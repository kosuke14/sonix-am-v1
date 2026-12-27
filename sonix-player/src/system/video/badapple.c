#include "badapple.h"

#include "badapple_video.h"

#if defined(__has_include)
#  if __has_include(<alsa/asoundlib.h>)
#    include <alsa/asoundlib.h>
#    define BADAPPLE_HAS_ALSA 1
#  endif
#endif
#ifndef BADAPPLE_HAS_ALSA
#  define BADAPPLE_HAS_ALSA 0
typedef struct snd_pcm snd_pcm_t;
typedef int snd_pcm_state_t;
typedef long snd_pcm_sframes_t;
typedef unsigned long snd_pcm_uframes_t;
#define SND_PCM_STREAM_PLAYBACK 0
#define SND_PCM_FORMAT_S16_LE 0
#define SND_PCM_ACCESS_RW_INTERLEAVED 0
#define SND_PCM_STATE_SUSPENDED 7
static inline int snd_pcm_open(snd_pcm_t **p, const char *n, int s, int m) { (void)p; (void)n; (void)s; (void)m; return -1; }
static inline int snd_pcm_set_params(snd_pcm_t *p, int f, int a, unsigned c, unsigned r, int sr, unsigned l) {
	(void)p; (void)f; (void)a; (void)c; (void)r; (void)sr; (void)l; return -1;
}
static inline snd_pcm_sframes_t snd_pcm_writei(snd_pcm_t *p, const void *b, snd_pcm_uframes_t s) { (void)p; (void)b; (void)s; return -1; }
static inline int snd_pcm_recover(snd_pcm_t *p, int e, int s) { (void)p; (void)e; (void)s; return -1; }
static inline int snd_pcm_delay(snd_pcm_t *p, snd_pcm_sframes_t *d) { (void)p; (void)d; return -1; }
static inline int snd_pcm_drop(snd_pcm_t *p) { (void)p; return 0; }
static inline int snd_pcm_close(snd_pcm_t *p) { (void)p; return 0; }
static inline int snd_pcm_prepare(snd_pcm_t *p) { (void)p; return 0; }
static inline int snd_pcm_resume(snd_pcm_t *p) { (void)p; return 0; }
static inline snd_pcm_state_t snd_pcm_state(snd_pcm_t *p) { (void)p; return SND_PCM_STATE_SUSPENDED; }
static inline const char *snd_strerror(int e) { (void)e; return "no alsa"; }
#endif

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "src/system/audio/audio.h"
#include "src/system/audio/swvolume.h"
#include "src/system/core/panel.h"
#include "src/system/decode/dr_mp3.h"

#define BADAPPLE_AUDIO_CHUNK 1024
#define BADAPPLE_PCM_LATENCY_US 200000

static volatile badapple_state_t g_state = BADAPPLE_STOPPED;
static badapple_video_t *g_video;
static uint32_t g_fps;
static uint32_t g_last_frame = UINT32_MAX;
static uint8_t *g_bits;
static uint16_t *g_rgb;
static uint16_t g_expand[256][8];
static bool g_expand_ready;
static uint32_t g_start_wall_ms;
static uint32_t g_paused_at_ms;
static bool g_loop;
static volatile uint32_t g_loop_generation;
static uint32_t g_last_loop_gen;
static char g_audio_path[768];

static drmp3 g_mp3;
static bool g_mp3_ready;
static unsigned g_audio_rate;
static unsigned g_audio_channels;
static snd_pcm_t *g_pcm;
static pthread_t g_audio_thread;
static bool g_thread_started;
static volatile bool g_stop_requested;
static volatile bool g_pause_requested;
static volatile bool g_audio_ready;
static volatile bool g_audio_done;
static volatile bool g_audio_failed;
static volatile uint32_t g_audio_clock_ms;
static volatile uint32_t g_audio_done_ms;
static volatile uint32_t g_audio_done_wall_ms;

static uint32_t now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint32_t)((uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u);
}

static void prepare_expand_table(void) {
	if (g_expand_ready) {
		return;
	}
	for (int b = 0; b < 256; b++) {
		for (int i = 0; i < 8; i++) {
			g_expand[b][i] = (b & (0x80 >> i)) ? 0xFFFFu : 0x0000u;
		}
	}
	g_expand_ready = true;
}

static void convert_frame(const uint8_t *bits, uint16_t *rgb, uint32_t w, uint32_t h) {
	const uint32_t stride = (w + 7u) / 8u;
	for (uint32_t y = 0; y < h; y++) {
		const uint8_t *src = bits + (size_t)y * stride;
		uint16_t *dst = rgb + (size_t)y * w;
		for (uint32_t bx = 0; bx < stride; bx++) {
			const uint32_t px = bx * 8u;
			uint32_t n = w - px;
			if (n > 8u) {
				n = 8u;
			}
			memcpy(dst + px, g_expand[src[bx]], (size_t)n * sizeof(uint16_t));
		}
	}
}

