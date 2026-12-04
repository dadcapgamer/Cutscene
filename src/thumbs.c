/* Thumbnails for the art cache (runs on mc_art's worker threads). Keys:
 *   "t:<video>"           a video's thumbnail
 *   "f:<dir>\x1f<video>"  a folder's poster: poster / folder / cover image in <dir>, else <video>'s
 *                         thumbnail (the first video inside, in natural order)
 * For each video, the first that exists wins:
 *   1. an image beside it: <name>.jpg / .png, or poster / folder / cover .jpg / .png in its folder
 *   2. the cover art inside the MP4 (covr)
 *   3. Vita only: a frame from ~10% in (capped at two minutes), grabbed with a second
 *      SceAvPlayer and cached in thumbs/<hash>.rgba
 * Each comes out at its exact display size with the corner radius baked in (GXM can't mask). */
#include "cutscene.h"
#include "video.h"
#include "vav.h"
#include "framegrab.h"
#include <SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

/* Log lines from the grab path go to memory and are written in one go when nothing on screen is
 * waiting (vid_log opens the file per line: tens of ms each on a memory card). */
static char g_tlog[8192];
static size_t g_tlog_n;
static SDL_mutex *g_time_mu;
static void tlog(const char *fmt, ...) {
    if (!g_time_mu) return;
    va_list ap;
    va_start(ap, fmt);
    SDL_LockMutex(g_time_mu);
    if (g_tlog_n < sizeof g_tlog - 256) {
        int n = vsnprintf(g_tlog + g_tlog_n, sizeof g_tlog - g_tlog_n - 1, fmt, ap);
        if (n > 0) { g_tlog_n += (size_t)n < sizeof g_tlog - g_tlog_n - 2 ? (size_t)n : sizeof g_tlog - g_tlog_n - 2; g_tlog[g_tlog_n++] = '\n'; g_tlog[g_tlog_n] = 0; }
    }
    SDL_UnlockMutex(g_time_mu);
    va_end(ap);
}

static SDL_mutex *g_grab_mu;
static SDL_mutex *g_tile_mu;   /* two workers may finish the same tile: one writer at a time */   /* one decoder at a time: two workers may both want a frame */

#define GRAB_W 256
#define GRAB_H 144

/* Which image names exist in a folder, from one listing: probing a dozen possible names with
 * fopen costs a card lookup each, and most videos have none. The last few folders are kept. */
#define DIRS 4
static struct { char path[MC_PATH]; McDir d; uint32_t used; } g_dirs[DIRS];
static uint32_t g_dir_tick;
static SDL_mutex *g_dir_mu;

static bool dir_has(const char *dir, const char *name) {
    static const char *const IMG[] = { "jpg", "jpeg", "png", NULL };
    SDL_LockMutex(g_dir_mu);
    int at = -1, lru = 0;
    for (int i = 0; i < DIRS; i++) {
        if (g_dirs[i].path[0] && !strcmp(g_dirs[i].path, dir)) at = i;
        if (g_dirs[i].used < g_dirs[lru].used) lru = i;
    }
    if (at < 0) {
        at = lru;
        mc_dir_free(&g_dirs[at].d);
        memset(&g_dirs[at].d, 0, sizeof g_dirs[at].d);
        mc_dir_read(dir, &g_dirs[at].d, IMG, false);
        snprintf(g_dirs[at].path, sizeof g_dirs[at].path, "%s", dir);
    }
    g_dirs[at].used = ++g_dir_tick;
    bool has = false;
    for (int i = 0; i < g_dirs[at].d.n && !has; i++)
        if (!g_dirs[at].d.e[i].dir && !mc_strcasecmp(g_dirs[at].d.e[i].name, name)) has = true;
    SDL_UnlockMutex(g_dir_mu);
    return has;
}
static void dirs_forget(void) {
    SDL_LockMutex(g_dir_mu);
    for (int i = 0; i < DIRS; i++) { mc_dir_free(&g_dirs[i].d); memset(&g_dirs[i], 0, sizeof g_dirs[i]); }
    SDL_UnlockMutex(g_dir_mu);
}
/* Loads dir/name if the listing has it. */
static uint8_t *img_in(const char *dir, const char *name, int *w, int *h) {
    if (!dir_has(dir, name)) return NULL;
    char p[MC_PATH];
    mc_path_join(p, sizeof p, dir, name);
    return as_rgba_load(p, 1024, w, h);
}

void thumb_key(char *out, size_t n, char kind, const char *path) { snprintf(out, n, "%c:%s", kind, path); }

static const char *const FOLDER_ART[] = { "poster.jpg", "poster.png", "folder.jpg", "folder.png", "cover.jpg", "cover.png", "fanart.jpg" };

