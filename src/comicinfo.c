#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "comicinfo.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

ComicInfo *comicinfo_create(void) { return calloc(1, sizeof(ComicInfo)); }

static int is_xml_space(char c) {
  return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

/* Returns a NUL-terminated copy with UTF-8 BOM and XML comments removed
 * (preserving CDATA). */
static char *preprocess_xml(const char *xml_data, size_t len) {
  size_t offset = 0;
  if (len >= 3 && (unsigned char)xml_data[0] == 0xEF &&
      (unsigned char)xml_data[1] == 0xBB &&
      (unsigned char)xml_data[2] == 0xBF) {
    offset = 3;
  }

  char *out = malloc(len - offset + 1);
  if (!out)
    return NULL;

  size_t r = offset, w = 0;
  while (r < len) {
    if (r + 9 <= len && memcmp(xml_data + r, "<![CDATA[", 9) == 0) {
      size_t end = r + 9;
      while (end + 3 <= len && memcmp(xml_data + end, "]]>", 3) != 0)
        end++;
      size_t copy_end = (end + 3 <= len) ? (end + 3) : len;
      memcpy(out + w, xml_data + r, copy_end - r);
      w += copy_end - r;
      r = copy_end;
    } else if (r + 4 <= len && memcmp(xml_data + r, "<!--", 4) == 0) {
      r += 4;
      while (r + 3 <= len && memcmp(xml_data + r, "-->", 3) != 0)
        r++;
      r = (r + 3 <= len) ? (r + 3) : len;
    } else {
      out[w++] = xml_data[r++];
    }
  }
  out[w] = '\0';
  return out;
}

static void append_utf8(char *out, size_t out_sz, size_t *pos, long cp) {
  char tmp[4];
  size_t n = 0;

  if (cp <= 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
    return;

  if (cp <= 0x7F) {
    tmp[0] = (char)cp;
    n = 1;
  } else if (cp <= 0x7FF) {
    tmp[0] = (char)(0xC0 | ((cp >> 6) & 0x1F));
    tmp[1] = (char)(0x80 | (cp & 0x3F));
    n = 2;
  } else if (cp <= 0xFFFF) {
    tmp[0] = (char)(0xE0 | ((cp >> 12) & 0x0F));
    tmp[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
    tmp[2] = (char)(0x80 | (cp & 0x3F));
    n = 3;
  } else {
    tmp[0] = (char)(0xF0 | ((cp >> 18) & 0x07));
    tmp[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    tmp[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    tmp[3] = (char)(0x80 | (cp & 0x3F));
    n = 4;
  }

  if (*pos + n < out_sz) {
    memcpy(out + *pos, tmp, n);
    *pos += n;
  }
}

static void append_segment(char *out, size_t out_sz, size_t *pos,
                           const char *seg, size_t seg_len,
                           int decode_entities) {
  if (!decode_entities) {
    size_t avail = (*pos + 1 < out_sz) ? (out_sz - 1 - *pos) : 0;
    size_t copy = (seg_len < avail) ? seg_len : avail;
    if (copy > 0) {
      memcpy(out + *pos, seg, copy);
      *pos += copy;
    }
    return;
  }

  size_t i = 0;
  while (i < seg_len && *pos + 1 < out_sz) {
    if (seg[i] == '&') {
      size_t rem = seg_len - i;
      if (rem >= 5 && memcmp(seg + i, "&amp;", 5) == 0) {
        out[(*pos)++] = '&';
        i += 5;
        continue;
      }
      if (rem >= 4 && memcmp(seg + i, "&lt;", 4) == 0) {
        out[(*pos)++] = '<';
        i += 4;
        continue;
      }
      if (rem >= 4 && memcmp(seg + i, "&gt;", 4) == 0) {
        out[(*pos)++] = '>';
        i += 4;
        continue;
      }
      if (rem >= 6 && memcmp(seg + i, "&quot;", 6) == 0) {
        out[(*pos)++] = '"';
        i += 6;
        continue;
      }
      if (rem >= 6 && memcmp(seg + i, "&apos;", 6) == 0) {
        out[(*pos)++] = '\'';
        i += 6;
        continue;
      }
      if (rem >= 4 && seg[i + 1] == '#') {
        int is_hex = (seg[i + 2] == 'x' || seg[i + 2] == 'X');
        size_t num_start = i + 2 + (size_t)is_hex;
        size_t semi = num_start;
        while (semi < seg_len && seg[semi] != ';' && semi - num_start <= 8)
          semi++;
        if (semi < seg_len && seg[semi] == ';' && semi > num_start) {
          char num_buf[16];
          size_t num_len = semi - num_start;
          memcpy(num_buf, seg + num_start, num_len);
          num_buf[num_len] = '\0';

          errno = 0;
          char *end = NULL;
          long val = strtol(num_buf, &end, is_hex ? 16 : 10);
          if (errno != ERANGE && end == num_buf + num_len && val > 0 &&
              val <= 0x10FFFF && !(val >= 0xD800 && val <= 0xDFFF)) {
            append_utf8(out, out_sz, pos, val);
            i = semi + 1;
            continue;
          }
        }
      }
    }
    out[(*pos)++] = seg[i++];
  }
}

static void trim_inplace(char *s) {
  char *start = s;
  while (*start && is_xml_space(*start))
    start++;
  size_t len = strlen(start);
  while (len > 0 && is_xml_space(start[len - 1]))
    len--;
  if (start != s)
    memmove(s, start, len);
  s[len] = '\0';
}

/* Finds the '>' ending an XML tag starting at p, respecting quoted attribute
 * values. */
static const char *find_tag_close(const char *p) {
  char quote = '\0';
  for (; *p; p++) {
    if (quote) {
      if (*p == quote)
        quote = '\0';
    } else if (*p == '"' || *p == '\'') {
      quote = *p;
    } else if (*p == '>') {
      return p;
    }
  }
  return NULL;
}

static void extract_tag_content(const char *xml, const char *tag, char *out,
                                size_t out_sz) {
  if (!out || out_sz == 0)
    return;

  size_t tag_len = strlen(tag);
  const char *p = xml;

  while ((p = strchr(p, '<')) != NULL) {
    if (strncmp(p, "<![CDATA[", 9) == 0) {
      const char *cd_end = strstr(p + 9, "]]>");
      if (!cd_end)
        return;
      p = cd_end + 3;
      continue;
    }

    if (strncasecmp(p + 1, tag, tag_len) == 0) {
      char next = p[1 + tag_len];
      if (next == '>' || next == '/' || is_xml_space(next)) {
        const char *gt = find_tag_close(p + 1 + tag_len);
        if (!gt)
          return;

        /* Check for self-closing tag like <Title /> */
        const char *chk = gt - 1;
        while (chk > p && is_xml_space(*chk))
          chk--;
        if (*chk == '/') {
          out[0] = '\0';
          return;
        }

        const char *content_start = gt + 1;
        const char *scan = content_start;
        const char *close_start = NULL;

        while ((scan = strchr(scan, '<')) != NULL) {
          if (strncmp(scan, "<![CDATA[", 9) == 0) {
            const char *cd_end = strstr(scan + 9, "]]>");
            if (!cd_end)
              return;
            scan = cd_end + 3;
            continue;
          }
          if (scan[1] == '/' && strncasecmp(scan + 2, tag, tag_len) == 0) {
            const char *after = scan + 2 + tag_len;
            while (*after && is_xml_space(*after))
              after++;
            if (*after == '>') {
              close_start = scan;
              break;
            }
          }
          scan++;
        }

        if (!close_start)
          return;

        size_t pos = 0;
        const char *cur = content_start;
        while (cur < close_start) {
          const char *cd = strstr(cur, "<![CDATA[");
          if (cd && cd < close_start) {
            if (cd > cur)
              append_segment(out, out_sz, &pos, cur, (size_t)(cd - cur), 1);
            const char *cd_body = cd + 9;
            const char *cd_end = strstr(cd_body, "]]>");
            if (!cd_end || cd_end > close_start)
              break;
            append_segment(out, out_sz, &pos, cd_body,
                           (size_t)(cd_end - cd_body), 0);
            cur = cd_end + 3;
          } else {
            append_segment(out, out_sz, &pos, cur, (size_t)(close_start - cur),
                           1);
            break;
          }
        }
        out[pos] = '\0';
        trim_inplace(out);
        return;
      }
    }
    p++;
  }
}

static int parse_nonneg_int_n(const char *s, size_t len, int *out) {
  while (len > 0 && is_xml_space(*s)) {
    s++;
    len--;
  }
  while (len > 0 && is_xml_space(s[len - 1]))
    len--;
  if (len == 0 || len >= 16)
    return 0;

  char buf[16];
  memcpy(buf, s, len);
  buf[len] = '\0';

  errno = 0;
  char *end = NULL;
  long v = strtol(buf, &end, 10);
  if (errno == ERANGE || end != buf + len || v < 0 || v > INT_MAX)
    return 0;
  *out = (int)v;
  return 1;
}

static int is_attr_true(const char *s, size_t len) {
  while (len > 0 && is_xml_space(*s)) {
    s++;
    len--;
  }
  while (len > 0 && is_xml_space(s[len - 1]))
    len--;

  return (len == 4 && strncasecmp(s, "true", 4) == 0) ||
         (len == 1 && s[0] == '1') ||
         (len == 3 && strncasecmp(s, "yes", 3) == 0);
}

static void parse_page_type_tokens(const char *val, size_t len, int *is_deleted,
                                   int *is_spread, int *is_front, int *is_back,
                                   int *has_type) {
  size_t i = 0;
  while (i < len) {
    while (i < len && (is_xml_space(val[i]) || val[i] == ','))
      i++;
    size_t start = i;
    while (i < len && !is_xml_space(val[i]) && val[i] != ',')
      i++;
    size_t tok_len = i - start;
    if (tok_len == 0)
      continue;

    *has_type = 1;
    if (tok_len == 7 && strncasecmp(val + start, "Deleted", 7) == 0)
      *is_deleted = 1;
    else if (tok_len == 6 && strncasecmp(val + start, "Spread", 6) == 0)
      *is_spread = 1;
    else if (tok_len == 10 && strncasecmp(val + start, "FrontCover", 10) == 0)
      *is_front = 1;
    else if (tok_len == 9 && strncasecmp(val + start, "BackCover", 9) == 0)
      *is_back = 1;
  }
}

static void parse_page_tags(ComicInfo *info, const char *xml, int total_pages) {
  const char *p = xml;
  while ((p = strchr(p, '<')) != NULL) {
    if (strncmp(p, "<![CDATA[", 9) == 0) {
      const char *cd_end = strstr(p + 9, "]]>");
      if (!cd_end)
        break;
      p = cd_end + 3;
      continue;
    }

    if (strncasecmp(p + 1, "Page", 4) == 0 && is_xml_space(p[5])) {
      const char *tag_end = find_tag_close(p + 5);
      if (!tag_end)
        break;

      int has_image = 0, page_idx = -1;
      int is_deleted = 0, is_spread = 0, is_double = 0;
      int is_front = 0, is_back = 0, has_type = 0;

      const char *q = p + 5;
      while (q < tag_end) {
        while (q < tag_end && (is_xml_space(*q) || *q == '/'))
          q++;
        if (q >= tag_end)
          break;

        const char *name_start = q;
        while (q < tag_end && !is_xml_space(*q) && *q != '=' && *q != '/')
          q++;
        size_t name_len = (size_t)(q - name_start);

        while (q < tag_end && is_xml_space(*q))
          q++;
        if (q >= tag_end || *q != '=')
          continue;
        q++; /* skip '=' */

        while (q < tag_end && is_xml_space(*q))
          q++;
        if (q >= tag_end)
          break;

        const char *val_start = NULL;
        size_t val_len = 0;
        if (*q == '"' || *q == '\'') {
          char quote = *q++;
          val_start = q;
          while (q < tag_end && *q != quote)
            q++;
          val_len = (size_t)(q - val_start);
          if (q < tag_end && *q == quote)
            q++;
        } else {
          val_start = q;
          while (q < tag_end && !is_xml_space(*q) && *q != '/')
            q++;
          val_len = (size_t)(q - val_start);
        }

        if (name_len == 5 && strncasecmp(name_start, "Image", 5) == 0) {
          if (parse_nonneg_int_n(val_start, val_len, &page_idx))
            has_image = 1;
        } else if (name_len == 4 && strncasecmp(name_start, "Type", 4) == 0) {
          parse_page_type_tokens(val_start, val_len, &is_deleted, &is_spread,
                                 &is_front, &is_back, &has_type);
        } else if (name_len == 10 &&
                   strncasecmp(name_start, "DoublePage", 10) == 0) {
          if (is_attr_true(val_start, val_len))
            is_double = 1;
        }
      }

      if (has_image && page_idx >= 0 && page_idx < total_pages) {
        if (is_deleted)
          info->page_types[page_idx] = PAGE_TYPE_DELETED;
        else if (is_double || is_spread)
          info->page_types[page_idx] = PAGE_TYPE_SPREAD;
        else if (is_front)
          info->page_types[page_idx] = PAGE_TYPE_FRONT_COVER;
        else if (is_back)
          info->page_types[page_idx] = PAGE_TYPE_BACK_COVER;
        else if (has_type)
          info->page_types[page_idx] = PAGE_TYPE_STORY;
      }

      p = tag_end + 1;
      continue;
    }
    p++;
  }
}

void comicinfo_parse_xml(ComicInfo *info, const char *xml_data, size_t len,
                         int total_pages) {
  if (!info || !xml_data || len == 0)
    return;

  /* Reset previous state so re-parsing never leaks or retains stale metadata */
  free(info->page_types);
  memset(info, 0, sizeof(*info));

  char *buf = preprocess_xml(xml_data, len);
  if (!buf)
    return;

  extract_tag_content(buf, "Title", info->title, sizeof(info->title));
  extract_tag_content(buf, "Series", info->series, sizeof(info->series));
  extract_tag_content(buf, "Volume", info->volume, sizeof(info->volume));
  extract_tag_content(buf, "Number", info->number, sizeof(info->number));

  char manga_tag[64] = {0};
  extract_tag_content(buf, "Manga", manga_tag, sizeof(manga_tag));
  if (strcasecmp(manga_tag, "YesAndRightToLeft") == 0 ||
      strcasecmp(manga_tag, "Yes") == 0 ||
      strcasecmp(manga_tag, "RightToLeft") == 0) {
    info->is_manga = 1;
  }

  if (total_pages > 0) {
    info->page_types = calloc((size_t)total_pages, sizeof(ComicPageType));
    if (!info->page_types) {
      free(buf);
      return;
    }
    info->page_type_count = total_pages;

    for (int i = 0; i < total_pages; i++)
      info->page_types[i] = PAGE_TYPE_STORY;

    parse_page_tags(info, buf, total_pages);
  }

  info->has_metadata = 1;
  free(buf);
}

void comicinfo_destroy(ComicInfo *info) {
  if (!info)
    return;
  free(info->page_types);
  free(info);
}
