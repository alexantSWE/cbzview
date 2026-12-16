#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#ifndef GL_GLEXT_PROTOTYPES
#define GL_GLEXT_PROTOTYPES 1
#endif

#include "renderer.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  int valid;
  int slot_idx;
  int page_idx;
  int width;
  int height;
  int channels;
  const unsigned char *pixels;
  GLuint tex_id;
  int needs_upload;
} SlotSnapshot;

static GLuint make_shader(GLenum type, const char *src) {
  GLuint shader = glCreateShader(type);
  glShaderSource(shader, 1, &src, NULL);
  glCompileShader(shader);
  GLint ok = 0;
  glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
  if (!ok) {
    char log[512];
    glGetShaderInfoLog(shader, sizeof(log), NULL, log);
    fprintf(stderr, "Shader compile error: %s\n", log);
    glDeleteShader(shader);
    return 0;
  }
  return shader;
}

static GLuint make_bicubic_program(void) {
  static const char *vs_src =
      "#version 330 core\n"
      "layout (location = 0) in vec2 a_pos;\n"
      "uniform vec2 u_viewport;\n"
      "uniform vec2 u_pan;\n"
      "uniform float u_zoom;\n"
      "uniform vec4 u_rect;\n"
      "out vec2 v_uv;\n"
      "void main() {\n"
      "    v_uv = a_pos;\n"
      "    vec2 p = mix(u_rect.xy, u_rect.zw, a_pos);\n"
      "    vec2 world = p * u_zoom + u_pan;\n"
      "    gl_Position = vec4(world.x / (u_viewport.x * 0.5), -world.y / "
      "(u_viewport.y * 0.5), 0.0, 1.0);\n"
      "}\n";

  static const char *fs_src =
      "#version 330 core\n"
      "in vec2 v_uv;\n"
      "out vec4 FragColor;\n"
      "uniform sampler2D u_tex;\n"
      "uniform vec2 u_tex_size;\n"
      "uniform int u_contrast;\n"
      "uniform int u_is_placeholder;\n"
      "\n"
      "vec4 sampleBicubic(sampler2D tex, vec2 uv, vec2 texSize) {\n"
      "    vec2 invTexSize = 1.0 / texSize;\n"
      "    vec2 pt = uv * texSize - 0.5;\n"
      "    vec2 f = fract(pt);\n"
      "    vec2 i = floor(pt);\n"
      "    vec2 f2 = f * f;\n"
      "    vec2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));\n"
      "    vec2 w1 = 1.0 + f2 * (-2.5 + 1.5 * f);\n"
      "    vec2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));\n"
      "    vec2 w3 = f2 * (-0.5 + 0.5 * f);\n"
      "    vec2 w12 = w1 + w2;\n"
      "    vec2 offset12 = w2 / w12;\n"
      "    vec2 texPos0  = (i - 0.5) * invTexSize;\n"
      "    vec2 texPos12 = (i + 0.5 + offset12) * invTexSize;\n"
      "    vec2 texPos3  = (i + 2.5) * invTexSize;\n"
      "    vec4 r0  = texture(tex, vec2(texPos0.x,  texPos0.y))  * w0.x\n"
      "             + texture(tex, vec2(texPos12.x, texPos0.y))  * w12.x\n"
      "             + texture(tex, vec2(texPos3.x,  texPos0.y))  * w3.x;\n"
      "    vec4 r12 = texture(tex, vec2(texPos0.x,  texPos12.y)) * w0.x\n"
      "             + texture(tex, vec2(texPos12.x, texPos12.y)) * w12.x\n"
      "             + texture(tex, vec2(texPos3.x,  texPos12.y)) * w3.x;\n"
      "    vec4 r3  = texture(tex, vec2(texPos0.x,  texPos3.y))  * w0.x\n"
      "             + texture(tex, vec2(texPos12.x, texPos3.y))  * w12.x\n"
      "             + texture(tex, vec2(texPos3.x,  texPos3.y))  * w3.x;\n"
      "    return clamp(r0 * w0.y + r12 * w12.y + r3 * w3.y, 0.0, 1.0);\n"
      "}\n"
      "\n"
      "void main() {\n"
      "    if (u_is_placeholder == 1) {\n"
      "        vec2 grid = step(vec2(0.06), fract(v_uv * 18.0));\n"
      "        float pat = mix(0.12, 0.17, grid.x * grid.y);\n"
      "        FragColor = vec4(vec3(pat), 1.0);\n"
      "        return;\n"
      "    }\n"
      "    if (u_is_placeholder == 2) {\n"
      "        vec2 grid = step(vec2(0.06), fract(v_uv * 18.0));\n"
      "        float pat = mix(0.10, 0.16, grid.x * grid.y);\n"
      "        FragColor = vec4(pat * 1.9, pat * 0.65, pat * 0.65, 1.0);\n"
      "        return;\n"
      "    }\n"
      "    vec4 c = sampleBicubic(u_tex, v_uv, u_tex_size);\n"
      "    if (u_contrast == 1) {\n"
      "        c.rgb = clamp((c.rgb - 0.08) / 0.84, 0.0, 1.0);\n"
      "    }\n"
      "    FragColor = c;\n"
      "}\n";

  GLuint vs = make_shader(GL_VERTEX_SHADER, vs_src);
  GLuint fs = make_shader(GL_FRAGMENT_SHADER, fs_src);
  if (!vs || !fs) {
    if (vs)
      glDeleteShader(vs);
    if (fs)
      glDeleteShader(fs);
    return 0;
  }

  GLuint prog = glCreateProgram();
  glAttachShader(prog, vs);
  glAttachShader(prog, fs);
  glLinkProgram(prog);

  glDeleteShader(vs);
  glDeleteShader(fs);

  GLint ok = 0;
  glGetProgramiv(prog, GL_LINK_STATUS, &ok);
  if (!ok) {
    char log[512];
    glGetProgramInfoLog(prog, sizeof(log), NULL, log);
    fprintf(stderr, "Shader link error: %s\n", log);
    glDeleteProgram(prog);
    return 0;
  }
  return prog;
}

