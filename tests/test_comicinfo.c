#include "comicinfo.h"
#include "test_harness.h"

static void test_comicinfo_metadata_entities_bom_comments_cdata(void) {
  const char *xml =
      "\xEF\xBB\xBF"
      "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
      "<ComicInfo>\n"
      "  <!-- <Manga>Yes</Manga> <Title>Commented Out</Title> -->\n"
      "  <TitleSort>Wrong Tag</TitleSort>\n"
      "  <Title xml:lang=\"en\">  A &amp; B &lt;3&gt; &quot;Q&quot; "
      "&apos;X&apos; &#x3042; &#x1F4D6;  </Title>\n"
      "  <Series><![CDATA[Raw &amp; <Series> Name]]></Series>\n"
      "  <Volume>  3  </Volume>\n"
      "  <Number>12.5</Number>\n"
      "  <Manga>No</Manga>\n"
      "</ComicInfo>\n";

  ComicInfo *info = comicinfo_create();
  ASSERT_NOT_NULL(info);

  comicinfo_parse_xml(info, xml, strlen(xml), 5);
  ASSERT_EQ_INT(1, info->has_metadata);
  ASSERT_STREQ("A & B <3> \"Q\" 'X' \xE3\x81\x82 \xF0\x9F\x93\x96",
               info->title);
  ASSERT_STREQ("Raw &amp; <Series> Name", info->series);
  ASSERT_STREQ("3", info->volume);
  ASSERT_STREQ("12.5", info->number);
  ASSERT_EQ_INT(0, info->is_manga);

  comicinfo_destroy(info);
}

static void test_comicinfo_invalid_entities_do_not_truncate(void) {
  /* &#0; and surrogate &#xD800; must NOT inject NUL or corrupt output */
  const char *xml =
      "<ComicInfo><Title>AB&#0;CD&#xD800;EF&#x110000;GH</Title></ComicInfo>";
  ComicInfo *info = comicinfo_create();
  ASSERT_NOT_NULL(info);

  comicinfo_parse_xml(info, xml, strlen(xml), 2);
  ASSERT_STREQ("AB&#0;CD&#xD800;EF&#x110000;GH", info->title);

  comicinfo_destroy(info);
}

static void test_comicinfo_pages_doublepage_quotes_and_traps(void) {
  const char *xml =
      "<ComicInfo>\n"
      "  <Manga>YesAndRightToLeft</Manga>\n"
      "  <Pages>\n"
      "    <Page Image=\"0\" Type=\"FrontCover\" />\n"
      "    <Page Image='1' DoublePage='true' />\n"
      "    <Page\n"
      "        Image = \"2\"\n"
      "        Type = \"Story\"\n"
      "        DoublePage = \"true\" />\n"
      "    <Page Image=\"3\" Type=\"Deleted\" DoublePage=\"true\" />\n"
      "    <Page Image=\"4\" CustomType=\"Deleted\" />\n"
      "    <Page Image=\"5\" Type=\"BackCover\" />\n"
      "    <Page Image=\"abc\" Type=\"Deleted\" />\n"
      "    <Page Image=\"-1\" Type=\"Deleted\" />\n"
      "    <Page Image=\"99\" Type=\"Deleted\" />\n"
      "  </Pages>\n"
      "</ComicInfo>";

  ComicInfo *info = comicinfo_create();
  ASSERT_NOT_NULL(info);

  comicinfo_parse_xml(info, xml, strlen(xml), 6);
  ASSERT_EQ_INT(1, info->is_manga);
  ASSERT_EQ_INT(6, info->page_type_count);
  ASSERT_EQ_INT(PAGE_TYPE_FRONT_COVER,
                info->page_types[0]); /* Image="abc" did NOT clobber 0 */
  ASSERT_EQ_INT(PAGE_TYPE_SPREAD,
                info->page_types[1]); /* DoublePage without Type */
  ASSERT_EQ_INT(PAGE_TYPE_SPREAD,
                info->page_types[2]); /* DoublePage overrides Story */
  ASSERT_EQ_INT(PAGE_TYPE_DELETED,
                info->page_types[3]); /* Deleted overrides DoublePage */
  ASSERT_EQ_INT(PAGE_TYPE_STORY, info->page_types[4]); /* CustomType ignored */
  ASSERT_EQ_INT(PAGE_TYPE_BACK_COVER, info->page_types[5]);

  /* Re-parsing into the same struct must cleanly replace state with zero leaks
   */
  const char *xml2 = "<ComicInfo><Title/><Manga>No</Manga></ComicInfo>";
  comicinfo_parse_xml(info, xml2, strlen(xml2), 0);
  ASSERT_STREQ("", info->title);
  ASSERT_EQ_INT(0, info->is_manga);
  ASSERT_NULL(info->page_types);
  ASSERT_EQ_INT(0, info->page_type_count);

  comicinfo_destroy(info);
}

void run_comicinfo_tests(void) {
  RUN_TEST(test_comicinfo_metadata_entities_bom_comments_cdata);
  RUN_TEST(test_comicinfo_invalid_entities_do_not_truncate);
  RUN_TEST(test_comicinfo_pages_doublepage_quotes_and_traps);
}
