#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "bookmark.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define BOOKMARK_MAX_ENTRIES 2048

typedef struct {
  char *path;
  int page;
  LayoutMode layout;
  ReadDirection direction;
  FitMode fit;
  int spread_offset;
} BookmarkEntry;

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

static int valid_layout(int v) {
  return v == LAYOUT_SINGLE || v == LAYOUT_DUAL || v == LAYOUT_WEBTOON;
}

static int valid_direction(int v) { return v == DIR_LTR || v == DIR_RTL; }

static int valid_fit(int v) { return v == FIT_HEIGHT || v == FIT_WIDTH; }

static int parse_strict_int(const char *s, int *out) {
  if (!s || !*s)
    return 0;
  errno = 0;
  char *end = NULL;
  long v = strtol(s, &end, 10);
  if (errno == ERANGE || end == s || *end != '\0' || v < INT_MIN || v > INT_MAX)
    return 0;
  *out = (int)v;
  return 1;
}

static char *unescape_path(const char *src) {
  size_t len = strlen(src);
  char *out = malloc(len + 1);
  if (!out)
    return NULL;

  char *w = out;
  for (size_t i = 0; i < len; i++) {
    if (src[i] == '\\' && i + 1 < len) {
      i++;
      switch (src[i]) {
      case 'n':
        *w++ = '\n';
        break;
      case 'r':
        *w++ = '\r';
        break;
      case 't':
        *w++ = '\t';
        break;
      case '\\':
        *w++ = '\\';
        break;
      default:
        *w++ = src[i];
        break;
      }
    } else {
      *w++ = src[i];
    }
  }
  *w = '\0';
  return out;
}

static int write_escaped_path(FILE *f, const char *path) {
  for (const char *p = path; *p; p++) {
    switch (*p) {
    case '\\':
      if (fputs("\\\\", f) == EOF)
        return -1;
      break;
    case '\n':
      if (fputs("\\n", f) == EOF)
        return -1;
      break;
    case '\r':
      if (fputs("\\r", f) == EOF)
        return -1;
      break;
    case '\t':
      if (fputs("\\t", f) == EOF)
        return -1;
      break;
    default:
      if (fputc((unsigned char)*p, f) == EOF)
        return -1;
      break;
    }
  }
  return 0;
}

static int parse_bookmark_line(char *line, BookmarkEntry *entry) {
  size_t len = strlen(line);
  while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r'))
    line[--len] = '\0';
  if (len == 0)
    return 0;

  int p, l, d, f, so = 0;

  /* Current format:
   * v2\t<page>\t<layout>\t<dir>\t<fit>\t<spread_offset>\t<escaped_path> */
  if (strncmp(line, "v2\t", 3) == 0) {
    char *fields[6];
    char *cur = line + 3;
    for (int i = 0; i < 5; i++) {
      char *tab = strchr(cur, '\t');
      if (!tab)
        return 0;
      *tab = '\0';
      fields[i] = cur;
      cur = tab + 1;
    }
    fields[5] = cur; /* escaped path (rest of line) */

    if (!*fields[5] || !parse_strict_int(fields[0], &p) ||
        !parse_strict_int(fields[1], &l) || !parse_strict_int(fields[2], &d) ||
        !parse_strict_int(fields[3], &f) || !parse_strict_int(fields[4], &so))
      return 0;

    if (p < 0 || !valid_layout(l) || !valid_direction(d) || !valid_fit(f))
      return 0;

    char *decoded = unescape_path(fields[5]);
    if (!decoded)
      return 0;

    entry->path = decoded;
    entry->page = p;
    entry->layout = (LayoutMode)l;
    entry->direction = (ReadDirection)d;
    entry->fit = (FitMode)f;
    entry->spread_offset = (so != 0);
    return 1;
  }

  /* Legacy format: <path>:<page>:<layout>:<dir>:<fit> (parsed from the right to
   * allow ':' in paths) */
  char *c[4];
  for (int i = 3; i >= 0; i--) {
    c[i] = strrchr(line, ':');
    if (!c[i])
      return 0;
    *c[i] = '\0';
  }

  if (!*line || !parse_strict_int(c[0] + 1, &p) ||
      !parse_strict_int(c[1] + 1, &l) || !parse_strict_int(c[2] + 1, &d) ||
      !parse_strict_int(c[3] + 1, &f))
    return 0;

  if (p < 0 || !valid_layout(l) || !valid_direction(d) || !valid_fit(f))
    return 0;

  entry->path = strdup(line);
  if (!entry->path)
    return 0;

  entry->page = p;
  entry->layout = (LayoutMode)l;
  entry->direction = (ReadDirection)d;
  entry->fit = (FitMode)f;
  entry->spread_offset = 0;
  return 1;
}