static uint8_t *sidecar(const char *path, int *w, int *h) {
    char dir[MC_PATH], base[MC_PATH], n[MC_PATH];
    mc_dirname(path, dir, sizeof dir);
    const char *slash = strrchr(path, '/');
    snprintf(base, sizeof base, "%s", slash ? slash + 1 : path);
    char *dot = strrchr(base, '.');
    if (dot) *dot = 0;
    static const char *const EXT[] = { ".jpg", ".jpeg", ".png", "-thumb.jpg", "-poster.jpg" };
    for (size_t i = 0; i < AS_LEN(EXT); i++) {
        snprintf(n, sizeof n, "%s%s", base, EXT[i]);
        uint8_t *px = img_in(dir, n, w, h);
        if (px) return px;
    }
    for (size_t i = 0; i < AS_LEN(FOLDER_ART); i++) {
        uint8_t *px = img_in(dir, FOLDER_ART[i], w, h);
        if (px) return px;
    }
    return NULL;
}

static uint8_t *folder_poster(const char *dir, int *w, int *h) {
    for (size_t i = 0; i < AS_LEN(FOLDER_ART); i++) {
        uint8_t *px = img_in(dir, FOLDER_ART[i], w, h);
        if (px) return px;
    }
    return NULL;
}

static uint8_t *embedded(const char *path, int *w, int *h) {
    McTags t;
    if (!mc_tags_read(path, &t) || t.art_len <= 0) return NULL;
    uint8_t *bytes = mc_tags_art(path, t.art_off, t.art_len);
    if (!bytes) return NULL;
    uint8_t *px = as_rgba_load_mem(bytes, (size_t)t.art_len, 1024, w, h);
    free(bytes);
    return px;
}

#ifdef __vita__
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>

static inline uint8_t clamp8(int v) { return v < 0 ? 0 : v > 255 ? 255 : (uint8_t)v; }

/* NV12 (padded) -> RGBA at GRAB_W x GRAB_H, cropped to 16:9. */
static uint8_t *nv12_to_rgba(const uint8_t *src, int sw, int sh, uint32_t pitch, uint32_t plane_h) {
    size_t ysz = (size_t)pitch * plane_h;
    uint8_t *copy = malloc(ysz + ysz / 2), *out = malloc(GRAB_W * GRAB_H * 4);
    if (!copy || !out) { free(copy); free(out); return NULL; }
    memcpy(copy, src, ysz + ysz / 2);   /* one sequential read out of uncached memory */
    const uint8_t *Y = copy, *UV = copy + ysz;
    /* HD is BT.709, SD BT.601 (the same choice the player makes) */
    bool hd = sh > 576;
    int rv = hd ? 459 : 409, gu = hd ? 55 : 100, gv = hd ? 136 : 208, bu = hd ? 541 : 516;
    float ta = (float)GRAB_W / GRAB_H, cx = 0, cy = 0, cw = (float)sw, ch = (float)sh;
    if (sw / (float)sh > ta) { cw = sh * ta; cx = (sw - cw) / 2; } else { ch = sw / ta; cy = (sh - ch) / 2; }
    for (int y = 0; y < GRAB_H; y++) {
        int iy = AS_CLAMP((int)(cy + (y + 0.5f) * ch / GRAB_H), 0, sh - 1);
        for (int x = 0; x < GRAB_W; x++) {
            int ix = AS_CLAMP((int)(cx + (x + 0.5f) * cw / GRAB_W), 0, sw - 1);
            int yy = (Y[iy * pitch + ix] - 16) * 298;
            const uint8_t *c = UV + (iy >> 1) * pitch + (ix & ~1);
            int u = c[0] - 128, v = c[1] - 128;
            uint8_t *o = out + (y * GRAB_W + x) * 4;
            o[0] = clamp8((yy + rv * v + 128) >> 8);
            o[1] = clamp8((yy - gu * u - gv * v + 128) >> 8);
            o[2] = clamp8((yy + bu * u + 128) >> 8);
            o[3] = 255;
        }
    }
    free(copy);
    return out;
}

static void drain_audio(SceAvPlayerHandle h) {
    for (int i = 0; i < 8; i++) {
        SceAvPlayerFrameInfo a;
        memset(&a, 0, sizeof a);
        if (!sceAvPlayerGetAudioData(h, &a)) break;
    }
}

static uint8_t *grab(const char *path) {
    SceAvPlayerHandle h = vav_create(2);
    if (!VAV_OK(h)) return NULL;
    uint8_t *out = NULL;
    if (sceAvPlayerAddSource(h, path) < 0) goto done;
    uint64_t t0 = sceKernelGetProcessTimeWide();
    while (!sceAvPlayerIsActive(h)) {
        if (sceKernelGetProcessTimeWide() - t0 > 6000000 || mc_art_paused()) goto done;
        sceKernelDelayThread(10000);
    }
    uint64_t dur = 0;
    while (!(dur = vav_duration(h)) && sceKernelGetProcessTimeWide() - t0 < 1500000 && !mc_art_paused()) { drain_audio(h); sceKernelDelayThread(10000); }
    uint64_t target = dur ? dur / 10 : 5000;
    if (target > 120000) target = 120000;
    /* The decoder ignores a jump made before it has shown its first frame, so: take the first
     * frame, jump, then take the first frame from past the jump. (It hands frames out in real
     * time, so decoding up to the exact target would cost up to a keyframe interval.) */
    bool jumped = target < 4000, got = false;
    uint32_t first_ms = 0;
    SceAvPlayerFrameInfo f, last;
    while (sceKernelGetProcessTimeWide() - t0 < 8000000 && sceAvPlayerIsActive(h) && !mc_art_paused()) {
        drain_audio(h);
        memset(&f, 0, sizeof f);
        if (sceAvPlayerGetVideoData(h, &f) && f.pData) {
            last = f;
            got = true;
            if (jumped && (target < 4000 || f.timeStamp * 2 >= target)) break;
            if (!jumped) {
                first_ms = (uint32_t)((sceKernelGetProcessTimeWide() - t0) / 1000);
                sceAvPlayerJumpToTime(h, target);
                jumped = true;
            }
        } else sceKernelDelayThread(5000);
    }
    if (got) vid_log("  grab: first frame %u ms, used ts %u of target %u", first_ms, (unsigned)last.timeStamp, (unsigned)target);
    if (got) {
        sceAvPlayerPause(h);
        uint32_t w = last.details.video.width, hh = last.details.video.height, pitch, plane;
        if (w && hh) {
            vav_frame_layout(last.pData, w, hh, &pitch, &plane);
            out = nv12_to_rgba(last.pData, (int)w, (int)hh, pitch, plane);
        }
    }
done:
    sceAvPlayerStop(h);
    sceAvPlayerClose(h);
    return out;
}