ComicRenderer *renderer_init(void) {
  ComicRenderer *rend = calloc(1, sizeof(*rend));
  if (!rend)
    return NULL;

  rend->layout = LAYOUT_SINGLE;
  rend->direction = DIR_LTR;
  rend->fit = FIT_HEIGHT;
  rend->zoom = 1.0f;
  rend->spread_offset = 0;
  rend->spread_aspect_threshold = 1.15f;

  rend->unpack_alignment = 1;
  glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
  glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);

  rend->shader_prog = make_bicubic_program();
  if (!rend->shader_prog) {
    free(rend);
    return NULL;
  }

  rend->u_tex = glGetUniformLocation(rend->shader_prog, "u_tex");
  rend->u_tex_size = glGetUniformLocation(rend->shader_prog, "u_tex_size");
  rend->u_contrast = glGetUniformLocation(rend->shader_prog, "u_contrast");
  rend->u_viewport = glGetUniformLocation(rend->shader_prog, "u_viewport");
  rend->u_pan = glGetUniformLocation(rend->shader_prog, "u_pan");
  rend->u_zoom = glGetUniformLocation(rend->shader_prog, "u_zoom");
  rend->u_rect = glGetUniformLocation(rend->shader_prog, "u_rect");
  rend->u_is_placeholder =
      glGetUniformLocation(rend->shader_prog, "u_is_placeholder");

  static const float quad_verts[] = {0.0f, 0.0f, 1.0f, 0.0f,
                                     0.0f, 1.0f, 1.0f, 1.0f};
  glGenVertexArrays(1, &rend->vao);
  glGenBuffers(1, &rend->vbo);
  glBindVertexArray(rend->vao);
  glBindBuffer(GL_ARRAY_BUFFER, rend->vbo);
  glBufferData(GL_ARRAY_BUFFER, sizeof(quad_verts), quad_verts, GL_STATIC_DRAW);
  glEnableVertexAttribArray(0);
  glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 2 * sizeof(float), (void *)0);
  glBindVertexArray(0);
  glBindBuffer(GL_ARRAY_BUFFER, 0);

  glGenBuffers(PBO_RING_SIZE, rend->pbos);

  for (int i = 0; i < CACHE_CAPACITY; i++) {
    glGenTextures(1, &rend->textures[i].tex_id);
    glBindTexture(GL_TEXTURE_2D, rend->textures[i].tex_id);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    rend->textures[i].page_idx = -1;
  }
  glBindTexture(GL_TEXTURE_2D, 0);

  return rend;
}

