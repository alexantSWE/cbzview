#include "test_harness.h"
#include "decoder.h"

#include <limits.h>
#include <png.h>
#include <pthread.h>
#include <time.h>
#include <turbojpeg.h>
#include <webp/encode.h>

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int wake_count;
} TestWakeState;

static void test_wake_cb(void *ud)
{
    TestWakeState *ws = ud;
    pthread_mutex_lock(&ws->mu);
    ws->wake_count++;
    pthread_cond_broadcast(&ws->cv);
    pthread_mutex_unlock(&ws->mu);
}

static int add_zip_blob(zip_t *z, const char *name, const void *data, size_t len)
{
    void *copy = malloc(len ? len : 1);
    if (!copy)
        return 0;
    if (len > 0)
        memcpy(copy, data, len);
    zip_source_t *src = zip_source_buffer(z, copy, len, 1);
    if (!src) {
        free(copy);
        return 0;
    }
    if (zip_file_add(z, name, src, ZIP_FL_ENC_UTF_8) < 0) {
        zip_source_free(src);
        return 0;
    }
    return 1;
}

static unsigned char *make_solid_jpeg(int w, int h, unsigned char r, unsigned char g, unsigned char b,
                                      unsigned long *out_len)
{
    unsigned char *rgb = malloc((size_t)w * (size_t)h * 3);
    if (!rgb)
        return NULL;
    for (int i = 0; i < w * h; i++) {
        rgb[i * 3 + 0] = r;
        rgb[i * 3 + 1] = g;
        rgb[i * 3 + 2] = b;
    }
    tjhandle tj = tjInitCompress();
    unsigned char *jpg = NULL;
    *out_len = 0;
    if (tj) {
        if (tjCompress2(tj, rgb, w, 0, h, TJPF_RGB, &jpg, out_len, TJSAMP_444, 95, 0) != 0) {
            tjFree(jpg);
            jpg = NULL;
        }
        tjDestroy(tj);
    }
    free(rgb);
    return jpg;
}

static unsigned char *make_solid_cmyk_jpeg(int w, int h,
                                           unsigned char c, unsigned char m,
                                           unsigned char y, unsigned char k,
                                           unsigned long *out_len)
{
    unsigned char *cmyk = malloc((size_t)w * (size_t)h * 4);
    if (!cmyk)
        return NULL;
    for (int i = 0; i < w * h; i++) {
        cmyk[i * 4 + 0] = c;
        cmyk[i * 4 + 1] = m;
        cmyk[i * 4 + 2] = y;
        cmyk[i * 4 + 3] = k;
    }
    tjhandle tj = tjInitCompress();
    unsigned char *jpg = NULL;
    *out_len = 0;
    if (tj) {
        if (tjCompress2(tj, cmyk, w, 0, h, TJPF_CMYK, &jpg, out_len, TJSAMP_444, 95, 0) != 0) {
            tjFree(jpg);
            jpg = NULL;
        }
        tjDestroy(tj);
    }
    free(cmyk);
    return jpg;
}

static unsigned char *make_solid_png(int w, int h, unsigned char r, unsigned char g, unsigned char b,
                                     size_t *out_len)
{
    unsigned char *rgba = malloc((size_t)w * (size_t)h * 4);
    if (!rgba)
        return NULL;
    for (int i = 0; i < w * h; i++) {
        rgba[i * 4 + 0] = r;
        rgba[i * 4 + 1] = g;
        rgba[i * 4 + 2] = b;
        rgba[i * 4 + 3] = 255;
    }
    png_image img;
    memset(&img, 0, sizeof(img));
    img.version = PNG_IMAGE_VERSION;
    img.width = (png_uint_32)w;
    img.height = (png_uint_32)h;
    img.format = PNG_FORMAT_RGBA;
    png_alloc_size_t sz = 0;
    unsigned char *buf = NULL;
    if (png_image_write_to_memory(&img, NULL, &sz, 0, rgba, 0, NULL)) {
        buf = malloc(sz);
        if (buf && !png_image_write_to_memory(&img, buf, &sz, 0, rgba, 0, NULL)) {
            free(buf);
            buf = NULL;
        }
    }
    png_image_free(&img);
    free(rgba);
    *out_len = buf ? (size_t)sz : 0;
    return buf;
}

static unsigned char *make_solid_webp(int w, int h, unsigned char r, unsigned char g, unsigned char b,
                                      size_t *out_len)
{
    unsigned char *rgba = malloc((size_t)w * (size_t)h * 4);
    if (!rgba)
        return NULL;
    for (int i = 0; i < w * h; i++) {
        rgba[i * 4 + 0] = r;
        rgba[i * 4 + 1] = g;
        rgba[i * 4 + 2] = b;
        rgba[i * 4 + 3] = 255;
    }
    uint8_t *out = NULL;
    *out_len = WebPEncodeLosslessRGBA(rgba, w, h, w * 4, &out);
    free(rgba);
    return out;
}