static void update_audio_clock(uint64_t written) {
	snd_pcm_sframes_t delay = 0;
	if (g_pcm && (snd_pcm_delay(g_pcm, &delay) < 0 || delay < 0)) {
		delay = 0;
	}
	int64_t played = (int64_t)written - (int64_t)delay;
	if (played < 0) {
		played = 0;
	}
	if ((uint64_t)played > written) {
		played = (int64_t)written;
	}
	g_audio_clock_ms = (uint32_t)(((uint64_t)played * 1000u) / (uint64_t)(g_audio_rate ? g_audio_rate : 44100u));
}

static void pcm_restart_after_pause(void) {
	if (!g_pcm) {
		return;
	}
	if (snd_pcm_state(g_pcm) == SND_PCM_STATE_SUSPENDED) {
		for (int i = 0; i < 20; i++) {
			if (snd_pcm_resume(g_pcm) != -EAGAIN) {
				break;
			}
			usleep(100 * 1000);
		}
	}
	snd_pcm_prepare(g_pcm);
}

static bool pcm_delay_remaining(void) {
	if (!g_pcm) {
		return false;
	}
	snd_pcm_sframes_t delay = 0;
	return snd_pcm_delay(g_pcm, &delay) >= 0 && delay > 0;
}

static bool reopen_audio_for_loop(void) {
	drmp3_uninit(&g_mp3);
	if (!drmp3_init_file(&g_mp3, g_audio_path, NULL)) {
		fprintf(stderr, "badapple: cannot reopen audio %s\n", g_audio_path);
		g_mp3_ready = false;
		return false;
	}
	if (g_mp3.sampleRate != g_audio_rate || g_mp3.channels != g_audio_channels) {
		fprintf(stderr, "badapple: audio format changed on loop\n");
		drmp3_uninit(&g_mp3);
		g_mp3_ready = false;
		return false;
	}
	return true;
}

static void *audio_thread_fn(void *arg) {
	(void)arg;
	int16_t decoded[BADAPPLE_AUDIO_CHUNK];
	int16_t stereo[BADAPPLE_AUDIO_CHUNK * 2];
	uint64_t written = 0;
	bool paused = false;

	while (!g_stop_requested) {
		if (g_pause_requested) {
			if (!paused) {
				paused = true;
				update_audio_clock(written);
				while (!g_stop_requested && pcm_delay_remaining()) {
					usleep(20 * 1000);
					update_audio_clock(written);
				}
				if (!g_stop_requested) {
					snd_pcm_prepare(g_pcm);
				}
			}
			usleep(10 * 1000);
			continue;
		}
		if (paused) {
			paused = false;
			pcm_restart_after_pause();
			update_audio_clock(written);
		}

		uint64_t got;
		if (g_audio_channels == 1) {
			got = drmp3_read_pcm_frames_s16(&g_mp3, BADAPPLE_AUDIO_CHUNK, decoded);
			if (got > 0) {
				for (uint64_t i = 0; i < got; i++) {
					stereo[i * 2] = decoded[i];
					stereo[i * 2 + 1] = decoded[i];
				}
			}
		} else {
			got = drmp3_read_pcm_frames_s16(&g_mp3, BADAPPLE_AUDIO_CHUNK, stereo);
		}
		if (got == 0) {
			if (!g_loop) {
				break;
			}
			// Play the last period out first, so the loop restarts exactly where
			// this pass's sound ended. A pause raised meanwhile waits too.
			while (!g_stop_requested) {
				update_audio_clock(written);
				if (!pcm_delay_remaining()) {
					break;
				}
				usleep(20 * 1000);
			}
			while (!g_stop_requested && g_pause_requested) {
				usleep(10 * 1000);
			}
			if (g_stop_requested) {
				break;
			}
			if (g_pcm && snd_pcm_prepare(g_pcm) < 0) {
				fprintf(stderr, "badapple: could not prepare audio for loop\n");
			}
			if (!reopen_audio_for_loop()) {
				g_audio_failed = true;
				break;
			}
			written = 0;
			g_audio_clock_ms = 0;
			g_loop_generation++;
			continue;
		}

		swvolume_apply_s16(stereo, (int)(got * 2));
		int16_t *p = stereo;
		uint64_t left = got;
		while (left > 0 && !g_stop_requested) {
			snd_pcm_sframes_t wr = snd_pcm_writei(g_pcm, p, (snd_pcm_uframes_t)left);
			if (wr < 0) {
				if (wr == -EAGAIN) {
					usleep(1000);
					continue;
				}
				wr = snd_pcm_recover(g_pcm, (int)wr, 0);
				if (wr < 0) {
					if (snd_pcm_prepare(g_pcm) < 0) {
						usleep(10000);
					}
					continue;
				}
				if (wr == 0) {
					usleep(1000);
					continue;
				}
			}
			p += (size_t)wr * 2;
			left -= (uint64_t)wr;
			written += (uint64_t)wr;
			update_audio_clock(written);
		}
	}

	if (!g_stop_requested && !g_audio_failed) {
		// Let the last period on the card play out, with the clock moving
		// alongside it, before calling the audio finished.
		while (!g_stop_requested) {
			update_audio_clock(written);
			if (!pcm_delay_remaining()) {
				break;
			}
			usleep(20 * 1000);
		}
		g_audio_done_ms = g_audio_clock_ms;
		g_audio_done_wall_ms = now_ms();
		g_audio_done = true;
		while (!g_stop_requested) {
			usleep(20 * 1000);
		}
	}
	return NULL;
}

