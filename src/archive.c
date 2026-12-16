#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "archive.h"

#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

#define MAX_PAGE_BYTES ((size_t)256 * 1024 * 1024)
#define MAX_COMICINFO_BYTES ((uint64_t)50 * 1024 * 1024)
#define SCRATCH_SHRINK_THRESHOLD ((size_t)8 * 1024 * 1024)

#define ZIP_SIG_EOCD 0x06054b50u
#define ZIP_SIG_Z64LOC 0x07064b50u
#define ZIP_SIG_Z64EOCD 0x06064b50u
#define ZIP_SIG_CDH 0x02014b50u
#define ZIP_SIG_LFH 0x04034b50u

#define ZIP_METHOD_STORE 0u
#define ZIP_METHOD_DEFLATE 8u

struct ArchiveWorkerScratch {
  unsigned char *inflate_buf;
  size_t inflate_cap;
  z_stream zstrm;
  int zstrm_ready;
  zip_t *fallback_za;
};

/* ---------- Fast Little-Endian & Inline ASCII Helpers ---------- */

static inline uint16_t read_u16_le(const unsigned char *p) {
  uint16_t v;
  memcpy(&v, p, sizeof(v));
  return v;
}

static inline uint32_t read_u32_le(const unsigned char *p) {
  uint32_t v;
  memcpy(&v, p, sizeof(v));
  return v;
}

static inline uint64_t read_u64_le(const unsigned char *p) {
  uint64_t v;
  memcpy(&v, p, sizeof(v));
  return v;
}

static inline int ascii_isdigit(unsigned char c) {
  return (unsigned)(c - (unsigned char)'0') <= 9u;
}

static inline unsigned char ascii_tolower(unsigned char c) {
  return ((unsigned)(c - (unsigned char)'A') <= 25u)
             ? (unsigned char)(c | 0x20u)
             : c;
}

#define PACK3(a, b, c)                                                         \
  (((uint32_t)(a) << 16) | ((uint32_t)(b) << 8) | (uint32_t)(c))
#define PACK4(a, b, c, d)                                                      \
  (((uint32_t)(a) << 24) | ((uint32_t)(b) << 16) | ((uint32_t)(c) << 8) |      \
   (uint32_t)(d))

static inline int is_image_extension_n(const char *name, size_t len) {
  if (len >= 4 && name[len - 4] == '.') {
    uint32_t ext3 = PACK3(ascii_tolower((unsigned char)name[len - 3]),
                          ascii_tolower((unsigned char)name[len - 2]),
                          ascii_tolower((unsigned char)name[len - 1]));
    if (ext3 == PACK3('j', 'p', 'g') || ext3 == PACK3('p', 'n', 'g') ||
        ext3 == PACK3('j', 'x', 'l'))
      return 1;
  }
  if (len >= 5 && name[len - 5] == '.') {
    uint32_t ext4 = PACK4(ascii_tolower((unsigned char)name[len - 4]),
                          ascii_tolower((unsigned char)name[len - 3]),
                          ascii_tolower((unsigned char)name[len - 2]),
                          ascii_tolower((unsigned char)name[len - 1]));
    if (ext4 == PACK4('j', 'p', 'e', 'g') ||
        ext4 == PACK4('j', 'f', 'i', 'f') ||
        ext4 == PACK4('w', 'e', 'b', 'p') || ext4 == PACK4('a', 'v', 'i', 'f'))
      return 1;
  }
  return 0;
}

static inline int is_junk_entry_n(const char *name, size_t len) {
  if (!name || len == 0 || name[len - 1] == '/')
    return 1;

  if (name[0] == '_') {
    if (len == 8 && memcmp(name, "__MACOSX", 8) == 0)
      return 1;
    if (len >= 9 && memcmp(name, "__MACOSX/", 9) == 0)
      return 1;
  }

  const char *slash = memrchr(name, '/', len);
  const char *base = slash ? (slash + 1) : name;
  size_t base_len = len - (size_t)(base - name);
  if (base_len >= 2 && base[0] == '.' && base[1] == '_')
    return 1;

  if (slash && len >= 10 && memmem(name, len, "/__MACOSX/", 10) != NULL)
    return 1;

  return 0;
}

/* Returns directory depth (>= 0) if entry is ComicInfo.xml, or -1 otherwise. */
static inline int comicinfo_path_depth_n(const char *name, size_t len) {
  static const char target[] = "comicinfo.xml";
  if (len < 13)
    return -1;
  /* Instant single-byte reject for 99.9% of entries (all images) */
  if (ascii_tolower((unsigned char)name[len - 1]) != 'l')
    return -1;
  if (len > 13 && name[len - 14] != '/')
    return -1;

  const char *base = name + (len - 13);
  for (size_t i = 0; i < 13; i++) {
    if (ascii_tolower((unsigned char)base[i]) != (unsigned char)target[i])
      return -1;
  }

  int depth = 0;
  size_t prefix_len = len - 13;
  for (size_t i = 0; i < prefix_len; i++) {
    if (name[i] == '/')
      depth++;
  }
  return depth;
}

