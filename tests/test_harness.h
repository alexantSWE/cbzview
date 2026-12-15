#ifndef TEST_HARNESS_H
#define TEST_HARNESS_H

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <ftw.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern int g_tests_run;
extern int g_tests_failed;
extern int g_current_failed;

#define TEST_FAIL(fmt, ...)                                                    \
  do {                                                                         \
    fprintf(stderr, "    [FAIL] %s:%d: " fmt "\n", __FILE__,                   \
            __LINE__, ##__VA_ARGS__);                                          \
    g_current_failed = 1;                                                      \
    return;                                                                    \
  } while (0)

#define ASSERT_TRUE(cond)                                                      \
  do {                                                                         \
    if (!(cond))                                                               \
      TEST_FAIL("expected true: %s", #cond);                                   \
  } while (0)

#define ASSERT_FALSE(cond)                                                     \
  do {                                                                         \
    if ((cond))                                                                \
      TEST_FAIL("expected false: %s", #cond);                                  \
  } while (0)

#define ASSERT_NULL(ptr)                                                       \
  do {                                                                         \
    if ((ptr) != NULL)                                                         \
      TEST_FAIL("expected NULL: %s", #ptr);                                    \
  } while (0)

#define ASSERT_NOT_NULL(ptr)                                                   \
  do {                                                                         \
    if ((ptr) == NULL)                                                         \
      TEST_FAIL("expected non-NULL: %s", #ptr);                                \
  } while (0)

#define ASSERT_EQ_INT(expected, actual)                                        \
  do {                                                                         \
    long long _e = (long long)(expected);                                      \
    long long _a = (long long)(actual);                                        \
    if (_e != _a)                                                              \
      TEST_FAIL("%s: expected %lld, got %lld", #actual, _e, _a);               \
  } while (0)

#define ASSERT_EQ_SIZE(expected, actual)                                       \
  do {                                                                         \
    size_t _e = (size_t)(expected);                                            \
    size_t _a = (size_t)(actual);                                              \
    if (_e != _a)                                                              \
      TEST_FAIL("%s: expected %zu, got %zu", #actual, _e, _a);                 \
  } while (0)

#define ASSERT_EQ_FLOAT(expected, actual, eps)                                 \
  do {                                                                         \
    double _e = (double)(expected);                                            \
    double _a = (double)(actual);                                              \
    if (fabs(_e - _a) > (double)(eps))                                         \
      TEST_FAIL("%s: expected %.4f, got %.4f", #actual, _e, _a);               \
  } while (0)

#define ASSERT_STREQ(expected, actual)                                         \
  do {                                                                         \
    const char *_e = (expected);                                               \
    const char *_a = (actual);                                                 \
    if (!_a || strcmp(_e, _a) != 0)                                            \
      TEST_FAIL("%s: expected \"%s\", got \"%s\"", #actual, _e,                \
                _a ? _a : "(null)");                                           \
  } while (0)

#define RUN_TEST(fn)                                                           \
  do {                                                                         \
    g_tests_run++;                                                             \
    g_current_failed = 0;                                                      \
    fn();                                                                      \
    if (g_current_failed) {                                                    \
      g_tests_failed++;                                                        \
      fprintf(stderr, "  FAIL  %s\n", #fn);                                    \
    } else {                                                                   \
      printf("  PASS  %s\n", #fn);                                             \
    }                                                                          \
  } while (0)

static inline int test_rm_cb(const char *fpath, const struct stat *sb,
                             int typeflag, struct FTW *ftwbuf) {
  (void)sb;
  (void)typeflag;
  (void)ftwbuf;
  return remove(fpath);
}

static inline void test_rm_rf(const char *path) {
  if (path && *path)
    nftw(path, test_rm_cb, 32, FTW_DEPTH | FTW_PHYS);
}

static inline int test_make_tmpdir(char *buf, size_t sz) {
  int n = snprintf(buf, sz, "/tmp/cbzview_test_XXXXXX");
  if (n <= 0 || (size_t)n >= sz)
    return 0;
  return mkdtemp(buf) != NULL;
}

static inline int test_join_path(char *out, size_t out_sz, const char *base,
                                 const char *rel) {
  int n = snprintf(out, out_sz, "%s/%s", base, rel);
  return n > 0 && (size_t)n < out_sz;
}

void run_config_tests(void);
void run_bookmark_tests(void);
void run_comicinfo_tests(void);
void run_archive_tests(void);
void run_decoder_tests(void);
void run_renderer_layout_tests(void);

#endif /* TEST_HARNESS_H */