#else
/* Desktop has no decoder: with CUTSCENE_FAKE_GRAB=<ms> set, a "grab" takes that long and
 * returns a pattern, so the background pass and fill-in can be exercised here. */
static uint8_t *grab(const char *path) {
    const char *e = getenv("CUTSCENE_FAKE_GRAB");
    if (!e) return NULL;
    SDL_Delay((Uint32)atoi(e));
    uint8_t *out = malloc(GRAB_W * GRAB_H * 4);
    if (!out) return NULL;
    uint32_t hh = mc_hash(path);
    for (int i = 0; i < GRAB_W * GRAB_H; i++) {
        out[i * 4] = (uint8_t)(hh >> 16) ^ (uint8_t)(i % GRAB_W); out[i * 4 + 1] = (uint8_t)(hh >> 8);
        out[i * 4 + 2] = (uint8_t)hh ^ (uint8_t)(i / GRAB_W); out[i * 4 + 3] = 255;
    }
    return out;
}
#endif

#ifdef __vita__
/* ---- the next video's keyframe is found (file opened, index read: ~55 ms on a memory card) on
 * a helper thread while the current one decodes */
static struct {
    SDL_mutex *mu;
    SDL_cond *cv;
    char want[MC_PATH], doing[MC_PATH], have[MC_PATH];
    bool ok;
    FgKey k;
    char why[64];
} PF;

static int pf_thread(void *u) {
    (void)u;
    mc_thread_background_on(1);
    SDL_LockMutex(PF.mu);
    for (;;) {
        while (!PF.want[0]) SDL_CondWait(PF.cv, PF.mu);
        char path[MC_PATH];
        snprintf(path, sizeof path, "%s", PF.want);
        snprintf(PF.doing, sizeof PF.doing, "%s", path);
        PF.want[0] = 0;
        SDL_UnlockMutex(PF.mu);
        FgKey k;
        char why[64] = "";
        bool ok = fg_locate(path, &k, why, sizeof why);
        SDL_LockMutex(PF.mu);
        if (PF.have[0] && PF.ok) fg_free(&PF.k);   /* one nobody came for */
        PF.k = k; PF.ok = ok;
        snprintf(PF.why, sizeof PF.why, "%s", why);
        snprintf(PF.have, sizeof PF.have, "%s", path);
        PF.doing[0] = 0;
        SDL_CondBroadcast(PF.cv);
    }
    return 0;
}

static void pf_ask(const char *path) {
    if (!PF.mu) return;
    SDL_LockMutex(PF.mu);
    if (strcmp(PF.have, path) && strcmp(PF.doing, path)) {
        snprintf(PF.want, sizeof PF.want, "%s", path);
        SDL_CondBroadcast(PF.cv);
    }
    SDL_UnlockMutex(PF.mu);
}

/* 1: found ahead (k filled); -1: found to fail (why); 0: not looked for, do it here */
static int pf_take(const char *path, FgKey *k, char *why, size_t wn) {
    if (!PF.mu) return 0;
    SDL_LockMutex(PF.mu);
    if (!strcmp(PF.want, path)) PF.want[0] = 0;   /* not started yet: quicker to do it here */
    while (!strcmp(PF.doing, path)) SDL_CondWait(PF.cv, PF.mu);
    int r = 0;
    if (!strcmp(PF.have, path)) {
        r = PF.ok ? 1 : -1;
        if (PF.ok) *k = PF.k; else snprintf(why, wn, "%s", PF.why);
        memset(&PF.k, 0, sizeof PF.k);
        PF.have[0] = 0;
        PF.ok = false;
    }
    SDL_UnlockMutex(PF.mu);
    return r;
}

static bool next_grab(char *out, size_t n);
#endif

