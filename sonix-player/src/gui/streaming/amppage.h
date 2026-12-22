#ifndef AMPPAGE_H
#define AMPPAGE_H

#include "src/gui/shell/gui.h"
#include "src/system/streaming/ampapi.h"

extern lv_obj_t *amp_screen;
void amppage_init(gui_config_t *cfg);

// The catalog album's tracks, in the list page the search uses. False when
// a job is already running or the guest is not configured. The track menu
// calls it on a playing Apple Music track's album.
bool amppage_open_album(const char *album_id, const char *title);
bool amppage_open_artist(const char *name);
bool amppage_add_song_to_library(const ampapi_song_t *song);
// Invalidate the Library tab's Recently Added shelf after a library change made
// outside the list page (for example the Now Playing heart).
void amppage_library_changed(void);

// Apple Music credits page. `amppage_fetch_credits` asks the catalog for the
// song's composer/credit metadata on the page worker and then opens the page;
// `amppage_show_credits` opens it directly with already-known fields.
void amppage_show_credits(const char *title, const char *artist, const char *album,
						  const char *composer);
bool amppage_fetch_credits(const ampapi_song_t *song);

#endif
