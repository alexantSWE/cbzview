#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "decoder.h"

#include <avif/avif.h>
#include <jxl/decode.h>
#include <limits.h>
#include <png.h>
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/sysinfo.h>
#include <turbojpeg.h>
#include <unistd.h>
#include <webp/decode.h>

#define MAX_IMAGE_WIDTH 65536u
#define MAX_IMAGE_HEIGHT 131072u
#define MAX_IMAGE_PIXELS (64ULL * 1024ULL * 1024ULL)
#define SHRINK_THRESHOLD ((size_t)12 * 1024 * 1024)
#define HUGEPAGE_MIN_BYTES ((size_t)4 * 1024 * 1024)

typedef struct {
  PageDecoder *dec;
  int thread_id;
  tjhandle tj;
  avifDecoder *avif;
  JxlDecoder *jxl;
  ArchiveWorkerScratch *scratch;
  unsigned char *cmyk_buf;
  size_t cmyk_buf_cap;
  png_bytep *png_rows;
  size_t png_rows_cap;
} WorkerContext;

static inline int check_image_dims(uint64_t w, uint64_t h, size_t channels,
                                   size_t *out_bytes) {
  if (!out_bytes || channels == 0 || w == 0 || h == 0 || w > MAX_IMAGE_WIDTH ||
      h > MAX_IMAGE_HEIGHT)
    return 0;
  if (w > MAX_IMAGE_PIXELS / h)
    return 0;
  uint64_t pixels = w * h;
  if (pixels > SIZE_MAX / channels)
    return 0;
  *out_bytes = (size_t)pixels * channels;
  return 1;
}

static int ensure_pixel_buffer(unsigned char **buf, size_t *cap,
                               size_t needed) {
  if (*cap < needed || (*cap > SHRINK_THRESHOLD && needed < *cap / 2)) {
    size_t alloc_sz = needed;
    if (*cap < needed && alloc_sz <= SIZE_MAX - (alloc_sz >> 3))
      alloc_sz += (alloc_sz >> 3);

    unsigned char *replacement = NULL;
    if (alloc_sz >= HUGEPAGE_MIN_BYTES) {
      void *aligned = NULL;
      if (posix_memalign(&aligned, 4096, alloc_sz) == 0)
        replacement = aligned;
    }
    if (!replacement)
      replacement = malloc(alloc_sz);
    if (!replacement)
      return 0;

#if defined(MADV_HUGEPAGE)
    if (alloc_sz >= HUGEPAGE_MIN_BYTES) {
      uintptr_t raw = (uintptr_t)replacement;
      uintptr_t a_start = (raw + 4095u) & ~(uintptr_t)4095u;
      uintptr_t a_end = (raw + alloc_sz) & ~(uintptr_t)4095u;
      if (a_end > a_start)
        madvise((void *)a_start, (size_t)(a_end - a_start), MADV_HUGEPAGE);
    }
#endif

    free(*buf);
    *buf = replacement;
    *cap = alloc_sz;
  }
  return 1;
}

/* ---------- JPEG Decoder (libjpeg-turbo + Grayscale Fast Path) ---------- */