static int compare_natural_str(const char *a, const char *b) {
  const unsigned char *pa = (const unsigned char *)a;
  const unsigned char *pb = (const unsigned char *)b;

  while (*pa && *pb) {
    if (ascii_isdigit(*pa) && ascii_isdigit(*pb)) {
      while (*pa == '0')
        pa++;
      while (*pb == '0')
        pb++;

      const unsigned char *sa = pa;
      const unsigned char *sb = pb;
      while (ascii_isdigit(*pa))
        pa++;
      while (ascii_isdigit(*pb))
        pb++;

      size_t len_a = (size_t)(pa - sa);
      size_t len_b = (size_t)(pb - sb);
      if (len_a != len_b)
        return (len_a < len_b) ? -1 : 1;

      int cmp = memcmp(sa, sb, len_a);
      if (cmp != 0)
        return (cmp < 0) ? -1 : 1;
    } else {
      unsigned char ca = ascii_tolower(*pa);
      unsigned char cb = ascii_tolower(*pb);
      if (ca != cb)
        return (ca < cb) ? -1 : 1;
      pa++;
      pb++;
    }
  }

  if (*pa != *pb)
    return (*pa < *pb) ? -1 : 1;

  int tie = strcmp(a, b);
  return (tie < 0) ? -1 : (tie > 0) ? 1 : 0;
}

static int compare_natural(const void *a, const void *b) {
  const PageMeta *pa = a;
  const PageMeta *pb = b;
  return compare_natural_str(pa->filename, pb->filename);
}

/* ---------- Contiguous Filename Arena Builder ---------- */

typedef struct {
  char *buf;
  size_t used;
  size_t cap;
} NameArena;

static int arena_append(NameArena *arena, const char *name, size_t len,
                        size_t *out_off) {
  if (len > SIZE_MAX - 1 - arena->used)
    return 0;
  size_t needed = arena->used + len + 1;
  if (needed > arena->cap) {
    size_t new_cap = arena->cap ? arena->cap : 4096;
    while (new_cap < needed) {
      if (new_cap > SIZE_MAX / 2) {
        new_cap = needed;
        break;
      }
      new_cap *= 2;
    }
    char *grown = realloc(arena->buf, new_cap);
    if (!grown)
      return 0;
    arena->buf = grown;
    arena->cap = new_cap;
  }
  *out_off = arena->used;
  memcpy(arena->buf + arena->used, name, len);
  arena->buf[arena->used + len] = '\0';
  arena->used += len + 1;
  return 1;
}

/* ---------- Raw Zlib DEFLATE Decompression (No CRC32 Overhead) ---------- */

static int inflate_raw_stream(z_stream *zs, const unsigned char *src,
                              uint64_t comp_size, unsigned char *dst,
                              size_t uncomp_size) {
  if (inflateReset2(zs, -MAX_WBITS) != Z_OK)
    return 0;

  uint64_t src_rem = comp_size;
  size_t dst_rem = uncomp_size;
  const unsigned char *sp = src;
  unsigned char *dp = dst;

  for (;;) {
    if (zs->avail_in == 0 && src_rem > 0) {
      uInt chunk = (src_rem > (uint64_t)UINT_MAX) ? UINT_MAX : (uInt)src_rem;
      zs->next_in = (Bytef *)(uintptr_t)sp;
      zs->avail_in = chunk;
      sp += chunk;
      src_rem -= chunk;
    }
    if (zs->avail_out == 0 && dst_rem > 0) {
      uInt chunk = (dst_rem > (size_t)UINT_MAX) ? UINT_MAX : (uInt)dst_rem;
      zs->next_out = (Bytef *)dp;
      zs->avail_out = chunk;
      dp += chunk;
      dst_rem -= chunk;
    }

    int ret =
        inflate(zs, (src_rem == 0 && dst_rem == 0) ? Z_FINISH : Z_NO_FLUSH);
    if (ret == Z_STREAM_END)
      return (dst_rem == 0 && zs->avail_out == 0);
    if (ret == Z_BUF_ERROR && (src_rem > 0 || dst_rem > 0))
      continue;
    if (ret != Z_OK)
      return 0;
  }
}

static int inflate_raw_oneshot(const unsigned char *src, uint64_t comp_size,
                               unsigned char *dst, size_t uncomp_size) {
  z_stream zs;
  memset(&zs, 0, sizeof(zs));
  if (inflateInit2(&zs, -MAX_WBITS) != Z_OK)
    return 0;
  int ok = inflate_raw_stream(&zs, src, comp_size, dst, uncomp_size);
  inflateEnd(&zs);
  return ok;
}

/* ---------- Lazy Lock-Free Local File Header Resolution ---------- */

