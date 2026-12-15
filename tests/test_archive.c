#include "archive.h"
#include "test_harness.h"

#include <limits.h>
#include <pthread.h>
#include <sys/stat.h>

static int add_zip_entry(zip_t *z, const char *name, const void *data,
                         size_t len) {
  void *copy = NULL;
  if (len > 0) {
    copy = malloc(len);
    if (!copy)
      return 0;
    memcpy(copy, data, len);
  }
  zip_source_t *src = zip_source_buffer(z, copy, len, copy != NULL ? 1 : 0);
  if (!src) {
    free(copy);
    return 0;
  }
  if (zip_file_add(z, name, src, ZIP_FL_ENC_UTF_8) < 0) {
    zip_source_free(src);
    return 0;
  }
  return 1;
}

static void test_archive_natural_sort_junk_and_comicinfo_sync(void) {
  char tmp[PATH_MAX], cbz[PATH_MAX];
  ASSERT_TRUE(test_make_tmpdir(tmp, sizeof(tmp)));
  ASSERT_TRUE(test_join_path(cbz, sizeof(cbz), tmp, "sort_test.cbz"));

  int err = 0;
  zip_t *z = zip_open(cbz, ZIP_CREATE | ZIP_TRUNCATE, &err);
  ASSERT_NOT_NULL(z);

  /* Tricky sorting order including the classic strverscmp 099 vs 0100 bug */
  ASSERT_TRUE(add_zip_entry(z, "0100.jpg", "p100", 4));
  ASSERT_TRUE(add_zip_entry(z, "099.jpg", "p99", 3));
  ASSERT_TRUE(add_zip_entry(z, "Page_10.PNG", "p10", 3));
  ASSERT_TRUE(add_zip_entry(z, "page_2.png", "p2", 2));
  ASSERT_TRUE(add_zip_entry(z, "page_1.webp", "p1", 2));
  ASSERT_TRUE(
      add_zip_entry(z, "big_1000000000000000000000000000002.jxl", "big2", 4));
  ASSERT_TRUE(
      add_zip_entry(z, "big_1000000000000000000000000000001.avif", "big1", 4));

  /* Junk entries that MUST be filtered out */
  ASSERT_TRUE(add_zip_entry(z, "__MACOSX/001.jpg", "junk", 4));
  ASSERT_TRUE(add_zip_entry(z, "vol1/._001.jpg", "junk", 4));
  ASSERT_TRUE(add_zip_entry(z, "._000.png", "junk", 4));
  ASSERT_TRUE(add_zip_entry(z, "notes.txt", "text", 4));
  ASSERT_TRUE(add_zip_entry(z, "empty.jpg", "", 0));

  /* Nested ComicInfo.xml (should be picked when no root ComicInfo.xml exists)
   */
  const char *nested_xml =
      "<ComicInfo><Series>NestedSeries</Series><Manga>Yes</Manga>"
      "<Pages><Page Image=\"0\" Type=\"FrontCover\"/><Page Image=\"1\" "
      "DoublePage=\"true\"/></Pages>"
      "</ComicInfo>";
  ASSERT_TRUE(
      add_zip_entry(z, "Vol1/ComicInfo.xml", nested_xml, strlen(nested_xml)));

  ASSERT_EQ_INT(0, zip_close(z));

  CBZArchive *arch = archive_open(cbz);
  ASSERT_NOT_NULL(arch);
  ASSERT_EQ_INT(7, arch->total_pages);

  ASSERT_STREQ("099.jpg", arch->pages[0].filename);
  ASSERT_STREQ("0100.jpg", arch->pages[1].filename);
  ASSERT_STREQ("big_1000000000000000000000000000001.avif",
               arch->pages[2].filename);
  ASSERT_STREQ("big_1000000000000000000000000000002.jxl",
               arch->pages[3].filename);
  ASSERT_STREQ("page_1.webp", arch->pages[4].filename);
  ASSERT_STREQ("page_2.png", arch->pages[5].filename);
  ASSERT_STREQ("Page_10.PNG", arch->pages[6].filename);

  /* Verify ComicInfo parsed & synchronized into PageMeta.type */
  ASSERT_NOT_NULL(arch->info);
  ASSERT_EQ_INT(1, arch->info->has_metadata);
  ASSERT_STREQ("NestedSeries", arch->info->series);
  ASSERT_EQ_INT(1, arch->info->is_manga);
  ASSERT_EQ_INT(PAGE_TYPE_FRONT_COVER, arch->pages[0].type);
  ASSERT_EQ_INT(PAGE_TYPE_SPREAD, arch->pages[1].type);
  ASSERT_EQ_INT(PAGE_TYPE_STORY, arch->pages[2].type);

  /* Verify reading page content */
  size_t sz = 999;
  unsigned char *data = archive_read_file(arch, 0, &sz);
  ASSERT_NOT_NULL(data);
  ASSERT_EQ_SIZE(3, sz);
  ASSERT_EQ_INT(0, memcmp(data, "p99", 3));
  free(data);

  /* Out-of-bounds read returns NULL and zeroes out_size */
  sz = 123;
  ASSERT_NULL(archive_read_file(arch, -1, &sz));
  ASSERT_EQ_SIZE(0, sz);
  sz = 123;
  ASSERT_NULL(archive_read_file(arch, 7, &sz));
  ASSERT_EQ_SIZE(0, sz);

  archive_close(arch);
  test_rm_rf(tmp);
}

