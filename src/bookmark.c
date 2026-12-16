#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "bookmark.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define BOOKMARK_MAX_ENTRIES 2048
#define BOOKMARK_MAX_FILE_BYTES ((size_t)64 * 1024 * 1024)
#define BOOKMARK_STACK_BUF_SIZE 16384

static int mkdir_p(const char *dir, mode_t mode) {
  char tmp[PATH_MAX];
  size_t len = strlen(dir);
  if (len == 0 || len >= sizeof(tmp))
    return -1;

  memcpy(tmp, dir, len + 1);
  while (len > 1 && tmp[len - 1] == '/')
    tmp[--len] = '\0';

  for (char *p = tmp + 1; *p; p++) {
    if (*p == '/') {
      *p = '\0';
      if (mkdir(tmp, mode) != 0 && errno != EEXIST)
        return -1;
      *p = '/';
    }
  }
  if (mkdir(tmp, mode) != 0 && errno != EEXIST)
    return -1;
  return 0;
}

static int bookmark_file_path(char *out, size_t size, int create_dir) {
  const char *base = getenv("XDG_STATE_HOME");
  char directory[PATH_MAX];
  int n;

  if (base && *base) {
    n = snprintf(directory, sizeof(directory), "%s/cbzview", base);
  } else {
    base = getenv("HOME");
    if (!base || !*base)
      return 0;
    n = snprintf(directory, sizeof(directory), "%s/.local/state/cbzview", base);
  }

  if (n < 0 || (size_t)n >= sizeof(directory))
    return 0;

  if (create_dir && mkdir_p(directory, 0755) != 0)
    return 0;

  n = snprintf(out, size, "%s/bookmarks", directory);
  return n > 0 && (size_t)n < size;
}

static inline int valid_layout(int v) {
  return v == LAYOUT_SINGLE || v == LAYOUT_DUAL || v == LAYOUT_WEBTOON;
}

static inline int valid_direction(int v) {
  return v == DIR_LTR || v == DIR_RTL;
}

static inline int valid_fit(int v) { return v == FIT_HEIGHT || v == FIT_WIDTH; }

static inline int parse_strict_int_n(const char *s, size_t len, int *out) {
  if (len == 0)
    return 0;
  size_t i = 0;
  int neg = 0;
  if (s[0] == '-') {
    neg = 1;
    i = 1;
  } else if (s[0] == '+') {
    i = 1;
  }
  if (i >= len)
    return 0;

  unsigned long long acc = 0;
  unsigned long long limit =
      neg ? ((unsigned long long)INT_MAX + 1ULL) : (unsigned long long)INT_MAX;
  for (; i < len; i++) {
    unsigned char c = (unsigned char)s[i];
    if ((unsigned)(c - '0') > 9u)
      return 0;
    acc = acc * 10ULL + (unsigned long long)(c - '0');
    if (acc > limit)
      return 0;
  }

  *out = neg ? (acc == (unsigned long long)INT_MAX + 1ULL ? INT_MIN : -(int)acc)
             : (int)acc;
  return 1;
}

static int escape_path_to_buf(const char *src, char *dst, size_t dst_cap,
                              size_t *out_len) {
  size_t w = 0;
  for (const char *p = src; *p; p++) {
    char esc = '\0';
    switch (*p) {
    case '\\':
      esc = '\\';
      break;
    case '\n':
      esc = 'n';
      break;
    case '\r':
      esc = 'r';
      break;
    case '\t':
      esc = 't';
      break;
    default:
      break;
    }
    if (esc) {
      if (w + 2 >= dst_cap)
        return 0;
      dst[w++] = '\\';
      dst[w++] = esc;
    } else {
      if (w + 1 >= dst_cap)
        return 0;
      dst[w++] = *p;
    }
  }
  dst[w] = '\0';
  *out_len = w;
  return 1;
}

/* Reads entire bookmark file into stack_buf if it fits, else allocates
 * *heap_out. */
