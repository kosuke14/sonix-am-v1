#ifndef SPINNER_H
#define SPINNER_H

#include "lvgl/lvgl.h"

// The spinner: an icon rotating on itself, to say work is in progress.
//
// An icon rather than lv_spinner_create(): the artwork is the same lucide set
// the rest of the interface uses, it recolours with the theme, and rotating a
// small bitmap is cheaper than redrawing an arc in full on every frame.
//
// The animation dies with the object: LVGL cancels animations targeting an
// object when it destroys it, so a spinner created inside a list that will be
// cleared needs no bookkeeping.
//
// `icon` is &icon_loader_small or &icon_loader_big.
lv_obj_t *spinner_create(lv_obj_t *parent, const lv_image_dsc_t *icon);

// A Material-style indeterminate circular progress indicator: a rounded
// accent arc over a faint full ring, turning continuously while its sweep
// grows and shrinks like an intermediate linear progress bar bent into a
// circle. It is one lv_arc widget coloured from the active theme; deleting the
// object cancels its animations with it.
lv_obj_t *spinner_ring_create(lv_obj_t *parent, int size);

#endif /* SPINNER_H */