int bookmark_load(const char *filepath, int *page, LayoutMode *layout,
                  ReadDirection *direction, FitMode *fit, int *spread_offset) {
  if (!filepath)
    return 0;

  char *real_path = realpath(filepath, NULL);
  if (!real_path)
    return 0;

  char file_path[PATH_MAX];
  if (!bookmark_file_path(file_path, sizeof(file_path), 0)) {
    free(real_path);
    return 0;
  }

  FILE *file = fopen(file_path, "r");
  if (!file) {
    free(real_path);
    return 0;
  }

  char *line = NULL;
  size_t cap = 0;
  int found = 0;

  while (getline(&line, &cap, file) != -1) {
    BookmarkEntry entry;
    if (!parse_bookmark_line(line, &entry))
      continue;

    if (strcmp(entry.path, real_path) == 0) {
      if (page)
        *page = entry.page;
      if (layout)
        *layout = entry.layout;
      if (direction)
        *direction = entry.direction;
      if (fit)
        *fit = entry.fit;
      if (spread_offset)
        *spread_offset = entry.spread_offset;
      found = 1;
      free(entry.path);
      break;
    }
    free(entry.path);
  }

  free(line);
  fclose(file);
  free(real_path);
  return found;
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

  char *real_path = realpath(filepath, NULL);
  if (!real_path)
    return;

  char file_path[PATH_MAX];
  if (!bookmark_file_path(file_path, sizeof(file_path), 1)) {
    free(real_path);
    return;
  }

  BookmarkEntry *entries = NULL;
  size_t count = 0, capacity = 0;

  FILE *file = fopen(file_path, "r");
  if (file) {
    char *line = NULL;
    size_t line_cap = 0;
    while (getline(&line, &line_cap, file) != -1) {
      BookmarkEntry entry;
      if (!parse_bookmark_line(line, &entry))
        continue;

      /* Skip existing record for this file; we will append the updated one at
       * the end (LRU) */
      if (strcmp(entry.path, real_path) == 0) {
        free(entry.path);
        continue;
      }

      if (count == capacity) {
        size_t new_cap = capacity ? capacity * 2 : 64;
        BookmarkEntry *tmp = realloc(entries, new_cap * sizeof(*entries));
        if (!tmp) {
          free(entry.path);
          free(line);
          fclose(file);
          for (size_t i = 0; i < count; i++)
            free(entries[i].path);
          free(entries);
          free(real_path);
          return;
        }
        entries = tmp;
        capacity = new_cap;
      }
      entries[count++] = entry;
    }
    free(line);
    fclose(file);
  }

  /* Append updated entry */
  if (count == capacity) {
    size_t new_cap = capacity ? capacity + 1 : 1;
    BookmarkEntry *tmp = realloc(entries, new_cap * sizeof(*entries));
    if (!tmp) {
      for (size_t i = 0; i < count; i++)
        free(entries[i].path);
      free(entries);
      free(real_path);
      return;
    }
    entries = tmp;
    capacity = new_cap;
  }

  entries[count++] = (BookmarkEntry){
      .path = real_path, /* transfer ownership */
      .page = page,
      .layout = layout,
      .direction = direction,
      .fit = fit,
      .spread_offset = (spread_offset != 0),
  };

  /* Atomic write: write to temp file in same directory, then rename */
  char tmp_path[PATH_MAX];
  int n = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.XXXXXX", file_path);
  if (n > 0 && (size_t)n < sizeof(tmp_path)) {
    int tmp_fd = mkstemp(tmp_path);
    if (tmp_fd >= 0) {
      FILE *out = fdopen(tmp_fd, "w");
      if (!out) {
        close(tmp_fd);
        unlink(tmp_path);
      } else {
        size_t start =
            (count > BOOKMARK_MAX_ENTRIES) ? (count - BOOKMARK_MAX_ENTRIES) : 0;
        int write_err = 0;
        for (size_t i = start; i < count; i++) {
          if (fprintf(out, "v2\t%d\t%d\t%d\t%d\t%d\t", entries[i].page,
                      (int)entries[i].layout, (int)entries[i].direction,
                      (int)entries[i].fit, entries[i].spread_offset) < 0 ||
              write_escaped_path(out, entries[i].path) != 0 ||
              fputc('\n', out) == EOF) {
            write_err = 1;
            break;
          }
        }
        if (fflush(out) != 0 || ferror(out))
          write_err = 1;
        if (fclose(out) != 0)
          write_err = 1;

        if (write_err || rename(tmp_path, file_path) != 0)
          unlink(tmp_path);
      }
    }
  }

  for (size_t i = 0; i < count; i++)
    free(entries[i].path);
  free(entries);
}