static int read_entire_file(const char *path, char *stack_buf, size_t stack_cap,
                            char **buf_out, size_t *len_out, int *is_heap) {
  *buf_out = NULL;
  *len_out = 0;
  *is_heap = 0;

  int fd = open(path, O_RDONLY);
  if (fd < 0)
    return 0;

  struct stat st;
  if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
      (uint64_t)st.st_size > BOOKMARK_MAX_FILE_BYTES) {
    close(fd);
    return 0;
  }

  size_t fsz = (size_t)st.st_size;
  char *buf;
  if (fsz < stack_cap) {
    buf = stack_buf;
  } else {
    buf = malloc(fsz + 1);
    if (!buf) {
      close(fd);
      return 0;
    }
    *is_heap = 1;
  }

  size_t total = 0;
  while (total < fsz) {
    ssize_t r = read(fd, buf + total, fsz - total);
    if (r < 0) {
      if (errno == EINTR)
        continue;
      if (*is_heap)
        free(buf);
      close(fd);
      return 0;
    }
    if (r == 0)
      break;
    total += (size_t)r;
  }
  close(fd);

  buf[total] = '\0';
  *buf_out = buf;
  *len_out = total;
  return total > 0;
}

/* Parses fields of a v2 line (excluding "v2\t"); returns 1 if valid, setting
 * path slice. */
static int parse_v2_fields(const char *line, size_t len, int *p, int *l, int *d,
                           int *f, int *so, const char **path_out,
                           size_t *path_len_out) {
  if (len <= 3 || memcmp(line, "v2\t", 3) != 0)
    return 0;

  const char *cur = line + 3;
  const char *end = line + len;
  const char *f_ptr[5];
  size_t f_len[5];

  for (int i = 0; i < 5; i++) {
    const char *tab = memchr(cur, '\t', (size_t)(end - cur));
    if (!tab)
      return 0;
    f_ptr[i] = cur;
    f_len[i] = (size_t)(tab - cur);
    cur = tab + 1;
  }

  size_t plen = (size_t)(end - cur);
  if (plen == 0)
    return 0;

  int pv, lv, dv, fv, sov;
  if (!parse_strict_int_n(f_ptr[0], f_len[0], &pv) ||
      !parse_strict_int_n(f_ptr[1], f_len[1], &lv) ||
      !parse_strict_int_n(f_ptr[2], f_len[2], &dv) ||
      !parse_strict_int_n(f_ptr[3], f_len[3], &fv) ||
      !parse_strict_int_n(f_ptr[4], f_len[4], &sov))
    return 0;

  if (pv < 0 || !valid_layout(lv) || !valid_direction(dv) || !valid_fit(fv))
    return 0;

  *p = pv;
  *l = lv;
  *d = dv;
  *f = fv;
  *so = (sov != 0);
  *path_out = cur;
  *path_len_out = plen;
  return 1;
}

/* Parses legacy <path>:<page>:<layout>:<dir>:<fit> without allocating or
 * mutating. */
static int parse_legacy_fields(const char *line, size_t len, int *p, int *l,
                               int *d, int *f, const char **path_out,
                               size_t *path_len_out) {
  const char *colons[4];
  const char *scan_end = line + len;
  for (int i = 3; i >= 0; i--) {
    const char *c = memrchr(line, ':', (size_t)(scan_end - line));
    if (!c)
      return 0;
    colons[i] = c;
    scan_end = c;
  }

  size_t plen = (size_t)(colons[0] - line);
  if (plen == 0)
    return 0;

  int pv, lv, dv, fv;
  if (!parse_strict_int_n(colons[0] + 1, (size_t)(colons[1] - (colons[0] + 1)),
                          &pv) ||
      !parse_strict_int_n(colons[1] + 1, (size_t)(colons[2] - (colons[1] + 1)),
                          &lv) ||
      !parse_strict_int_n(colons[2] + 1, (size_t)(colons[3] - (colons[2] + 1)),
                          &dv) ||
      !parse_strict_int_n(colons[3] + 1,
                          (size_t)((line + len) - (colons[3] + 1)), &fv))
    return 0;

  if (pv < 0 || !valid_layout(lv) || !valid_direction(dv) || !valid_fit(fv))
    return 0;

  *p = pv;
  *l = lv;
  *d = dv;
  *f = fv;
  *path_out = line;
  *path_len_out = plen;
  return 1;
}

