#ifndef RIPPLE_H
#define RIPPLE_H

// Global touch ripple. Watches every pointer input device and paints a short
// expanding circle clipped to the pressed control, on the top layer. While the
// finger is held it expands slowly and holds at peak opacity; releasing starts
// a fast fade-out. A press on a screen, veil or oversized container is left
// alone. Controlled by [ui] ripple (default on) and [ui] animations.
void ripple_init(void);

#endif /* RIPPLE_H */
