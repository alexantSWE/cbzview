#include "decoder.h"

#include <avif/avif.h>
#include <jxl/decode.h>
#include <limits.h>
#include <png.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysinfo.h>
#include <turbojpeg.h>
#include <unistd.h>
#include <webp/decode.h>

#define MAX_IMAGE_WIDTH   65536u
#define MAX_IMAGE_HEIGHT  131072u
#define MAX_IMAGE_PIXELS  (64ULL * 1024ULL * 1024ULL)
#define SHRINK_THRESHOLD  ((size_t)32 * 1024 * 1024)

typedef struct {
    PageDecoder *dec;
    int thread_id;
    tjhandle tj;
    zip_t *za;
    unsigned char *cmyk_buf;
    size_t cmyk_buf_cap;
} WorkerContext;

static int check_image_dims(uint64_t w, uint64_t h, size_t channels, size_t *out_bytes)
{
    if (!out_bytes || channels == 0 || w == 0 || h == 0 ||
        w > MAX_IMAGE_WIDTH || h > MAX_IMAGE_HEIGHT)
        return 0;
    if (w > MAX_IMAGE_PIXELS / h)
        return 0;
    uint64_t pixels = w * h;
    if (pixels > SIZE_MAX / channels)
        return 0;
    *out_bytes = (size_t)pixels * channels;
    return 1;
}

static int ensure_pixel_buffer(unsigned char **buf, size_t *cap, size_t needed)
{
    if (*cap < needed || (*cap > SHRINK_THRESHOLD && needed < *cap / 2)) {
        unsigned char *replacement = malloc(needed);
        if (!replacement)
            return 0;
        free(*buf);
        *buf = replacement;
        *cap = needed;
    }
    return 1;
}

static int decode_jpeg(WorkerContext *ctx, const unsigned char *compressed, size_t size,
                       int *out_w, int *out_h, int *out_channels,
                       unsigned char **out_pixels, size_t *buf_cap)
{
    if (!ctx->tj || size > (size_t)ULONG_MAX)
        return 0;

    int width = 0, height = 0, subsamp = 0, colorspace = 0;
    if (tjDecompressHeader3(ctx->tj, compressed, (unsigned long)size,
                            &width, &height, &subsamp, &colorspace) != 0 ||
        width <= 0 || height <= 0)
        return 0;

    size_t needed = 0;
    if (!check_image_dims((uint64_t)width, (uint64_t)height, 3, &needed) ||
        !ensure_pixel_buffer(out_pixels, buf_cap, needed))
        return 0;

    if (colorspace == TJCS_CMYK || colorspace == TJCS_YCCK) {
        size_t cmyk_needed = 0;
        if (!check_image_dims((uint64_t)width, (uint64_t)height, 4, &cmyk_needed) ||
            !ensure_pixel_buffer(&ctx->cmyk_buf, &ctx->cmyk_buf_cap, cmyk_needed))
            return 0;
        if (tjDecompress2(ctx->tj, compressed, (unsigned long)size,
                          ctx->cmyk_buf, width, 0, height, TJPF_CMYK, TJFLAG_FASTDCT) != 0)
            return 0;

        const unsigned char *src = ctx->cmyk_buf;
        unsigned char *dst = *out_pixels;
        size_t total_pixels = (size_t)width * (size_t)height;
        for (size_t i = 0; i < total_pixels; i++) {
            unsigned int c = src[i * 4 + 0];
            unsigned int m = src[i * 4 + 1];
            unsigned int y = src[i * 4 + 2];
            unsigned int k = src[i * 4 + 3];
            dst[i * 3 + 0] = (unsigned char)(((255u - c) * (255u - k)) / 255u);
            dst[i * 3 + 1] = (unsigned char)(((255u - m) * (255u - k)) / 255u);
            dst[i * 3 + 2] = (unsigned char)(((255u - y) * (255u - k)) / 255u);
        }
    } else if (tjDecompress2(ctx->tj, compressed, (unsigned long)size,
                             *out_pixels, width, 0, height, TJPF_RGB, TJFLAG_FASTDCT) != 0) {
        return 0;
    }

    *out_w = width;
    *out_h = height;
    *out_channels = 3;
    return 1;
}