void renderer_invalidate_textures(ComicRenderer *rend) {
  if (!rend)
    return;
  for (int i = 0; i < CACHE_CAPACITY; i++)
    rend->textures[i].page_idx = -1;
}

int renderer_is_page_solo_locked(const ComicRenderer *rend, PageDecoder *dec,
                                 int page_idx) {
  if (!rend || !dec || !dec->arch || page_idx < 0 ||
      page_idx >= dec->arch->total_pages)
    return 1;
  if (page_idx == 0 && !rend->spread_offset)
    return 1;
  if (dec->arch->info && dec->arch->info->has_metadata &&
      dec->arch->info->page_types &&
      page_idx < dec->arch->info->page_type_count) {
    ComicPageType pt = dec->arch->info->page_types[page_idx];
    if (pt == PAGE_TYPE_FRONT_COVER || pt == PAGE_TYPE_SPREAD ||
        pt == PAGE_TYPE_BACK_COVER)
      return 1;
  }
  float threshold = (rend->spread_aspect_threshold > 0.0f)
                        ? rend->spread_aspect_threshold
                        : 1.15f;
  DecodedSlot *slot = decoder_get_slot_locked(dec, page_idx);
  return slot && slot->is_ready && slot->width > 0 && slot->height > 0 &&
         (float)slot->width > (float)slot->height * threshold;
}

int renderer_get_step_locked(const ComicRenderer *rend, PageDecoder *dec,
                             int cur_page, int move_dir) {
  if (!rend || !dec || !dec->arch || rend->layout != LAYOUT_DUAL ||
      cur_page < 0 || cur_page >= dec->arch->total_pages)
    return 1;
  int total = dec->arch->total_pages;
  if (move_dir >= 0) {
    if (renderer_is_page_solo_locked(rend, dec, cur_page) ||
        cur_page + 1 >= total ||
        renderer_is_page_solo_locked(rend, dec, cur_page + 1))
      return 1;
    return 2;
  }
  if (cur_page <= 1 || renderer_is_page_solo_locked(rend, dec, cur_page - 1) ||
      renderer_is_page_solo_locked(rend, dec, cur_page - 2))
    return 1;
  return 2;
}

/* ---------- Lock-Free 2-PBO Ring Upload & Snapshot Helpers ---------- */

static inline int valid_channels(int ch) {
  return ch == 1 || ch == 3 || ch == 4;
}

static inline int texture_slot_is_synced(const GPUTextureSlot *tex,
                                         const DecodedSlot *slot) {
  return tex->page_idx == slot->page_idx && tex->alloc_w == slot->width &&
         tex->alloc_h == slot->height && tex->alloc_channels == slot->channels;
}

/* Must be called while holding dec->mutex. Already-in-VRAM slots need no CPU
 * buffer. */
