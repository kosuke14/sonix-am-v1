#ifndef BADAPPLE_VIDEO_H
#define BADAPPLE_VIDEO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// The packed Bad Apple picture stream: a BAV1 header, an offset table and one
// zlib-compressed 1-bit frame per entry. The file is mapped read-only, so the
// clip costs neither RAM nor flash reads until a frame is actually shown.
typedef struct badapple_video badapple_video_t;

badapple_video_t *badapple_video_open(const char *path);
void badapple_video_close(badapple_video_t *video);

uint32_t badapple_video_width(const badapple_video_t *video);
uint32_t badapple_video_height(const badapple_video_t *video);
uint32_t badapple_video_fps(const badapple_video_t *video);
uint32_t badapple_video_frame_count(const badapple_video_t *video);
size_t badapple_video_frame_bytes(const badapple_video_t *video);

// Inflates one frame into dst (badapple_video_frame_bytes() bytes). Every bit
// is a pixel, MSB first, 1 = white.
bool badapple_video_decode(const badapple_video_t *video, uint32_t frame, uint8_t *dst);

#endif /* BADAPPLE_VIDEO_H */