static uint64_t resolve_data_offset(const CBZArchive *arch, uint64_t lh_off,
                                    uint64_t comp_size, uint64_t uncomp_size,
                                    uint16_t method) {
  if (lh_off > arch->file_size || arch->file_size - lh_off < 30)
    return 0;

  const unsigned char *lfh = (const unsigned char *)arch->mmap_base + lh_off;
  if (read_u32_le(lfh) != ZIP_SIG_LFH)
    return 0;

  uint64_t lfh_name_len = read_u16_le(lfh + 26);
  uint64_t lfh_extra_len = read_u16_le(lfh + 28);
  uint64_t header_total = 30u + lfh_name_len + lfh_extra_len;
  if (header_total > arch->file_size - lh_off)
    return 0;

  uint64_t data_off = lh_off + header_total;
  if (comp_size > arch->file_size - data_off)
    return 0;
  if (method == ZIP_METHOD_STORE && comp_size != uncomp_size)
    return 0;

  return data_off;
}

static inline uint64_t get_page_data_offset(CBZArchive *arch, PageMeta *page) {
  uint64_t off = __atomic_load_n(&page->data_offset, __ATOMIC_ACQUIRE);
  if (off != 0)
    return off;

  off = resolve_data_offset(arch, page->local_header_offset, page->comp_size,
                            page->uncomp_size, page->comp_method);
  if (off != 0)
    __atomic_store_n(&page->data_offset, off, __ATOMIC_RELEASE);
  return off;
}

/* ---------- Native mmap ZIP64 Central Directory Parser ---------- */

typedef struct {
  int found;
  int depth;
  zip_uint64_t index;
  uint64_t lh_offset;
  uint64_t comp_size;
  uint64_t uncomp_size;
  uint16_t comp_method;
  uint8_t is_encrypted;
} ComicInfoLoc;

/* Returns: 1 = native parse OK (pages populated), 0 = valid ZIP with 0 images,
 * -1 = fallback to libzip */
