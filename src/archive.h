#ifndef ARCHIVE_H
#define ARCHIVE_H

#include "comicinfo.h"
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <zip.h>

typedef struct {
  char *filename;
  zip_uint64_t index;
  uint64_t uncomp_size;
  uint64_t comp_size;
  uint64_t local_header_offset;
  uint64_t data_offset; /* 0 = unresolved; accessed atomically */
  size_t name_off;      /* Offset into CBZArchive.filename_arena */
  uint16_t name_len;
  uint16_t comp_method;
  uint8_t is_encrypted;
  ComicPageType type;
} PageMeta;

typedef struct {
  zip_t *za; /* Lazy fallback handle; NULL on native ZIP fast path */
  int fd;
  void *mmap_base;
  size_t file_size;
  size_t os_page_size;
  int native_zip; /* 1 if parsed via direct mmap ZIP64 Central Directory */
  char *filename_arena;
  PageMeta *pages;
  int total_pages;
  ComicInfo *info;
  pthread_mutex_t lock; /* Protects lazy libzip fallback handle */
} CBZArchive;

/* Reusable per-worker scratch state (DEFLATE z_stream + buffer + lazy fallback)
 */
typedef struct ArchiveWorkerScratch ArchiveWorkerScratch;

/* Zero-copy (STORE) or scratch-backed (DEFLATE) page view */
typedef struct {
  const unsigned char *data;
  size_t size;
  unsigned char *owned_buf; /* Non-NULL only if release must free() */
} PageView;

CBZArchive *archive_open(const char *filepath);
void archive_close(CBZArchive *arch);

/* Fast worker zero-copy / scratch API */
ArchiveWorkerScratch *archive_worker_scratch_create(void);
void archive_worker_scratch_destroy(ArchiveWorkerScratch *scratch);
int archive_acquire_page_view(CBZArchive *arch, ArchiveWorkerScratch *scratch,
                              int page_idx, PageView *out_view);
void archive_release_page_view(PageView *view);

/* Asynchronous kernel page-cache prefetching (MADV_WILLNEED) */
void archive_prefetch_page(const CBZArchive *arch, int page_idx);
void archive_release_page_cache(const CBZArchive *arch, int page_idx);

/* Legacy / test-compatible allocating read APIs */
zip_t *archive_open_worker_handle(CBZArchive *arch);
void archive_close_worker_handle(zip_t *za);
unsigned char *archive_read_file(CBZArchive *arch, int page_idx,
                                 size_t *out_size);
unsigned char *archive_read_file_worker(CBZArchive *arch, zip_t *za,
                                        int page_idx, size_t *out_size);

#endif /* ARCHIVE_H */
