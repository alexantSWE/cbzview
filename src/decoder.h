#ifndef DECODER_H
#define DECODER_H

#include "archive.h"
#include <pthread.h>
#include <stdint.h>

#define CACHE_CAPACITY 24
#define DECODER_FREE_POOL_MAX 2

typedef struct {
  unsigned char *ptr;
  size_t cap;
} PixelBuffer;

typedef struct {
  int page_idx;
  int width;
  int height;
  int channels; /* 1 for GRAY (B&W manga), 3 for RGB (JPEG), 4 for RGBA */
  unsigned char *rgba;
  size_t buffer_capacity;
  int is_ready;
  int in_progress;
  int is_failed;
  int pinned; /* Atomic refcount preventing eviction during lock-free GL upload
               */
  uint64_t last_access;
} DecodedSlot;

typedef void (*DecoderWakeCallback)(void *userdata);

typedef struct {
  CBZArchive *arch;
  pthread_t *threads;
  int num_threads;
  int running;

  pthread_mutex_t mutex;
  pthread_cond_t cond;

  DecoderWakeCallback wake_cb;
  void *wake_userdata;

  int current_requested_page;
  int priority_queue[CACHE_CAPACITY];
  int priority_count;

  DecodedSlot slots[CACHE_CAPACITY];
  uint64_t tick_counter;

  /* Bounded recycle pool for CPU pixel buffers released after VRAM upload */
  PixelBuffer free_pool[DECODER_FREE_POOL_MAX];
  int free_pool_count;

  uint64_t visible_ready_gen; /* Atomic: increments when page near current
                                 finishes */
  uint64_t gpu_upload_gen;    /* Atomic: increments when any page decodes
                                 successfully */
} PageDecoder;

PageDecoder *decoder_init(CBZArchive *arch);
void decoder_set_wake_callback(PageDecoder *dec, DecoderWakeCallback cb,
                               void *userdata);
void decoder_request_page(PageDecoder *dec, int page_idx, int direction);
DecodedSlot *decoder_get_slot_locked(PageDecoder *dec, int page_idx);
int decoder_get_slot_index_locked(PageDecoder *dec, int page_idx);
int decoder_is_page_failed_locked(PageDecoder *dec, int page_idx);
void decoder_pin_slot_locked(PageDecoder *dec, int slot_idx);
void decoder_unpin_slot(PageDecoder *dec, int slot_idx);
void decoder_release_slot_pixels(PageDecoder *dec, int slot_idx, int page_idx);
uint64_t decoder_get_visible_gen(const PageDecoder *dec);
uint64_t decoder_get_upload_gen(const PageDecoder *dec);
void decoder_lock(PageDecoder *dec);
void decoder_unlock(PageDecoder *dec);
void decoder_cleanup(PageDecoder *dec);

#endif /* DECODER_H */
