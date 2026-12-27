#include "badapple_video.h"

#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "src/system/image/miniz/miniz_tinfl.h"

#define BADAPPLE_MAGIC "BAV1"
#define BADAPPLE_HEADER_SIZE 24
#define BADAPPLE_MAX_DIM 1024
#define BADAPPLE_MAX_FPS 60
#define BADAPPLE_MAX_FRAMES 200000

struct badapple_video {
	int fd;
	uint8_t *map;
	size_t size;
	uint32_t width;
	uint32_t height;
	uint32_t fps;
	uint32_t frames;
	uint32_t stride;
	size_t frame_bytes;
};

static uint32_t read_le32(const uint8_t *p) {
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint32_t frame_offset(const badapple_video_t *v, uint32_t i) {
	return read_le32(v->map + BADAPPLE_HEADER_SIZE + (size_t)i * 4);
}

static void close_video(badapple_video_t *v) {
	if (!v) {
		return;
	}
	if (v->map && v->map != MAP_FAILED) {
		munmap(v->map, v->size);
	}
	if (v->fd >= 0) {
		close(v->fd);
	}
	free(v);
}

badapple_video_t *badapple_video_open(const char *path) {
	if (!path || !path[0]) {
		return NULL;
	}
	int fd = open(path, O_RDONLY);
	if (fd < 0) {
		return NULL;
	}
	struct stat st;
	if (fstat(fd, &st) != 0 || st.st_size < BADAPPLE_HEADER_SIZE) {
		close(fd);
		return NULL;
	}
	size_t size = (size_t)st.st_size;
	uint8_t *map = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
	if (map == MAP_FAILED) {
		close(fd);
		return NULL;
	}
	if (memcmp(map, BADAPPLE_MAGIC, 4) != 0) {
		munmap(map, size);
		close(fd);
		return NULL;
	}

	uint32_t width = read_le32(map + 4);
	uint32_t height = read_le32(map + 8);
	uint32_t fps = read_le32(map + 12);
	uint32_t frames = read_le32(map + 16);
	uint32_t stride = read_le32(map + 20);
	bool bad = width < 8 || height < 1 || width > BADAPPLE_MAX_DIM || height > BADAPPLE_MAX_DIM ||
		   fps < 1 || fps > BADAPPLE_MAX_FPS || frames < 1 || frames > BADAPPLE_MAX_FRAMES ||
		   stride != (width + 7) / 8;
	size_t table = (size_t)(frames + 1) * 4;
	size_t data_start = BADAPPLE_HEADER_SIZE + table;
	size_t frame_bytes = (size_t)stride * height;
	if (!bad && (table / 4 != (size_t)frames + 1 || data_start < BADAPPLE_HEADER_SIZE || size < data_start ||
		     frame_bytes == 0 || frame_bytes > (1u << 20))) {
		bad = true;
	}
	if (bad) {
		munmap(map, size);
		close(fd);
		return NULL;
	}

	badapple_video_t *v = calloc(1, sizeof(*v));
	if (!v) {
		munmap(map, size);
		close(fd);
		return NULL;
	}
	v->fd = fd;
	v->map = map;
	v->size = size;
	v->width = width;
	v->height = height;
	v->fps = fps;
	v->frames = frames;
	v->stride = stride;
	v->frame_bytes = frame_bytes;
	(void)data_start;
	uint32_t prev = data_start;
	for (uint32_t i = 0; i <= frames; i++) {
		uint32_t off = frame_offset(v, i);
		if ((i == 0 && off != data_start) || off < prev || off > size) {
			bad = true;
			break;
		}
		if (i > 0 && off == prev) {
			bad = true;
			break;
		}
		prev = off;
	}
	if (bad) {
		close_video(v);
		return NULL;
	}
	return v;
}

void badapple_video_close(badapple_video_t *video) { close_video(video); }

uint32_t badapple_video_width(const badapple_video_t *video) { return video ? video->width : 0; }
uint32_t badapple_video_height(const badapple_video_t *video) { return video ? video->height : 0; }
uint32_t badapple_video_fps(const badapple_video_t *video) { return video ? video->fps : 0; }
uint32_t badapple_video_frame_count(const badapple_video_t *video) { return video ? video->frames : 0; }
size_t badapple_video_frame_bytes(const badapple_video_t *video) { return video ? video->frame_bytes : 0; }

bool badapple_video_decode(const badapple_video_t *video, uint32_t frame, uint8_t *dst) {
	if (!video || !dst || frame >= video->frames) {
		return false;
	}
	uint32_t start = frame_offset(video, frame);
	uint32_t end = frame_offset(video, frame + 1);
	if (end <= start || end > video->size) {
		return false;
	}
	size_t got = tinfl_decompress_mem_to_mem(dst, video->frame_bytes, video->map + start, end - start,
						 TINFL_FLAG_PARSE_ZLIB_HEADER |
							 TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF);
	return got == video->frame_bytes;
}
