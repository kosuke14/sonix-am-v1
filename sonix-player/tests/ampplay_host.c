// The real Apple Music chain, played end to end on this machine: the native
// session mints the tokens, calls Apple's playback dispatch and FPS, decrypts
// every sample natively, and the player's own producer + buffered decoder turn
// it into PCM. No guest tree, no mocks anywhere.
// AMP_HOST_REPEAT=N loops the queue N times and prints RSS after each track;
// AMP_HOST_NULL_PCM=1 discards PCM so long soak runs do not write files.
#include "src/system/streaming/ampstream.h"
#include "src/system/streaming/ampapi.h"
#include "src/system/streaming/ampnative.h"
#include "src/system/streaming/anisette.h"
#include "src/system/decode/decode.h"
#include "src/system/core/config.h"
#include "src/system/device/system.h"
#include "src/system/net/http.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <time.h>

int main(void) {
	signal(SIGPIPE, SIG_IGN);
	setvbuf(stdout, NULL, _IONBF, 0);

	char ini[128];
	snprintf(ini, sizeof(ini), "/tmp/ampplay-host.ini");
	unlink(ini);
	(void)config_init(ini);
	const char *host_root = getenv("AMP_HOST_ROOT");
	if (!host_root || !host_root[0]) {
		host_root = storage_sd_root();
	}
	ampnative_set_root(host_root);
	anisette_set_root(host_root);
	anisette_set_server(config_get("applemusic", "anisette_url", ""));
	// Overridable: AMP_HOST_QUALITY (2 = Lossless, 3 = Hi-Res),
	// AMP_HOST_ATMOS, AMP_HOST_ADAM (the track).
	config_set_int("applemusic", "quality",
				   getenv("AMP_HOST_QUALITY") ? atoi(getenv("AMP_HOST_QUALITY")) : 2);
	config_set_int("applemusic", "atmos",
				   getenv("AMP_HOST_ATMOS") ? atoi(getenv("AMP_HOST_ATMOS")) : 0);
	config_set("applemusic", "storefront", "jp");

	// One or more comma-separated Adam ids (the 90% prefetch is gone now, so
	// this also exercises the natural second-track transition the UI takes).
	ampapi_song_t tracks[4];
	memset(tracks, 0, sizeof(tracks));
	int track_count = 0;
	const char *adam_list = getenv("AMP_HOST_ADAM") ? getenv("AMP_HOST_ADAM") : "1624611021";
	char list_copy[256];
	snprintf(list_copy, sizeof(list_copy), "%s", adam_list);
	for (char *tok = strtok(list_copy, ","); tok && track_count < 4; tok = strtok(NULL, ",")) {
		snprintf(tracks[track_count].id, sizeof(tracks[track_count].id), "%s", tok);
		snprintf(tracks[track_count].title, sizeof(tracks[track_count].title), "Track %d",
				 track_count + 1);
		snprintf(tracks[track_count].artist, sizeof(tracks[track_count].artist), "Test");
		snprintf(tracks[track_count].album, sizeof(tracks[track_count].album), "Test Album");
		tracks[track_count].duration_ms = 600000;
		track_count++;
	}
	if (track_count == 0) {
		return 1;
	}
	char paths[4][AMP_PATH_MAX], error[512] = "";
	const char *pointers[4];
	int queued = 0, selected = 0;
	if (!ampstream_queue(tracks, track_count, 0, paths, pointers, &queued, &selected, error,
						sizeof(error))) {
		fprintf(stderr, "queue failed: %s\n", error);
		return 1;
	}
	printf("queued: %d paths, first=%s\n", queued, paths[0]);
	long max_secs = getenv("AMP_HOST_MAX_SECS") ? atol(getenv("AMP_HOST_MAX_SECS")) : 0;
	bool realtime = getenv("AMP_HOST_REALTIME") && atoi(getenv("AMP_HOST_REALTIME")) != 0;
	double seek_secs = getenv("AMP_HOST_SEEK_SECS") ? atof(getenv("AMP_HOST_SEEK_SECS")) : 0.0;
	double seek2_secs = getenv("AMP_HOST_SEEK2_SECS") ? atof(getenv("AMP_HOST_SEEK2_SECS")) : 0.0;
	int repeat = getenv("AMP_HOST_REPEAT") ? atoi(getenv("AMP_HOST_REPEAT")) : 1;
	bool null_pcm = getenv("AMP_HOST_NULL_PCM") && atoi(getenv("AMP_HOST_NULL_PCM")) != 0;
	bool any_failed = false;
	for (int round = 0; round < repeat && !any_failed; round++) {
	for (int ti = 0; ti < queued; ti++) {
		int seeks_done = 0;
		uint64_t seek_anchor = 0;
		struct timespec t0, t1;
		clock_gettime(CLOCK_MONOTONIC, &t0);
		ampstream_prepare(paths[ti], sizeof(paths[ti]));
		ampstream_start_state_t start = ampstream_start_state(paths[ti]);
		decoder_t *dec = decoder_open(paths[ti], decode_detect_format(paths[ti]));
		if (!dec) {
			char why[192];
			ampstream_take_error(why, sizeof(why));
			fprintf(stderr, "decoder_open failed (track %d): %s\n", ti,
					why[0] ? why : "(no error)");
			any_failed = true;
			break;
		}
		clock_gettime(CLOCK_MONOTONIC, &t1);
		double open_ms = (t1.tv_sec - t0.tv_sec) * 1000.0 + (t1.tv_nsec - t0.tv_nsec) / 1e6;
		ampstream_start_state_t ready = ampstream_start_state(paths[ti]);
		printf("track %d codec=%s rate=%d ch=%d bits=%d open_ms=%.0f start=%d ready=%d\n", ti,
			   decoder_codec_name(dec), decoder_sample_rate(dec), decoder_channels(dec),
			   decoder_source_bits(dec), open_ms, (int)start, (int)ready);
		if (ready != AMPSTREAM_START_READY) {
			any_failed = true;
		}
		char pcm_name[96];
		if (null_pcm) {
			snprintf(pcm_name, sizeof(pcm_name), "/dev/null");
		} else {
			snprintf(pcm_name, sizeof(pcm_name), "/tmp/ampplay-host-%d.pcm", ti);
		}
		FILE *out = fopen(pcm_name, "wb");
		assert(out);
		short pcm[4096 * 2];
		unsigned long long frames = 0, last = 0;
		int rate = decoder_sample_rate(dec) > 0 ? decoder_sample_rate(dec) : 48000;
		clock_gettime(CLOCK_MONOTONIC, &t0);
		for (;;) {
			bool want_first = seek_secs > 0.0 && seeks_done == 0 &&
							  frames >= (unsigned long long)rate * 2;
			bool want_second = seek2_secs > 0.0 && seeks_done == 1 &&
							   frames >= seek_anchor + (unsigned long long)rate * 2;
			if (want_first || want_second) {
				double to_secs = want_first ? seek_secs : seek2_secs;
				uint64_t target = (uint64_t)(to_secs * (double)rate);
				uint64_t total = decoder_total_pcm_frames(dec);
				if (total > 0 && target >= total) {
					target = total - 1;
				}
				decoder_amp_seek_request(dec, target);
				for (int w = 0; w < 3000 && (decoder_seekable_limit(dec) < target || decoder_amp_seek_pending(dec)); w++) {
					usleep(10 * 1000);
				}
				int ok = decoder_seek_to_frame(dec, target);
				decoder_amp_set_seek_target(dec, 0);
				printf("  seek from %.3f s to %.2f s (frame %llu): ok=%d produced=%llu\n",
					   (double)frames / (double)rate, (double)target / (double)rate,
					   (unsigned long long)target, ok,
					   (unsigned long long)decoder_seekable_limit(dec));
				seeks_done++;
				if (ok) {
					frames = target;
					last = frames;
					seek_anchor = frames;
				} else {
					any_failed = true;
				}
			}
			if (!decoder_wait_buffered(dec, NULL)) {
				break;
			}
			uint64_t got = decoder_read_pcm_frames_s16(dec, 4096, pcm);
			if (!got) {
				break;
			}
			if (!null_pcm) {
				fwrite(pcm, sizeof(short), (size_t)got * 2, out);
			}
			frames += got;
			if (realtime && rate > 0) {
				usleep((useconds_t)((double)got * 1000000.0 / (double)rate));
			}
			if (max_secs > 0 && (double)frames / rate >= (double)max_secs) {
				printf("  ... stopped at host max %.1f s\n", (double)frames / rate);
				break;
			}
			if (frames - last >= (unsigned long long)rate * 10) {
				double ahead = -1.0;
				(void)decoder_amp_headroom_secs(dec, rate, &ahead);
				printf("  ... %llu frames (%.1f s), ahead %.1f s\n", frames,
					   (double)frames / rate, ahead);
				last = frames;
			}
		}
		fclose(out);
		clock_gettime(CLOCK_MONOTONIC, &t1);
		double wall_s = (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) / 1e9;
		char why[192];
		bool failed = decoder_buffered_failed(dec);
		ampstream_take_error(why, sizeof(why));
		if (repeat == 1) {
			printf("track %d done: %llu frames = %.3f s in %.2f s wall, failed=%d err=%s\n", ti,
				   frames, (double)frames / rate, wall_s, failed, why);
		} else {
			printf("track %d.%d done: %llu frames = %.3f s in %.2f s wall, failed=%d err=%s\n",
				   round, ti, frames, (double)frames / rate, wall_s, failed, why);
		}
		decoder_close(dec);
		if (failed) {
			any_failed = true;
		}
		long rss_pages = 0, size_pages = 0;
		FILE *sm = fopen("/proc/self/statm", "r");
		if (sm) {
			if (fscanf(sm, "%ld %ld", &size_pages, &rss_pages) != 2) {
				rss_pages = 0;
			}
			fclose(sm);
		}
		printf("mem round %d: rss_kb=%ld\n", round, rss_pages * (sysconf(_SC_PAGESIZE) / 1024));
	}
	}
	ampstream_reset();
	return any_failed ? 1 : 0;
}