static int decode_jpeg(WorkerContext *ctx, const unsigned char *compressed,
                       size_t size, int *out_w, int *out_h, int *out_channels,
                       unsigned char **out_pixels, size_t *buf_cap) {
  if (!ctx->tj || size > (size_t)ULONG_MAX)
    return 0;

  int width = 0, height = 0, subsamp = 0, colorspace = 0;
  if (tjDecompressHeader3(ctx->tj, compressed, (unsigned long)size, &width,
                          &height, &subsamp, &colorspace) != 0 ||
      width <= 0 || height <= 0)
    return 0;

  if (colorspace == TJCS_GRAY) {
    size_t needed = 0;
    if (!check_image_dims((uint64_t)width, (uint64_t)height, 1, &needed) ||
        !ensure_pixel_buffer(out_pixels, buf_cap, needed))
      return 0;
    if (tjDecompress2(ctx->tj, compressed, (unsigned long)size, *out_pixels,
                      width, 0, height, TJPF_GRAY, TJFLAG_FASTDCT) != 0)
      return 0;
    *out_w = width;
    *out_h = height;
    *out_channels = 1;
    return 1;
  }

  size_t needed = 0;
  if (!check_image_dims((uint64_t)width, (uint64_t)height, 3, &needed) ||
      !ensure_pixel_buffer(out_pixels, buf_cap, needed))
    return 0;

  if (colorspace == TJCS_CMYK || colorspace == TJCS_YCCK) {
    size_t cmyk_needed = 0;
    if (!check_image_dims((uint64_t)width, (uint64_t)height, 4, &cmyk_needed) ||
        !ensure_pixel_buffer(&ctx->cmyk_buf, &ctx->cmyk_buf_cap, cmyk_needed))
      return 0;
    if (tjDecompress2(ctx->tj, compressed, (unsigned long)size, ctx->cmyk_buf,
                      width, 0, height, TJPF_CMYK, TJFLAG_FASTDCT) != 0)
      return 0;

    const unsigned char *restrict src = ctx->cmyk_buf;
    unsigned char *restrict dst = *out_pixels;
    size_t total_pixels = (size_t)width * (size_t)height;
    for (size_t i = 0; i < total_pixels; i++) {
      unsigned int inv_k = 255u - (unsigned int)src[i * 4 + 3];
      unsigned int r = (255u - (unsigned int)src[i * 4 + 0]) * inv_k;
      unsigned int g = (255u - (unsigned int)src[i * 4 + 1]) * inv_k;
      unsigned int b = (255u - (unsigned int)src[i * 4 + 2]) * inv_k;
      dst[i * 3 + 0] = (unsigned char)((r + 1u + (r >> 8)) >> 8);
      dst[i * 3 + 1] = (unsigned char)((g + 1u + (g >> 8)) >> 8);
      dst[i * 3 + 2] = (unsigned char)((b + 1u + (b >> 8)) >> 8);
    }
  } else if (tjDecompress2(ctx->tj, compressed, (unsigned long)size,
                           *out_pixels, width, 0, height, TJPF_RGB,
                           TJFLAG_FASTDCT) != 0) {
    return 0;
  }

  *out_w = width;
  *out_h = height;
  *out_channels = 3;
  return 1;
}

/* ---------- WebP Decoder (Single-Pass Direct RGBA) ---------- */

static int decode_webp(const unsigned char *compressed, size_t size, int *out_w,
                       int *out_h, int *out_channels,
                       unsigned char **out_pixels, size_t *buf_cap) {
  WebPDecoderConfig cfg;
  if (!WebPInitDecoderConfig(&cfg))
    return 0;
  if (WebPGetFeatures(compressed, size, &cfg.input) != VP8_STATUS_OK ||
      cfg.input.width <= 0 || cfg.input.height <= 0)
    return 0;

  int width = cfg.input.width;
  int height = cfg.input.height;
  size_t needed = 0;
  if (!check_image_dims((uint64_t)width, (uint64_t)height, 4, &needed) ||
      !ensure_pixel_buffer(out_pixels, buf_cap, needed))
    return 0;

  cfg.output.colorspace = MODE_RGBA;
  cfg.output.is_external_memory = 1;
  cfg.output.u.RGBA.rgba = *out_pixels;
  cfg.output.u.RGBA.stride = width * 4;
  cfg.output.u.RGBA.size = needed;
  cfg.options.use_threads = 0;
  cfg.options.no_fancy_upsampling = 1;

  VP8StatusCode st = WebPDecode(compressed, size, &cfg);
  WebPFreeDecBuffer(&cfg.output);
  if (st != VP8_STATUS_OK)
    return 0;

  *out_w = width;
  *out_h = height;
  *out_channels = 4;
  return 1;
}

/* ---------- Low-Level Direct libpng Decoder ---------- */

typedef struct {
  const unsigned char *data;
  size_t size;
  size_t offset;
} PngMemReader;

static void png_mem_read_cb(png_structp png_ptr, png_bytep out_bytes,
                            png_size_t count) {
  PngMemReader *r = (PngMemReader *)png_get_io_ptr(png_ptr);
  if (!r || count > r->size - r->offset) {
    png_error(png_ptr, "PNG EOF");
    return;
  }
  memcpy(out_bytes, r->data + r->offset, count);
  r->offset += count;
}

static void png_silent_error_cb(png_structp png_ptr, png_const_charp msg) {
  (void)msg;
  png_longjmp(png_ptr, 1);
}

static void png_silent_warn_cb(png_structp png_ptr, png_const_charp msg) {
  (void)png_ptr;
  (void)msg;
}

