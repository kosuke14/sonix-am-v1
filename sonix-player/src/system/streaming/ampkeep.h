#ifndef AMPKEEP_H
#define AMPKEEP_H

#include <stdbool.h>
#include <stddef.h>

#include "ampapi.h"

// Apple Music downloads, the Tidal/Qobuz "keep on card" twin.
//
// An Apple track streams as encrypted HLS: fMP4 segments whose samples are
// FairPlay CBCS-protected. A download therefore cannot be a plain file copy
// like Tidal's -- this module assembles one: the playback dispatch for the
// adam id, the variant playlist, the init segment rewritten to a plain
// (non-encrypted) audio sample entry, and every media segment fetched,
// decrypted natively and spliced back in place. What lands
// on the card is
//
//     <card>/Music/Apple Music/<artist>/<album>/<nn> <title>.m4a
//
// with a .tags sidecar and a .jpg cover beside it, so the next scan finds an
// ordinary track with an ordinary title, artist and sleeve. From then on it
// behaves like anything else on the card: no network, no account, playable
// in the file browser at once.

// The folder under the card's Music root where finished downloads are kept.
#define AMPKEEP_FOLDER "Music/Apple Music"

// Downloads one track, on a worker thread. False when another keep is
// already running or the arguments are broken. `notify_result` posts a
// result toast; bulk callers suppress it and report once.
bool ampkeep_keep(const ampapi_song_t *song, bool notify_result);

// Downloads a whole album, one track at a time, on the same worker (the
// per-track toasts suppressed; one summary toast at the end). `songs` are
// the album's tracks in disc/track order, as the album page already holds
// them. False when another keep is running.
bool ampkeep_album(const ampapi_song_t *songs, int count);

// Whether a keep is running. One at a time: they are card writes, and the

// card is also what playback reads from.
bool ampkeep_busy(void);
bool ampkeep_album_busy(void);

// The per-track download in flight, for the list row's progress ring. Album
// batches still run one track at a time, so this is always the currently
// written track. When a per-track worker is mid-download `active` is true,
// `id` is the song's identity (its play_id -- the catalogue Adam id -- when
// present, else its resource id; match it against the row's id *or*
// play_id) and `percent` advances 0..100 as its segments land. When nothing
// is being downloaded `active` is false and `id` is emptied.
void ampkeep_download_status(char *id, size_t id_size, int *percent, bool *active);

// The finished download on the card, for the row's local mark and the
// Remove/Re-download actions. The path is the same <artist>/<album>/<title>
// the worker writes; remove deletes the .m4a and its .tags/.jpg sidecars and
// leaves the removed .m4a path (when non-NULL) for the library index update.
bool ampkeep_song_downloaded(const ampapi_song_t *song);
bool ampkeep_song_remove(const ampapi_song_t *song, char *removed_path,
						 size_t removed_path_size);

// Copies the latest start or completion failure into `out`; false means the
// last keep succeeded or there is no saved failure.
bool ampkeep_last_error(char *out, size_t out_size);

#endif /* AMPKEEP_H */