/* A frame from the video. Not cached on its own: the finished tile is (see tile()). */
static uint8_t *frame_thumb(const char *path, int *w, int *h, bool *defer) {
    if (defer) { *defer = true; return NULL; }   /* only the background pass grabs */
    uint32_t t0 = SDL_GetTicks();
    SDL_LockMutex(g_grab_mu);
    uint8_t *px = NULL;
#ifdef __vita__
    {   /* fast: decode the keyframe directly; else the full player */
        FgKey k;
        char why[64] = "";
        bool too_big = false;
        int pr = pf_take(path, &k, why, sizeof why);
        bool found = pr == 1 || (pr == 0 && fg_locate(path, &k, why, sizeof why));
        char nx[MC_PATH];
        if (next_grab(nx, sizeof nx) && strcmp(nx, path)) pf_ask(nx);   /* while this one decodes */
        if (!found && !strcmp(why, FG_HEVC)) {
            too_big = true;   /* the player can't decode it either: don't spend seconds trying */
        } else if (found && (k.w > 1280 || k.h > 720)) {
            /* past what the decoder takes while the interface runs: the player can't either */
            snprintf(why, sizeof why, "%dx%d is over 720p", k.w, k.h);
            fg_free(&k);
            too_big = true;
        } else if (!why[0]) {
            uint32_t t1 = SDL_GetTicks();
            FgStats st;
            px = fg_decode(&k, GRAB_W, GRAB_H, &st, why, sizeof why);
            char rs[40] = "", op[40] = "";
            if (st.restarted) snprintf(rs, sizeof rs, ", restarted decoder in %d ms", st.restart_ms);
            if (st.opened) snprintf(op, sizeof op, ", opened %sdecoder in %d ms", st.exact ? "exact-size " : "", st.open_ms);
            if (px) tlog("  fast grab: %dx%d refs %d, keyframe %u for %u ms, index read %u KB: find %u ms, decode %u ms (%d step%s, %d out, up to %d a call%s%s)",
                            k.w, k.h, k.refs, (unsigned)k.sample, (unsigned)k.target_ms, (unsigned)k.moov_kb,
                            (unsigned)(t1 - t0), (unsigned)(SDL_GetTicks() - t1), st.aus, st.aus == 1 ? "" : "s", st.outs, st.max_outs,
                            rs, op);
            fg_free(&k);
        }
        if (too_big) tlog("  no frame grab: %s", why);
        else if (!px) { tlog("  fast grab failed (%s), using the player", why); fg_release(); }
        if (too_big) { SDL_UnlockMutex(g_grab_mu); return NULL; }
    }
#endif
    if (!px) px = grab(path);
    SDL_UnlockMutex(g_grab_mu);
    unsigned ms = (unsigned)(SDL_GetTicks() - t0);
    if (!px) {
        if (!mc_art_paused()) tlog("thumb: grab failed (%u ms) for %s", ms, path);
        return NULL;
    }
    tlog("thumb: grabbed in %u ms: %s", ms, path);
    *w = GRAB_W; *h = GRAB_H;
    return px;
}

/* Videos the loader already found with no image beside them and no art inside: the background
 * pass goes straight to the grab instead of opening and parsing the file again. */
static uint32_t g_bare[64];
static int g_bare_at;

static bool bare(const char *path, bool set) {
    uint32_t hh = mc_hash(path) | 1;
    bool found = false;
    SDL_LockMutex(g_tile_mu);
    for (int i = 0; i < 64 && !found; i++) found = g_bare[i] == hh;
    if (set && !found) { g_bare[g_bare_at] = hh; g_bare_at = (g_bare_at + 1) % 64; }
    SDL_UnlockMutex(g_tile_mu);
    return found;
}

static uint32_t g_art_ms;   /* time the last video_art spent on side images and tags (log) */

static uint8_t *video_art(const char *path, int *w, int *h, bool *defer) {
    uint8_t *src = NULL;
    uint32_t t0 = SDL_GetTicks();
    if (defer || !bare(path, false)) {
        src = sidecar(path, w, h);
        if (!src) src = embedded(path, w, h);
        if (!src && defer) bare(path, true);
    }
    g_art_ms = SDL_GetTicks() - t0;
    if (!src) src = frame_thumb(path, w, h, defer);
    return src;
}

/* ------------------------------------------------------------------ tile cache
 * Every finished tile (any source, already resized with corners baked) is kept in
 * thumbs/<hash>.tile, stamped with the video's size and date (and the folder's date for a
 * poster), so later launches read one small file per tile instead of decoding JPEGs, parsing
 * MP4s or grabbing frames again. */
#define TILE_W ((int)COVER_W)
#define TILE_H ((int)COVER_H)
#define TILE_BYTES ((size_t)TILE_W * TILE_H * 4)

static void tile_file(const char *key, char *out, size_t n) {
    char name[48];
    snprintf(name, sizeof name, "thumbs/%08x.tile", (unsigned)mc_hash(key));
    mc_data_path(out, n, name);
}

/* Stamps already worked out this session (each costs a stat on the memory card, and a tile's
 * key comes through here several times); forgotten when the library is scanned again. */
#define STAMPS 128
static struct { uint32_t key, stamp; } g_stamps[STAMPS];
static int g_stamps_at;
static SDL_mutex *g_stamp_mu;

static void stamps_forget(void) {
    if (g_stamp_mu) SDL_LockMutex(g_stamp_mu);
    memset(g_stamps, 0, sizeof g_stamps);
    if (g_stamp_mu) SDL_UnlockMutex(g_stamp_mu);
}