static int decode_png(WorkerContext *ctx, const unsigned char *compressed,
                      size_t size, int *out_w, int *out_h, int *out_channels,
                      unsigned char **out_pixels, size_t *buf_cap) {
  png_structp png_ptr = png_create_read_struct(
      PNG_LIBPNG_VER_STRING, NULL, png_silent_error_cb, png_silent_warn_cb);
  if (!png_ptr)
    return 0;

  png_infop info_ptr = png_create_info_struct(png_ptr);
  if (!info_ptr) {
    png_destroy_read_struct(&png_ptr, NULL, NULL);
    return 0;
  }

  if (setjmp(png_jmpbuf(png_ptr))) {
    png_destroy_read_struct(&png_ptr, &info_ptr, NULL);
    return 0;
  }

  png_set_crc_action(png_ptr, PNG_CRC_QUIET_USE, PNG_CRC_QUIET_USE);
#if defined(PNG_SKIP_sRGB_CHECK_PROFILE)
  png_set_option(png_ptr, PNG_SKIP_sRGB_CHECK_PROFILE, PNG_OPTION_ON);
#endif

  PngMemReader reader = {compressed, size, 0};
  png_set_read_fn(png_ptr, &reader, png_mem_read_cb);
  png_read_info(png_ptr, info_ptr);

  png_uint_32 w = 0, h = 0;
  int bit_depth = 0, color_type = 0;
  png_get_IHDR(png_ptr, info_ptr, &w, &h, &bit_depth, &color_type, NULL, NULL,
               NULL);

  int has_trns = (png_get_valid(png_ptr, info_ptr, PNG_INFO_tRNS) != 0);
  int is_pure_gray = (color_type == PNG_COLOR_TYPE_GRAY && !has_trns);
  int target_ch = is_pure_gray ? 1 : 4;

  if (bit_depth == 16)
    png_set_strip_16(png_ptr);

  if (is_pure_gray) {
    if (bit_depth < 8)
      png_set_expand_gray_1_2_4_to_8(png_ptr);
  } else {
    if (color_type == PNG_COLOR_TYPE_PALETTE)
      png_set_palette_to_rgb(png_ptr);
    if (color_type == PNG_COLOR_TYPE_GRAY && bit_depth < 8)
      png_set_expand_gray_1_2_4_to_8(png_ptr);
    if (has_trns)
      png_set_tRNS_to_alpha(png_ptr);
    if (color_type == PNG_COLOR_TYPE_GRAY ||
        color_type == PNG_COLOR_TYPE_GRAY_ALPHA)
      png_set_gray_to_rgb(png_ptr);
    if (color_type == PNG_COLOR_TYPE_RGB || color_type == PNG_COLOR_TYPE_GRAY ||
        color_type == PNG_COLOR_TYPE_PALETTE)
      png_set_filler(png_ptr, 0xFF, PNG_FILLER_AFTER);
  }

  png_read_update_info(png_ptr, info_ptr);

  size_t needed = 0;
  if (!check_image_dims((uint64_t)w, (uint64_t)h, (size_t)target_ch, &needed)) {
    png_destroy_read_struct(&png_ptr, &info_ptr, NULL);
    return 0;
  }

  size_t stride = (size_t)w * (size_t)target_ch;
  if (png_get_rowbytes(png_ptr, info_ptr) != stride ||
      !ensure_pixel_buffer(out_pixels, buf_cap, needed)) {
    png_destroy_read_struct(&png_ptr, &info_ptr, NULL);
    return 0;
  }

  if (ctx->png_rows_cap < (size_t)h) {
    png_bytep *rows = realloc(ctx->png_rows, (size_t)h * sizeof(*rows));
    if (!rows) {
      png_destroy_read_struct(&png_ptr, &info_ptr, NULL);
      return 0;
    }
    ctx->png_rows = rows;
    ctx->png_rows_cap = (size_t)h;
  }

  unsigned char *base = *out_pixels;
  for (png_uint_32 y = 0; y < h; y++)
    ctx->png_rows[y] = base + (size_t)y * stride;

  png_read_image(png_ptr, ctx->png_rows);
  png_destroy_read_struct(&png_ptr, &info_ptr, NULL);

  *out_w = (int)w;
  *out_h = (int)h;
  *out_channels = target_ch;
  return 1;
}

/* ---------- AVIF & JXL Decoders (Reusable Per-Worker Handles) ---------- */

