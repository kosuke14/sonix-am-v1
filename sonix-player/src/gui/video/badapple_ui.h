#ifndef BADAPPLE_UI_H
#define BADAPPLE_UI_H

#include <stdbool.h>

#include "lvgl/lvgl.h"

#include "src/gui/shell/gui.h"

// How long the glass has to be held before the clip closes. Long enough that
// a tap cannot end it by accident, short enough not to feel stuck.
#define BADAPPLE_EXIT_HOLD_MS 700u

extern lv_obj_t *badapple_screen;

void badapple_ui_init(gui_config_t *cfg);
void badapple_open(void);

// Pauses and releases the framebuffer while the panel is dark, and puts the
// current picture back on wake.
void badapple_ui_suspend(void);
void badapple_ui_resume(void);
bool badapple_ui_is_suspended(void);

#endif /* BADAPPLE_UI_H */
