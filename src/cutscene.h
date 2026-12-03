/* Cutscene - a video player for the PS Vita, built on Astro.
 * Shared state and the pieces each screen needs from the others. */
#pragma once
#include "mc.h"

#ifndef CUTSCENE_VERSION
#define CUTSCENE_VERSION "dev"   /* set by CMakeLists.txt (APP_VERSION) */
#endif
extern const char *const CUTSCENE_EXTS[];

/* ================================================================== settings */
enum { ASPECT_FIT, ASPECT_FILL, ASPECT_STRETCH, ASPECT_16_9, ASPECT_4_3, ASPECT_ORIGINAL, ASPECT_COUNT };
typedef struct Settings {
    int view;                 /* McView */
    int chosen;               /* first-run choice made */
    char root[MC_PATH];       /* library folder */
    int resume, autoplay, skip, double_tap, gestures;
    int aspect, volume;       /* volume 0..100 */
    int mode, accent, reduce_motion, clock12;
} Settings;
extern Settings S;
void settings_load(void);
void settings_save(void);
void settings_apply(void);    /* theme, motion, clock */
const char *aspect_name(int a);

/* ================================================================== library */
typedef struct Video {
    char *path, *title, *dir;
    const char *dir_name;     /* points into dir */
    long long size, mtime;
    int dur_ms;
    int coll;                 /* collection (folder) index */
} Video;
typedef struct Coll { char *dir; const char *name; int *items; int n; long long newest; } Coll;
typedef struct Lib {
    Video *v; int n;
    Coll *c; int nc;
    int *recent;              /* video indices, newest file first */
} Lib;
extern Lib L;

void lib_init(void);
void lib_scan(void);          /* starts a background rescan of S.root */
bool lib_poll(void);          /* main thread: adopts a finished scan; true when it changed */
bool lib_scanning(int *found);
int  lib_find(const char *path);
/* The next video after `path` in the same folder (natural order), or false. */
bool lib_next_in_folder(const char *path, char *out, size_t n);
bool lib_prev_in_folder(const char *path, char *out, size_t n);
void video_title(const char *path, char *out, size_t n);   /* library title or a tidy file name */

/* ================================================================== history */
typedef struct Hist { char path[MC_PATH]; int pos_ms, dur_ms; bool watched; long long last; } Hist;
Hist *hist_get(const char *path);              /* NULL if never played */
void  hist_update(const char *path, int pos_ms, int dur_ms);
void  hist_set_watched(const char *path, bool watched, int dur_ms);
void  hist_save(void);
void  hist_load(void);
float hist_progress(const char *path);         /* 0..1 resume point; 0 when unplayed or watched */
bool  hist_watched(const char *path);
/* Videos in progress, most recently played first. Returns how many (≤ max). */
int   hist_continue(int *out, int max);

/* ================================================================== thumbnails (mc_art keys) */
/* "t:<video>" a video's thumbnail; "f:<dir>\x1f<video>" a folder's poster (see thumbs.c).
 * Both are COVER_W x COVER_H with the corners baked in. */
#define COVER_W 200.0f
#define COVER_H 112.0f
void thumbs_init(void);
void thumbs_prefetch(void);                 /* after the library changes: grab missing frames in the background */
void thumbs_release_decoder(void);          /* before playback: the grabber keeps a video decoder open */
void thumbs_shown(const char *key);         /* a tile's art just appeared (for the timing log) */
void thumb_key(char *out, size_t n, char kind, const char *path);

/* ================================================================== screens */
typedef enum { SC_FIRST, SC_BROWSE, SC_SETTINGS, SC_PICKER, SC_PLAYER } Screen;
void go(Screen s);
Screen current_screen(void);

void browse_enter(void);
void browse_frame(void);
void browse_library_changed(void);
void browse_reveal(const char *path);   /* folders view: open the file's folder, focus it */
void browse_root_changed(void);         /* the library folder moved */

void settings_enter(void);
void settings_frame(void);
void picker_enter(void);
void picker_frame(void);

/* Starts playback (returns to the browse screen after). from_start ignores the resume point. */
void player_start(const char *path, bool from_start);
void player_frame(void);

/* Status line under a title: "Folder · 42 min · 12 min left". */
void video_meta(int vi, char *out, size_t n);
void fmt_minutes(int ms, char *out, size_t n);