static int decode_avif(WorkerContext *ctx, const unsigned char *compressed,
                       size_t size, int *out_w, int *out_h, int *out_channels,
                       unsigned char **out_pixels, size_t *buf_cap) {
  if (!ctx->avif) {
    ctx->avif = avifDecoderCreate();
    if (!ctx->avif)
      return 0;
    ctx->avif->maxThreads = 1;
    ctx->avif->strictFlags = AVIF_STRICT_DISABLED;
  }

  avifDecoder *decoder = ctx->avif;
  if (avifDecoderSetIOMemory(decoder, compressed, size) != AVIF_RESULT_OK ||
      avifDecoderParse(decoder) != AVIF_RESULT_OK ||
      avifDecoderNextImage(decoder) != AVIF_RESULT_OK || !decoder->image) {
    return 0;
  }

  uint32_t w = decoder->image->width;
  uint32_t h = decoder->image->height;
  size_t needed = 0;
  if (!check_image_dims(w, h, 4, &needed) ||
      !ensure_pixel_buffer(out_pixels, buf_cap, needed))
    return 0;

  avifRGBImage rgb;
  avifRGBImageSetDefaults(&rgb, decoder->image);
  rgb.format = AVIF_RGB_FORMAT_RGBA;
  rgb.depth = 8;
  rgb.chromaUpsampling = AVIF_CHROMA_UPSAMPLING_FASTEST;
  rgb.pixels = *out_pixels;
  rgb.rowBytes = w * 4u;
  if (avifImageYUVToRGB(decoder->image, &rgb) != AVIF_RESULT_OK)
    return 0;

  *out_w = (int)w;
  *out_h = (int)h;
  *out_channels = 4;
  return 1;
}

static int decode_jxl(WorkerContext *ctx, const unsigned char *compressed,
                      size_t size, int *out_w, int *out_h, int *out_channels,
                      unsigned char **out_pixels, size_t *buf_cap) {
  if (!ctx->jxl) {
    ctx->jxl = JxlDecoderCreate(NULL);
    if (!ctx->jxl)
      return 0;
  } else {
    JxlDecoderReset(ctx->jxl);
  }

  JxlDecoder *dec = ctx->jxl;
  if (JxlDecoderSubscribeEvents(dec, JXL_DEC_BASIC_INFO | JXL_DEC_FULL_IMAGE) !=
          JXL_DEC_SUCCESS ||
      JxlDecoderSetInput(dec, compressed, size) != JXL_DEC_SUCCESS)
    return 0;
  JxlDecoderCloseInput(dec);

  JxlBasicInfo info;
  JxlPixelFormat format = {4, JXL_TYPE_UINT8, JXL_NATIVE_ENDIAN, 0};
  int w = 0, h = 0;
  size_t needed = 0;
  int got_basic_info = 0;
  int got_full_image = 0;

  for (;;) {
    JxlDecoderStatus status = JxlDecoderProcessInput(dec);
    if (status == JXL_DEC_ERROR || status == JXL_DEC_NEED_MORE_INPUT)
      return 0;
    if (status == JXL_DEC_BASIC_INFO) {
      if (JxlDecoderGetBasicInfo(dec, &info) != JXL_DEC_SUCCESS ||
          !check_image_dims(info.xsize, info.ysize, 4, &needed))
        return 0;
      w = (int)info.xsize;
      h = (int)info.ysize;
      if (!ensure_pixel_buffer(out_pixels, buf_cap, needed))
        return 0;
      got_basic_info = 1;
    } else if (status == JXL_DEC_NEED_IMAGE_OUT_BUFFER) {
      if (!got_basic_info || !*out_pixels ||
          JxlDecoderSetImageOutBuffer(dec, &format, *out_pixels, needed) !=
              JXL_DEC_SUCCESS)
        return 0;
    } else if (status == JXL_DEC_FULL_IMAGE) {
      got_full_image = 1;
      break;
    } else if (status == JXL_DEC_SUCCESS) {
      break;
    }
  }

  if (!got_basic_info || !got_full_image)
    return 0;
  *out_w = w;
  *out_h = h;
  *out_channels = 4;
  return 1;
}

/* ---------- Single-Instruction Magic Dispatch ---------- */