static int parse_zip_native(CBZArchive *arch, NameArena *arena,
                            ComicInfoLoc *ci_out) {
  const unsigned char *base = (const unsigned char *)arch->mmap_base;
  size_t fsz = arch->file_size;
  if (fsz < 22)
    return -1;

  /* Locate End of Central Directory (EOCD) scanning backwards from EOF */
  size_t max_back = (fsz > (size_t)(65535 + 22)) ? (size_t)(65535 + 22) : fsz;
  size_t min_off = fsz - max_back;
  size_t eocd_off = SIZE_MAX;

  for (size_t pos = fsz - 22;; pos--) {
    if (base[pos] == 0x50u && read_u32_le(base + pos) == ZIP_SIG_EOCD) {
      uint16_t cmt_len = read_u16_le(base + pos + 20);
      if (pos + 22u + (size_t)cmt_len == fsz) {
        eocd_off = pos;
        break;
      }
    }
    if (pos == min_off)
      break;
  }
  if (eocd_off == SIZE_MAX)
    return -1;

  uint32_t disk_num = read_u16_le(base + eocd_off + 4);
  uint32_t cd_disk = read_u16_le(base + eocd_off + 6);
  uint64_t entries_total = read_u16_le(base + eocd_off + 10);
  uint64_t cd_size = read_u32_le(base + eocd_off + 12);
  uint64_t cd_offset = read_u32_le(base + eocd_off + 16);

  int has_zip64 = 0;
  if (eocd_off >= 20 && read_u32_le(base + eocd_off - 20) == ZIP_SIG_Z64LOC) {
    uint32_t loc_disk = read_u32_le(base + eocd_off - 16);
    uint64_t z64_off = read_u64_le(base + eocd_off - 12);
    uint32_t total_disks = read_u32_le(base + eocd_off - 4);
    if (loc_disk == 0 && total_disks <= 1 && z64_off <= fsz - 56 &&
        read_u32_le(base + z64_off) == ZIP_SIG_Z64EOCD) {
      uint64_t rec_size = read_u64_le(base + z64_off + 4);
      if (rec_size >= 44 && rec_size <= fsz - z64_off - 12) {
        disk_num = read_u32_le(base + z64_off + 16);
        cd_disk = read_u32_le(base + z64_off + 20);
        entries_total = read_u64_le(base + z64_off + 32);
        cd_size = read_u64_le(base + z64_off + 40);
        cd_offset = read_u64_le(base + z64_off + 48);
        has_zip64 = 1;
      }
    }
  }

  if (!has_zip64 &&
      (disk_num == 0xFFFFu || cd_disk == 0xFFFFu || entries_total == 0xFFFFu ||
       cd_size == 0xFFFFFFFFu || cd_offset == 0xFFFFFFFFu))
    return -1;

  if (disk_num != 0 || cd_disk != 0)
    return -1;
  if (entries_total == 0)
    return 0;
  if (cd_offset > fsz || cd_size > fsz - cd_offset)
    return -1;
  if (entries_total > cd_size / 46u)
    return -1;

  /* Hint kernel to sequentially fault in ONLY the contiguous Central Directory
   */
  if (arch->os_page_size > 0 && cd_size > 0) {
    size_t mask = arch->os_page_size - 1;
    size_t a_start = (size_t)cd_offset & ~mask;
    size_t a_end = ((size_t)(cd_offset + cd_size) + mask) & ~mask;
    if (a_end > fsz)
      a_end = fsz;
    if (a_end > a_start)
      madvise((char *)arch->mmap_base + a_start, a_end - a_start,
              MADV_WILLNEED);
  }

  size_t alloc_entries = (entries_total > (uint64_t)INT_MAX)
                             ? (size_t)INT_MAX
                             : (size_t)entries_total;
  arch->pages = calloc(alloc_entries, sizeof(*arch->pages));
  if (!arch->pages)
    return -1;

  /* Pre-size filename arena reasonably to avoid early reallocs */
  size_t init_arena =
      (cd_size < 256u * 1024u) ? (size_t)cd_size : (256u * 1024u);
  if (init_arena < 4096)
    init_arena = 4096;
  arena->buf = malloc(init_arena);
  if (arena->buf)
    arena->cap = init_arena;

  const unsigned char *p = base + cd_offset;
  const unsigned char *cd_end = p + cd_size;

  for (uint64_t i = 0; i < entries_total; i++) {
    if ((size_t)(cd_end - p) < 46u || read_u32_le(p) != ZIP_SIG_CDH)
      return -1;

    uint16_t flags = read_u16_le(p + 8);
    uint16_t method = read_u16_le(p + 10);
    uint64_t comp_size = read_u32_le(p + 20);
    uint64_t uncomp_size = read_u32_le(p + 24);
    uint16_t name_len = read_u16_le(p + 28);
    uint16_t extra_len = read_u16_le(p + 30);
    uint16_t comment_len = read_u16_le(p + 32);
    uint64_t lh_offset = read_u32_le(p + 42);

    size_t entry_len =
        46u + (size_t)name_len + (size_t)extra_len + (size_t)comment_len;
    if (entry_len > (size_t)(cd_end - p))
      return -1;

    const char *name_ptr = (const char *)(p + 46);
    const unsigned char *extra_ptr = p + 46 + name_len;
    p += entry_len;

    /* Skip directories and junk BEFORE parsing ZIP64 extra fields */
    if (is_junk_entry_n(name_ptr, name_len))
      continue;

    int ci_depth = comicinfo_path_depth_n(name_ptr, name_len);
    int is_img = (ci_depth < 0) ? is_image_extension_n(name_ptr, name_len) : 0;
    if (ci_depth < 0 && !is_img)
      continue;

    /* Resolve ZIP64 64-bit sizes/offsets if sentinel values are present */
    if (uncomp_size == 0xFFFFFFFFu || comp_size == 0xFFFFFFFFu ||
        lh_offset == 0xFFFFFFFFu) {
      const unsigned char *ex = extra_ptr;
      const unsigned char *ex_end = extra_ptr + extra_len;
      while (ex + 4 <= ex_end) {
        uint16_t hid = read_u16_le(ex);
        uint16_t hsz = read_u16_le(ex + 2);
        ex += 4;
        if ((size_t)hsz > (size_t)(ex_end - ex))
          break;
        if (hid == 0x0001u) {
          const unsigned char *ep = ex;
          const unsigned char *ep_end = ex + hsz;
          if (uncomp_size == 0xFFFFFFFFu) {
            if (ep + 8 > ep_end)
              return -1;
            uncomp_size = read_u64_le(ep);
            ep += 8;
          }
          if (comp_size == 0xFFFFFFFFu) {
            if (ep + 8 > ep_end)
              return -1;
            comp_size = read_u64_le(ep);
            ep += 8;
          }
          if (lh_offset == 0xFFFFFFFFu) {
            if (ep + 8 > ep_end)
              return -1;
            lh_offset = read_u64_le(ep);
            ep += 8;
          }
          break;
        }
        ex += hsz;
      }
      if (uncomp_size == 0xFFFFFFFFu || comp_size == 0xFFFFFFFFu ||
          lh_offset == 0xFFFFFFFFu)
        return -1;
    }

    if (ci_depth >= 0) {
      if (!ci_out->found || ci_depth < ci_out->depth) {
        ci_out->found = 1;
        ci_out->depth = ci_depth;
        ci_out->index = i;
        ci_out->lh_offset = lh_offset;
        ci_out->comp_size = comp_size;
        ci_out->uncomp_size = uncomp_size;
        ci_out->comp_method = method;
        ci_out->is_encrypted = (uint8_t)(flags & 1u);
      }
      continue;
    }

    if (arch->total_pages >= INT_MAX)
      break;
    if (uncomp_size == 0 || uncomp_size > SIZE_MAX || lh_offset >= fsz)
      continue;

    size_t name_off = 0;
    if (!arena_append(arena, name_ptr, name_len, &name_off))
      return -1;

    PageMeta *page = &arch->pages[arch->total_pages++];
    page->filename = NULL; /* Bound after arena finalization */
    page->index = i;
    page->uncomp_size = uncomp_size;
    page->comp_size = comp_size;
    page->local_header_offset = lh_offset;
    page->data_offset = 0;
    page->name_off = name_off;
    page->name_len = name_len;
    page->comp_method = method;
    page->is_encrypted = (uint8_t)(flags & 1u);
    page->type = PAGE_TYPE_STORY;
  }

  return (arch->total_pages > 0) ? 1 : 0;
}

/* ---------- Lazy libzip Fallback Helper ---------- */

