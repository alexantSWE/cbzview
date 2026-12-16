#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "comicinfo.h"

#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

ComicInfo *comicinfo_create(void) { return calloc(1, sizeof(ComicInfo)); }

static inline int is_xml_space(char c) {
  return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static inline unsigned char ascii_tolower(unsigned char c) {
  return ((unsigned)(c - (unsigned char)'A') <= 25u)
             ? (unsigned char)(c | 0x20u)
             : c;
}

static inline int ascii_eq_ci_n(const char *a, const char *lower_lit,
                                size_t len) {
  for (size_t i = 0; i < len; i++) {
    if (ascii_tolower((unsigned char)a[i]) != (unsigned char)lower_lit[i])
      return 0;
  }
  return 1;
}

static inline int ascii_eq_ci_pair(const char *a, const char *b, size_t len) {
  for (size_t i = 0; i < len; i++) {
    if (ascii_tolower((unsigned char)a[i]) !=
        ascii_tolower((unsigned char)b[i]))
      return 0;
  }
  return 1;
}

static inline const char *find_seq(const char *p, const char *end,
                                   const char *needle, size_t nlen) {
  if (nlen == 0 || (size_t)(end - p) < nlen)
    return NULL;
  return (const char *)memmem(p, (size_t)(end - p), needle, nlen);
}

static void append_utf8(char *out, size_t out_sz, size_t *pos, uint32_t cp) {
  char tmp[4];
  size_t n = 0;

  if (cp == 0 || cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu))
    return;

  if (cp <= 0x7Fu) {
    tmp[0] = (char)cp;
    n = 1;
  } else if (cp <= 0x7FFu) {
    tmp[0] = (char)(0xC0u | ((cp >> 6) & 0x1Fu));
    tmp[1] = (char)(0x80u | (cp & 0x3Fu));
    n = 2;
  } else if (cp <= 0xFFFFu) {
    tmp[0] = (char)(0xE0u | ((cp >> 12) & 0x0Fu));
    tmp[1] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
    tmp[2] = (char)(0x80u | (cp & 0x3Fu));
    n = 3;
  } else {
    tmp[0] = (char)(0xF0u | ((cp >> 18) & 0x07u));
    tmp[1] = (char)(0x80u | ((cp >> 12) & 0x3Fu));
    tmp[2] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
    tmp[3] = (char)(0x80u | (cp & 0x3Fu));
    n = 4;
  }

  if (*pos + n < out_sz) {
    memcpy(out + *pos, tmp, n);
    *pos += n;
  }
}