static int wait_for_page_done(PageDecoder *dec, TestWakeState *ws, int page_idx)
{
    for (int tries = 0; tries < 200; tries++) {
        decoder_lock(dec);
        DecodedSlot *slot = decoder_get_slot_locked(dec, page_idx);
        int ready = slot != NULL;
        int failed = decoder_is_page_failed_locked(dec, page_idx);
        decoder_unlock(dec);
        if (ready)
            return 1;
        if (failed)
            return -1;
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 20 * 1000 * 1000;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec += 1;
            ts.tv_nsec -= 1000000000L;
        }
        pthread_mutex_lock(&ws->mu);
        pthread_cond_timedwait(&ws->cv, &ws->mu, &ts);
        pthread_mutex_unlock(&ws->mu);
    }
    return 0;
}

static void test_decoder_real_formats_and_corrupt_handling(void)
{
    char tmp[PATH_MAX], cbz[PATH_MAX];
    ASSERT_TRUE(test_make_tmpdir(tmp, sizeof(tmp)));
    ASSERT_TRUE(test_join_path(cbz, sizeof(cbz), tmp, "formats.cbz"));
    int err = 0;
    zip_t *z = zip_open(cbz, ZIP_CREATE | ZIP_TRUNCATE, &err);
    ASSERT_NOT_NULL(z);

    unsigned long jpg_len = 0;
    unsigned char *jpg = make_solid_jpeg(16, 12, 10, 200, 30, &jpg_len);
    ASSERT_NOT_NULL(jpg);
    ASSERT_TRUE(add_zip_blob(z, "01_rgb.jpg", jpg, jpg_len));
    tjFree(jpg);

    unsigned long cmyk_len = 0;
    unsigned char *cmyk_jpg = make_solid_cmyk_jpeg(12, 10, 0, 255, 255, 0, &cmyk_len);
    ASSERT_NOT_NULL(cmyk_jpg);
    ASSERT_TRUE(add_zip_blob(z, "02_cmyk.jpg", cmyk_jpg, cmyk_len));
    tjFree(cmyk_jpg);

    size_t png_len = 0;
    unsigned char *png = make_solid_png(14, 18, 20, 40, 240, &png_len);
    ASSERT_NOT_NULL(png);
    ASSERT_TRUE(add_zip_blob(z, "03_rgba.png", png, png_len));
    free(png);

    size_t webp_len = 0;
    unsigned char *webp = make_solid_webp(10, 14, 230, 210, 15, &webp_len);
    ASSERT_NOT_NULL(webp);
    ASSERT_TRUE(add_zip_blob(z, "04_lossless.webp", webp, webp_len));
    WebPFree(webp);

    const unsigned char bad_jpg[] = {0xff, 0xd8, 0x00, 0x11, 0x22, 0x33};
    ASSERT_TRUE(add_zip_blob(z, "05_corrupt.jpg", bad_jpg, sizeof(bad_jpg)));
    const unsigned char bad_jxl[] = {0xff, 0x0a, 0xde, 0xad, 0xbe, 0xef};
    ASSERT_TRUE(add_zip_blob(z, "06_corrupt.jxl", bad_jxl, sizeof(bad_jxl)));
    ASSERT_EQ_INT(0, zip_close(z));

    CBZArchive *arch = archive_open(cbz);
    ASSERT_NOT_NULL(arch);
    ASSERT_EQ_INT(6, arch->total_pages);
    PageDecoder *dec = decoder_init(arch);
    ASSERT_NOT_NULL(dec);
    TestWakeState ws = { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, 0 };
    decoder_set_wake_callback(dec, test_wake_cb, &ws);
    decoder_request_page(dec, 0, 1);

    ASSERT_EQ_INT(1, wait_for_page_done(dec, &ws, 0));
    decoder_lock(dec);
    DecodedSlot *s0 = decoder_get_slot_locked(dec, 0);
    ASSERT_NOT_NULL(s0);
    ASSERT_EQ_INT(16, s0->width);
    ASSERT_EQ_INT(12, s0->height);
    ASSERT_EQ_INT(3, s0->channels);
    ASSERT_TRUE(abs((int)s0->rgba[0] - 10) <= 5);
    ASSERT_TRUE(abs((int)s0->rgba[1] - 200) <= 5);
    ASSERT_TRUE(abs((int)s0->rgba[2] - 30) <= 5);
    decoder_unlock(dec);

    ASSERT_EQ_INT(1, wait_for_page_done(dec, &ws, 1));
    decoder_lock(dec);
    DecodedSlot *s1 = decoder_get_slot_locked(dec, 1);
    ASSERT_NOT_NULL(s1);
    ASSERT_EQ_INT(12, s1->width);
    ASSERT_EQ_INT(10, s1->height);
    ASSERT_EQ_INT(3, s1->channels);
    ASSERT_TRUE(s1->rgba[0] > 235 && s1->rgba[1] < 20 && s1->rgba[2] < 20);
    decoder_unlock(dec);

    ASSERT_EQ_INT(1, wait_for_page_done(dec, &ws, 2));
    decoder_lock(dec);
    DecodedSlot *s2 = decoder_get_slot_locked(dec, 2);
    ASSERT_NOT_NULL(s2);
    ASSERT_EQ_INT(14, s2->width);
    ASSERT_EQ_INT(18, s2->height);
    ASSERT_EQ_INT(4, s2->channels);
    ASSERT_EQ_INT(20, s2->rgba[0]);
    ASSERT_EQ_INT(40, s2->rgba[1]);
    ASSERT_EQ_INT(240, s2->rgba[2]);
    ASSERT_EQ_INT(255, s2->rgba[3]);
    decoder_unlock(dec);

    ASSERT_EQ_INT(1, wait_for_page_done(dec, &ws, 3));
    decoder_lock(dec);
    DecodedSlot *s3 = decoder_get_slot_locked(dec, 3);
    ASSERT_NOT_NULL(s3);
    ASSERT_EQ_INT(10, s3->width);
    ASSERT_EQ_INT(14, s3->height);
    ASSERT_EQ_INT(4, s3->channels);
    ASSERT_EQ_INT(230, s3->rgba[0]);
    ASSERT_EQ_INT(210, s3->rgba[1]);
    ASSERT_EQ_INT(15, s3->rgba[2]);
    ASSERT_EQ_INT(255, s3->rgba[3]);
    decoder_unlock(dec);

    ASSERT_EQ_INT(-1, wait_for_page_done(dec, &ws, 4));
    ASSERT_EQ_INT(-1, wait_for_page_done(dec, &ws, 5));
    ASSERT_TRUE(ws.wake_count >= 6);
    decoder_cleanup(dec);
    archive_close(arch);
    pthread_mutex_destroy(&ws.mu);
    pthread_cond_destroy(&ws.cv);
    test_rm_rf(tmp);
}