static zip_t *ensure_libzip_handle_locked(CBZArchive *arch) {
  if (arch->za)
    return arch->za;
  arch->za = archive_open_worker_handle(arch);
  return arch->za;
}

static unsigned char *read_via_libzip(zip_t *za, zip_uint64_t entry_idx,
                                      size_t expected_size, size_t *out_size) {
  if (!za || expected_size == 0 || expected_size > MAX_PAGE_BYTES)
    return NULL;

  unsigned char *buffer = malloc(expected_size);
  if (!buffer)
    return NULL;

  zip_file_t *zf = zip_fopen_index(za, entry_idx, 0);
  if (!zf) {
    free(buffer);
    return NULL;
  }

  size_t total_read = 0;
  while (total_read < expected_size) {
    zip_int64_t r =
        zip_fread(zf, buffer + total_read, expected_size - total_read);
    if (r < 0) {
      free(buffer);
      zip_fclose(zf);
      return NULL;
    }
    if (r == 0)
      break;
    total_read += (size_t)r;
  }
  zip_fclose(zf);

  if (total_read != expected_size) {
    free(buffer);
    return NULL;
  }

  if (out_size)
    *out_size = total_read;
  return buffer;
}

static int parse_zip_libzip_fallback(CBZArchive *arch, NameArena *arena,
                                     ComicInfoLoc *ci_out) {
  zip_t *za = archive_open_worker_handle(arch);
  if (!za)
    return 0;
  arch->za = za;

  zip_int64_t num_entries = zip_get_num_entries(za, 0);
  if (num_entries <= 0)
    return 0;

  size_t alloc_entries =
      (num_entries > INT_MAX) ? (size_t)INT_MAX : (size_t)num_entries;
  arch->pages = calloc(alloc_entries, sizeof(*arch->pages));
  if (!arch->pages)
    return 0;

  for (zip_uint64_t i = 0; i < (zip_uint64_t)num_entries; i++) {
    const char *name = zip_get_name(za, i, 0);
    if (!name)
      continue;
    size_t nlen = strlen(name);
    if (is_junk_entry_n(name, nlen))
      continue;

    int ci_depth = comicinfo_path_depth_n(name, nlen);
    if (ci_depth >= 0) {
      if (!ci_out->found || ci_depth < ci_out->depth) {
        ci_out->found = 1;
        ci_out->depth = ci_depth;
        ci_out->index = i;
      }
      continue;
    }

    if (!is_image_extension_n(name, nlen))
      continue;
    if (arch->total_pages >= INT_MAX)
      break;

    struct zip_stat entry_st;
    zip_stat_init(&entry_st);
    if (zip_stat_index(za, i, 0, &entry_st) != 0 ||
        !(entry_st.valid & ZIP_STAT_SIZE) || entry_st.size == 0 ||
        entry_st.size > SIZE_MAX)
      continue;

    size_t name_off = 0;
    if (!arena_append(arena, name, nlen, &name_off))
      return 0;

    PageMeta *page = &arch->pages[arch->total_pages++];
    page->filename = NULL;
    page->index = i;
    page->uncomp_size = entry_st.size;
    page->name_off = name_off;
    page->name_len = (nlen > UINT16_MAX) ? UINT16_MAX : (uint16_t)nlen;
    page->comp_method = 0xFFFFu; /* Force libzip path */
    page->type = PAGE_TYPE_STORY;
  }

  return arch->total_pages > 0;
}

/* ---------- Archive Open / Close ---------- */