static SlotSnapshot snapshot_slot_locked(const ComicRenderer *rend,
                                         PageDecoder *dec, int page_idx) {
  SlotSnapshot snap;
  memset(&snap, 0, sizeof(snap));
  snap.slot_idx = -1;
  snap.page_idx = -1;

  int sidx = decoder_get_slot_index_locked(dec, page_idx);
  if (sidx < 0)
    return snap;

  const DecodedSlot *slot = &dec->slots[sidx];
  if (!slot->is_ready || slot->width <= 0 || slot->height <= 0 ||
      !valid_channels(slot->channels))
    return snap;

  const GPUTextureSlot *tex = &rend->textures[sidx];
  if (texture_slot_is_synced(tex, slot)) {
    snap.valid = 1;
    snap.slot_idx = sidx;
    snap.page_idx = slot->page_idx;
    snap.width = slot->width;
    snap.height = slot->height;
    snap.channels = slot->channels;
    snap.tex_id = tex->tex_id;
    snap.needs_upload = 0;
    return snap;
  }

  if (!slot->rgba)
    return snap;

  snap.valid = 1;
  snap.slot_idx = sidx;
  snap.page_idx = slot->page_idx;
  snap.width = slot->width;
  snap.height = slot->height;
  snap.channels = slot->channels;
  snap.tex_id = tex->tex_id;
  snap.pixels = slot->rgba;
  snap.needs_upload = 1;
  decoder_pin_slot_locked(dec, sidx);
  return snap;
}

/* Called completely OUTSIDE dec->mutex. Uploads via 2-PBO ring and recycles CPU
 * buffer. */
static GLuint commit_snapshot_unlocked(ComicRenderer *rend, PageDecoder *dec,
                                       SlotSnapshot *snap) {
  if (!snap->valid)
    return 0;
  if (!snap->needs_upload)
    return snap->tex_id;

  GPUTextureSlot *tex_slot = &rend->textures[snap->slot_idx];
  GLenum gl_fmt;
  GLenum gl_internal;
  if (snap->channels == 1) {
    gl_fmt = GL_RED;
    gl_internal = GL_R8;
  } else if (snap->channels == 3) {
    gl_fmt = GL_RGB;
    gl_internal = GL_RGB8;
  } else {
    gl_fmt = GL_RGBA;
    gl_internal = GL_RGBA8;
  }

  GLint align = (snap->channels == 4) ? 4 : 1;
  if (rend->unpack_alignment != align) {
    glPixelStorei(GL_UNPACK_ALIGNMENT, align);
    rend->unpack_alignment = align;
  }

  size_t size =
      (size_t)snap->width * (size_t)snap->height * (size_t)snap->channels;

  GLuint pbo = rend->pbos[rend->pbo_idx];
  rend->pbo_idx = (rend->pbo_idx + 1) % PBO_RING_SIZE;

  glBindBuffer(GL_PIXEL_UNPACK_BUFFER, pbo);
  glBufferData(GL_PIXEL_UNPACK_BUFFER, (GLsizeiptr)size, NULL, GL_STREAM_DRAW);
  void *mapped =
      glMapBufferRange(GL_PIXEL_UNPACK_BUFFER, 0, (GLsizeiptr)size,
                       GL_MAP_WRITE_BIT | GL_MAP_INVALIDATE_BUFFER_BIT |
                           GL_MAP_UNSYNCHRONIZED_BIT);
  if (mapped) {
    memcpy(mapped, snap->pixels, size);
    glUnmapBuffer(GL_PIXEL_UNPACK_BUFFER);
  } else {
    glBufferSubData(GL_PIXEL_UNPACK_BUFFER, 0, (GLsizeiptr)size, snap->pixels);
  }

  glBindTexture(GL_TEXTURE_2D, tex_slot->tex_id);

  if (tex_slot->alloc_channels != snap->channels) {
    if (snap->channels == 1) {
      static const GLint swz_gray[4] = {GL_RED, GL_RED, GL_RED, GL_ONE};
      glTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_RGBA, swz_gray);
    } else if (snap->channels == 3) {
      static const GLint swz_rgb[4] = {GL_RED, GL_GREEN, GL_BLUE, GL_ONE};
      glTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_RGBA, swz_rgb);
    } else {
      static const GLint swz_rgba[4] = {GL_RED, GL_GREEN, GL_BLUE, GL_ALPHA};
      glTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_RGBA, swz_rgba);
    }
  }

  if (tex_slot->alloc_w == snap->width && tex_slot->alloc_h == snap->height &&
      tex_slot->alloc_channels == snap->channels) {
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, snap->width, snap->height, gl_fmt,
                    GL_UNSIGNED_BYTE, 0);
  } else {
    glTexImage2D(GL_TEXTURE_2D, 0, (GLint)gl_internal, snap->width,
                 snap->height, 0, gl_fmt, GL_UNSIGNED_BYTE, 0);
    tex_slot->alloc_w = snap->width;
    tex_slot->alloc_h = snap->height;
    tex_slot->alloc_channels = snap->channels;
  }

  glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
  tex_slot->page_idx = snap->page_idx;

  /* Texture is now queued in VRAM; immediately recycle CPU pixel buffer & unpin
   */
  decoder_release_slot_pixels(dec, snap->slot_idx, snap->page_idx);
  snap->needs_upload = 0;

  return tex_slot->tex_id;
}