static uint32_t stamp_work(const char *key);

static uint32_t stamp_of(const char *key) {
    uint32_t kh = mc_hash(key) | 1, st = 0;
    if (g_stamp_mu) SDL_LockMutex(g_stamp_mu);
    for (int i = 0; i < STAMPS && !st; i++) if (g_stamps[i].key == kh) st = g_stamps[i].stamp;
    if (g_stamp_mu) SDL_UnlockMutex(g_stamp_mu);
    if (st) return st;
    st = stamp_work(key);
    if (g_stamp_mu) SDL_LockMutex(g_stamp_mu);
    g_stamps[g_stamps_at].key = kh; g_stamps[g_stamps_at].stamp = st;
    g_stamps_at = (g_stamps_at + 1) % STAMPS;
    if (g_stamp_mu) SDL_UnlockMutex(g_stamp_mu);
    return st;
}

static uint32_t stamp_work(const char *key) {
    char b[64];
    uint32_t h = 2166136261u;
    const char *video = key + 2;
    if (key[0] == 'f') {
        const char *sep = strchr(key + 2, '\x1f');
        if (!sep) return 0;
        char dir[MC_PATH];
        snprintf(dir, sizeof dir, "%.*s", (int)(sep - (key + 2)), key + 2);
        snprintf(b, sizeof b, "%lld", mc_file_mtime(dir));
        h ^= mc_hash(b);
        video = sep + 1;
    }
    long long size, mtime;
    mc_file_info(video, &size, &mtime);
    snprintf(b, sizeof b, "%lld/%lld/v16", size, mtime);
    return (h ^ mc_hash(b)) * 16777619u;
}

/* 0 = no tile, 1 = tile (pixels in *out if out), 2 = known to have no art */
static int tile_read(const char *key, uint32_t stamp, uint8_t **out) {
    char p[MC_PATH];
    tile_file(key, p, sizeof p);
    if (!out) {   /* just whether it's there: the header and the size, not 90 KB */
        uint8_t h[12];
        FILE *f = fopen(p, "rb");
        if (!f) return 0;
        bool hdr = fread(h, 1, 12, f) == 12;
        long n = hdr && fseek(f, 0, SEEK_END) == 0 ? ftell(f) : -1;
        fclose(f);
        uint32_t st = hdr ? (uint32_t)h[8] | (uint32_t)h[9] << 8 | (uint32_t)h[10] << 16 | (uint32_t)h[11] << 24 : 0;
        if (!hdr || st != stamp) return 0;
        if (!memcmp(h, "RTL1", 4) && n == (long)(12 + TILE_BYTES)) return 1;
        return !memcmp(h, "RTL0", 4) ? 2 : 0;
    }
    size_t len = 0;
    uint8_t *b = (uint8_t *)mc_read_file(p, &len, 512 * 1024);
    if (!b) return 0;
    int r = 0;
    uint32_t st = len >= 12 ? (uint32_t)b[8] | (uint32_t)b[9] << 8 | (uint32_t)b[10] << 16 | (uint32_t)b[11] << 24 : 0;
    if (len >= 12 && st == stamp) {
        if (!memcmp(b, "RTL1", 4) && len == 12 + TILE_BYTES && b[4] == (TILE_W & 255) && b[6] == (TILE_H & 255)) {
            r = 1;
            if (out) { *out = malloc(TILE_BYTES); if (*out) memcpy(*out, b + 12, TILE_BYTES); else r = 0; }
        } else if (!memcmp(b, "RTL0", 4)) r = 2;
    }
    free(b);
    return r;
}

static void tile_write(const char *key, uint32_t stamp, const uint8_t *px) {
    char p[MC_PATH];
    tile_file(key, p, sizeof p);
    size_t n = 12 + (px ? TILE_BYTES : 0);
    uint8_t *f = malloc(n);
    if (!f) return;
    memcpy(f, px ? "RTL1" : "RTL0", 4);
    f[4] = TILE_W & 255; f[5] = TILE_W >> 8; f[6] = TILE_H & 255; f[7] = TILE_H >> 8;
    f[8] = stamp & 255; f[9] = (stamp >> 8) & 255; f[10] = (stamp >> 16) & 255; f[11] = stamp >> 24;
    if (px) memcpy(f + 12, px, TILE_BYTES);
    SDL_LockMutex(g_tile_mu);
    mc_write_file(p, f, n);
    SDL_UnlockMutex(g_tile_mu);
    free(f);
}

static uint8_t *tile(const char *key, int *ow, int *oh, bool *defer, bool later, bool fresh);