static int decode_webp(const unsigned char *compressed, size_t size,
                       int *out_w, int *out_h, int *out_channels,
                       unsigned char **out_pixels, size_t *buf_cap)
{
    int width = 0, height = 0;
    if (!WebPGetInfo(compressed, size, &width, &height) || width <= 0 || height <= 0)
        return 0;
    size_t needed = 0;
    if (!check_image_dims((uint64_t)width, (uint64_t)height, 4, &needed) ||
        !ensure_pixel_buffer(out_pixels, buf_cap, needed))
        return 0;
    if (!WebPDecodeRGBAInto(compressed, size, *out_pixels, needed, width * 4))
        return 0;
    *out_w = width;
    *out_h = height;
    *out_channels = 4;
    return 1;
}

static int decode_png(const unsigned char *compressed, size_t size,
                      int *out_w, int *out_h, int *out_channels,
                      unsigned char **out_pixels, size_t *buf_cap)
{
    png_image image;
    memset(&image, 0, sizeof(image));
    image.version = PNG_IMAGE_VERSION;
    if (!png_image_begin_read_from_memory(&image, compressed, size))
        return 0;

    size_t needed = 0;
    if (!check_image_dims(image.width, image.height, 4, &needed)) {
        png_image_free(&image);
        return 0;
    }
    image.format = PNG_FORMAT_RGBA;
    if (PNG_IMAGE_SIZE(image) != needed) {
        png_image_free(&image);
        return 0;
    }
    if (!ensure_pixel_buffer(out_pixels, buf_cap, needed)) {
        png_image_free(&image);
        return 0;
    }
    if (!png_image_finish_read(&image, NULL, *out_pixels, 0, NULL)) {
        png_image_free(&image);
        return 0;
    }
    *out_w = (int)image.width;
    *out_h = (int)image.height;
    *out_channels = 4;
    png_image_free(&image);
    return 1;
}

static int decode_avif(const unsigned char *compressed, size_t size,
                       int *out_w, int *out_h, int *out_channels,
                       unsigned char **out_pixels, size_t *buf_cap)
{
    avifDecoder *decoder = avifDecoderCreate();
    if (!decoder)
        return 0;
    decoder->maxThreads = 1;
    if (avifDecoderSetIOMemory(decoder, compressed, size) != AVIF_RESULT_OK ||
        avifDecoderParse(decoder) != AVIF_RESULT_OK ||
        avifDecoderNextImage(decoder) != AVIF_RESULT_OK || !decoder->image) {
        avifDecoderDestroy(decoder);
        return 0;
    }

    uint32_t w = decoder->image->width;
    uint32_t h = decoder->image->height;
    size_t needed = 0;
    if (!check_image_dims(w, h, 4, &needed) ||
        !ensure_pixel_buffer(out_pixels, buf_cap, needed)) {
        avifDecoderDestroy(decoder);
        return 0;
    }
    avifRGBImage rgb;
    avifRGBImageSetDefaults(&rgb, decoder->image);
    rgb.format = AVIF_RGB_FORMAT_RGBA;
    rgb.depth = 8;
    rgb.pixels = *out_pixels;
    rgb.rowBytes = w * 4u;
    avifResult res = avifImageYUVToRGB(decoder->image, &rgb);
    avifDecoderDestroy(decoder);
    if (res != AVIF_RESULT_OK)
        return 0;
    *out_w = (int)w;
    *out_h = (int)h;
    *out_channels = 4;
    return 1;
}

