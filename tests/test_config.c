#include "config.h"
#include "test_harness.h"

#include <dirent.h>
#include <limits.h>
#include <sys/stat.h>

static void test_config_creates_nested_dirs_and_defaults(void) {
  char tmp[PATH_MAX], xdg[PATH_MAX], cfg_file[PATH_MAX];
  ASSERT_TRUE(test_make_tmpdir(tmp, sizeof(tmp)));
  ASSERT_TRUE(test_join_path(xdg, sizeof(xdg), tmp, "nested/a/b"));
  setenv("XDG_CONFIG_HOME", xdg, 1);

  AppConfig cfg;
  config_load(&cfg);

  ASSERT_EQ_INT(1, cfg.auto_resume);
  ASSERT_EQ_INT(1, cfg.remember_settings);
  ASSERT_EQ_INT(LAYOUT_SINGLE, cfg.default_layout);
  ASSERT_EQ_INT(DIR_LTR, cfg.default_direction);
  ASSERT_EQ_INT(FIT_HEIGHT, cfg.default_fit);
  ASSERT_EQ_INT(0, cfg.contrast_boost);
  ASSERT_EQ_INT(0, cfg.start_fullscreen);
  ASSERT_EQ_INT(1280, cfg.window_width);
  ASSERT_EQ_INT(800, cfg.window_height);
  ASSERT_EQ_FLOAT(80.0f, cfg.webtoon_scroll_speed, 0.001f);
  ASSERT_EQ_FLOAT(1.12f, cfg.zoom_step, 0.001f);
  ASSERT_EQ_FLOAT(1.15f, cfg.spread_aspect_threshold, 0.001f);

  ASSERT_TRUE(
      test_join_path(cfg_file, sizeof(cfg_file), xdg, "cbzview/config"));
  struct stat st;
  ASSERT_EQ_INT(0, stat(cfg_file, &st));

  test_rm_rf(tmp);
}

static void test_config_parsing_comments_clamping_and_overrides(void) {
  char tmp[PATH_MAX], dir[PATH_MAX], cfg_file[PATH_MAX];
  ASSERT_TRUE(test_make_tmpdir(tmp, sizeof(tmp)));
  setenv("XDG_CONFIG_HOME", tmp, 1);

  ASSERT_TRUE(test_join_path(dir, sizeof(dir), tmp, "cbzview"));
  ASSERT_EQ_INT(0, mkdir(dir, 0755));
  ASSERT_TRUE(test_join_path(cfg_file, sizeof(cfg_file), dir, "config"));

  FILE *f = fopen(cfg_file, "w");
  ASSERT_NOT_NULL(f);
  /* Include a >512-byte comment line containing '=' to verify getline safety */
  fputs("# ", f);
  for (int i = 0; i < 600; i++)
    fputc('x', f);
  fputs(" auto_resume = 0\n", f);
  fputs("; semicolon comment default_direction = rtl\n"
        "auto_resume = false # inline comment\n"
        "remember_settings = no\n"
        "default_layout = dual\n"
        "default_layout = single\n"
        "default_direction = RTL\n"
        "default_fit = width ; inline semicolon\n"
        "contrast_boost = yes\n"
        "start_fullscreen = on\n"
        "window_width = 999999\n"
        "window_height = 50\n"
        "webtoon_scroll_speed = 9999.0\n"
        "zoom_step = NaN\n"
        "spread_aspect_threshold = 0.2\n",
        f);
  fclose(f);

  AppConfig cfg;
  config_load(&cfg);

  ASSERT_EQ_INT(0, cfg.auto_resume);
  ASSERT_EQ_INT(0, cfg.remember_settings);
  ASSERT_EQ_INT(LAYOUT_SINGLE, cfg.default_layout);
  ASSERT_EQ_INT(DIR_RTL, cfg.default_direction);
  ASSERT_EQ_INT(FIT_WIDTH, cfg.default_fit);
  ASSERT_EQ_INT(1, cfg.contrast_boost);
  ASSERT_EQ_INT(1, cfg.start_fullscreen);
  ASSERT_EQ_INT(7680, cfg.window_width); /* clamped max */
  ASSERT_EQ_INT(240, cfg.window_height); /* clamped min */
  ASSERT_EQ_FLOAT(500.0f, cfg.webtoon_scroll_speed, 0.001f);
  ASSERT_EQ_FLOAT(1.12f, cfg.zoom_step, 0.001f); /* NaN rejected -> default */
  ASSERT_EQ_FLOAT(1.0f, cfg.spread_aspect_threshold, 0.001f);

  test_rm_rf(tmp);
}

static void test_config_save_roundtrip_and_no_temp_leftovers(void) {
  char tmp[PATH_MAX], dir[PATH_MAX];
  ASSERT_TRUE(test_make_tmpdir(tmp, sizeof(tmp)));
  setenv("XDG_CONFIG_HOME", tmp, 1);

  AppConfig out = {
      .auto_resume = 0,
      .remember_settings = 1,
      .default_layout = LAYOUT_WEBTOON,
      .default_direction = DIR_RTL,
      .default_fit = FIT_WIDTH,
      .contrast_boost = 1,
      .start_fullscreen = 1,
      .window_width = 1920,
      .window_height = 1080,
      .webtoon_scroll_speed = 125.5f,
      .zoom_step = 1.25f,
      .spread_aspect_threshold = 1.30f,
  };

  ASSERT_EQ_INT(1, config_save(&out));

  AppConfig in;
  config_load(&in);

  ASSERT_EQ_INT(out.auto_resume, in.auto_resume);
  ASSERT_EQ_INT(out.remember_settings, in.remember_settings);
  ASSERT_EQ_INT(out.default_layout, in.default_layout);
  ASSERT_EQ_INT(out.default_direction, in.default_direction);
  ASSERT_EQ_INT(out.default_fit, in.default_fit);
  ASSERT_EQ_INT(out.contrast_boost, in.contrast_boost);
  ASSERT_EQ_INT(out.start_fullscreen, in.start_fullscreen);
  ASSERT_EQ_INT(out.window_width, in.window_width);
  ASSERT_EQ_INT(out.window_height, in.window_height);
  ASSERT_EQ_FLOAT(out.webtoon_scroll_speed, in.webtoon_scroll_speed, 0.01f);
  ASSERT_EQ_FLOAT(out.zoom_step, in.zoom_step, 0.005f);
  ASSERT_EQ_FLOAT(out.spread_aspect_threshold, in.spread_aspect_threshold,
                  0.01f);

  /* Ensure atomic rename left no .tmp files behind */
  ASSERT_TRUE(test_join_path(dir, sizeof(dir), tmp, "cbzview"));
  DIR *d = opendir(dir);
  ASSERT_NOT_NULL(d);
  int tmp_files = 0;
  struct dirent *de;
  while ((de = readdir(d)) != NULL) {
    if (strstr(de->d_name, ".tmp.") != NULL)
      tmp_files++;
  }
  closedir(d);
  ASSERT_EQ_INT(0, tmp_files);

  test_rm_rf(tmp);
}

void run_config_tests(void) {
  RUN_TEST(test_config_creates_nested_dirs_and_defaults);
  RUN_TEST(test_config_parsing_comments_clamping_and_overrides);
  RUN_TEST(test_config_save_roundtrip_and_no_temp_leftovers);
}
