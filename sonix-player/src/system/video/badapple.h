#ifndef BADAPPLE_H
#define BADAPPLE_H

#include <stdbool.h>

typedef enum {
	BADAPPLE_STOPPED = 0,
	BADAPPLE_PLAYING,
	BADAPPLE_PAUSED,
	BADAPPLE_FINISHED,
	BADAPPLE_ERROR,
} badapple_state_t;

// Opens the packed clip and its MP3 track, takes the ALSA output away from the
// music player and starts decoding. `loop` repeats the clip from the start when
// the last frame and the audio tail have finished; false ends at the clip's
// natural end. The caller owns the framebuffer's direct video mode before
// calling this and calls badapple_tick() from the GUI thread.
bool badapple_play(const char *video_path, const char *audio_path, bool loop);
void badapple_stop(void);

void badapple_pause(void);
void badapple_resume(void);
void badapple_toggle_pause(void);

badapple_state_t badapple_get_state(void);
bool badapple_is_active(void);

// Decodes and blits the frame due at the current audio clock. Returns false
// once the clip has finished or failed; the state says which.
bool badapple_tick(void);
// Forces the next tick to draw the current frame again after the panel was
// handed back from screen-off.
void badapple_redraw(void);

#endif /* BADAPPLE_H */