static void close_pcm(void) {
	if (g_pcm) {
		snd_pcm_drop(g_pcm);
		snd_pcm_close(g_pcm);
		g_pcm = NULL;
	}
}

bool badapple_play(const char *video_path, const char *audio_path, bool loop) {
	if (!video_path || !video_path[0] || !audio_path || !audio_path[0] ||
	    strlen(audio_path) >= sizeof(g_audio_path)) {
		return false;
	}
	badapple_stop();
	snprintf(g_audio_path, sizeof(g_audio_path), "%s", audio_path);
	g_loop = loop;

	audio_stop();
	for (int i = 0; i < 50 && audio_device_is_open(); i++) {
		usleep(20 * 1000);
	}

	g_video = badapple_video_open(video_path);
	if (!g_video) {
		fprintf(stderr, "badapple: cannot open video %s\n", video_path);
		g_state = BADAPPLE_ERROR;
		return false;
	}
	g_fps = badapple_video_fps(g_video);
	uint32_t w = badapple_video_width(g_video);
	uint32_t h = badapple_video_height(g_video);
	g_bits = malloc(badapple_video_frame_bytes(g_video));
	g_rgb = malloc((size_t)w * h * sizeof(uint16_t));
	if (!g_bits || !g_rgb) {
		badapple_stop();
		g_state = BADAPPLE_ERROR;
		return false;
	}
	prepare_expand_table();

	if (!drmp3_init_file(&g_mp3, audio_path, NULL)) {
		fprintf(stderr, "badapple: cannot open audio %s\n", audio_path);
		badapple_stop();
		g_state = BADAPPLE_ERROR;
		return false;
	}
	g_mp3_ready = true;
	g_audio_rate = g_mp3.sampleRate;
	g_audio_channels = g_mp3.channels;
	if ((g_audio_channels != 1 && g_audio_channels != 2) || g_audio_rate < 8000 || g_audio_rate > 96000) {
		fprintf(stderr, "badapple: unsupported audio format\n");
		badapple_stop();
		g_state = BADAPPLE_ERROR;
		return false;
	}

	int err = snd_pcm_open(&g_pcm, "default", SND_PCM_STREAM_PLAYBACK, 0);
	if (err >= 0) {
		err = snd_pcm_set_params(g_pcm, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 2, g_audio_rate, 1,
					 BADAPPLE_PCM_LATENCY_US);
	}
	if (err < 0) {
		fprintf(stderr, "badapple: no audio output: %s\n", snd_strerror(err));
		close_pcm();
		g_audio_ready = false;
	} else {
		g_audio_ready = true;
	}

	g_last_frame = UINT32_MAX;
	g_audio_done = false;
	g_audio_failed = false;
	g_audio_clock_ms = 0;
	g_audio_done_ms = 0;
	g_audio_done_wall_ms = 0;
	g_loop_generation = 0;
	g_last_loop_gen = 0;
	g_stop_requested = false;
	g_pause_requested = false;
	g_start_wall_ms = now_ms();
	g_state = BADAPPLE_PLAYING;

	if (g_audio_ready) {
		if (pthread_create(&g_audio_thread, NULL, audio_thread_fn, NULL) == 0) {
			g_thread_started = true;
		} else {
			close_pcm();
			g_audio_ready = false;
		}
	}
	return true;
}

void badapple_stop(void) {
	g_stop_requested = true;
	g_pause_requested = false;
	if (g_thread_started) {
		pthread_join(g_audio_thread, NULL);
		g_thread_started = false;
	}
	close_pcm();
	if (g_mp3_ready) {
		drmp3_uninit(&g_mp3);
		g_mp3_ready = false;
	}
	if (g_video) {
		badapple_video_close(g_video);
		g_video = NULL;
	}
	free(g_bits);
	g_bits = NULL;
	free(g_rgb);
	g_rgb = NULL;
	g_audio_ready = false;
	g_audio_done = false;
	g_audio_failed = false;
	g_loop = false;
	g_loop_generation = 0;
	g_last_loop_gen = 0;
	g_audio_path[0] = '\0';
	g_last_frame = UINT32_MAX;
	g_fps = 0;
	g_state = BADAPPLE_STOPPED;
}