CBZArchive *archive_open(const char *filepath) {
  if (!filepath || !*filepath)
    return NULL;

  int fd = open(filepath, O_RDONLY);
  if (fd < 0) {
    perror("Error opening CBZ archive");
    return NULL;
  }

  struct stat st;
  if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) {
    close(fd);
    return NULL;
  }
  size_t file_size = (size_t)st.st_size;

  void *mmap_base = mmap(NULL, file_size, PROT_READ, MAP_SHARED, fd, 0);
  if (mmap_base == MAP_FAILED) {
    perror("mmap failed for CBZ file");
    close(fd);
    return NULL;
  }

  /* Prevent blind kernel readahead thrashing on multi-GB archives */
  madvise(mmap_base, file_size, MADV_RANDOM);

  CBZArchive *arch = calloc(1, sizeof(*arch));
  if (!arch) {
    munmap(mmap_base, file_size);
    close(fd);
    return NULL;
  }

  arch->fd = fd;
  arch->mmap_base = mmap_base;
  arch->file_size = file_size;
  long ps = sysconf(_SC_PAGESIZE);
  arch->os_page_size = (ps > 0) ? (size_t)ps : 4096u;
  pthread_mutex_init(&arch->lock, NULL);

  NameArena arena = {0};
  ComicInfoLoc ci_loc;
  memset(&ci_loc, 0, sizeof(ci_loc));
  ci_loc.depth = INT_MAX;

  int native_rc = parse_zip_native(arch, &arena, &ci_loc);
  if (native_rc == 1) {
    arch->native_zip = 1;
  } else if (native_rc == 0) {
    free(arena.buf);
    archive_close(arch);
    return NULL;
  } else {
    /* Reset partial state and fall back cleanly to libzip */
    free(arch->pages);
    arch->pages = NULL;
    arch->total_pages = 0;
    free(arena.buf);
    memset(&arena, 0, sizeof(arena));
    memset(&ci_loc, 0, sizeof(ci_loc));
    ci_loc.depth = INT_MAX;

    if (!parse_zip_libzip_fallback(arch, &arena, &ci_loc)) {
      free(arena.buf);
      archive_close(arch);
      return NULL;
    }
  }

  /* Shrink filename arena & pages array to exact final sizes */
  if (arena.used > 0 && arena.used < arena.cap) {
    char *shrunk_arena = realloc(arena.buf, arena.used);
    if (shrunk_arena)
      arena.buf = shrunk_arena;
  }
  arch->filename_arena = arena.buf;

  PageMeta *shrunk_pages =
      realloc(arch->pages, (size_t)arch->total_pages * sizeof(*arch->pages));
  if (shrunk_pages)
    arch->pages = shrunk_pages;

  /* Bind filename pointers and check if entries are already naturally sorted */
  int already_sorted = 1;
  for (int i = 0; i < arch->total_pages; i++) {
    arch->pages[i].filename = arch->filename_arena + arch->pages[i].name_off;
    if (already_sorted && i > 0 &&
        compare_natural_str(arch->pages[i - 1].filename,
                            arch->pages[i].filename) > 0) {
      already_sorted = 0;
    }
  }

  if (!already_sorted) {
    qsort(arch->pages, (size_t)arch->total_pages, sizeof(*arch->pages),
          compare_natural);
  }

  /* Parse ComicInfo.xml (zero-copy for STORE, raw zlib for DEFLATE, libzip
   * fallback) */
  arch->info = comicinfo_create();
  if (arch->info && ci_loc.found) {
    int parsed_fast = 0;
    if (arch->native_zip && !ci_loc.is_encrypted && ci_loc.uncomp_size > 0 &&
        ci_loc.uncomp_size < MAX_COMICINFO_BYTES &&
        (ci_loc.comp_method == ZIP_METHOD_STORE ||
         ci_loc.comp_method == ZIP_METHOD_DEFLATE)) {
      uint64_t data_off =
          resolve_data_offset(arch, ci_loc.lh_offset, ci_loc.comp_size,
                              ci_loc.uncomp_size, ci_loc.comp_method);
      if (data_off != 0) {
        const unsigned char *src =
            (const unsigned char *)arch->mmap_base + data_off;
        size_t xml_sz = (size_t)ci_loc.uncomp_size;
        if (ci_loc.comp_method == ZIP_METHOD_STORE) {
          comicinfo_parse_xml(arch->info, (const char *)src, xml_sz,
                              arch->total_pages);
          parsed_fast = 1;
        } else {
          unsigned char *xml_buf = malloc(xml_sz);
          if (xml_buf) {
            if (inflate_raw_oneshot(src, ci_loc.comp_size, xml_buf, xml_sz)) {
              comicinfo_parse_xml(arch->info, (const char *)xml_buf, xml_sz,
                                  arch->total_pages);
              parsed_fast = 1;
            }
            free(xml_buf);
          }
        }
      }
    }

    if (!parsed_fast) {
      pthread_mutex_lock(&arch->lock);
      zip_t *za = ensure_libzip_handle_locked(arch);
      if (za) {
        struct zip_stat xml_st;
        zip_stat_init(&xml_st);
        if (zip_stat_index(za, ci_loc.index, 0, &xml_st) == 0 &&
            (xml_st.valid & ZIP_STAT_SIZE) && xml_st.size > 0 &&
            xml_st.size < MAX_COMICINFO_BYTES) {
          size_t xml_sz = 0;
          unsigned char *xml_buf =
              read_via_libzip(za, ci_loc.index, (size_t)xml_st.size, &xml_sz);
          if (xml_buf) {
            comicinfo_parse_xml(arch->info, (const char *)xml_buf, xml_sz,
                                arch->total_pages);
            free(xml_buf);
          }
        }
      }
      pthread_mutex_unlock(&arch->lock);
    }
  }

  /* Synchronize PageMeta.type with parsed ComicInfo page_types */
  if (arch->info && arch->info->page_types &&
      arch->info->page_type_count == arch->total_pages) {
    for (int i = 0; i < arch->total_pages; i++)
      arch->pages[i].type = arch->info->page_types[i];
  }

  return arch;
}

void archive_close(CBZArchive *arch) {
  if (!arch)
    return;

  comicinfo_destroy(arch->info);
  free(arch->pages);
  free(arch->filename_arena);

  pthread_mutex_destroy(&arch->lock);

  if (arch->za)
    zip_close(arch->za);
  if (arch->mmap_base && arch->file_size)
    munmap(arch->mmap_base, arch->file_size);
  if (arch->fd >= 0)
    close(arch->fd);

  free(arch);
}

/* ---------- Fast Worker Scratch & Zero-Copy Page View API ---------- */

