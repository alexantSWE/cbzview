#ifndef BOOKMARK_H
#define BOOKMARK_H

#include "renderer.h"

int bookmark_load(const char *filepath, int *page, LayoutMode *layout,
                  ReadDirection *direction, FitMode *fit, int *spread_offset);
void bookmark_save(const char *filepath, int page, LayoutMode layout,
                   ReadDirection direction, FitMode fit, int spread_offset);

#endif /* BOOKMARK_H */
