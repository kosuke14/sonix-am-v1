#ifndef RIPPLE_H
#define RIPPLE_H

// Global touch ripple. Watches every pointer input device and paints a short
// expanding circle clipped to the pressed control, on the top layer. A press on
// a screen, veil or oversized container is left alone. Controlled by
// [ui] ripple (default on) and [ui] animations.
void ripple_init(void);

#endif /* RIPPLE_H */