static uint8_t *build(const char *key, int *ow, int *oh, bool *defer) {
    int w = 0, h = 0;
    uint8_t *src = NULL;
    if (key[0] == 'f') {
        char dir[MC_PATH];
        const char *sep = strchr(key + 2, '\x1f');
        if (!sep) return NULL;
        snprintf(dir, sizeof dir, "%.*s", (int)(sep - (key + 2)), key + 2);
        src = folder_poster(dir, &w, &h);
        if (!src) {
            /* no poster: the first video's own tile, made once for both (and kept in memory so
             * the video's tile, a moment later, doesn't grab the same frame again) */
            char tk[MC_PATH + 2];
            thumb_key(tk, sizeof tk, 't', sep + 1);
            uint8_t *t = tile(tk, ow, oh, defer, true, false);
            if (t) mc_art_put(tk, t, *ow, *oh);   /* the video's tile too, if it's waiting */
            return t;
        }
    } else src = video_art(key + 2, &w, &h, defer);
    if (!src) return NULL;
    const int dw = (int)COVER_W, dh = (int)COVER_H;
    uint8_t *out = as_rgba_resize(src, w, h, dw, dh, true);
    free(src);
    if (!out) return NULL;
    as_rgba_round_corners(out, dw, dh, AS_R_MD);
    *ow = dw; *oh = dh;
    return out;
}

static void urgent_push(const char *key);

/* The finished tile for key: from the tile cache, else built (and cached). With defer set, a
 * video that still needs a frame grabbed isn't grabbed here: *defer comes back true. */
/* Tiles built while tiles on screen are still waiting aren't written yet (~70 ms each on a
 * memory card): they're shown from memory, kept here, and saved once the screen is served. */
#define PENDING 48
static struct { char key[MC_PATH + 2]; uint32_t stamp; uint8_t *px; } g_pend[PENDING];
static int g_pend_n;

static uint8_t *pending_get(const char *key, uint32_t stamp) {
    uint8_t *px = NULL;
    SDL_LockMutex(g_tile_mu);
    for (int i = 0; i < g_pend_n && !px; i++)
        if (g_pend[i].stamp == stamp && !strcmp(g_pend[i].key, key) && (px = malloc(TILE_BYTES))) memcpy(px, g_pend[i].px, TILE_BYTES);
    SDL_UnlockMutex(g_tile_mu);
    return px;
}

static void pending_flush(void) {
    for (;;) {
        SDL_LockMutex(g_tile_mu);
        if (!g_pend_n) { SDL_UnlockMutex(g_tile_mu); return; }
        uint32_t stamp = g_pend[0].stamp;
        uint8_t *px = g_pend[0].px;
        char key[MC_PATH + 2];
        snprintf(key, sizeof key, "%s", g_pend[0].key);
        SDL_UnlockMutex(g_tile_mu);
        tile_write(key, stamp, px);   /* written before it leaves the list, so a reader always finds it */
        SDL_LockMutex(g_tile_mu);
        free(g_pend[0].px);
        memmove(g_pend, g_pend + 1, sizeof g_pend[0] * (size_t)(--g_pend_n));
        SDL_UnlockMutex(g_tile_mu);
    }
}

/* The finished tile for key: from the tile cache, else built (and cached). With defer set, a
 * video that still needs a frame grabbed isn't grabbed here: *defer comes back true. With later
 * set, a built tile is saved later (pending_flush) instead of now. */
static uint8_t *tile(const char *key, int *ow, int *oh, bool *defer, bool later, bool fresh) {
    uint32_t stamp = stamp_of(key);
    uint8_t *px = pending_get(key, stamp);
    if (px) { *ow = TILE_W; *oh = TILE_H; return px; }
    /* (a key on screen that's waiting for a grab was just looked for by the loader: no file) */
    int r = fresh ? 0 : tile_read(key, stamp, &px);
    if (r == 1) { *ow = TILE_W; *oh = TILE_H; return px; }
    if (r == 2) return NULL;
    uint32_t t0 = SDL_GetTicks();
    px = build(key, ow, oh, defer);
    if (defer && *defer) return NULL;
    /* a grab cut short by playback isn't "no art": leave it uncached so it's tried again */
    if (px && *ow == TILE_W && *oh == TILE_H) {
        bool queued = false;
        if (later) {
            SDL_LockMutex(g_tile_mu);
            if (g_pend_n < PENDING && (g_pend[g_pend_n].px = malloc(TILE_BYTES))) {
                memcpy(g_pend[g_pend_n].px, px, TILE_BYTES);
                snprintf(g_pend[g_pend_n].key, sizeof g_pend[0].key, "%s", key);
                g_pend[g_pend_n].stamp = stamp;
                g_pend_n++;
                queued = true;
            }
            SDL_UnlockMutex(g_tile_mu);
        }
        if (!queued) tile_write(key, stamp, px);
    } else if (!px && !mc_art_paused()) tile_write(key, stamp, NULL);
    if (!defer) tlog("  tile built in %u ms (side images and tags %u ms)", (unsigned)(SDL_GetTicks() - t0), (unsigned)g_art_ms);
    return px;
}

/* mc_art's loader. Frame grabs take seconds and use the one spare decoder, so they never run
 * here: the key goes to the front of the background pass, which grabs it and calls
 * mc_art_refresh. Meanwhile both workers stay free for tiles that are already cached. */
static uint8_t *load(const char *key, void *user, int *ow, int *oh) {
    (void)user;
    if (strlen(key) < 3 || key[1] != ':') return NULL;
    bool defer = false;
    uint8_t *px = tile(key, ow, oh, &defer, false, false);
    if (defer) { urgent_push(key); *ow = -1; return NULL; }
    return px;
}