ArchiveWorkerScratch *archive_worker_scratch_create(void) {
  return calloc(1, sizeof(ArchiveWorkerScratch));
}

void archive_worker_scratch_destroy(ArchiveWorkerScratch *scratch) {
  if (!scratch)
    return;
  if (scratch->zstrm_ready)
    inflateEnd(&scratch->zstrm);
  if (scratch->fallback_za)
    zip_close(scratch->fallback_za);
  free(scratch->inflate_buf);
  free(scratch);
}

static int scratch_ensure_buf(ArchiveWorkerScratch *scratch, size_t needed) {
  if (scratch->inflate_cap < needed ||
      (scratch->inflate_cap > SCRATCH_SHRINK_THRESHOLD &&
       needed < scratch->inflate_cap / 2)) {
    size_t alloc_sz = needed;
    if (alloc_sz <= SIZE_MAX - (alloc_sz >> 3))
      alloc_sz += (alloc_sz >> 3); /* +12.5% headroom avoids resize churn */
    unsigned char *next = malloc(alloc_sz);
    if (!next)
      return 0;
    free(scratch->inflate_buf);
    scratch->inflate_buf = next;
    scratch->inflate_cap = alloc_sz;
  }
  return 1;
}

int archive_acquire_page_view(CBZArchive *arch, ArchiveWorkerScratch *scratch,
                              int page_idx, PageView *out_view) {
  if (out_view) {
    out_view->data = NULL;
    out_view->size = 0;
    out_view->owned_buf = NULL;
  }
  if (!arch || !out_view || page_idx < 0 || page_idx >= arch->total_pages)
    return 0;

  PageMeta *page = &arch->pages[page_idx];
  size_t size = (size_t)page->uncomp_size;
  if (size == 0 || size > MAX_PAGE_BYTES)
    return 0;

  /* Fast Path 1: Zero-copy STORE straight from mmap page cache */
  if (arch->native_zip && !page->is_encrypted &&
      page->comp_method == ZIP_METHOD_STORE) {
    uint64_t data_off = get_page_data_offset(arch, page);
    if (data_off != 0) {
      out_view->data = (const unsigned char *)arch->mmap_base + data_off;
      out_view->size = size;
      out_view->owned_buf = NULL;
      return 1;
    }
  }

  /* Fast Path 2: Raw zlib DEFLATE directly into reusable worker scratch */
  if (arch->native_zip && !page->is_encrypted &&
      page->comp_method == ZIP_METHOD_DEFLATE) {
    uint64_t data_off = get_page_data_offset(arch, page);
    if (data_off != 0) {
      const unsigned char *src =
          (const unsigned char *)arch->mmap_base + data_off;
      if (scratch) {
        if (!scratch_ensure_buf(scratch, size))
          return 0;
        if (!scratch->zstrm_ready) {
          memset(&scratch->zstrm, 0, sizeof(scratch->zstrm));
          if (inflateInit2(&scratch->zstrm, -MAX_WBITS) != Z_OK)
            return 0;
          scratch->zstrm_ready = 1;
        }
        if (inflate_raw_stream(&scratch->zstrm, src, page->comp_size,
                               scratch->inflate_buf, size)) {
          out_view->data = scratch->inflate_buf;
          out_view->size = size;
          out_view->owned_buf = NULL;
          return 1;
        }
      } else {
        unsigned char *buf = malloc(size);
        if (!buf)
          return 0;
        if (inflate_raw_oneshot(src, page->comp_size, buf, size)) {
          out_view->data = buf;
          out_view->size = size;
          out_view->owned_buf = buf;
          return 1;
        }
        free(buf);
      }
    }
  }

  /* Fallback Path: Exotic compression / encryption / non-standard ZIP via
   * libzip */
  size_t read_sz = 0;
  unsigned char *buf = NULL;
  if (scratch) {
    if (!scratch->fallback_za)
      scratch->fallback_za = archive_open_worker_handle(arch);
    buf = read_via_libzip(scratch->fallback_za, page->index, size, &read_sz);
  } else {
    pthread_mutex_lock(&arch->lock);
    zip_t *za = ensure_libzip_handle_locked(arch);
    buf = read_via_libzip(za, page->index, size, &read_sz);
    pthread_mutex_unlock(&arch->lock);
  }

  if (!buf)
    return 0;
  out_view->data = buf;
  out_view->size = read_sz;
  out_view->owned_buf = buf;
  return 1;
}

void archive_release_page_view(PageView *view) {
  if (!view)
    return;
  free(view->owned_buf);
  view->data = NULL;
  view->size = 0;
  view->owned_buf = NULL;
}

/* ---------- Asynchronous Kernel Page-Cache Prefetching ---------- */

