/* SceAvPlayer helpers (Vita only): a player whose decoded frames live in GPU-mapped memory, and
 * the decoder's real frame layout (H.264 pads frames to 16-line macroblocks, 1080 -> 1088). */
#pragma once
#ifdef __vita__
#include <psp2/avplayer.h>
#include <stdint.h>

/* SceAvPlayerHandle is a pointer into user memory, so it is "negative" as an int; only 0 or an
 * SCE error code (0x80xxxxxx) means failure. */
#define VAV_OK(h) ((h) != 0 && (((unsigned int)(h)) >> 24) != 0x80)

void vav_global_init(void);
SceAvPlayerHandle vav_create(int buffers);
void vav_frame_layout(const void *data, uint32_t w, uint32_t h, uint32_t *pitch, uint32_t *plane_h);
uint64_t vav_duration(SceAvPlayerHandle h);
void vav_log_free(const char *when);
#endif
