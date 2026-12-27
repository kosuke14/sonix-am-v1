/* The packed Bad Apple picture stream: header validation, every frame in the
 * shipped clip inflating to one bitmap, and a few known frames matching the
 * bytes the packer produced. No ALSA, framebuffer or LVGL needed. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "src/system/video/badapple_video.h"

static uint32_t crc32(const uint8_t *data, size_t n) {
	uint32_t crc = 0xFFFFFFFFu;
	for (size_t i = 0; i < n; i++) {
		crc ^= data[i];
		for (int b = 0; b < 8; b++) {
			crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
		}
	}
	return ~crc;
}

static bool write_file(const char *path, const void *data, size_t n) {
	FILE *f = fopen(path, "wb");
	if (!f) return false;
	bool ok = fwrite(data, 1, n, f) == n;
	fclose(f);
	return ok;
}

int main(int argc, char **argv) {
	assert(argc == 2);
	badapple_video_t *v = badapple_video_open(argv[1]);
	assert(v);
	assert(badapple_video_width(v) == 320);
	assert(badapple_video_height(v) == 240);
	assert(badapple_video_fps(v) == 20);
	assert(badapple_video_frame_count(v) == 4381);
	assert(badapple_video_frame_bytes(v) == 9600);

	uint8_t *frame = malloc(badapple_video_frame_bytes(v));
	assert(frame);
	assert(!badapple_video_decode(v, badapple_video_frame_count(v), frame));
	assert(!badapple_video_decode(v, 0, NULL));
	uint32_t frames = badapple_video_frame_count(v);
	for (uint32_t i = 0; i < frames; i++) {
		assert(badapple_video_decode(v, i, frame));
		if (i == 0) assert(crc32(frame, 9600) == 0x519a8031u);
		if (i == 1000) assert(crc32(frame, 9600) == 0xea25fa77u);
		if (i == frames - 1) assert(crc32(frame, 9600) == 0x519a8031u);
	}
	free(frame);
	badapple_video_close(v);
	badapple_video_close(NULL);

	char dir[] = "/tmp/sonix-badapple-test-XXXXXX";
	assert(mkdtemp(dir));
	char bad[256];
	snprintf(bad, sizeof(bad), "%s/bad.bv", dir);
	assert(write_file(bad, "NOPE", 4));
	assert(!badapple_video_open(bad));
	assert(!badapple_video_open(NULL));
	assert(!badapple_video_open(""));
	unlink(bad);
	rmdir(dir);
	printf("PASS badapple video: 4381 frames, header/index checks and corrupt-file rejection\n");
	return 0;
}
