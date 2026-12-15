#include "test_harness.h"

int g_tests_run = 0;
int g_tests_failed = 0;
int g_current_failed = 0;

int main(void) {
  printf("=== cbzview test suite ===\n");

  printf("\n[config]\n");
  run_config_tests();

  printf("\n[bookmark]\n");
  run_bookmark_tests();

  printf("\n[comicinfo]\n");
  run_comicinfo_tests();

  printf("\n[archive]\n");
  run_archive_tests();

  printf("\n[decoder]\n");
  run_decoder_tests();

  printf("\n[renderer layout]\n");
  run_renderer_layout_tests();

  printf("\n=================================\n");
  printf("Total: %d | Passed: %d | Failed: %d\n", g_tests_run,
         g_tests_run - g_tests_failed, g_tests_failed);

  return (g_tests_failed == 0) ? 0 : 1;
}
