#include "archive.h"
#include "bookmark.h"
#include "config.h"
#include "decoder.h"
#include "osd.h"
#include "renderer.h"
#include <GLFW/glfw3.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>

static int current_page;
static int config_dirty;
static int is_fullscreen;
static int needs_redraw = 1;
static int pending_preuploads;
static uint64_t last_visible_gen;
static uint64_t last_upload_gen;
static int saved_wx = 100, saved_wy = 100, saved_ww = 1280, saved_wh = 800;
static ComicRenderer *renderer;
static PageDecoder *decoder;
static OSD *osd;
static CBZArchive *archive;
static int dragging;
static double last_x, last_y;
static char comic_file_path[PATH_MAX];
static AppConfig config;

static void clamp_page(void);
static void update_title(GLFWwindow *window);

static void decoder_wake_cb(void *userdata) {
  (void)userdata;
  glfwPostEmptyEvent();
}

static void framebuffer_size_callback(GLFWwindow *window, int width,
                                      int height) {
  (void)window;
  (void)width;
  (void)height;
  needs_redraw = 1;
}

static void window_refresh_callback(GLFWwindow *window) {
  (void)window;
  needs_redraw = 1;
}

static void set_fullscreen(GLFWwindow *window, int enable) {
  if (enable == is_fullscreen)
    return;

  if (enable) {
    glfwGetWindowPos(window, &saved_wx, &saved_wy);
    glfwGetWindowSize(window, &saved_ww, &saved_wh);
    GLFWmonitor *monitor = glfwGetPrimaryMonitor();
    const GLFWvidmode *mode = monitor ? glfwGetVideoMode(monitor) : NULL;
    if (monitor && mode) {
      glfwSetWindowMonitor(window, monitor, 0, 0, mode->width, mode->height,
                           mode->refreshRate);
      is_fullscreen = 1;
      needs_redraw = 1;
    }
  } else {
    glfwSetWindowMonitor(window, NULL, saved_wx, saved_wy, saved_ww, saved_wh,
                         0);
    is_fullscreen = 0;
    needs_redraw = 1;
  }
}

static void open_comic(GLFWwindow *window, const char *path) {
  ComicRenderer *rend = renderer;
  CBZArchive *new_archive = archive_open(path);
  if (!new_archive || new_archive->total_pages == 0) {
    fprintf(stderr, "Failed to load archive or no supported images found: %s\n",
            path);
    archive_close(new_archive);
    return;
  }

  PageDecoder *new_decoder = decoder_init(new_archive);
  if (!new_decoder) {
    archive_close(new_archive);
    fprintf(stderr, "Failed to initialize page decoder: %s\n", path);
    return;
  }
  decoder_set_wake_callback(new_decoder, decoder_wake_cb, NULL);
  if (!rend) {
    decoder_cleanup(new_decoder);
    archive_close(new_archive);
    return;
  }

  if (archive && config.auto_resume && comic_file_path[0]) {
    bookmark_save(comic_file_path, current_page, rend->layout, rend->direction,
                  rend->fit, rend->spread_offset);
  }
  if (decoder)
    decoder_cleanup(decoder);
  if (archive)
    archive_close(archive);

  archive = new_archive;
  decoder = new_decoder;
  snprintf(comic_file_path, sizeof(comic_file_path), "%s", path);

  renderer_invalidate_textures(rend);
  rend->pan_x = rend->pan_y = 0.0f;
  rend->zoom = 1.0f;
  rend->layout = config.default_layout;
  rend->direction = config.default_direction;
  rend->fit = config.default_fit;
  rend->spread_offset = 0;
  rend->spread_aspect_threshold = config.spread_aspect_threshold;
  current_page = 0;

  if (archive->info && archive->info->has_metadata && archive->info->is_manga)
    rend->direction = DIR_RTL;

  if (config.auto_resume) {
    bookmark_load(comic_file_path, &current_page, &rend->layout,
                  &rend->direction, &rend->fit, &rend->spread_offset);
  }
  clamp_page();

  last_visible_gen = 0;
  last_upload_gen = 0;
  pending_preuploads = 0;
  needs_redraw = 1;

  /* Forward reading order is always +1 in page index (even for RTL Manga) */
  decoder_request_page(decoder, current_page, 1);
  osd_trigger(osd);
  update_title(window);
}