static int decode_image(WorkerContext *ctx, const unsigned char *compressed,
                        size_t size, int *out_w, int *out_h, int *out_channels,
                        unsigned char **out_pixels, size_t *buf_cap) {
  if (!compressed || size < 2)
    return 0;

  if (compressed[0] == 0xffu && compressed[1] == 0xd8u)
    return decode_jpeg(ctx, compressed, size, out_w, out_h, out_channels,
                       out_pixels, buf_cap);

  if (size >= 12 && memcmp(compressed, "RIFF", 4) == 0 &&
      memcmp(compressed + 8, "WEBP", 4) == 0)
    return decode_webp(compressed, size, out_w, out_h, out_channels, out_pixels,
                       buf_cap);

  static const unsigned char png_sig[8] = {0x89, 'P',  'N',  'G',
                                           '\r', '\n', 0x1a, '\n'};
  if (size >= 8 && memcmp(compressed, png_sig, 8) == 0)
    return decode_png(ctx, compressed, size, out_w, out_h, out_channels,
                      out_pixels, buf_cap);

  if (size >= 12 && memcmp(compressed + 4, "ftyp", 4) == 0) {
    avifROData raw = {(const uint8_t *)compressed, size};
    if (avifPeekCompatibleFileType(&raw))
      return decode_avif(ctx, compressed, size, out_w, out_h, out_channels,
                         out_pixels, buf_cap);
  }

  if ((compressed[0] == 0xffu && compressed[1] == 0x0au) ||
      (size >= 12 && memcmp(compressed, "\x00\x00\x00\x0cJXL ", 8) == 0)) {
    if (JxlSignatureCheck(compressed, size) >= JXL_SIG_CODESTREAM)
      return decode_jxl(ctx, compressed, size, out_w, out_h, out_channels,
                        out_pixels, buf_cap);
  }

  return 0;
}

/* ---------- Bounded Pixel Buffer Pool & Cache Scheduling ---------- */

static void free_pool_push_locked(PageDecoder *dec, unsigned char *ptr,
                                  size_t cap) {
  if (!ptr)
    return;
  if (dec->free_pool_count < DECODER_FREE_POOL_MAX && cap <= SHRINK_THRESHOLD) {
    dec->free_pool[dec->free_pool_count++] = (PixelBuffer){ptr, cap};
  } else {
    free(ptr);
  }
}

static void free_pool_pop_locked(PageDecoder *dec, unsigned char **buf,
                                 size_t *cap) {
  if (*buf || dec->free_pool_count <= 0)
    return;
  PixelBuffer pb = dec->free_pool[--dec->free_pool_count];
  *buf = pb.ptr;
  *cap = pb.cap;
}

static int select_eviction_slot(PageDecoder *dec, int target_page) {
  int best_slot = -1;
  int max_dist = -1;
  uint64_t oldest_access = UINT64_MAX;
  for (int i = 0; i < CACHE_CAPACITY; i++) {
    if (dec->slots[i].in_progress ||
        __atomic_load_n(&dec->slots[i].pinned, __ATOMIC_ACQUIRE) > 0)
      continue;
    if (dec->slots[i].page_idx == -1)
      return i;
    int dist = abs(dec->slots[i].page_idx - target_page);
    if (dist > max_dist ||
        (dist == max_dist && dec->slots[i].last_access < oldest_access)) {
      max_dist = dist;
      oldest_access = dec->slots[i].last_access;
      best_slot = i;
    }
  }
  return best_slot;
}

static int pick_next_work_locked(PageDecoder *dec, int *out_slot,
                                 int *out_evicted_page) {
  *out_evicted_page = -1;
  if (dec->priority_count <= 0)
    return -1;

  int p0 = dec->priority_queue[0];
  int p0_done = 0;
  for (int s = 0; s < CACHE_CAPACITY; s++) {
    if (dec->slots[s].page_idx == p0 &&
        (dec->slots[s].is_ready || dec->slots[s].is_failed)) {
      p0_done = 1;
      break;
    }
  }

  int scan_limit =
      (!p0_done && dec->priority_count > 2) ? 2 : dec->priority_count;
  int blocked_by_pin = 0;

  for (int i = 0; i < scan_limit; i++) {
    int p = dec->priority_queue[i];
    int already = 0;
    for (int s = 0; s < CACHE_CAPACITY; s++) {
      if (dec->slots[s].page_idx == p &&
          (dec->slots[s].is_ready || dec->slots[s].in_progress ||
           dec->slots[s].is_failed)) {
        already = 1;
        break;
      }
    }
    if (!already) {
      int slot = select_eviction_slot(dec, dec->current_requested_page);
      if (slot >= 0) {
        *out_evicted_page = dec->slots[slot].page_idx;
        dec->slots[slot].page_idx = p;
        dec->slots[slot].width = 0;
        dec->slots[slot].height = 0;
        dec->slots[slot].channels = 0;
        dec->slots[slot].in_progress = 1;
        dec->slots[slot].is_ready = 0;
        dec->slots[slot].is_failed = 0;
        *out_slot = slot;
        return p;
      }
      blocked_by_pin = 1;
    }
  }

  if (p0_done && !blocked_by_pin)
    dec->priority_count = 0;

  return -1;
}

