#include "test_harness.h"
#include "renderer.h"

static void set_mock_slot(PageDecoder *dec, int slot_idx, int page_idx, int w, int h)
{
    dec->slots[slot_idx].page_idx = page_idx;
    dec->slots[slot_idx].width = w;
    dec->slots[slot_idx].height = h;
    dec->slots[slot_idx].channels = 3;
    dec->slots[slot_idx].is_ready = 1;
}

static void test_dual_spread_cover_and_wide_stepping(void)
{
    CBZArchive arch;
    memset(&arch, 0, sizeof(arch));
    arch.total_pages = 8;

    ComicInfo *info = comicinfo_create();
    ASSERT_NOT_NULL(info);
    const char *xml =
        "<ComicInfo><Pages>"
        "<Page Image=\"0\" Type=\"FrontCover\"/>"
        "<Page Image=\"5\" DoublePage=\"true\"/>"
        "<Page Image=\"7\" Type=\"BackCover\"/>"
        "</Pages></ComicInfo>";
    comicinfo_parse_xml(info, xml, strlen(xml), arch.total_pages);
    arch.info = info;

    PageDecoder dec;
    memset(&dec, 0, sizeof(dec));
    dec.arch = &arch;
    for (int i = 0; i < CACHE_CAPACITY; i++)
        dec.slots[i].page_idx = -1;

    for (int i = 0; i < 8; i++)
        set_mock_slot(&dec, i, i, 800, 1200);
    set_mock_slot(&dec, 4, 4, 1600, 1200);

    ComicRenderer rend;
    memset(&rend, 0, sizeof(rend));
    rend.layout = LAYOUT_DUAL;
    rend.spread_offset = 0;
    rend.spread_aspect_threshold = 1.15f;

    ASSERT_EQ_INT(1, renderer_is_page_solo_locked(&rend, &dec, 0));
    ASSERT_EQ_INT(0, renderer_is_page_solo_locked(&rend, &dec, 1));
    ASSERT_EQ_INT(1, renderer_is_page_solo_locked(&rend, &dec, 4));
    ASSERT_EQ_INT(1, renderer_is_page_solo_locked(&rend, &dec, 5));
    ASSERT_EQ_INT(0, renderer_is_page_solo_locked(&rend, &dec, 6));
    ASSERT_EQ_INT(1, renderer_is_page_solo_locked(&rend, &dec, 7));

    ASSERT_EQ_INT(1, renderer_get_step_locked(&rend, &dec, 0, +1));
    ASSERT_EQ_INT(2, renderer_get_step_locked(&rend, &dec, 1, +1));
    ASSERT_EQ_INT(1, renderer_get_step_locked(&rend, &dec, 3, +1));
    ASSERT_EQ_INT(1, renderer_get_step_locked(&rend, &dec, 4, +1));
    ASSERT_EQ_INT(1, renderer_get_step_locked(&rend, &dec, 5, +1));
    ASSERT_EQ_INT(1, renderer_get_step_locked(&rend, &dec, 6, +1));
    ASSERT_EQ_INT(1, renderer_get_step_locked(&rend, &dec, 7, +1));

    ASSERT_EQ_INT(1, renderer_get_step_locked(&rend, &dec, 7, -1));
    ASSERT_EQ_INT(1, renderer_get_step_locked(&rend, &dec, 6, -1));
    ASSERT_EQ_INT(1, renderer_get_step_locked(&rend, &dec, 5, -1));
    ASSERT_EQ_INT(1, renderer_get_step_locked(&rend, &dec, 1, -1));
    ASSERT_EQ_INT(2, renderer_get_step_locked(&rend, &dec, 3, -1));

    rend.spread_aspect_threshold = 1.40f;
    ASSERT_EQ_INT(0, renderer_is_page_solo_locked(&rend, &dec, 4));
    ASSERT_EQ_INT(2, renderer_get_step_locked(&rend, &dec, 3, +1));

    rend.layout = LAYOUT_SINGLE;
    ASSERT_EQ_INT(1, renderer_get_step_locked(&rend, &dec, 1, +1));
    rend.layout = LAYOUT_WEBTOON;
    ASSERT_EQ_INT(1, renderer_get_step_locked(&rend, &dec, 1, +1));

    comicinfo_destroy(info);
}

void run_renderer_layout_tests(void)
{
    RUN_TEST(test_dual_spread_cover_and_wide_stepping);
}