void badapple_pause(void) {
	if (g_state != BADAPPLE_PLAYING) {
		return;
	}
	g_paused_at_ms = now_ms();
	g_pause_requested = true;
	g_state = BADAPPLE_PAUSED;
}

void badapple_resume(void) {
	if (g_state != BADAPPLE_PAUSED) {
		return;
	}
	uint32_t delta = now_ms() - g_paused_at_ms;
	if (!g_audio_ready) {
		g_start_wall_ms += delta;
	} else if (g_audio_done) {
		g_audio_done_wall_ms += delta;
	}
	g_pause_requested = false;
	g_state = BADAPPLE_PLAYING;
}

void badapple_toggle_pause(void) {
	if (g_state == BADAPPLE_PLAYING) {
		badapple_pause();
	} else if (g_state == BADAPPLE_PAUSED) {
		badapple_resume();
	}
}

badapple_state_t badapple_get_state(void) { return g_state; }

bool badapple_is_active(void) { return g_state == BADAPPLE_PLAYING || g_state == BADAPPLE_PAUSED; }

bool badapple_tick(void) {
	if (g_state == BADAPPLE_STOPPED || g_state == BADAPPLE_FINISHED || g_state == BADAPPLE_ERROR) {
		return false;
	}
	if (!g_video || !g_bits || !g_rgb) {
		g_state = BADAPPLE_ERROR;
		return false;
	}

	if (g_audio_ready && g_audio_failed) {
		g_state = BADAPPLE_ERROR;
		return false;
	}

	uint32_t now = now_ms();
	uint32_t clock_now = (g_state == BADAPPLE_PAUSED) ? g_paused_at_ms : now;
	uint32_t frames = badapple_video_frame_count(g_video);
	uint32_t frame;
	if (g_loop) {
		uint32_t generation = g_loop_generation;
		if (generation != g_last_loop_gen) {
			g_last_loop_gen = generation;
			g_last_frame = UINT32_MAX;
		}
		if (g_audio_ready) {
			uint32_t elapsed_ms = g_audio_clock_ms;
			frame = (uint32_t)(((uint64_t)elapsed_ms * g_fps) / 1000u);
			if (frame >= frames) {
				// Hold the final picture for the short audio tail until the
				// audio thread starts the next pass and bumps the generation.
				frame = frames - 1;
			}
		} else {
			uint32_t elapsed_ms = clock_now - g_start_wall_ms;
			uint32_t loop_ms = (uint32_t)(((uint64_t)frames * 1000u) / g_fps);
			if (loop_ms == 0) {
				loop_ms = 1;
			}
			uint32_t loop_elapsed = elapsed_ms % loop_ms;
			frame = (uint32_t)(((uint64_t)loop_elapsed * g_fps) / 1000u);
			if (frame >= frames) {
				frame = frames - 1;
			}
		}
	} else {
		uint32_t elapsed_ms;
		if (g_audio_ready) {
			if (g_audio_done) {
				elapsed_ms = g_audio_done_ms + (clock_now - g_audio_done_wall_ms);
			} else {
				elapsed_ms = g_audio_clock_ms;
			}
		} else {
			elapsed_ms = clock_now - g_start_wall_ms;
		}
		frame = (uint32_t)(((uint64_t)elapsed_ms * g_fps) / 1000u);
		if (frame >= frames) {
			if (g_audio_ready && !g_audio_done) {
				// Hold the final picture while the audio tail finishes.
				if (g_last_frame != frames - 1) {
					frame = frames - 1;
				} else {
					return true;
				}
			} else {
				g_state = BADAPPLE_FINISHED;
				return false;
			}
		}
	}
	if (frame != g_last_frame) {
		if (!badapple_video_decode(g_video, frame, g_bits)) {
			fprintf(stderr, "badapple: corrupt frame %u\n", frame);
			g_state = BADAPPLE_ERROR;
			return false;
		}
		uint32_t w = badapple_video_width(g_video);
		uint32_t h = badapple_video_height(g_video);
		convert_frame(g_bits, g_rgb, w, h);
		if (!display_video_blit_rgb565(g_rgb, (int)w, (int)h, (int)w, NULL)) {
			g_state = BADAPPLE_ERROR;
			return false;
		}
		g_last_frame = frame;
	}
	return true;
}

void badapple_redraw(void) { g_last_frame = UINT32_MAX; }
