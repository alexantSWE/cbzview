#include "bookmark.h"
#include "test_harness.h"

#include <limits.h>
#include <sys/stat.h>

static void create_dummy_file(const char *path) {
  FILE *f = fopen(path, "w");
  if (f) {
    fputs("x", f);
    fclose(f);
  }
}

static void test_bookmark_colons_tabs_utf8_and_spread_offset(void) {
  char tmp[PATH_MAX], state[PATH_MAX], comic[PATH_MAX];
  ASSERT_TRUE(test_make_tmpdir(tmp, sizeof(tmp)));
  ASSERT_TRUE(test_join_path(state, sizeof(state), tmp, "deep/state/dir"));
  setenv("XDG_STATE_HOME", state, 1);

  ASSERT_TRUE(test_join_path(comic, sizeof(comic), tmp,
                             "Re:Zero: Vol 1\t日本語 \\ [test].cbz"));
  create_dummy_file(comic);

  bookmark_save(comic, 42, LAYOUT_DUAL, DIR_RTL, FIT_WIDTH, 1);

  int page = -1, spread = -1;
  LayoutMode layout = LAYOUT_SINGLE;
  ReadDirection dir = DIR_LTR;
  FitMode fit = FIT_HEIGHT;

  ASSERT_EQ_INT(1, bookmark_load(comic, &page, &layout, &dir, &fit, &spread));
  ASSERT_EQ_INT(42, page);
  ASSERT_EQ_INT(LAYOUT_DUAL, layout);
  ASSERT_EQ_INT(DIR_RTL, dir);
  ASSERT_EQ_INT(FIT_WIDTH, fit);
  ASSERT_EQ_INT(1, spread);

  /* Updating overwrites previous record rather than duplicating */
  bookmark_save(comic, 99, LAYOUT_WEBTOON, DIR_LTR, FIT_HEIGHT, 0);
  ASSERT_EQ_INT(1, bookmark_load(comic, &page, &layout, &dir, &fit, &spread));
  ASSERT_EQ_INT(99, page);
  ASSERT_EQ_INT(LAYOUT_WEBTOON, layout);
  ASSERT_EQ_INT(DIR_LTR, dir);
  ASSERT_EQ_INT(FIT_HEIGHT, fit);
  ASSERT_EQ_INT(0, spread);

  test_rm_rf(tmp);
}

static void test_bookmark_legacy_migration_and_corrupt_line_resilience(void) {
  char tmp[PATH_MAX], dir[PATH_MAX], bm_file[PATH_MAX];
  char comic_a[PATH_MAX], comic_b[PATH_MAX];
  ASSERT_TRUE(test_make_tmpdir(tmp, sizeof(tmp)));
  setenv("XDG_STATE_HOME", tmp, 1);

  ASSERT_TRUE(test_join_path(dir, sizeof(dir), tmp, "cbzview"));
  ASSERT_EQ_INT(0, mkdir(dir, 0755));
  ASSERT_TRUE(test_join_path(bm_file, sizeof(bm_file), dir, "bookmarks"));

  ASSERT_TRUE(
      test_join_path(comic_a, sizeof(comic_a), tmp, "Batman: Year One.cbz"));
  ASSERT_TRUE(test_join_path(comic_b, sizeof(comic_b), tmp, "Normal.cbz"));
  create_dummy_file(comic_a);
  create_dummy_file(comic_b);

  char *real_a = realpath(comic_a, NULL);
  char *real_b = realpath(comic_b, NULL);
  ASSERT_NOT_NULL(real_a);
  ASSERT_NOT_NULL(real_b);

  FILE *f = fopen(bm_file, "w");
  ASSERT_NOT_NULL(f);
  fprintf(f, "\n");                             /* blank line */
  fprintf(f, "totally corrupt garbage line\n"); /* malformed */
  fprintf(f, "%s:5:99:0:0\n", real_b);          /* invalid enum -> must skip */
  fprintf(f, "%s:17:1:1:1\n", real_a); /* valid legacy WITH colon in path */
  fprintf(f, "%s:23:2:0:0\n", real_b); /* valid legacy AFTER bad lines */
  fclose(f);

  int page = 0, spread = 1;
  LayoutMode layout = LAYOUT_SINGLE;
  ReadDirection dir_mode = DIR_LTR;
  FitMode fit = FIT_HEIGHT;

  ASSERT_EQ_INT(
      1, bookmark_load(comic_a, &page, &layout, &dir_mode, &fit, &spread));
  ASSERT_EQ_INT(17, page);
  ASSERT_EQ_INT(LAYOUT_DUAL, layout);
  ASSERT_EQ_INT(DIR_RTL, dir_mode);
  ASSERT_EQ_INT(FIT_WIDTH, fit);
  ASSERT_EQ_INT(0, spread);

  ASSERT_EQ_INT(1,
                bookmark_load(comic_b, &page, &layout, &dir_mode, &fit, NULL));
  ASSERT_EQ_INT(23, page);
  ASSERT_EQ_INT(LAYOUT_WEBTOON, layout);

  /* Saving comic_b preserves comic_a and migrates both cleanly */
  bookmark_save(comic_b, 25, LAYOUT_SINGLE, DIR_LTR, FIT_HEIGHT, 1);
  ASSERT_EQ_INT(
      1, bookmark_load(comic_a, &page, &layout, &dir_mode, &fit, &spread));
  ASSERT_EQ_INT(17, page);
  ASSERT_EQ_INT(
      1, bookmark_load(comic_b, &page, &layout, &dir_mode, &fit, &spread));
  ASSERT_EQ_INT(25, page);
  ASSERT_EQ_INT(1, spread);

  free(real_a);
  free(real_b);
  test_rm_rf(tmp);
}

void run_bookmark_tests(void) {
  RUN_TEST(test_bookmark_colons_tabs_utf8_and_spread_offset);
  RUN_TEST(test_bookmark_legacy_migration_and_corrupt_line_resilience);
}