static void *worker_thread_func(void *arg) {
  WorkerContext *ctx = arg;
  PageDecoder *dec = ctx->dec;
  ctx->tj = tjInitDecompress();
  ctx->scratch = archive_worker_scratch_create();
  unsigned char *local_buf = NULL;
  size_t local_buf_cap = 0;

  if (!ctx->scratch) {
    if (ctx->tj)
      tjDestroy(ctx->tj);
    free(ctx);
    return NULL;
  }

  while (1) {
    pthread_mutex_lock(&dec->mutex);
    int target_page = -1;
    int target_slot = -1;
    int evicted_page = -1;
    while (dec->running) {
      target_page = pick_next_work_locked(dec, &target_slot, &evicted_page);
      if (target_page >= 0)
        break;
      pthread_cond_wait(&dec->cond, &dec->mutex);
    }
    if (!dec->running) {
      pthread_mutex_unlock(&dec->mutex);
      break;
    }
    free_pool_pop_locked(dec, &local_buf, &local_buf_cap);
    pthread_mutex_unlock(&dec->mutex);

    /* Drop evicted page's mmap PTEs so RSS stays O(1) even on multi-GB CBZs */
    if (evicted_page >= 0)
      archive_release_page_cache(dec->arch, evicted_page);

    PageView view;
    int w = 0, h = 0, ch = 0, success = 0;
    if (archive_acquire_page_view(dec->arch, ctx->scratch, target_page,
                                  &view)) {
      success = decode_image(ctx, view.data, view.size, &w, &h, &ch, &local_buf,
                             &local_buf_cap);
      archive_release_page_view(&view);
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
        __atomic_fetch_add(&dec->gpu_upload_gen, 1, __ATOMIC_RELEASE);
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

    if (dec->current_requested_page >= 0 &&
        abs(target_page - dec->current_requested_page) <= 1) {
      __atomic_fetch_add(&dec->visible_ready_gen, 1, __ATOMIC_RELEASE);
    }

    if (dec->priority_count > 0 && target_page == dec->priority_queue[0])
      pthread_cond_broadcast(&dec->cond);

    wake_cb = dec->wake_cb;
    wake_ud = dec->wake_userdata;
    pthread_mutex_unlock(&dec->mutex);

    if (wake_cb)
      wake_cb(wake_ud);
  }

  archive_worker_scratch_destroy(ctx->scratch);
  if (ctx->tj)
    tjDestroy(ctx->tj);
  if (ctx->avif)
    avifDecoderDestroy(ctx->avif);
  if (ctx->jxl)
    JxlDecoderDestroy(ctx->jxl);
  free(ctx->cmyk_buf);
  free(ctx->png_rows);
  free(local_buf);
  free(ctx);
  return NULL;
}

/* ---------- Public Decoder Lifecycle & Query API ---------- */

PageDecoder *decoder_init(CBZArchive *arch) {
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
    if (pthread_create(&dec->threads[dec->num_threads], NULL,
                       worker_thread_func, ctx) != 0) {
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

void decoder_set_wake_callback(PageDecoder *dec, DecoderWakeCallback cb,
                               void *userdata) {
  if (!dec)
    return;
  pthread_mutex_lock(&dec->mutex);
  dec->wake_cb = cb;
  dec->wake_userdata = userdata;
  pthread_mutex_unlock(&dec->mutex);
}

void decoder_request_page(PageDecoder *dec, int page_idx, int direction) {
  if (!dec || !dec->arch || dec->arch->total_pages <= 0)
    return;

  static const int offsets[16] = {0, 1, 2, -1, 3, 4,  -2, 5,
                                  6, 7, 8, -3, 9, 10, 11, 12};
  int dir = (direction >= 0) ? 1 : -1;
  int total = dec->arch->total_pages;

  int to_prefetch[16];
  int prefetch_count = 0;

  pthread_mutex_lock(&dec->mutex);
  dec->current_requested_page = page_idx;
  dec->priority_count = 0;

  for (int i = 0; i < 16 && dec->priority_count < CACHE_CAPACITY; i++) {
    int p = page_idx + offsets[i] * dir;
    if (p < 0 || p >= total)
      continue;
    dec->priority_queue[dec->priority_count++] = p;

    int in_cache = 0;
    for (int s = 0; s < CACHE_CAPACITY; s++) {
      if (dec->slots[s].page_idx == p &&
          (dec->slots[s].is_ready || dec->slots[s].in_progress ||
           dec->slots[s].is_failed)) {
        in_cache = 1;
        break;
      }
    }
    if (!in_cache && prefetch_count < 16)
      to_prefetch[prefetch_count++] = p;
  }

  pthread_cond_broadcast(&dec->cond);
  pthread_mutex_unlock(&dec->mutex);

  for (int i = 0; i < prefetch_count; i++)
    archive_prefetch_page(dec->arch, to_prefetch[i]);
}

int decoder_get_slot_index_locked(PageDecoder *dec, int page_idx) {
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

DecodedSlot *decoder_get_slot_locked(PageDecoder *dec, int page_idx) {
  int idx = decoder_get_slot_index_locked(dec, page_idx);
  return (idx >= 0) ? &dec->slots[idx] : NULL;
}

int decoder_is_page_failed_locked(PageDecoder *dec, int page_idx) {
  if (!dec)
    return 0;
  for (int i = 0; i < CACHE_CAPACITY; i++) {
    if (dec->slots[i].page_idx == page_idx && dec->slots[i].is_failed)
      return 1;
  }
  return 0;
}

void decoder_pin_slot_locked(PageDecoder *dec, int slot_idx) {
  if (!dec || slot_idx < 0 || slot_idx >= CACHE_CAPACITY)
    return;
  __atomic_fetch_add(&dec->slots[slot_idx].pinned, 1, __ATOMIC_ACQUIRE);
}

void decoder_unpin_slot(PageDecoder *dec, int slot_idx) {
  if (!dec || slot_idx < 0 || slot_idx >= CACHE_CAPACITY)
    return;
  __atomic_fetch_sub(&dec->slots[slot_idx].pinned, 1, __ATOMIC_RELEASE);
}

/* Unpins slot and returns its CPU pixel buffer to the bounded pool once in
 * VRAM. */
void decoder_release_slot_pixels(PageDecoder *dec, int slot_idx, int page_idx) {
  if (!dec || slot_idx < 0 || slot_idx >= CACHE_CAPACITY)
    return;

  pthread_mutex_lock(&dec->mutex);
  int rem_pins =
      __atomic_sub_fetch(&dec->slots[slot_idx].pinned, 1, __ATOMIC_ACQ_REL);
  if (rem_pins == 0 && dec->slots[slot_idx].page_idx == page_idx &&
      dec->slots[slot_idx].is_ready && dec->slots[slot_idx].rgba) {
    unsigned char *ptr = dec->slots[slot_idx].rgba;
    size_t cap = dec->slots[slot_idx].buffer_capacity;
    dec->slots[slot_idx].rgba = NULL;
    dec->slots[slot_idx].buffer_capacity = 0;
    free_pool_push_locked(dec, ptr, cap);
  }
  pthread_mutex_unlock(&dec->mutex);
}

uint64_t decoder_get_visible_gen(const PageDecoder *dec) {
  if (!dec)
    return 0;
  return __atomic_load_n(&dec->visible_ready_gen, __ATOMIC_ACQUIRE);
}

uint64_t decoder_get_upload_gen(const PageDecoder *dec) {
  if (!dec)
    return 0;
  return __atomic_load_n(&dec->gpu_upload_gen, __ATOMIC_ACQUIRE);
}

void decoder_lock(PageDecoder *dec) {
  if (dec)
    pthread_mutex_lock(&dec->mutex);
}

void decoder_unlock(PageDecoder *dec) {
  if (dec)
    pthread_mutex_unlock(&dec->mutex);
}

void decoder_cleanup(PageDecoder *dec) {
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
  for (int i = 0; i < dec->free_pool_count; i++)
    free(dec->free_pool[i].ptr);
  pthread_mutex_destroy(&dec->mutex);
  pthread_cond_destroy(&dec->cond);
  free(dec);
}