int bookmark_load(const char *filepath, int *page, LayoutMode *layout,
                  ReadDirection *direction, FitMode *fit, int *spread_offset) {
  if (!filepath)
    return 0;

  char real_path[PATH_MAX];
  if (!realpath(filepath, real_path))
    return 0;
  size_t real_len = strlen(real_path);

  char escaped_real[PATH_MAX * 2 + 1];
  size_t escaped_len = 0;
  if (!escape_path_to_buf(real_path, escaped_real, sizeof(escaped_real),
                          &escaped_len))
    return 0;

  char file_path[PATH_MAX];
  if (!bookmark_file_path(file_path, sizeof(file_path), 0))
    return 0;

  char stack_buf[BOOKMARK_STACK_BUF_SIZE];
  char *buf = NULL;
  size_t fsize = 0;
  int is_heap = 0;
  if (!read_entire_file(file_path, stack_buf, sizeof(stack_buf), &buf, &fsize,
                        &is_heap))
    return 0;

  int found = 0;
  const char *cursor = buf + fsize;

  /* Reverse scan from EOF: most recently opened comics match on the 1st line!
   */
  while (cursor > buf) {
    const char *line_end = cursor;
    while (line_end > buf && (line_end[-1] == '\n' || line_end[-1] == '\r'))
      line_end--;
    if (line_end == buf)
      break;

    const char *prev_nl = memrchr(buf, '\n', (size_t)(line_end - buf));
    const char *line_start = prev_nl ? (prev_nl + 1) : buf;
    size_t line_len = (size_t)(line_end - line_start);
    cursor = prev_nl ? prev_nl : buf;

    if (line_len == 0)
      continue;

    int pv = 0, lv = 0, dv = 0, fv = 0, sov = 0;
    const char *epath = NULL;
    size_t epath_len = 0;

    if (line_len > 3 && memcmp(line_start, "v2\t", 3) == 0) {
      /* Ultra-fast suffix reject before touching any tabs or integers */
      if (line_len < 3u + 5u + escaped_len ||
          line_end[-(ptrdiff_t)escaped_len - 1] != '\t' ||
          memcmp(line_end - escaped_len, escaped_real, escaped_len) != 0)
        continue;

      if (parse_v2_fields(line_start, line_len, &pv, &lv, &dv, &fv, &sov,
                          &epath, &epath_len) &&
          epath_len == escaped_len &&
          memcmp(epath, escaped_real, escaped_len) == 0) {
        found = 1;
      }
    } else {
      if (line_len <= real_len || line_start[real_len] != ':' ||
          memcmp(line_start, real_path, real_len) != 0)
        continue;

      if (parse_legacy_fields(line_start, line_len, &pv, &lv, &dv, &fv, &epath,
                              &epath_len) &&
          epath_len == real_len && memcmp(epath, real_path, real_len) == 0) {
        sov = 0;
        found = 1;
      }
    }

    if (found) {
      if (page)
        *page = pv;
      if (layout)
        *layout = (LayoutMode)lv;
      if (direction)
        *direction = (ReadDirection)dv;
      if (fit)
        *fit = (FitMode)fv;
      if (spread_offset)
        *spread_offset = sov;
      break;
    }
  }

  if (is_heap)
    free(buf);
  return found;
}

typedef struct {
  const char *raw_line;
  size_t raw_len;
  int is_legacy;
  int page;
  int layout;
  int direction;
  int fit;
  const char *legacy_path;
  size_t legacy_path_len;
} SavedLine;