static inline int parse_entity_uint(const char *s, size_t len, int is_hex,
                                    uint32_t *out) {
  if (len == 0 || len > 8)
    return 0;
  uint32_t val = 0;
  if (is_hex) {
    for (size_t i = 0; i < len; i++) {
      unsigned char c = (unsigned char)s[i];
      uint32_t d;
      if ((unsigned)(c - '0') <= 9u)
        d = (uint32_t)(c - '0');
      else if ((unsigned)((c | 0x20u) - 'a') <= 5u)
        d = (uint32_t)((c | 0x20u) - 'a' + 10u);
      else
        return 0;
      val = (val << 4) | d;
    }
  } else {
    for (size_t i = 0; i < len; i++) {
      unsigned char c = (unsigned char)s[i];
      if ((unsigned)(c - '0') > 9u)
        return 0;
      val = val * 10u + (uint32_t)(c - '0');
    }
  }
  *out = val;
  return 1;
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
          uint32_t val = 0;
          if (parse_entity_uint(seg + num_start, semi - num_start, is_hex,
                                &val) &&
              val > 0 && val <= 0x10FFFFu &&
              !(val >= 0xD800u && val <= 0xDFFFu)) {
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

static void trim_inplace(char *s, size_t len) {
  size_t start = 0;
  while (start < len && is_xml_space(s[start]))
    start++;
  while (len > start && is_xml_space(s[len - 1]))
    len--;
  size_t trimmed = len - start;
  if (start > 0 && trimmed > 0)
    memmove(s, s + start, trimmed);
  s[trimmed] = '\0';
}

/* Finds the '>' ending an XML tag within [p, end), respecting quoted
 * attributes. */
static const char *find_tag_close_n(const char *p, const char *end) {
  char quote = '\0';
  for (; p < end; p++) {
    char c = *p;
    if (quote) {
      if (c == quote)
        quote = '\0';
    } else if (c == '"' || c == '\'') {
      quote = c;
    } else if (c == '>') {
      return p;
    }
  }
  return NULL;
}

static int extract_content_bounded(const char *content_start, const char *end,
                                   const char *tag_name, size_t tag_len,
                                   char *out, size_t out_sz,
                                   const char **after_close) {
  char tmp[256];
  size_t cap = (out_sz < sizeof(tmp)) ? out_sz : sizeof(tmp);
  if (cap == 0)
    return 0;

  size_t pos = 0;
  const char *cur = content_start;

  while (cur < end) {
    const char *lt = memchr(cur, '<', (size_t)(end - cur));
    if (!lt)
      return 0; /* Unclosed tag */

    if (lt > cur)
      append_segment(tmp, cap, &pos, cur, (size_t)(lt - cur), 1);

    size_t rem = (size_t)(end - lt);
    if (rem >= 9 && memcmp(lt, "<![CDATA[", 9) == 0) {
      const char *cd_body = lt + 9;
      const char *cd_end = find_seq(cd_body, end, "]]>", 3);
      if (!cd_end)
        return 0;
      append_segment(tmp, cap, &pos, cd_body, (size_t)(cd_end - cd_body), 0);
      cur = cd_end + 3;
      continue;
    }

    if (rem >= 4 && memcmp(lt, "<!--", 4) == 0) {
      const char *cmt_end = find_seq(lt + 4, end, "-->", 3);
      if (!cmt_end)
        return 0;
      cur = cmt_end + 3;
      continue;
    }

    if (rem >= 2 + tag_len && lt[1] == '/' &&
        ascii_eq_ci_pair(lt + 2, tag_name, tag_len)) {
      const char *after = lt + 2 + tag_len;
      while (after < end && is_xml_space(*after))
        after++;
      if (after < end && *after == '>') {
        tmp[pos] = '\0';
        trim_inplace(tmp, pos);
        memcpy(out, tmp, strlen(tmp) + 1);
        *after_close = after + 1;
        return 1;
      }
    }

    append_segment(tmp, cap, &pos, lt, 1, 1);
    cur = lt + 1;
  }

  return 0;
}

static inline int parse_nonneg_int_n(const char *s, size_t len, int *out) {
  while (len > 0 && is_xml_space(*s)) {
    s++;
    len--;
  }
  while (len > 0 && is_xml_space(s[len - 1]))
    len--;
  if (len == 0)
    return 0;

  int val = 0;
  for (size_t i = 0; i < len; i++) {
    unsigned char c = (unsigned char)s[i];
    if ((unsigned)(c - '0') > 9u)
      return 0;
    int d = (int)(c - '0');
    if (val > (INT_MAX - d) / 10)
      return 0;
    val = val * 10 + d;
  }
  *out = val;
  return 1;
}

static inline int is_attr_true(const char *s, size_t len) {
  while (len > 0 && is_xml_space(*s)) {
    s++;
    len--;
  }
  while (len > 0 && is_xml_space(s[len - 1]))
    len--;

  return (len == 4 && ascii_eq_ci_n(s, "true", 4)) ||
         (len == 1 && s[0] == '1') || (len == 3 && ascii_eq_ci_n(s, "yes", 3));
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
    if (tok_len == 7 && ascii_eq_ci_n(val + start, "deleted", 7))
      *is_deleted = 1;
    else if (tok_len == 6 && ascii_eq_ci_n(val + start, "spread", 6))
      *is_spread = 1;
    else if (tok_len == 10 && ascii_eq_ci_n(val + start, "frontcover", 10))
      *is_front = 1;
    else if (tok_len == 9 && ascii_eq_ci_n(val + start, "backcover", 9))
      *is_back = 1;
  }
}

static void parse_single_page_attrs(ComicInfo *info, const char *q,
                                    const char *tag_end, int total_pages) {
  int has_image = 0, page_idx = -1;
  int is_deleted = 0, is_spread = 0, is_double = 0;
  int is_front = 0, is_back = 0, has_type = 0;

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
    q++;

    while (q < tag_end && is_xml_space(*q))
      q++;
    if (q >= tag_end)
      break;

    const char *val_start = NULL;
    size_t val_len = 0;
    if (*q == '"' || *q == '\'') {
      char quote = *q++;
      val_start = q;
      const char *qend = memchr(q, quote, (size_t)(tag_end - q));
      if (qend) {
        val_len = (size_t)(qend - val_start);
        q = qend + 1;
      } else {
        val_len = (size_t)(tag_end - val_start);
        q = tag_end;
      }
    } else {
      val_start = q;
      while (q < tag_end && !is_xml_space(*q) && *q != '/')
        q++;
      val_len = (size_t)(q - val_start);
    }

    if (name_len == 5 && ascii_eq_ci_n(name_start, "image", 5)) {
      if (parse_nonneg_int_n(val_start, val_len, &page_idx))
        has_image = 1;
    } else if (name_len == 4 && ascii_eq_ci_n(name_start, "type", 4)) {
      parse_page_type_tokens(val_start, val_len, &is_deleted, &is_spread,
                             &is_front, &is_back, &has_type);
    } else if (name_len == 10 && ascii_eq_ci_n(name_start, "doublepage", 10)) {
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
}

void comicinfo_parse_xml(ComicInfo *info, const char *xml_data, size_t len,
                         int total_pages) {
  if (!info || !xml_data || len == 0)
    return;

  free(info->page_types);
  memset(info, 0, sizeof(*info));

  if (total_pages > 0) {
    info->page_types = malloc((size_t)total_pages * sizeof(ComicPageType));
    if (!info->page_types)
      return;
    info->page_type_count = total_pages;
    for (int i = 0; i < total_pages; i++)
      info->page_types[i] = PAGE_TYPE_STORY;
  }

  const char *p = xml_data;
  const char *end = xml_data + len;

  /* Skip optional UTF-8 BOM without allocating or copying */
  if (len >= 3 && (unsigned char)p[0] == 0xEFu &&
      (unsigned char)p[1] == 0xBBu && (unsigned char)p[2] == 0xBFu) {
    p += 3;
  }

  int got_title = 0, got_series = 0, got_volume = 0, got_number = 0,
      got_manga = 0;

  while (p < end) {
    const char *lt = memchr(p, '<', (size_t)(end - p));
    if (!lt)
      break;
    p = lt;
    size_t rem = (size_t)(end - p);

    if (rem >= 4 && memcmp(p, "<!--", 4) == 0) {
      const char *cmt_end = find_seq(p + 4, end, "-->", 3);
      if (!cmt_end)
        break;
      p = cmt_end + 3;
      continue;
    }
    if (rem >= 9 && memcmp(p, "<![CDATA[", 9) == 0) {
      const char *cd_end = find_seq(p + 9, end, "]]>", 3);
      if (!cd_end)
        break;
      p = cd_end + 3;
      continue;
    }
    if (rem < 2)
      break;
    if (p[1] == '/' || p[1] == '?' || p[1] == '!') {
      const char *gt = find_tag_close_n(p + 2, end);
      if (!gt)
        break;
      p = gt + 1;
      continue;
    }

    const char *tag_start = p + 1;
    const char *t = tag_start;
    while (t < end && !is_xml_space(*t) && *t != '>' && *t != '/')
      t++;
    size_t tag_len = (size_t)(t - tag_start);

    const char *gt = find_tag_close_n(t, end);
    if (!gt)
      break;

    const char *chk = gt - 1;
    while (chk > p && is_xml_space(*chk))
      chk--;
    int self_closing = (*chk == '/');

    /* Fast dispatch by tag length */
    char *dst = NULL;
    size_t dst_sz = 0;
    int *got_flag = NULL;
    int is_manga_tag = 0;
    char manga_buf[64];

    if (tag_len == 4 && info->page_types &&
        ascii_eq_ci_n(tag_start, "page", 4) && t < gt && is_xml_space(*t)) {
      parse_single_page_attrs(info, t, gt, total_pages);
      p = gt + 1;
      continue;
    } else if (tag_len == 5) {
      if (!got_title && ascii_eq_ci_n(tag_start, "title", 5)) {
        dst = info->title;
        dst_sz = sizeof(info->title);
        got_flag = &got_title;
      } else if (!got_manga && ascii_eq_ci_n(tag_start, "manga", 5)) {
        manga_buf[0] = '\0';
        dst = manga_buf;
        dst_sz = sizeof(manga_buf);
        got_flag = &got_manga;
        is_manga_tag = 1;
      }
    } else if (tag_len == 6) {
      if (!got_series && ascii_eq_ci_n(tag_start, "series", 6)) {
        dst = info->series;
        dst_sz = sizeof(info->series);
        got_flag = &got_series;
      } else if (!got_volume && ascii_eq_ci_n(tag_start, "volume", 6)) {
        dst = info->volume;
        dst_sz = sizeof(info->volume);
        got_flag = &got_volume;
      } else if (!got_number && ascii_eq_ci_n(tag_start, "number", 6)) {
        dst = info->number;
        dst_sz = sizeof(info->number);
        got_flag = &got_number;
      }
    }

    if (dst) {
      if (self_closing) {
        dst[0] = '\0';
        *got_flag = 1;
        p = gt + 1;
      } else {
        const char *after = NULL;
        if (extract_content_bounded(gt + 1, end, tag_start, tag_len, dst,
                                    dst_sz, &after)) {
          *got_flag = 1;
          if (is_manga_tag &&
              (strcasecmp(manga_buf, "YesAndRightToLeft") == 0 ||
               strcasecmp(manga_buf, "Yes") == 0 ||
               strcasecmp(manga_buf, "RightToLeft") == 0)) {
            info->is_manga = 1;
          }
          p = after;
        } else {
          p = gt + 1;
        }
      }
    } else {
      p = gt + 1;
    }
  }

  info->has_metadata = 1;
}

void comicinfo_destroy(ComicInfo *info) {
  if (!info)
    return;
  free(info->page_types);
  free(info);
}
