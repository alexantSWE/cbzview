#ifndef RENDERER_H
#define RENDERER_H

#ifndef GL_GLEXT_PROTOTYPES
#define GL_GLEXT_PROTOTYPES 1
#endif

#include <GL/gl.h>
#include <GL/glext.h>

#include "decoder.h"

#define PBO_RING_SIZE 2

typedef enum { LAYOUT_SINGLE = 0, LAYOUT_DUAL, LAYOUT_WEBTOON } LayoutMode;

typedef enum { DIR_LTR = 0, DIR_RTL } ReadDirection;

typedef enum { FIT_HEIGHT = 0, FIT_WIDTH } FitMode;

typedef struct {
  GLuint tex_id;
  int page_idx;
  int alloc_w;
  int alloc_h;
  int alloc_channels;
} GPUTextureSlot;

typedef struct {
  LayoutMode layout;
  ReadDirection direction;
  FitMode fit;
  int contrast_boost;
  int spread_offset;
  float spread_aspect_threshold;
  float zoom;
  float pan_x;
  float pan_y;

  GLuint vao;
  GLuint vbo;

  GLuint shader_prog;
  GLint u_tex;
  GLint u_tex_size;
  GLint u_contrast;
  GLint u_viewport;
  GLint u_pan;
  GLint u_zoom;
  GLint u_rect;
  GLint u_is_placeholder;

  GLint unpack_alignment;
  GLuint pbos[PBO_RING_SIZE];
  int pbo_idx;

  GPUTextureSlot textures[CACHE_CAPACITY];
} ComicRenderer;

ComicRenderer *renderer_init(void);
void renderer_invalidate_textures(ComicRenderer *rend);
int renderer_is_page_solo_locked(const ComicRenderer *rend, PageDecoder *dec,
                                 int page_idx);
int renderer_get_step_locked(const ComicRenderer *rend, PageDecoder *dec,
                             int cur_page, int move_dir);
int renderer_preupload_budget(ComicRenderer *rend, PageDecoder *dec,
                              int cur_page, int max_uploads);
void renderer_render_frame(ComicRenderer *rend, PageDecoder *dec, int cur_page,
                           int win_w, int win_h);
void renderer_cleanup(ComicRenderer *rend);

#endif /* RENDERER_H */