static void drop_callback(GLFWwindow *window, int count, const char **paths) {
  if (count > 0 && paths && paths[0])
    open_comic(window, paths[0]);
}

static void update_title(GLFWwindow *window) {
  if (!window || !archive || !renderer)
    return;
  const char *layout = (renderer->layout == LAYOUT_SINGLE) ? "Single"
                       : (renderer->layout == LAYOUT_DUAL) ? "Dual Spread"
                                                           : "Webtoon";
  const char *direction = (renderer->direction == DIR_RTL) ? "RTL" : "LTR";
  const char *fit = (renderer->fit == FIT_HEIGHT) ? "Fit-Height" : "Fit-Width";

  char title[256];
  const char *shifted = renderer->spread_offset ? ", Shift" : "";
  if (archive->info && archive->info->has_metadata && *archive->info->series) {
    snprintf(title, sizeof(title), "cbzview - %s %s [%d / %d] (%s, %s, %s%s)",
             archive->info->series, archive->info->number, current_page + 1,
             archive->total_pages, layout, direction, fit, shifted);
  } else {
    snprintf(title, sizeof(title), "cbzview - [%d / %d] (%s, %s, %s%s)",
             current_page + 1, archive->total_pages, layout, direction, fit,
             shifted);
  }
  glfwSetWindowTitle(window, title);
}

static void clamp_page(void) {
  if (!archive || archive->total_pages <= 0) {
    current_page = 0;
    return;
  }
  if (current_page < 0)
    current_page = 0;
  if (current_page >= archive->total_pages)
    current_page = archive->total_pages - 1;
}

static void key_callback(GLFWwindow *window, int key, int scancode, int action,
                         int mods) {
  (void)scancode;
  (void)mods;
  if ((action != GLFW_PRESS && action != GLFW_REPEAT) || !renderer ||
      !decoder || !archive)
    return;

  int direction = (renderer->direction == DIR_RTL) ? -1 : 1;
  int title_dirty = 0;

  switch (key) {
  case GLFW_KEY_RIGHT:
  case GLFW_KEY_L:
  case GLFW_KEY_SPACE:
  case GLFW_KEY_PAGE_DOWN: {
    int prev_page = current_page;
    decoder_lock(decoder);
    int step_forward =
        renderer_get_step_locked(renderer, decoder, current_page, direction);
    decoder_unlock(decoder);
    current_page += step_forward * direction;
    clamp_page();
    if (current_page != prev_page) {
      decoder_request_page(decoder, current_page, direction);
      title_dirty = 1;
    }
    osd_trigger(osd);
    needs_redraw = 1;
    break;
  }

  case GLFW_KEY_LEFT:
  case GLFW_KEY_H:
  case GLFW_KEY_BACKSPACE:
  case GLFW_KEY_PAGE_UP: {
    int prev_page = current_page;
    decoder_lock(decoder);
    int step_backward =
        renderer_get_step_locked(renderer, decoder, current_page, -direction);
    decoder_unlock(decoder);
    current_page -= step_backward * direction;
    clamp_page();
    if (current_page != prev_page) {
      decoder_request_page(decoder, current_page, -direction);
      title_dirty = 1;
    }
    osd_trigger(osd);
    needs_redraw = 1;
    break;
  }

  case GLFW_KEY_HOME:
    if (current_page != 0) {
      current_page = 0;
      decoder_request_page(decoder, current_page, 1);
      title_dirty = 1;
    }
    osd_trigger(osd);
    needs_redraw = 1;
    break;

  case GLFW_KEY_END:
    if (current_page != archive->total_pages - 1) {
      current_page = archive->total_pages - 1;
      decoder_request_page(decoder, current_page, -1);
      title_dirty = 1;
    }
    osd_trigger(osd);
    needs_redraw = 1;
    break;

  case GLFW_KEY_D:
    renderer->layout = (renderer->layout == LAYOUT_SINGLE) ? LAYOUT_DUAL
                       : (renderer->layout == LAYOUT_DUAL) ? LAYOUT_WEBTOON
                                                           : LAYOUT_SINGLE;
    renderer->pan_x = renderer->pan_y = 0.0f;
    config.default_layout = renderer->layout;
    config_dirty = 1;
    osd_trigger(osd);
    title_dirty = 1;
    needs_redraw = 1;
    break;

  case GLFW_KEY_M:
    renderer->direction = (renderer->direction == DIR_LTR) ? DIR_RTL : DIR_LTR;
    config.default_direction = renderer->direction;
    config_dirty = 1;
    decoder_request_page(decoder, current_page, 1);
    osd_trigger(osd);
    title_dirty = 1;
    needs_redraw = 1;
    break;

  case GLFW_KEY_W:
  case GLFW_KEY_2:
    renderer->fit = (renderer->fit == FIT_HEIGHT) ? FIT_WIDTH : FIT_HEIGHT;
    config.default_fit = renderer->fit;
    config_dirty = 1;
    osd_trigger(osd);
    title_dirty = 1;
    needs_redraw = 1;
    break;

  case GLFW_KEY_C:
    renderer->contrast_boost = !renderer->contrast_boost;
    config.contrast_boost = renderer->contrast_boost;
    config_dirty = 1;
    osd_trigger(osd);
    needs_redraw = 1;
    break;

  case GLFW_KEY_S:
    renderer->spread_offset = !renderer->spread_offset;
    osd_trigger(osd);
    title_dirty = 1;
    needs_redraw = 1;
    break;

  case GLFW_KEY_R:
    renderer->zoom = 1.0f;
    renderer->pan_x = renderer->pan_y = 0.0f;
    needs_redraw = 1;
    break;

  case GLFW_KEY_F:
  case GLFW_KEY_F11:
    set_fullscreen(window, !is_fullscreen);
    break;

  case GLFW_KEY_Q:
  case GLFW_KEY_ESCAPE:
    glfwSetWindowShouldClose(window, GLFW_TRUE);
    break;
  }

  if (title_dirty)
    update_title(window);
}

