#ifndef AMPAUTOPLAY_H
#define AMPAUTOPLAY_H

#include <stdbool.h>

// Apple Music Autoplay: when an on-demand queue of catalog/library tracks
// runs out, continue with Apple's similar-song continuous station. The first
// batch seeds the station from up to five songs across the starting queue;
// later batches refill from the same station through next-tracks. The toggle
// is the infinity button on the queue page, and persists with the player's
// settings.
#define AMPAUTOPLAY_SEEDS 5
#define AMPAUTOPLAY_BATCH 10
#define AMPAUTOPLAY_SEEN 64
#define AMPAUTOPLAY_SEEN_ID 64

// The continuous-station session plus the queue's station flag, saved with the
// Apple Music resume snapshot so a restored queue continues the same station
// and keeps filtering the tracks it already offered.
typedef struct {
	bool enabled;
	bool station_active;
	char station_id[128];
	int seen_count;
	int seen_next;
	char seen_ids[AMPAUTOPLAY_SEEN][AMPAUTOPLAY_SEEN_ID];
} ampautoplay_session_t;

// The saved on/off setting (on until the listener switches it off).
bool ampautoplay_enabled(void);
void ampautoplay_set_enabled(bool on);

void ampautoplay_save_session(ampautoplay_session_t *out);
bool ampautoplay_restore_session(const ampautoplay_session_t *in);

// True while an Apple Music on-demand queue is playing (not a station, live
// stream, local file, podcast or book). The queue page shows its infinity
// toggle only when this answers true.
bool ampautoplay_eligible(void);

// The queue owner tells Autoplay whether the queue it just started is an
// Apple Music station (which already refills itself). Any queue change also
// drops the previous station anchor and invalidates a fetch in flight.
void ampautoplay_set_station(bool station);

// Called from the Apple Music page's periodic tick on the GUI thread. When
// the enabled queue is within a few tracks of its end it fetches one batch in
// a low-priority worker; the append happens on the GUI thread through gui_post.
void ampautoplay_tick(void);

#endif // AMPAUTOPLAY_H
