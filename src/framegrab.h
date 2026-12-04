/* Fast thumbnail frames straight from an MP4's keyframe (see framegrab.c). */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define FG_AUS 1                         /* only the keyframe is fed (see feed() in framegrab.c) */
#define FG_MAX_ES (2u * 1024 * 1024)   /* stream buffer: a keyframe can use half of it */

#define FG_HEVC "HEVC"   /* fg_locate's reason for an H.265 video, which nothing here can decode */

typedef struct {
    int fd;                              /* open until fg_free (0 = none) */
    uint8_t ps[1024];                    /* SPS/PPS with start codes */
    size_t ps_len;
    int nls;                             /* NAL length-prefix size */
    uint64_t au_pos[FG_AUS];
    uint32_t au_size[FG_AUS];
    int n_au;
    int w, h, refs;
    uint32_t sample;                     /* the keyframe's index, for the log */
    uint32_t target_ms;                  /* where it aimed: 10% in, at most 2:00 */
    uint32_t moov_kb;
} FgKey;

/* The keyframe at or before 10% in (at most 2:00). false, with a reason in why, if the file
 * isn't an MP4 with an H.264 track this can read. */
bool fg_locate(const char *path, FgKey *out, char *why, size_t wn);
/* Access unit i as Annex B (the keyframe gets the SPS/PPS in front); 0 on failure. */
size_t fg_au(FgKey *k, int i, uint8_t *dst, size_t cap);
void fg_free(FgKey *k);
#ifdef __vita__
typedef struct { bool opened, restarted, exact; int aus, outs, max_outs, open_ms, restart_ms; } FgStats;
/* Decodes it on the hardware decoder to ow x oh RGBA (16:9 crop). */
uint8_t *fg_decode(FgKey *k, int ow, int oh, FgStats *st, char *why, size_t wn);
/* Frees the decoder kept between grabs: before anything else uses the video decoder. */
void fg_release(void);
#endif