typedef struct {
  char *data;
  size_t len;
  size_t cap;
} OutBuf;

static int outbuf_reserve(OutBuf *ob, size_t add) {
  if (add > SIZE_MAX - ob->len)
    return 0;
  size_t needed = ob->len + add;
  if (needed <= ob->cap)
    return 1;
  size_t new_cap = ob->cap ? ob->cap : 8192;
  while (new_cap < needed) {
    if (new_cap > SIZE_MAX / 2) {
      new_cap = needed;
      break;
    }
    new_cap *= 2;
  }
  char *grown = realloc(ob->data, new_cap);
  if (!grown)
    return 0;
  ob->data = grown;
  ob->cap = new_cap;
  return 1;
}

static int outbuf_append_bytes(OutBuf *ob, const char *src, size_t n) {
  if (!outbuf_reserve(ob, n))
    return 0;
  memcpy(ob->data + ob->len, src, n);
  ob->len += n;
  return 1;
}

static int outbuf_append_escaped(OutBuf *ob, const char *src, size_t n) {
  if (!outbuf_reserve(ob, n * 2 + 1))
    return 0;
  char *w = ob->data + ob->len;
  for (size_t i = 0; i < n; i++) {
    switch (src[i]) {
    case '\\':
      *w++ = '\\';
      *w++ = '\\';
      break;
    case '\n':
      *w++ = '\\';
      *w++ = 'n';
      break;
    case '\r':
      *w++ = '\\';
      *w++ = 'r';
      break;
    case '\t':
      *w++ = '\\';
      *w++ = 't';
      break;
    default:
      *w++ = src[i];
      break;
    }
  }
  ob->len = (size_t)(w - ob->data);
  return 1;
}

static int write_all_fd(int fd, const char *data, size_t len) {
  size_t off = 0;
  while (off < len) {
    ssize_t w = write(fd, data + off, len - off);
    if (w < 0) {
      if (errno == EINTR)
        continue;
      return 0;
    }
    off += (size_t)w;
  }
  return 1;
}