/* ------------------------------------------------------------------ pre-grab
 * While nothing on screen is waiting, the art worker grabs frames for videos that have no image
 * of their own, so browsing finds them already cached instead of waiting seconds per tile. */
static SDL_mutex *g_pre_mu;
static char **g_pre;
static int g_pre_n, g_pre_next, g_pre_hit, g_pre_built;
static uint32_t g_pre_t0;


/* Keys whose tiles are on screen waiting for a grab: newest first, ahead of the library pass. */
#define URGENT_MAX 48
static char *g_urgent[URGENT_MAX];
static int g_urgent_n;

static bool pregrab_one(void *user);

/* ---- timing, for the log: when a tile on screen asked for a grab, when its tile was saved, and
 * when it first appeared. Lines are kept in memory and written by the background pass (the log
 * opens its file per line, too slow for the drawing thread). */
#define TIMES 64
static struct { uint32_t hash, want, built; } g_times[TIMES];

static void time_mark(const char *key, int what) {   /* 0 wanted, 1 built */
    if (!g_time_mu) return;
    uint32_t h = mc_hash(key), now = SDL_GetTicks();
    SDL_LockMutex(g_time_mu);
    int at = -1, free_at = -1;
    for (int i = 0; i < TIMES; i++) {
        if (g_times[i].hash == h) at = i;
        if (!g_times[i].hash && free_at < 0) free_at = i;
    }
    if (at < 0 && what == 0 && free_at >= 0) { at = free_at; g_times[at].hash = h; g_times[at].want = now; g_times[at].built = 0; }
    if (at >= 0 && what == 1 && !g_times[at].built) g_times[at].built = now;
    SDL_UnlockMutex(g_time_mu);
}

void thumbs_shown(const char *key) {
    if (!g_time_mu) return;
    uint32_t h = mc_hash(key), now = SDL_GetTicks();
    SDL_LockMutex(g_time_mu);
    for (int i = 0; i < TIMES; i++) {
        if (g_times[i].hash != h) continue;
        uint32_t want = g_times[i].want, built = g_times[i].built;
        g_times[i].hash = 0;
        SDL_UnlockMutex(g_time_mu);
        const char *name = strrchr(key, '/');
        tlog("  shown %.40s: wait->built %u ms, built->on screen %u ms", name ? name + 1 : key,
             built ? built - want : 0, built ? now - built : 0);
        return;
    }
    SDL_UnlockMutex(g_time_mu);
}

static bool time_pending(void) {
    bool pending = false;
    SDL_LockMutex(g_time_mu);
    for (int i = 0; i < TIMES; i++) if (g_times[i].hash && g_times[i].built) pending = true;
    SDL_UnlockMutex(g_time_mu);
    return pending;
}

static void time_flush(void) {
    char buf[sizeof g_tlog];
    SDL_LockMutex(g_time_mu);
    memcpy(buf, g_tlog, g_tlog_n + 1);
    size_t n = g_tlog_n;
    g_tlog_n = 0; g_tlog[0] = 0;
    SDL_UnlockMutex(g_time_mu);
    if (n) { if (buf[n - 1] == '\n') buf[n - 1] = 0; vid_log("%s", buf); }
}

static void urgent_push(const char *key) {
    time_mark(key, 0);
    SDL_LockMutex(g_pre_mu);
    int at = -1;
    for (int i = 0; i < g_urgent_n; i++) if (!strcmp(g_urgent[i], key)) at = i;
    char *k = at >= 0 ? g_urgent[at] : strdup(key);
    if (at >= 0) memmove(g_urgent + at, g_urgent + at + 1, sizeof(char *) * (size_t)(g_urgent_n - at - 1)), g_urgent_n--;
    else if (g_urgent_n == URGENT_MAX) { free(g_urgent[0]); memmove(g_urgent, g_urgent + 1, sizeof(char *) * (URGENT_MAX - 1)); g_urgent_n--; }
    if (k) g_urgent[g_urgent_n++] = k;   /* top of the stack */
    SDL_UnlockMutex(g_pre_mu);
    mc_art_idle(pregrab_one, NULL);
}

#ifdef __vita__
/* The video the background pass will most likely grab next (the same pick as below). */
static bool next_grab(char *out, size_t n) {
    bool got = false;
    SDL_LockMutex(g_pre_mu);
    if (g_urgent_n) {
        int at = g_urgent_n - 1;
        for (int i = g_urgent_n - 1; i >= 0; i--) if (mc_art_on_screen(g_urgent[i])) { at = i; break; }
        const char *k = g_urgent[at];
        const char *v = k[0] == 'f' ? strchr(k + 2, '\x1f') : k + 1;
        if (v && strlen(k) > 2) { snprintf(out, n, "%s", v + 1); got = true; }
    }
    SDL_UnlockMutex(g_pre_mu);
    return got;
}
#endif