static void scroll_callback(GLFWwindow *window, double xoffset,
                            double yoffset) {
  (void)xoffset;
  if (!window || !renderer || !decoder || !archive)
    return;

  if (renderer->layout == LAYOUT_WEBTOON) {
    int win_w, win_h;
    glfwGetFramebufferSize(window, &win_w, &win_h);
    if (win_w <= 0 || win_h <= 0)
      return;

    int prev_page = current_page;
    renderer->pan_y -= (float)(yoffset * (double)config.webtoon_scroll_speed);

    decoder_lock(decoder);
    DecodedSlot *cur = decoder_get_slot_locked(decoder, current_page);
    float cur_h = (cur && cur->width > 0 && cur->height > 0)
                      ? (float)cur->height * ((float)win_w / (float)cur->width)
                      : (float)win_h;
    decoder_unlock(decoder);

    float half_h = cur_h / 2.0f;
    if (renderer->pan_y < -half_h) {
      if (current_page + 1 < archive->total_pages) {
        current_page++;
        renderer->pan_y += cur_h;
      } else {
        renderer->pan_y = -half_h;
      }
    } else if (renderer->pan_y > half_h) {
      if (current_page > 0) {
        current_page--;
        decoder_lock(decoder);
        DecodedSlot *prev = decoder_get_slot_locked(decoder, current_page);
        float prev_h =
            (prev && prev->width > 0 && prev->height > 0)
                ? (float)prev->height * ((float)win_w / (float)prev->width)
                : (float)win_h;
        decoder_unlock(decoder);
        renderer->pan_y -= prev_h;
      } else {
        renderer->pan_y = half_h;
      }
    }

    if (current_page != prev_page) {
      decoder_request_page(decoder, current_page,
                           (current_page > prev_page) ? 1 : -1);
      update_title(window);
    }
    osd_trigger(osd);
    needs_redraw = 1;
    return;
  }

  double mx, my;
  glfwGetCursorPos(window, &mx, &my);
  int ww, wh;
  glfwGetWindowSize(window, &ww, &wh);
  if (ww <= 0 || wh <= 0)
    return;

  float mouse_x = (float)mx - ((float)ww / 2.0f);
  float mouse_y = ((float)wh / 2.0f) - (float)my;
  float old_zoom = renderer->zoom;
  float new_zoom = old_zoom;

  if (yoffset > 0) {
    new_zoom *= config.zoom_step;
  } else if (yoffset < 0) {
    new_zoom /= config.zoom_step;
    if (new_zoom < 0.15f)
      new_zoom = 0.15f;
  }

  if (new_zoom != old_zoom) {
    float ratio = new_zoom / old_zoom;
    renderer->pan_x = mouse_x - (mouse_x - renderer->pan_x) * ratio;
    renderer->pan_y = mouse_y - (mouse_y - renderer->pan_y) * ratio;
    renderer->zoom = new_zoom;
    needs_redraw = 1;
  }
  osd_trigger(osd);
}