typedef struct {
  CBZArchive *arch;
  int worker_id;
  int failed;
} WorkerArg;

static void *worker_thread_fn(void *arg) {
  WorkerArg *w = arg;
  zip_t *za = archive_open_worker_handle(w->arch);
  if (!za) {
    w->failed = 1;
    return NULL;
  }

  for (int iter = 0; iter < 20; iter++) {
    int idx = (iter + w->worker_id) % w->arch->total_pages;
    size_t sz = 0;
    unsigned char *buf = archive_read_file_worker(w->arch, za, idx, &sz);
    if (!buf || sz == 0) {
      w->failed = 1;
      free(buf);
      break;
    }
    char expected[32];
    int n = snprintf(expected, sizeof(expected), "payload-%02d", idx);
    if ((size_t)n != sz || memcmp(buf, expected, sz) != 0) {
      w->failed = 1;
      free(buf);
      break;
    }
    free(buf);
  }

  archive_close_worker_handle(za);
  return NULL;
}

static void test_archive_concurrent_worker_reads(void) {
  char tmp[PATH_MAX], cbz[PATH_MAX];
  ASSERT_TRUE(test_make_tmpdir(tmp, sizeof(tmp)));
  ASSERT_TRUE(test_join_path(cbz, sizeof(cbz), tmp, "concurrent.cbz"));

  int err = 0;
  zip_t *z = zip_open(cbz, ZIP_CREATE | ZIP_TRUNCATE, &err);
  ASSERT_NOT_NULL(z);

  for (int i = 0; i < 12; i++) {
    char name[32], payload[32];
    snprintf(name, sizeof(name), "page_%02d.jpg", i);
    int n = snprintf(payload, sizeof(payload), "payload-%02d", i);
    ASSERT_TRUE(add_zip_entry(z, name, payload, (size_t)n));
  }
  ASSERT_EQ_INT(0, zip_close(z));

  CBZArchive *arch = archive_open(cbz);
  ASSERT_NOT_NULL(arch);
  ASSERT_EQ_INT(12, arch->total_pages);

  pthread_t threads[4];
  WorkerArg args[4];
  for (int i = 0; i < 4; i++) {
    args[i] = (WorkerArg){.arch = arch, .worker_id = i, .failed = 0};
    ASSERT_EQ_INT(
        0, pthread_create(&threads[i], NULL, worker_thread_fn, &args[i]));
  }
  for (int i = 0; i < 4; i++) {
    ASSERT_EQ_INT(0, pthread_join(threads[i], NULL));
    ASSERT_EQ_INT(0, args[i].failed);
  }

  archive_close(arch);
  test_rm_rf(tmp);
}

static void test_archive_error_handling(void) {
  char tmp[PATH_MAX], bad[PATH_MAX], empty[PATH_MAX];
  ASSERT_TRUE(test_make_tmpdir(tmp, sizeof(tmp)));

  /* Directory path */
  ASSERT_NULL(archive_open(tmp));

  /* Nonexistent path */
  ASSERT_TRUE(test_join_path(bad, sizeof(bad), tmp, "does_not_exist.cbz"));
  ASSERT_NULL(archive_open(bad));

  /* Corrupt non-ZIP file */
  FILE *f = fopen(bad, "w");
  ASSERT_NOT_NULL(f);
  fputs("not a zip archive at all", f);
  fclose(f);
  ASSERT_NULL(archive_open(bad));

  /* Valid ZIP with zero image files */
  ASSERT_TRUE(test_join_path(empty, sizeof(empty), tmp, "no_images.cbz"));
  int err = 0;
  zip_t *z = zip_open(empty, ZIP_CREATE | ZIP_TRUNCATE, &err);
  ASSERT_NOT_NULL(z);
  ASSERT_TRUE(add_zip_entry(z, "readme.txt", "hello", 5));
  ASSERT_EQ_INT(0, zip_close(z));
  ASSERT_NULL(archive_open(empty));

  test_rm_rf(tmp);
}

void run_archive_tests(void) {
  RUN_TEST(test_archive_natural_sort_junk_and_comicinfo_sync);
  RUN_TEST(test_archive_concurrent_worker_reads);
  RUN_TEST(test_archive_error_handling);
}
