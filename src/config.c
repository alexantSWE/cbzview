#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "config.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#define CONFIG_STACK_BUF_SIZE 8192
#define CONFIG_MAX_FILE_BYTES ((size_t)1024 * 1024)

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

static int config_path(char *path, size_t size, int create_dir) {
  const char *base = getenv("XDG_CONFIG_HOME");
  char dir[PATH_MAX];
  int n;

  if (base && *base) {
    n = snprintf(dir, sizeof(dir), "%s/cbzview", base);
  } else {
    base = getenv("HOME");
    if (!base || !*base)
      return 0;
    n = snprintf(dir, sizeof(dir), "%s/.config/cbzview", base);
  }

  if (n < 0 || (size_t)n >= sizeof(dir))
    return 0;

  if (create_dir && mkdir_p(dir, 0755) != 0)
    return 0;

  n = snprintf(path, size, "%s/config", dir);
  return n > 0 && (size_t)n < size;
}

static char *trim_span(char *start, char *end) {
  while (start < end && (*start == ' ' || *start == '\t'))
    start++;
  while (end > start && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\n' ||
                         end[-1] == '\r'))
    end--;
  *end = '\0';
  return start;
}

static int parse_bool(const char *v, int *out) {
  if (strcmp(v, "1") == 0 || strcasecmp(v, "true") == 0 ||
      strcasecmp(v, "yes") == 0 || strcasecmp(v, "on") == 0) {
    *out = 1;
    return 1;
  }
  if (strcmp(v, "0") == 0 || strcasecmp(v, "false") == 0 ||
      strcasecmp(v, "no") == 0 || strcasecmp(v, "off") == 0) {
    *out = 0;
    return 1;
  }
  return 0;
}

static int parse_int_clamped(const char *v, int min_v, int max_v, int *out) {
  errno = 0;
  char *end = NULL;
  long val = strtol(v, &end, 10);
  if (errno == ERANGE || end == v || *end != '\0')
    return 0;
  if (val < min_v)
    val = min_v;
  if (val > max_v)
    val = max_v;
  *out = (int)val;
  return 1;
}

static int parse_float_clamped(const char *v, float min_v, float max_v,
                               float *out) {
  errno = 0;
  char *end = NULL;
  float val = strtof(v, &end);
  if (errno == ERANGE || end == v || *end != '\0' || !isfinite(val))
    return 0;
  if (val < min_v)
    val = min_v;
  if (val > max_v)
    val = max_v;
  *out = val;
  return 1;
}

static void config_set_defaults(AppConfig *config) {
  config->auto_resume = 1;
  config->remember_settings = 1;
  config->default_layout = LAYOUT_SINGLE;
  config->default_direction = DIR_LTR;
  config->default_fit = FIT_HEIGHT;
  config->contrast_boost = 0;
  config->start_fullscreen = 0;
  config->window_width = 1280;
  config->window_height = 800;
  config->webtoon_scroll_speed = 80.0f;
  config->zoom_step = 1.12f;
  config->spread_aspect_threshold = 1.15f;
}

int config_save(const AppConfig *config) {
  if (!config)
    return 0;

  char path[PATH_MAX];
  if (!config_path(path, sizeof(path), 1))
    return 0;

  const char *layout = (config->default_layout == LAYOUT_DUAL)      ? "dual"
                       : (config->default_layout == LAYOUT_WEBTOON) ? "webtoon"
                                                                    : "single";
  const char *dir = (config->default_direction == DIR_RTL) ? "rtl" : "ltr";
  const char *fit = (config->default_fit == FIT_WIDTH) ? "width" : "height";

  char buf[1024];
  int len =
      snprintf(buf, sizeof(buf),
               "# cbzview configuration\n"
               "auto_resume = %d\n"
               "remember_settings = %d\n"
               "default_layout = %s\n"
               "default_direction = %s\n"
               "default_fit = %s\n"
               "contrast_boost = %d\n"
               "start_fullscreen = %d\n"
               "window_width = %d\n"
               "window_height = %d\n"
               "webtoon_scroll_speed = %.2f\n"
               "zoom_step = %.3f\n"
               "spread_aspect_threshold = %.2f\n",
               config->auto_resume ? 1 : 0, config->remember_settings ? 1 : 0,
               layout, dir, fit, config->contrast_boost ? 1 : 0,
               config->start_fullscreen ? 1 : 0, config->window_width,
               config->window_height, config->webtoon_scroll_speed,
               config->zoom_step, config->spread_aspect_threshold);
  if (len <= 0 || (size_t)len >= sizeof(buf))
    return 0;

  char tmp_path[PATH_MAX];
  int n = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.XXXXXX", path);
  if (n <= 0 || (size_t)n >= sizeof(tmp_path))
    return 0;

  int tmp_fd = mkstemp(tmp_path);
  if (tmp_fd < 0)
    return 0;

  size_t off = 0;
  int err = 0;
  while (off < (size_t)len) {
    ssize_t w = write(tmp_fd, buf + off, (size_t)len - off);
    if (w < 0) {
      if (errno == EINTR)
        continue;
      err = 1;
      break;
    }
    off += (size_t)w;
  }

  (void)fchmod(tmp_fd, 0644);
  if (close(tmp_fd) != 0)
    err = 1;

  if (err || rename(tmp_path, path) != 0) {
    unlink(tmp_path);
    return 0;
  }
  return 1;
}