static void test_decoder_eviction_and_rapid_retargeting(void)
{
    char tmp[PATH_MAX], cbz[PATH_MAX];
    ASSERT_TRUE(test_make_tmpdir(tmp, sizeof(tmp)));
    ASSERT_TRUE(test_join_path(cbz, sizeof(cbz), tmp, "evict32.cbz"));
    int err = 0;
    zip_t *z = zip_open(cbz, ZIP_CREATE | ZIP_TRUNCATE, &err);
    ASSERT_NOT_NULL(z);
    for (int i = 0; i < 32; i++) {
        char name[32];
        snprintf(name, sizeof(name), "p_%02d.png", i);
        size_t len = 0;
        unsigned char *png = make_solid_png(8, 8, (unsigned char)(i * 7), 100, 150, &len);
        ASSERT_NOT_NULL(png);
        ASSERT_TRUE(add_zip_blob(z, name, png, len));
        free(png);
    }
    ASSERT_EQ_INT(0, zip_close(z));
    CBZArchive *arch = archive_open(cbz);
    ASSERT_NOT_NULL(arch);
    PageDecoder *dec = decoder_init(arch);
    ASSERT_NOT_NULL(dec);
    TestWakeState ws = { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, 0 };
    decoder_set_wake_callback(dec, test_wake_cb, &ws);
    for (int p = 0; p < 32; p += 3) {
        decoder_request_page(dec, p, 1);
        ASSERT_EQ_INT(1, wait_for_page_done(dec, &ws, p));
    }
    decoder_request_page(dec, 30, -1);
    ASSERT_EQ_INT(1, wait_for_page_done(dec, &ws, 30));
    ASSERT_EQ_INT(1, wait_for_page_done(dec, &ws, 29));
    decoder_lock(dec);
    DecodedSlot *s30 = decoder_get_slot_locked(dec, 30);
    ASSERT_NOT_NULL(s30);
    ASSERT_EQ_INT(30 * 7, s30->rgba[0]);
    decoder_unlock(dec);
    decoder_cleanup(dec);
    archive_close(arch);
    pthread_mutex_destroy(&ws.mu);
    pthread_cond_destroy(&ws.cv);
    test_rm_rf(tmp);
}

static void test_decoder_null_safety(void)
{
    ASSERT_NULL(decoder_init(NULL));
    decoder_cleanup(NULL);
    decoder_request_page(NULL, 0, 1);
    ASSERT_NULL(decoder_get_slot_locked(NULL, 0));
    ASSERT_EQ_INT(0, decoder_is_page_failed_locked(NULL, 0));
}

void run_decoder_tests(void)
{
    RUN_TEST(test_decoder_real_formats_and_corrupt_handling);
    RUN_TEST(test_decoder_eviction_and_rapid_retargeting);
    RUN_TEST(test_decoder_null_safety);
}