int renderer_preupload_budget(ComicRenderer *rend, PageDecoder *dec,
                              int cur_page, int max_uploads) {
  if (!rend || !dec || max_uploads <= 0)
    return 0;

  int uploaded = 0;
  while (uploaded < max_uploads) {
    SlotSnapshot snap;
    memset(&snap, 0, sizeof(snap));
    snap.slot_idx = -1;
    int remaining = 0;

    decoder_lock(dec);
    int best_sidx = -1;
    int best_score = INT_MAX;

    for (int i = 0; i < CACHE_CAPACITY; i++) {
      const DecodedSlot *slot = &dec->slots[i];
      if (!slot->is_ready || !slot->rgba || slot->width <= 0 ||
          slot->height <= 0 || !valid_channels(slot->channels))
        continue;
      if (texture_slot_is_synced(&rend->textures[i], slot))
        continue;

      remaining++;
      int diff = slot->page_idx - cur_page;
      int dist = (diff >= 0) ? diff : -diff;
      int score = dist * 2 + (diff < 0 ? 1 : 0);
      if (score < best_score) {
        best_score = score;
        best_sidx = i;
      }
    }

    if (best_sidx >= 0) {
      const DecodedSlot *slot = &dec->slots[best_sidx];
      snap.valid = 1;
      snap.slot_idx = best_sidx;
      snap.page_idx = slot->page_idx;
      snap.width = slot->width;
      snap.height = slot->height;
      snap.channels = slot->channels;
      snap.pixels = slot->rgba;
      snap.tex_id = rend->textures[best_sidx].tex_id;
      snap.needs_upload = 1;
      decoder_pin_slot_locked(dec, best_sidx);
    }
    decoder_unlock(dec);

    if (!snap.valid)
      return 0;

    commit_snapshot_unlocked(rend, dec, &snap);
    uploaded++;
    if (remaining <= 1)
      return 0;
  }

  return 1;
}

