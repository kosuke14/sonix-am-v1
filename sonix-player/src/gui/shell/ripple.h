#ifndef RIPPLE_H
#define RIPPLE_H

#include "lvgl/lvgl.h"

// Global touch ripple. Watches every pointer input device and paints a short
// expanding circle clipped to the pressed control, on the top layer. While the
// finger is held it expands slowly and holds at peak opacity; releasing starts
// a fast fade-out. Only real pressable controls ripple: screens, veils, scroll
// and gesture ground, keyboards' trays and other layout containers are left
// alone. Controlled by [ui] ripple (default on) and [ui] animations.
void ripple_init(void);

// Marks an object as gesture ground / a layout container that must not ripple
// itself. Its pressable children are unaffected. Inline so pages and helpers
// can mark their surfaces without pulling in the ripple implementation; user
// flag 1 is reserved for this (flag 0 belongs to switcher's fresh-start mark).
#define RIPPLE_IGNORE_USER_FLAG 1
static inline void ripple_ignore(lv_obj_t *obj) {
	if (obj) {
		lv_obj_set_user_flag(obj, RIPPLE_IGNORE_USER_FLAG, true);
	}
}

#endif /* RIPPLE_H */