void bookmark_save(const char *filepath, int page, LayoutMode layout,
                   ReadDirection direction, FitMode fit, int spread_offset) {
  if (!filepath)
    return;

  if (page < 0)
    page = 0;
  if (!valid_layout((int)layout) || !valid_direction((int)direction) ||
      !valid_fit((int)fit))
    return;

  char real_path[PATH_MAX];
  if (!realpath(filepath, real_path))
    return;
  size_t real_len = strlen(real_path);

  char escaped_real[PATH_MAX * 2 + 1];
  size_t escaped_len = 0;
  if (!escape_path_to_buf(real_path, escaped_real, sizeof(escaped_real),
                          &escaped_len))
    return;

  char file_path[PATH_MAX];
  if (!bookmark_file_path(file_path, sizeof(file_path), 1))
    return;

  char stack_buf[BOOKMARK_STACK_BUF_SIZE];
  char *old_buf = NULL;
  size_t old_size = 0;
  int old_is_heap = 0;
  int has_old = read_entire_file(file_path, stack_buf, sizeof(stack_buf),
                                 &old_buf, &old_size, &old_is_heap);

  SavedLine *lines = NULL;
  size_t count = 0, capacity = 0;

  if (has_old) {
    const char *p = old_buf;
    const char *end = old_buf + old_size;
    while (p < end) {
      const char *nl = memchr(p, '\n', (size_t)(end - p));
      const char *line_end = nl ? nl : end;
      const char *next_p = nl ? (nl + 1) : end;
      while (line_end > p && line_end[-1] == '\r')
        line_end--;
      size_t line_len = (size_t)(line_end - p);
      const char *line_start = p;
      p = next_p;

      if (line_len == 0)
        continue;

      SavedLine sl;
      memset(&sl, 0, sizeof(sl));
      int pv, lv, dv, fv, sov;
      const char *epath = NULL;
      size_t epath_len = 0;

      if (line_len > 3 && memcmp(line_start, "v2\t", 3) == 0) {
        if (!parse_v2_fields(line_start, line_len, &pv, &lv, &dv, &fv, &sov,
                             &epath, &epath_len))
          continue;
        if (epath_len == escaped_len &&
            memcmp(epath, escaped_real, escaped_len) == 0)
          continue;
        sl.raw_line = line_start;
        sl.raw_len = line_len;
        sl.is_legacy = 0;
      } else {
        if (!parse_legacy_fields(line_start, line_len, &pv, &lv, &dv, &fv,
                                 &epath, &epath_len))
          continue;
        if (epath_len == real_len && memcmp(epath, real_path, real_len) == 0)
          continue;
        sl.is_legacy = 1;
        sl.page = pv;
        sl.layout = lv;
        sl.direction = dv;
        sl.fit = fv;
        sl.legacy_path = epath;
        sl.legacy_path_len = epath_len;
      }

      if (count == capacity) {
        size_t new_cap = capacity ? capacity * 2 : 64;
        SavedLine *tmp = realloc(lines, new_cap * sizeof(*lines));
        if (!tmp) {
          free(lines);
          if (old_is_heap)
            free(old_buf);
          return;
        }
        lines = tmp;
        capacity = new_cap;
      }
      lines[count++] = sl;
    }
  }

  /* Build entire output buffer in memory, then flush in a single write()
   * syscall */
  OutBuf ob = {0};
  size_t est_cap = (has_old ? old_size : 0) + escaped_len + 128;
  if (outbuf_reserve(&ob, est_cap)) {
    size_t keep_max = BOOKMARK_MAX_ENTRIES - 1;
    size_t start = (count > keep_max) ? (count - keep_max) : 0;
    int ok = 1;

    for (size_t i = start; i < count && ok; i++) {
      if (!lines[i].is_legacy) {
        ok = outbuf_append_bytes(&ob, lines[i].raw_line, lines[i].raw_len) &&
             outbuf_append_bytes(&ob, "\n", 1);
      } else {
        char hdr[96];
        int hn =
            snprintf(hdr, sizeof(hdr), "v2\t%d\t%d\t%d\t%d\t0\t", lines[i].page,
                     lines[i].layout, lines[i].direction, lines[i].fit);
        ok = (hn > 0 && (size_t)hn < sizeof(hdr)) &&
             outbuf_append_bytes(&ob, hdr, (size_t)hn) &&
             outbuf_append_escaped(&ob, lines[i].legacy_path,
                                   lines[i].legacy_path_len) &&
             outbuf_append_bytes(&ob, "\n", 1);
      }
    }

    if (ok) {
      char hdr[96];
      int hn =
          snprintf(hdr, sizeof(hdr), "v2\t%d\t%d\t%d\t%d\t%d\t", page,
                   (int)layout, (int)direction, (int)fit, spread_offset != 0);
      ok = (hn > 0 && (size_t)hn < sizeof(hdr)) &&
           outbuf_append_bytes(&ob, hdr, (size_t)hn) &&
           outbuf_append_bytes(&ob, escaped_real, escaped_len) &&
           outbuf_append_bytes(&ob, "\n", 1);
    }

    if (ok) {
      char tmp_path[PATH_MAX];
      int n = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.XXXXXX", file_path);
      if (n > 0 && (size_t)n < sizeof(tmp_path)) {
        int tmp_fd = mkstemp(tmp_path);
        if (tmp_fd >= 0) {
          int w_ok = write_all_fd(tmp_fd, ob.data, ob.len);
          int c_ok = (close(tmp_fd) == 0);
          if (!w_ok || !c_ok || rename(tmp_path, file_path) != 0)
            unlink(tmp_path);
        }
      }
    }
  }

  free(ob.data);
  free(lines);
  if (old_is_heap)
    free(old_buf);
}