static bool pregrab_one(void *user) {
    (void)user;
    char *key = NULL, *path = NULL;
    SDL_LockMutex(g_pre_mu);
    if (g_urgent_n) {
        /* the newest request still on screen; tiles scrolled past wait (the library pass gets
         * them, or they come up again when they're back on screen) */
        int at = g_urgent_n - 1;
        for (int i = g_urgent_n - 1; i >= 0; i--) if (mc_art_on_screen(g_urgent[i])) { at = i; break; }
        key = g_urgent[at];
        memmove(g_urgent + at, g_urgent + at + 1, sizeof(char *) * (size_t)(g_urgent_n - at - 1));
        g_urgent_n--;
    } else if (g_pre_next < g_pre_n) { path = g_pre[g_pre_next]; g_pre[g_pre_next++] = NULL; }
    SDL_UnlockMutex(g_pre_mu);
    if (!key && !path) {
        /* nothing left: give the last tiles a moment to appear, then write their timings */
        static int lingers;
        pending_flush();
        if (time_pending() && lingers++ < 12) { SDL_Delay(250); return true; }
        lingers = 0;
        time_flush();
        return false;
    }
    char kb[MC_PATH + 2];
    bool urgent = key != NULL;
    if (path) { thumb_key(kb, sizeof kb, 't', path); free(path); }
    else { snprintf(kb, sizeof kb, "%s", key); free(key); }
    if (!urgent) { pending_flush(); time_flush(); }   /* the screen is served: save, then log */
    if (!urgent && tile_read(kb, stamp_of(kb), NULL)) { g_pre_hit++; mc_art_refresh(kb); }
    else {
        int w = 0, h = 0;
        g_pre_built++;
        uint8_t *px = tile(kb, &w, &h, NULL, urgent, urgent);
        if (mc_art_paused()) urgent_push(kb);   /* cut short by playback: first again afterwards */
        else time_mark(kb, 1);
        /* straight to the screen if it's waiting there; else it loads it when it's next needed */
        if (!px || !mc_art_put(kb, px, w, h)) mc_art_refresh(kb);
        free(px);
        if (!urgent) {   /* made by the library pass: an earlier request for it is answered too */
            SDL_LockMutex(g_pre_mu);
            for (int i = 0; i < g_urgent_n; i++)
                if (!strcmp(g_urgent[i], kb)) {
                    free(g_urgent[i]);
                    memmove(g_urgent + i, g_urgent + i + 1, sizeof(char *) * (size_t)(g_urgent_n - i - 1));
                    g_urgent_n--;
                    break;
                }
            SDL_UnlockMutex(g_pre_mu);
        }
    }
    SDL_LockMutex(g_pre_mu);
    bool more = g_urgent_n || g_pre_next < g_pre_n;
    SDL_UnlockMutex(g_pre_mu);
    if (!more) { pending_flush(); time_flush(); thumbs_release_decoder(); }
    if (!more) vid_log("thumbs: library pass done in %u ms (%d cached, %d built)",
                       (unsigned)(SDL_GetTicks() - g_pre_t0), g_pre_hit, g_pre_built);
    return more || time_pending();
}

void thumbs_prefetch(void) {
    if (!g_pre_mu) return;
    dirs_forget();   /* the library changed: images may have been added */
    stamps_forget();
    SDL_LockMutex(g_pre_mu);
    for (int i = 0; i < g_pre_n; i++) free(g_pre[i]);
    free(g_pre);
    g_pre = NULL;
    g_pre_n = g_pre_next = g_pre_hit = g_pre_built = 0;
    g_pre_t0 = SDL_GetTicks();
    if (L.n > 0 && (g_pre = malloc(sizeof(char *) * (size_t)L.n))) {
        int cont[64];
        int nc = hist_continue(cont, 64);   /* what's in progress first, then newest first */
        for (int i = 0; i < nc; i++) g_pre[g_pre_n++] = strdup(L.v[cont[i]].path);
        for (int k = 0; k < L.n && g_pre_n < L.n; k++) {
            int i = L.recent[k];
            bool dup = false;
            for (int j = 0; j < nc; j++) if (cont[j] == i) dup = true;
            if (!dup) g_pre[g_pre_n++] = strdup(L.v[i].path);
        }
    }
    SDL_UnlockMutex(g_pre_mu);
    mc_art_idle(pregrab_one, NULL);
}

void thumbs_release_decoder(void) {
#ifdef __vita__
    if (!g_grab_mu) return;
    SDL_LockMutex(g_grab_mu);
    fg_release();
    SDL_UnlockMutex(g_grab_mu);
#endif
}

void thumbs_init(void) {
    g_grab_mu = SDL_CreateMutex();
    g_tile_mu = SDL_CreateMutex();
    g_stamp_mu = SDL_CreateMutex();
    g_dir_mu = SDL_CreateMutex();
    g_time_mu = SDL_CreateMutex();
    g_pre_mu = SDL_CreateMutex();
#ifdef __vita__
    PF.mu = SDL_CreateMutex();
    PF.cv = SDL_CreateCond();
    if (!SDL_CreateThread(pf_thread, "thumb_find", NULL)) { SDL_DestroyMutex(PF.mu); PF.mu = NULL; }
#endif
    char dir[MC_PATH];
    mc_data_path(dir, sizeof dir, "thumbs");
    mc_mkdirs(dir);
    mc_art_set_workers(2);   /* one can read cached or sidecar art while the other grabs a frame */
    mc_art_init(load, NULL, 96);
}
