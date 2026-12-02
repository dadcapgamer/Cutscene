/* Thumbnails for the art cache (runs on mc_art's worker thread). For each video, the first that
 * exists wins:
 *   1. an image beside it: <name>.jpg / .png, or poster / folder / cover .jpg / .png in its folder
 *   2. the cover art inside the MP4 (covr)
 *   3. Vita only: a frame from ~10% in (capped at two minutes), grabbed with a second
 *      SceAvPlayer and cached in thumbs/<hash>.rgba
 * Each comes out at its exact display size with the corner radius baked in (GXM can't mask). */
#include "cutscene.h"
#include "video.h"
#include "vav.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define GRAB_W 256
#define GRAB_H 144

void thumb_key(char *out, size_t n, char kind, const char *path) { snprintf(out, n, "%c:%s", kind, path); }

static uint8_t *sidecar(const char *path, int *w, int *h) {
    char dir[MC_PATH], base[MC_PATH], p[MC_PATH];
    mc_dirname(path, dir, sizeof dir);
    snprintf(base, sizeof base, "%s", path);
    char *dot = strrchr(base, '.');
    if (dot && dot > strrchr(base, '/')) *dot = 0;
    static const char *const EXT[] = { ".jpg", ".jpeg", ".png", "-thumb.jpg", "-poster.jpg" };
    for (size_t i = 0; i < AS_LEN(EXT); i++) {
        snprintf(p, sizeof p, "%s%s", base, EXT[i]);
        uint8_t *px = as_rgba_load(p, 1024, w, h);
        if (px) return px;
    }
    static const char *const FOLDER[] = { "poster.jpg", "poster.png", "folder.jpg", "folder.png", "cover.jpg", "cover.png", "fanart.jpg" };
    for (size_t i = 0; i < AS_LEN(FOLDER); i++) {
        mc_path_join(p, sizeof p, dir, FOLDER[i]);
        uint8_t *px = as_rgba_load(p, 1024, w, h);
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
            o[0] = clamp8((yy + 409 * v + 128) >> 8);
            o[1] = clamp8((yy - 100 * u - 208 * v + 128) >> 8);
            o[2] = clamp8((yy + 516 * u + 128) >> 8);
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
    if (target) sceAvPlayerJumpToTime(h, target);
    t0 = sceKernelGetProcessTimeWide();
    SceAvPlayerFrameInfo f, last;
    bool got = false;
    while (sceKernelGetProcessTimeWide() - t0 < 4000000 && sceAvPlayerIsActive(h) && !mc_art_paused()) {
        drain_audio(h);
        memset(&f, 0, sizeof f);
        if (sceAvPlayerGetVideoData(h, &f) && f.pData) {
            last = f;
            got = true;
            if (f.timeStamp + 500 >= target) break;
        } else sceKernelDelayThread(5000);
    }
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

static uint8_t *frame_thumb(const char *path, int *w, int *h) {
    char name[48], p[MC_PATH];
    snprintf(name, sizeof name, "thumbs/%08x.rgba", (unsigned)mc_hash(path));
    mc_data_path(p, sizeof p, name);
    size_t len = 0;
    uint8_t *b = (uint8_t *)mc_read_file(p, &len, 1024 * 1024);
    if (b) {
        if (len == 8 + (size_t)GRAB_W * GRAB_H * 4 && !memcmp(b, "RTH1", 4)) {
            uint8_t *px = malloc((size_t)GRAB_W * GRAB_H * 4);
            if (px) memcpy(px, b + 8, (size_t)GRAB_W * GRAB_H * 4);
            free(b);
            *w = GRAB_W; *h = GRAB_H;
            return px;
        }
        /* "nog2": a grab failed before; don't retry every launch. Older marks ("none", "nogo")
         * date from builds whose decoder buffers were in scattered RAM and died after a frame,
         * so those files are tried again. */
        bool known_bad = len == 4 && !memcmp(b, "nog2", 4);
        free(b);
        if (known_bad) return NULL;
    }
    uint8_t *px = grab(path);
    if (!px && mc_art_paused()) return NULL;   /* cut short for playback: not a failure */
    char dir[MC_PATH];
    mc_data_path(dir, sizeof dir, "thumbs");
    mc_mkdirs(dir);
    if (!px) { vid_log("thumb: grab failed for %s", path); mc_write_file(p, "nog2", 4); return NULL; }
    vid_log("thumb: grabbed %s", path);
    size_t n = 8 + (size_t)GRAB_W * GRAB_H * 4;
    uint8_t *file = malloc(n);
    if (file) {
        memcpy(file, "RTH1", 4);
        file[4] = GRAB_W & 255; file[5] = GRAB_W >> 8; file[6] = GRAB_H & 255; file[7] = GRAB_H >> 8;
        memcpy(file + 8, px, n - 8);
        mc_write_file(p, file, n);
        free(file);
    }
    *w = GRAB_W; *h = GRAB_H;
    return px;
}
#endif

static uint8_t *load(const char *key, void *user, int *ow, int *oh) {
    (void)user;
    if (strlen(key) < 3 || key[1] != ':') return NULL;
    const char *path = key + 2;
    int dw = key[0] == 'h' ? HERO_W : (int)COVER_W, dh = key[0] == 'h' ? HERO_H : (int)COVER_H;
    float rad = key[0] == 'h' ? AS_R_LG : AS_R_MD;
    int w = 0, h = 0;
    uint8_t *src = sidecar(path, &w, &h);
    if (!src) src = embedded(path, &w, &h);
#ifdef __vita__
    if (!src) src = frame_thumb(path, &w, &h);
#endif
    if (!src) return NULL;
    uint8_t *out = as_rgba_resize(src, w, h, dw, dh, true);
    free(src);
    if (!out) return NULL;
    as_rgba_round_corners(out, dw, dh, rad);
    *ow = dw; *oh = dh;
    return out;
}

void thumbs_init(void) { mc_art_init(load, NULL, 96); }