static void mouse_button_callback(GLFWwindow *window, int button, int action,
                                  int mods) {
  (void)mods;
  if (button != GLFW_MOUSE_BUTTON_LEFT)
    return;

  if (action == GLFW_PRESS) {
    dragging = 1;
    glfwGetCursorPos(window, &last_x, &last_y);
  } else if (action == GLFW_RELEASE) {
    dragging = 0;
  }
}

static void cursor_position_callback(GLFWwindow *window, double x, double y) {
  (void)window;
  if (dragging && renderer) {
    renderer->pan_x += (float)(x - last_x);
    renderer->pan_y += (float)(y - last_y);
    last_x = x;
    last_y = y;
    osd_trigger(osd);
    needs_redraw = 1;
  }
}

int main(int argc, char **argv) {
  if (argc < 2) {
    fprintf(stderr, "Usage: %s <comic.cbz>\n", argv[0]);
    return 1;
  }

  config_load(&config);
  saved_ww = config.window_width;
  saved_wh = config.window_height;

  /* STEP 1: Open archive & resolve bookmark BEFORE GLFW/OpenGL init!
   * Failing on a bad path exits in <1ms without flashing a window. */
  archive = archive_open(argv[1]);
  if (!archive || archive->total_pages == 0) {
    fprintf(stderr, "Failed to load archive or no supported images found: %s\n",
            argv[1]);
    archive_close(archive);
    return 1;
  }
  snprintf(comic_file_path, sizeof(comic_file_path), "%s", argv[1]);

  LayoutMode init_layout = config.default_layout;
  ReadDirection init_dir = config.default_direction;
  FitMode init_fit = config.default_fit;
  int init_spread_offset = 0;
  current_page = 0;

  if (archive->info && archive->info->has_metadata && archive->info->is_manga)
    init_dir = DIR_RTL;

  if (config.auto_resume) {
    bookmark_load(comic_file_path, &current_page, &init_layout, &init_dir,
                  &init_fit, &init_spread_offset);
  }
  clamp_page();

  /* STEP 2: Start decoding Page 0 + prefetches in parallel with GLFW/GL
   * startup! By the time the window appears (~60-150ms), Page 0 and the next
   * 10+ pages are already decoded in RAM -> Frame 1 renders the comic
   * instantaneously. */
  decoder = decoder_init(archive);
  if (!decoder) {
    fprintf(stderr, "Failed to initialize page decoder: %s\n", argv[1]);
    archive_close(archive);
    return 1;
  }
  decoder_request_page(decoder, current_page, 1);

  /* STEP 3: Initialize GLFW & OpenGL context while workers decode in parallel
   */
  if (!glfwInit()) {
    fprintf(stderr, "Failed to initialize GLFW.\n");
    decoder_cleanup(decoder);
    archive_close(archive);
    return 1;
  }

#if defined(GLFW_WAYLAND_APP_ID)
  glfwWindowHintString(GLFW_WAYLAND_APP_ID, "cbzview");
#endif
#if defined(GLFW_X11_CLASS_NAME)
  glfwWindowHintString(GLFW_X11_CLASS_NAME, "cbzview");
#endif

  glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
  glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 3);
  glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
  glfwWindowHint(GLFW_OPENGL_FORWARD_COMPAT, GL_TRUE);

  GLFWwindow *window = glfwCreateWindow(
      config.window_width, config.window_height, "cbzview", NULL, NULL);
  if (!window) {
    decoder_cleanup(decoder);
    glfwTerminate();
    archive_close(archive);
    return 1;
  }

  glfwMakeContextCurrent(window);
  glfwSwapInterval(1);

  /* Now safe to arm glfwPostEmptyEvent() wakeups from decoder workers */
  decoder_set_wake_callback(decoder, decoder_wake_cb, NULL);

  glfwSetKeyCallback(window, key_callback);
  glfwSetScrollCallback(window, scroll_callback);
  glfwSetMouseButtonCallback(window, mouse_button_callback);
  glfwSetCursorPosCallback(window, cursor_position_callback);
  glfwSetDropCallback(window, drop_callback);
  glfwSetFramebufferSizeCallback(window, framebuffer_size_callback);
  glfwSetWindowRefreshCallback(window, window_refresh_callback);

  renderer = renderer_init();
  osd = osd_init();
  if (!renderer || !osd) {
    renderer_cleanup(renderer);
    osd_cleanup(osd);
    decoder_cleanup(decoder);
    glfwDestroyWindow(window);
    glfwTerminate();
    archive_close(archive);
    return 1;
  }

  renderer->layout = init_layout;
  renderer->direction = init_dir;
  renderer->fit = init_fit;
  renderer->contrast_boost = config.contrast_boost;
  renderer->spread_offset = init_spread_offset;
  renderer->spread_aspect_threshold = config.spread_aspect_threshold;

  if (config.start_fullscreen)
    set_fullscreen(window, 1);

  osd_trigger(osd);
  update_title(window);
  needs_redraw = 1;

  /* Zero-Waste Event-Driven Render & Background VRAM Pre-Upload Loop */
  while (!glfwWindowShouldClose(window)) {
    uint64_t vis_gen = decoder_get_visible_gen(decoder);
    if (vis_gen != last_visible_gen) {
      last_visible_gen = vis_gen;
      needs_redraw = 1;
    }

    double osd_wait = osd_next_wait_timeout(osd);
    if (osd_wait == 0.0)
      needs_redraw = 1;

    if (needs_redraw) {
      int width = 0, height = 0;
      glfwGetFramebufferSize(window, &width, &height);
      if (width > 0 && height > 0) {
        renderer_render_frame(renderer, decoder, current_page, width, height);
        osd_draw(osd, archive, current_page, width, height);
        glfwSwapBuffers(window);
      }
      needs_redraw = 0;
      osd_wait = osd_next_wait_timeout(osd);
    }

    /* Silently stream 1 decoded prefetched page into VRAM per idle cycle
     * so upcoming page turns take ~0.05ms with zero PCIe transfer stall. */
    int more_uploads = 0;
    uint64_t up_gen = decoder_get_upload_gen(decoder);
    if (up_gen != last_upload_gen || pending_preuploads) {
      last_upload_gen = up_gen;
      more_uploads =
          renderer_preupload_budget(renderer, decoder, current_page, 1);
      pending_preuploads = more_uploads;
    }

    if (needs_redraw || osd_wait == 0.0 || more_uploads) {
      glfwPollEvents();
    } else if (osd_wait > 0.0) {
      glfwWaitEventsTimeout(osd_wait);
    } else {
      glfwWaitEvents(); /* 0% CPU & 0% GPU during idle reading */
    }
  }

  if (config.auto_resume) {
    bookmark_save(comic_file_path, current_page, renderer->layout,
                  renderer->direction, renderer->fit, renderer->spread_offset);
  }
  if (config.remember_settings && config_dirty) {
    config_save(&config);
  }

  decoder_cleanup(decoder);
  renderer_cleanup(renderer);
  osd_cleanup(osd);

  glfwDestroyWindow(window);
  glfwTerminate();
  archive_close(archive);
  return 0;
}