static int decode_jxl(const unsigned char *compressed, size_t size,
                      int *out_w, int *out_h, int *out_channels,
                      unsigned char **out_pixels, size_t *buf_cap)
{
    JxlDecoder *dec = JxlDecoderCreate(NULL);
    if (!dec)
        return 0;
    if (JxlDecoderSubscribeEvents(dec, JXL_DEC_BASIC_INFO | JXL_DEC_FULL_IMAGE) != JXL_DEC_SUCCESS ||
        JxlDecoderSetInput(dec, compressed, size) != JXL_DEC_SUCCESS) {
        JxlDecoderDestroy(dec);
        return 0;
    }
    JxlDecoderCloseInput(dec);

    JxlBasicInfo info;
    JxlPixelFormat format = {4, JXL_TYPE_UINT8, JXL_NATIVE_ENDIAN, 0};
    int w = 0, h = 0;
    size_t needed = 0;
    int got_basic_info = 0;
    int got_full_image = 0;
    for (;;) {
        JxlDecoderStatus status = JxlDecoderProcessInput(dec);
        if (status == JXL_DEC_ERROR || status == JXL_DEC_NEED_MORE_INPUT) {
            JxlDecoderDestroy(dec);
            return 0;
        }
        if (status == JXL_DEC_BASIC_INFO) {
            if (JxlDecoderGetBasicInfo(dec, &info) != JXL_DEC_SUCCESS ||
                !check_image_dims(info.xsize, info.ysize, 4, &needed)) {
                JxlDecoderDestroy(dec);
                return 0;
            }
            w = (int)info.xsize;
            h = (int)info.ysize;
            if (!ensure_pixel_buffer(out_pixels, buf_cap, needed)) {
                JxlDecoderDestroy(dec);
                return 0;
            }
            got_basic_info = 1;
        } else if (status == JXL_DEC_NEED_IMAGE_OUT_BUFFER) {
            if (!got_basic_info || !*out_pixels ||
                JxlDecoderSetImageOutBuffer(dec, &format, *out_pixels, needed) != JXL_DEC_SUCCESS) {
                JxlDecoderDestroy(dec);
                return 0;
            }
        } else if (status == JXL_DEC_FULL_IMAGE) {
            got_full_image = 1;
            break;
        } else if (status == JXL_DEC_SUCCESS) {
            break;
        }
    }
    JxlDecoderDestroy(dec);
    if (!got_basic_info || !got_full_image)
        return 0;
    *out_w = w;
    *out_h = h;
    *out_channels = 4;
    return 1;
}

static int decode_image(WorkerContext *ctx, const unsigned char *compressed, size_t size,
                        int *out_w, int *out_h, int *out_channels,
                        unsigned char **out_pixels, size_t *buf_cap)
{
    if (!compressed || size == 0)
        return 0;
    if (size >= 2 && compressed[0] == 0xff && compressed[1] == 0xd8)
        return decode_jpeg(ctx, compressed, size, out_w, out_h, out_channels, out_pixels, buf_cap);
    if (size >= 12 && memcmp(compressed, "RIFF", 4) == 0 && memcmp(compressed + 8, "WEBP", 4) == 0)
        return decode_webp(compressed, size, out_w, out_h, out_channels, out_pixels, buf_cap);
    if (size >= 8 && png_sig_cmp((png_const_bytep)compressed, 0, 8) == 0)
        return decode_png(compressed, size, out_w, out_h, out_channels, out_pixels, buf_cap);
    avifROData raw = {(const uint8_t *)compressed, size};
    if (avifPeekCompatibleFileType(&raw))
        return decode_avif(compressed, size, out_w, out_h, out_channels, out_pixels, buf_cap);
    if (JxlSignatureCheck(compressed, size) >= JXL_SIG_CODESTREAM)
        return decode_jxl(compressed, size, out_w, out_h, out_channels, out_pixels, buf_cap);
    return 0;
}

static int select_eviction_slot(PageDecoder *dec, int target_page)
{
    int best_slot = -1;
    int max_dist = -1;
    uint64_t oldest_access = UINT64_MAX;
    for (int i = 0; i < CACHE_CAPACITY; i++) {
        if (!dec->slots[i].in_progress) {
            if (dec->slots[i].page_idx == -1)
                return i;
            int dist = abs(dec->slots[i].page_idx - target_page);
            if (dist > max_dist || (dist == max_dist && dec->slots[i].last_access < oldest_access)) {
                max_dist = dist;
                oldest_access = dec->slots[i].last_access;
                best_slot = i;
            }
        }
    }
    return best_slot;
}