void config_load(AppConfig *config) {
  if (!config)
    return;

  config_set_defaults(config);

  char path[PATH_MAX];
  if (!config_path(path, sizeof(path), 0))
    return;

  int fd = open(path, O_RDONLY);
  if (fd < 0) {
    config_save(config);
    return;
  }

  struct stat st;
  if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
      (size_t)st.st_size > CONFIG_MAX_FILE_BYTES) {
    close(fd);
    return;
  }

  size_t fsz = (size_t)st.st_size;
  char stack_buf[CONFIG_STACK_BUF_SIZE];
  char *buf = stack_buf;
  int is_heap = 0;
  if (fsz >= sizeof(stack_buf)) {
    buf = malloc(fsz + 1);
    if (!buf) {
      close(fd);
      return;
    }
    is_heap = 1;
  }

  size_t total = 0;
  while (total < fsz) {
    ssize_t r = read(fd, buf + total, fsz - total);
    if (r < 0) {
      if (errno == EINTR)
        continue;
      if (is_heap)
        free(buf);
      close(fd);
      return;
    }
    if (r == 0)
      break;
    total += (size_t)r;
  }
  close(fd);
  buf[total] = '\0';

  char *p = buf;
  char *end = buf + total;
  while (p < end) {
    char *nl = memchr(p, '\n', (size_t)(end - p));
    char *line_end = nl ? nl : end;
    char *next_p = nl ? (nl + 1) : end;

    /* Strip inline comments (# or ;) within line span */
    for (char *c = p; c < line_end; c++) {
      if (*c == '#' || *c == ';') {
        line_end = c;
        break;
      }
    }

    char *eq = memchr(p, '=', (size_t)(line_end - p));
    if (eq) {
      char *k = trim_span(p, eq);
      char *v = trim_span(eq + 1, line_end);
      if (*k && *v) {
        if (strcmp(k, "auto_resume") == 0) {
          parse_bool(v, &config->auto_resume);
        } else if (strcmp(k, "remember_settings") == 0) {
          parse_bool(v, &config->remember_settings);
        } else if (strcmp(k, "contrast_boost") == 0) {
          parse_bool(v, &config->contrast_boost);
        } else if (strcmp(k, "start_fullscreen") == 0) {
          parse_bool(v, &config->start_fullscreen);
        } else if (strcmp(k, "default_layout") == 0) {
          if (strcasecmp(v, "single") == 0)
            config->default_layout = LAYOUT_SINGLE;
          else if (strcasecmp(v, "dual") == 0)
            config->default_layout = LAYOUT_DUAL;
          else if (strcasecmp(v, "webtoon") == 0)
            config->default_layout = LAYOUT_WEBTOON;
        } else if (strcmp(k, "default_direction") == 0) {
          if (strcasecmp(v, "rtl") == 0)
            config->default_direction = DIR_RTL;
          else if (strcasecmp(v, "ltr") == 0)
            config->default_direction = DIR_LTR;
        } else if (strcmp(k, "default_fit") == 0) {
          if (strcasecmp(v, "width") == 0)
            config->default_fit = FIT_WIDTH;
          else if (strcasecmp(v, "height") == 0)
            config->default_fit = FIT_HEIGHT;
        } else if (strcmp(k, "window_width") == 0) {
          parse_int_clamped(v, 320, 7680, &config->window_width);
        } else if (strcmp(k, "window_height") == 0) {
          parse_int_clamped(v, 240, 4320, &config->window_height);
        } else if (strcmp(k, "webtoon_scroll_speed") == 0) {
          parse_float_clamped(v, 10.0f, 500.0f, &config->webtoon_scroll_speed);
        } else if (strcmp(k, "zoom_step") == 0) {
          parse_float_clamped(v, 1.02f, 2.0f, &config->zoom_step);
        } else if (strcmp(k, "spread_aspect_threshold") == 0) {
          parse_float_clamped(v, 1.0f, 3.0f, &config->spread_aspect_threshold);
        }
      }
    }
    p = next_p;
  }

  if (is_heap)
    free(buf);
}