static void draw_quad(ComicRenderer *rend, GLuint tex_id, int width, int height,
                      int failed_placeholder, float x0, float y0, float x1,
                      float y1) {
  glUniform4f(rend->u_rect, x0, y0, x1, y1);
  if (tex_id && width > 0 && height > 0) {
    glBindTexture(GL_TEXTURE_2D, tex_id);
    glUniform2f(rend->u_tex_size, (float)width, (float)height);
    glUniform1i(rend->u_is_placeholder, 0);
  } else {
    glUniform1i(rend->u_is_placeholder, failed_placeholder ? 2 : 1);
  }
  glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

void renderer_render_frame(ComicRenderer *rend, PageDecoder *dec, int cur_page,
                           int win_w, int win_h) {
  if (!rend || !dec || !dec->arch || dec->arch->total_pages <= 0 ||
      win_w <= 0 || win_h <= 0)
    return;

  glViewport(0, 0, win_w, win_h);
  glClearColor(0.06f, 0.06f, 0.06f, 1.0f);
  glClear(GL_COLOR_BUFFER_BIT);
  if (!rend->shader_prog)
    return;

  glUseProgram(rend->shader_prog);
  glActiveTexture(GL_TEXTURE0);
  glUniform1i(rend->u_tex, 0);
  glUniform1i(rend->u_contrast, rend->contrast_boost);
  glUniform2f(rend->u_viewport, (float)win_w, (float)win_h);
  glUniform2f(rend->u_pan, rend->pan_x, rend->pan_y);
  glUniform1f(rend->u_zoom, rend->zoom);
  glBindVertexArray(rend->vao);

  if (rend->layout == LAYOUT_WEBTOON) {
    decoder_lock(dec);
    SlotSnapshot cur_snap = snapshot_slot_locked(rend, dec, cur_page);
    int cur_failed =
        cur_snap.valid ? 0 : decoder_is_page_failed_locked(dec, cur_page);
    SlotSnapshot next_snap = {0};
    SlotSnapshot prev_snap = {0};
    if (cur_snap.valid) {
      if (cur_page + 1 < dec->arch->total_pages)
        next_snap = snapshot_slot_locked(rend, dec, cur_page + 1);
      if (cur_page > 0)
        prev_snap = snapshot_slot_locked(rend, dec, cur_page - 1);
    }
    decoder_unlock(dec);

    if (cur_snap.valid) {
      GLuint cur_tex = commit_snapshot_unlocked(rend, dec, &cur_snap);
      GLuint next_tex =
          next_snap.valid ? commit_snapshot_unlocked(rend, dec, &next_snap) : 0;
      GLuint prev_tex =
          prev_snap.valid ? commit_snapshot_unlocked(rend, dec, &prev_snap) : 0;

      float scale = (float)win_w / (float)cur_snap.width;
      float h = (float)cur_snap.height * scale;
      float top = -h / 2.0f;

      draw_quad(rend, cur_tex, cur_snap.width, cur_snap.height, 0,
                -(float)win_w / 2.0f, top, (float)win_w / 2.0f, top + h);
      if (next_tex) {
        float nh =
            (float)next_snap.height * ((float)win_w / (float)next_snap.width);
        draw_quad(rend, next_tex, next_snap.width, next_snap.height, 0,
                  -(float)win_w / 2.0f, top + h, (float)win_w / 2.0f,
                  top + h + nh);
      }
      if (prev_tex) {
        float ph =
            (float)prev_snap.height * ((float)win_w / (float)prev_snap.width);
        draw_quad(rend, prev_tex, prev_snap.width, prev_snap.height, 0,
                  -(float)win_w / 2.0f, top - ph, (float)win_w / 2.0f, top);
      }
    } else {
      float h = (float)win_h * 0.9f;
      float w = h * 0.7f;
      draw_quad(rend, 0, 0, 0, cur_failed, -w / 2.0f, -h / 2.0f, w / 2.0f,
                h / 2.0f);
    }
    goto finish_render;
  }

  decoder_lock(dec);
  int show_solo = (rend->layout == LAYOUT_SINGLE) ||
                  renderer_is_page_solo_locked(rend, dec, cur_page) ||
                  (cur_page + 1 >= dec->arch->total_pages) ||
                  renderer_is_page_solo_locked(rend, dec, cur_page + 1);

  if (show_solo) {
    SlotSnapshot cur_snap = snapshot_slot_locked(rend, dec, cur_page);
    int cur_failed =
        cur_snap.valid ? 0 : decoder_is_page_failed_locked(dec, cur_page);
    decoder_unlock(dec);

    if (cur_snap.valid) {
      GLuint tex = commit_snapshot_unlocked(rend, dec, &cur_snap);
      float scale = (rend->fit == FIT_HEIGHT)
                        ? ((float)win_h / (float)cur_snap.height)
                        : ((float)win_w / (float)cur_snap.width);
      float w = (float)cur_snap.width * scale;
      float h = (float)cur_snap.height * scale;
      draw_quad(rend, tex, cur_snap.width, cur_snap.height, 0, -w / 2.0f,
                -h / 2.0f, w / 2.0f, h / 2.0f);
    } else {
      float h = (float)win_h * 0.9f;
      float w = h * 0.7f;
      draw_quad(rend, 0, 0, 0, cur_failed, -w / 2.0f, -h / 2.0f, w / 2.0f,
                h / 2.0f);
    }
    goto finish_render;
  }

  int p0 = cur_page;
  int p1 = cur_page + 1;
  int left_idx = (rend->direction == DIR_LTR) ? p0 : p1;
  int right_idx = (rend->direction == DIR_LTR) ? p1 : p0;
  SlotSnapshot left_snap = snapshot_slot_locked(rend, dec, left_idx);
  SlotSnapshot right_snap = snapshot_slot_locked(rend, dec, right_idx);
  int left_failed =
      left_snap.valid ? 0 : decoder_is_page_failed_locked(dec, left_idx);
  int right_failed =
      right_snap.valid ? 0 : decoder_is_page_failed_locked(dec, right_idx);
  decoder_unlock(dec);

  if (left_snap.valid && right_snap.valid) {
    GLuint left_tex = commit_snapshot_unlocked(rend, dec, &left_snap);
    GLuint right_tex = commit_snapshot_unlocked(rend, dec, &right_snap);
    float total_w = (float)(left_snap.width + right_snap.width);
    int max_h = (left_snap.height > right_snap.height) ? left_snap.height
                                                       : right_snap.height;
    float scale = (rend->fit == FIT_HEIGHT) ? ((float)win_h / (float)max_h)
                                            : ((float)win_w / total_w);
    float lw = (float)left_snap.width * scale;
    float lh = (float)left_snap.height * scale;
    float rw = (float)right_snap.width * scale;
    float rh = (float)right_snap.height * scale;
    draw_quad(rend, left_tex, left_snap.width, left_snap.height, 0, -lw,
              -lh / 2.0f, 0.0f, lh / 2.0f);
    draw_quad(rend, right_tex, right_snap.width, right_snap.height, 0, 0.0f,
              -rh / 2.0f, rw, rh / 2.0f);
  } else if (left_snap.valid || right_snap.valid) {
    SlotSnapshot *single = left_snap.valid ? &left_snap : &right_snap;
    GLuint single_tex = commit_snapshot_unlocked(rend, dec, single);
    float scale = (rend->fit == FIT_HEIGHT)
                      ? ((float)win_h / (float)single->height)
                      : ((float)win_w / (float)(single->width * 2));
    float w = (float)single->width * scale;
    float h = (float)single->height * scale;
    if (left_snap.valid) {
      draw_quad(rend, single_tex, single->width, single->height, 0, -w,
                -h / 2.0f, 0.0f, h / 2.0f);
      draw_quad(rend, 0, 0, 0, right_failed, 0.0f, -h / 2.0f, w, h / 2.0f);
    } else {
      draw_quad(rend, 0, 0, 0, left_failed, -w, -h / 2.0f, 0.0f, h / 2.0f);
      draw_quad(rend, single_tex, single->width, single->height, 0, 0.0f,
                -h / 2.0f, w, h / 2.0f);
    }
  } else {
    float h = (float)win_h * 0.9f;
    float w = h * 0.7f;
    draw_quad(rend, 0, 0, 0, left_failed, -w, -h / 2.0f, 0.0f, h / 2.0f);
    draw_quad(rend, 0, 0, 0, right_failed, 0.0f, -h / 2.0f, w, h / 2.0f);
  }

finish_render:
  glBindVertexArray(0);
  glUseProgram(0);
}

void renderer_cleanup(ComicRenderer *rend) {
  if (!rend)
    return;
  if (rend->shader_prog)
    glDeleteProgram(rend->shader_prog);
  if (rend->vao)
    glDeleteVertexArrays(1, &rend->vao);
  if (rend->vbo)
    glDeleteBuffers(1, &rend->vbo);
  glDeleteBuffers(PBO_RING_SIZE, rend->pbos);
  for (int i = 0; i < CACHE_CAPACITY; i++)
    glDeleteTextures(1, &rend->textures[i].tex_id);
  free(rend);
}