static void *worker_thread_func(void *arg)
{
    WorkerContext *ctx = arg;
    PageDecoder *dec = ctx->dec;
    ctx->tj = tjInitDecompress();
    ctx->za = archive_open_worker_handle(dec->arch);
    unsigned char *local_buf = NULL;
    size_t local_buf_cap = 0;
    if (!ctx->za) {
        if (ctx->tj)
            tjDestroy(ctx->tj);
        free(ctx);
        return NULL;
    }

    while (1) {
        pthread_mutex_lock(&dec->mutex);
        while (dec->running && dec->priority_count == 0)
            pthread_cond_wait(&dec->cond, &dec->mutex);
        if (!dec->running) {
            pthread_mutex_unlock(&dec->mutex);
            break;
        }

        int target_page = -1;
        int target_slot = -1;
        for (int i = 0; i < dec->priority_count; i++) {
            int p = dec->priority_queue[i];
            int already = 0;
            for (int s = 0; s < CACHE_CAPACITY; s++) {
                if (dec->slots[s].page_idx == p &&
                    (dec->slots[s].is_ready || dec->slots[s].in_progress || dec->slots[s].is_failed)) {
                    already = 1;
                    break;
                }
            }
            if (!already) {
                target_slot = select_eviction_slot(dec, dec->current_requested_page);
                if (target_slot >= 0) {
                    target_page = p;
                    dec->slots[target_slot].page_idx = p;
                    dec->slots[target_slot].width = 0;
                    dec->slots[target_slot].height = 0;
                    dec->slots[target_slot].channels = 0;
                    dec->slots[target_slot].in_progress = 1;
                    dec->slots[target_slot].is_ready = 0;
                    dec->slots[target_slot].is_failed = 0;
                    break;
                }
            }
        }
        if (target_page == -1) {
            dec->priority_count = 0;
            pthread_mutex_unlock(&dec->mutex);
            continue;
        }
        pthread_mutex_unlock(&dec->mutex);

        size_t compressed_size = 0;
        unsigned char *compressed = archive_read_file_worker(dec->arch, ctx->za, target_page, &compressed_size);
        int w = 0, h = 0, ch = 0, success = 0;
        if (compressed) {
            success = decode_image(ctx, compressed, compressed_size, &w, &h, &ch,
                                   &local_buf, &local_buf_cap);
            free(compressed);
        }

        DecoderWakeCallback wake_cb = NULL;
        void *wake_ud = NULL;
        pthread_mutex_lock(&dec->mutex);
        if (target_slot >= 0 && dec->slots[target_slot].page_idx == target_page) {
            if (success) {
                unsigned char *tmp_ptr = dec->slots[target_slot].rgba;
                size_t tmp_cap = dec->slots[target_slot].buffer_capacity;
                dec->slots[target_slot].rgba = local_buf;
                dec->slots[target_slot].buffer_capacity = local_buf_cap;
                dec->slots[target_slot].width = w;
                dec->slots[target_slot].height = h;
                dec->slots[target_slot].channels = ch;
                dec->slots[target_slot].is_ready = 1;
                dec->slots[target_slot].is_failed = 0;
                dec->slots[target_slot].in_progress = 0;
                dec->slots[target_slot].last_access = ++dec->tick_counter;
                local_buf = tmp_ptr;
                local_buf_cap = tmp_cap;
            } else {
                dec->slots[target_slot].width = 0;
                dec->slots[target_slot].height = 0;
                dec->slots[target_slot].channels = 0;
                dec->slots[target_slot].is_ready = 0;
                dec->slots[target_slot].is_failed = 1;
                dec->slots[target_slot].in_progress = 0;
                dec->slots[target_slot].last_access = ++dec->tick_counter;
            }
        }
        wake_cb = dec->wake_cb;
        wake_ud = dec->wake_userdata;
        pthread_mutex_unlock(&dec->mutex);
        if (wake_cb)
            wake_cb(wake_ud);
    }

    archive_close_worker_handle(ctx->za);
    if (ctx->tj)
        tjDestroy(ctx->tj);
    free(ctx->cmyk_buf);
    free(local_buf);
    free(ctx);
    return NULL;
}

