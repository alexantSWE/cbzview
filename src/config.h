#ifndef CONFIG_H
#define CONFIG_H

#include "renderer.h"

typedef struct {
  int auto_resume;
  int remember_settings;
  LayoutMode default_layout;
  ReadDirection default_direction;
  FitMode default_fit;
  int contrast_boost;
  int start_fullscreen;
  int window_width;
  int window_height;
  float webtoon_scroll_speed;
  float zoom_step;
  float spread_aspect_threshold;
} AppConfig;

void config_load(AppConfig *config);
int config_save(const AppConfig *config);

#endif /* CONFIG_H */