void archive_prefetch_page(const CBZArchive *arch, int page_idx) {
  if (!arch || !arch->native_zip || !arch->mmap_base || page_idx < 0 ||
      page_idx >= arch->total_pages)
    return;

  const PageMeta *page = &arch->pages[page_idx];
  uint64_t start = page->local_header_offset;
  if (start >= arch->file_size)
    return;

  uint64_t resolved = __atomic_load_n(&page->data_offset, __ATOMIC_ACQUIRE);
  uint64_t end;
  if (resolved != 0) {
    start = resolved;
    end = (page->comp_size <= arch->file_size - resolved)
              ? (resolved + page->comp_size)
              : arch->file_size;
  } else {
    uint64_t est_span = 30u + (uint64_t)page->name_len + 128u + page->comp_size;
    end = (est_span <= arch->file_size - start) ? (start + est_span)
                                                : arch->file_size;
  }

  size_t mask = arch->os_page_size - 1;
  size_t a_start = (size_t)start & ~mask;
  size_t a_end = ((size_t)end + mask) & ~mask;
  if (a_end > arch->file_size)
    a_end = arch->file_size;
  if (a_end > a_start)
    madvise((char *)arch->mmap_base + a_start, a_end - a_start, MADV_WILLNEED);
}

void archive_release_page_cache(const CBZArchive *arch, int page_idx) {
  if (!arch || !arch->native_zip || !arch->mmap_base || page_idx < 0 ||
      page_idx >= arch->total_pages)
    return;

  const PageMeta *page = &arch->pages[page_idx];
  uint64_t resolved = __atomic_load_n(&page->data_offset, __ATOMIC_ACQUIRE);
  if (resolved == 0 || page->comp_size == 0 || resolved >= arch->file_size)
    return;

  uint64_t end = (page->comp_size <= arch->file_size - resolved)
                     ? (resolved + page->comp_size)
                     : arch->file_size;

  /* Align INWARD so adjacent entries sharing a 4KB boundary never fault */
  size_t mask = arch->os_page_size - 1;
  size_t a_start = ((size_t)resolved + mask) & ~mask;
  size_t a_end = (size_t)end & ~mask;
  if (a_end > a_start)
    madvise((char *)arch->mmap_base + a_start, a_end - a_start, MADV_DONTNEED);
}

/* ---------- Legacy / Test-Compatible Allocating Read APIs ---------- */

zip_t *archive_open_worker_handle(CBZArchive *arch) {
  if (!arch || !arch->mmap_base || arch->file_size == 0)
    return NULL;

  zip_error_t zerr;
  zip_error_init(&zerr);
  zip_source_t *src =
      zip_source_buffer_create(arch->mmap_base, arch->file_size, 0, &zerr);
  if (!src) {
    zip_error_fini(&zerr);
    return NULL;
  }

  zip_t *za = zip_open_from_source(src, ZIP_RDONLY, &zerr);
  if (!za)
    zip_source_free(src);
  zip_error_fini(&zerr);
  return za;
}

void archive_close_worker_handle(zip_t *za) {
  if (za)
    zip_close(za);
}

unsigned char *archive_read_file_worker(CBZArchive *arch, zip_t *za,
                                        int page_idx, size_t *out_size) {
  if (out_size)
    *out_size = 0;
  if (!arch || !out_size || page_idx < 0 || page_idx >= arch->total_pages)
    return NULL;

  PageMeta *page = &arch->pages[page_idx];
  size_t size = (size_t)page->uncomp_size;
  if (size == 0 || size > MAX_PAGE_BYTES)
    return NULL;

  /* Fast native path even when called through the legacy worker API */
  if (arch->native_zip && !page->is_encrypted &&
      (page->comp_method == ZIP_METHOD_STORE ||
       page->comp_method == ZIP_METHOD_DEFLATE)) {
    uint64_t data_off = get_page_data_offset(arch, page);
    if (data_off != 0) {
      unsigned char *buffer = malloc(size);
      if (!buffer)
        return NULL;
      const unsigned char *src =
          (const unsigned char *)arch->mmap_base + data_off;
      if (page->comp_method == ZIP_METHOD_STORE) {
        memcpy(buffer, src, size);
        *out_size = size;
        return buffer;
      }
      if (inflate_raw_oneshot(src, page->comp_size, buffer, size)) {
        *out_size = size;
        return buffer;
      }
      free(buffer);
    }
  }

  if (!za)
    return NULL;
  return read_via_libzip(za, page->index, size, out_size);
}

unsigned char *archive_read_file(CBZArchive *arch, int page_idx,
                                 size_t *out_size) {
  if (out_size)
    *out_size = 0;
  if (!arch || !out_size || page_idx < 0 || page_idx >= arch->total_pages)
    return NULL;

  /* Lock-free fast path for native STORE / DEFLATE entries */
  PageMeta *page = &arch->pages[page_idx];
  if (arch->native_zip && !page->is_encrypted &&
      (page->comp_method == ZIP_METHOD_STORE ||
       page->comp_method == ZIP_METHOD_DEFLATE)) {
    unsigned char *fast =
        archive_read_file_worker(arch, NULL, page_idx, out_size);
    if (fast)
      return fast;
  }

  pthread_mutex_lock(&arch->lock);
  zip_t *za = ensure_libzip_handle_locked(arch);
  unsigned char *buf =
      za ? read_via_libzip(za, page->index, (size_t)page->uncomp_size, out_size)
         : NULL;
  pthread_mutex_unlock(&arch->lock);
  return buf;
}
