/* Video playback engine. On the Vita: SceAvPlayer (hardware H.264 / AAC), frames uploaded to an
 * SDL NV12 streaming texture, audio pushed to SceAudioOut from its own thread. On desktop: a
 * moving test pattern on a fake clock, so the player's interface can be built and screenshot. */
#pragma once
#include <stdbool.h>

typedef struct SDL_Texture SDL_Texture;
enum { VID_LOADING, VID_PLAYING, VID_ENDED, VID_FAILED };

void vid_global_init(void);
bool vid_open(const char *path, int start_ms, int dur_hint_ms);
void vid_close(void);
void vid_update(void);              /* once per frame: new frame, state, clock */
int  vid_state(void);
bool vid_has_frame(void);
int  vid_pos_ms(void);
int  vid_dur_ms(void);
void vid_pause(bool p);
bool vid_paused(void);
void vid_seek(int ms);
void vid_set_volume(int v);         /* 0..100 */
SDL_Texture *vid_texture(int *w, int *h);

/* Diagnostics: playback variants for the on-device self-test, and a log at <data>/cutscene.log. */
typedef struct {
    int  buffers;          /* decoder output frames */
    bool audio_thread;     /* audio on its own thread to SceAudioOut; false = drained (silent) in vid_update */
    bool kick_jump;        /* JumpToTime(0) once the player turns active, as the grabber does */
    int  mem;              /* VAV_MEM_*: where the decoder's buffers go */
    bool sdl_copy;         /* upload frames with SDL's CPU copy instead of the DMA engine */
} VidKnobs;
extern VidKnobs vid_knobs;
extern bool vid_stats_all;   /* log playback stats every 2.5 s (the self-test); otherwise only when frames drop */
void vid_log(const char *fmt, ...);
int  vid_frames(void);
enum { VAV_MEM_AUTO, VAV_MEM_CDRAM, VAV_MEM_PHYCONT, VAV_MEM_UNCACHED, VAV_MEM_PLAIN };
void vav_mem_mode(int m);