PageDecoder *decoder_init(CBZArchive *arch)
{
    if (!arch)
        return NULL;
    PageDecoder *dec = calloc(1, sizeof(*dec));
    if (!dec)
        return NULL;
    dec->arch = arch;
    dec->running = 1;
    dec->current_requested_page = -1;
    for (int i = 0; i < CACHE_CAPACITY; i++)
        dec->slots[i].page_idx = -1;
    pthread_mutex_init(&dec->mutex, NULL);
    pthread_cond_init(&dec->cond, NULL);

    int nprocs = get_nprocs();
    int requested_threads = (nprocs > 1) ? (nprocs - 1) : 1;
    if (requested_threads > 8)
        requested_threads = 8;
    dec->threads = calloc((size_t)requested_threads, sizeof(pthread_t));
    if (!dec->threads) {
        pthread_mutex_destroy(&dec->mutex);
        pthread_cond_destroy(&dec->cond);
        free(dec);
        return NULL;
    }
    dec->num_threads = 0;
    for (int i = 0; i < requested_threads; i++) {
        WorkerContext *ctx = calloc(1, sizeof(*ctx));
        if (!ctx)
            break;
        ctx->dec = dec;
        ctx->thread_id = i;
        if (pthread_create(&dec->threads[dec->num_threads], NULL, worker_thread_func, ctx) != 0) {
            free(ctx);
            break;
        }
        dec->num_threads++;
    }
    if (dec->num_threads == 0) {
        decoder_cleanup(dec);
        return NULL;
    }
    return dec;
}

void decoder_set_wake_callback(PageDecoder *dec, DecoderWakeCallback cb, void *userdata)
{
    if (!dec)
        return;
    pthread_mutex_lock(&dec->mutex);
    dec->wake_cb = cb;
    dec->wake_userdata = userdata;
    pthread_mutex_unlock(&dec->mutex);
}

void decoder_request_page(PageDecoder *dec, int page_idx, int direction)
{
    if (!dec || !dec->arch || dec->arch->total_pages <= 0)
        return;
    pthread_mutex_lock(&dec->mutex);
    dec->current_requested_page = page_idx;
    dec->priority_count = 0;
    int dir = (direction >= 0) ? 1 : -1;
    int candidates[8] = {page_idx, page_idx + dir, page_idx + 2 * dir, page_idx - dir,
                         page_idx + 3 * dir, page_idx + 4 * dir, page_idx - 2 * dir,
                         page_idx + 5 * dir};
    for (int i = 0; i < 8 && dec->priority_count < CACHE_CAPACITY; i++) {
        int p = candidates[i];
        if (p >= 0 && p < dec->arch->total_pages)
            dec->priority_queue[dec->priority_count++] = p;
    }
    pthread_cond_broadcast(&dec->cond);
    pthread_mutex_unlock(&dec->mutex);
}

int decoder_get_slot_index_locked(PageDecoder *dec, int page_idx)
{
    if (!dec)
        return -1;
    for (int i = 0; i < CACHE_CAPACITY; i++) {
        if (dec->slots[i].page_idx == page_idx && dec->slots[i].is_ready) {
            dec->slots[i].last_access = ++dec->tick_counter;
            return i;
        }
    }
    return -1;
}

DecodedSlot *decoder_get_slot_locked(PageDecoder *dec, int page_idx)
{
    int idx = decoder_get_slot_index_locked(dec, page_idx);
    return (idx >= 0) ? &dec->slots[idx] : NULL;
}

int decoder_is_page_failed_locked(PageDecoder *dec, int page_idx)
{
    if (!dec)
        return 0;
    for (int i = 0; i < CACHE_CAPACITY; i++) {
        if (dec->slots[i].page_idx == page_idx && dec->slots[i].is_failed)
            return 1;
    }
    return 0;
}

void decoder_lock(PageDecoder *dec)
{
    if (dec)
        pthread_mutex_lock(&dec->mutex);
}

void decoder_unlock(PageDecoder *dec)
{
    if (dec)
        pthread_mutex_unlock(&dec->mutex);
}

void decoder_cleanup(PageDecoder *dec)
{
    if (!dec)
        return;
    pthread_mutex_lock(&dec->mutex);
    dec->running = 0;
    dec->wake_cb = NULL;
    dec->wake_userdata = NULL;
    pthread_cond_broadcast(&dec->cond);
    pthread_mutex_unlock(&dec->mutex);
    for (int i = 0; i < dec->num_threads; i++)
        pthread_join(dec->threads[i], NULL);
    free(dec->threads);
    for (int i = 0; i < CACHE_CAPACITY; i++)
        free(dec->slots[i].rgba);
    pthread_mutex_destroy(&dec->mutex);
    pthread_cond_destroy(&dec->cond);
    free(dec);
}
