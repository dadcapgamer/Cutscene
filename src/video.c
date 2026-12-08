/* Video playback engine (see video.h). */
#include "video.h"
#include "astro/astro.h"
#include <SDL.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <stdio.h>
#include "mc.h"

static int g_state = VID_FAILED;
static bool g_paused, g_has_frame;
static int g_dur, g_pos, g_seek_to, g_seek_hold;
static SDL_Texture *g_tex;
static int g_tw, g_th;
static volatile int g_volume = 80;
bool vid_stats_all;
VidKnobs vid_knobs = { 2, true, false, VAV_MEM_AUTO, false };   /* 2 frames: 720p fits the phycont pool with ~3 MB spare */
static int g_frames;          /* video frames uploaded since vid_open */

void vid_log(const char *fmt, ...) {
    char p[MC_PATH];
    mc_data_path(p, sizeof p, "cutscene.log");
    FILE *f = fopen(p, "a");
    if (!f) return;
    fseek(f, 0, SEEK_END);
    if (ftell(f) > 128 * 1024) { fclose(f); f = fopen(p, "w"); if (!f) return; }   /* keep it small: start over */
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fclose(f);
}
int vid_frames(void) { return g_frames; }

void vid_set_volume(int v) { g_volume = AS_CLAMP(v, 0, 100); }
int  vid_state(void) { return g_state; }
bool vid_has_frame(void) { return g_has_frame; }
int  vid_dur_ms(void) { return g_dur; }
bool vid_paused(void) { return g_paused; }
int  vid_pos_ms(void) { int p = g_seek_hold != 0 ? g_seek_to : g_pos; return g_dur > 0 ? AS_CLAMP(p, 0, g_dur) : AS_MAX(p, 0); }
SDL_Texture *vid_texture(int *w, int *h) { if (w) *w = g_tw; if (h) *h = g_th; return g_tex; }

static int clamp_seek(int ms) {
    if (ms < 0) ms = 0;
    if (g_dur > 1000 && ms > g_dur - 1000) ms = g_dur - 1000;
    return ms;
}

#ifdef __vita__
static bool g_resuming;   /* hold the loading card until frames from the resume point arrive */
/* ------------------------------------------------------------------ Vita */
#include "vav.h"
#include <psp2/audioout.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/dmac.h>

static SceAvPlayerHandle g_av;
static volatile int g_audio_run, g_audio_paused;
static SceUID g_audio_th = -1;
static int g_seen_active, g_inactive, g_waiting, g_seek_retry, g_no_picture;
static volatile int g_audio_frames, g_audio_port_rc = 1;
static uint64_t g_t0;
#define MS_SINCE_OPEN ((int)((sceKernelGetProcessTimeWide() - g_t0) / 1000))

/* Playback stats, logged every 2.5 s while playing: frames from the decoder and gaps in their
 * timestamps (frames it dropped), how often and how evenly we're called (the UI frame), what a
 * texture upload costs, audio packets, and how fast the player's clock runs against the wall. */
static struct {
    uint64_t t0, last_call, last_ts;
    int pos0, calls, vframes, dropped, audio0;
    uint32_t call_max_us, gap_max_ms, frame_ms;   /* frame_ms: smallest timestamp step seen */
    uint64_t up_us, up_max_us;
} ST;

static void stats_reset(uint64_t now) {
    uint32_t fm = ST.frame_ms;
    uint64_t lts = ST.last_ts;
    memset(&ST, 0, sizeof ST);
    ST.t0 = ST.last_call = now; ST.pos0 = g_pos; ST.audio0 = g_audio_frames; ST.frame_ms = fm; ST.last_ts = lts;
}

static void stats_tick(uint64_t now) {
    if (ST.last_call) { uint32_t d = (uint32_t)(now - ST.last_call); if (d > ST.call_max_us) ST.call_max_us = d; }
    ST.last_call = now;
    ST.calls++;
    uint64_t span = now - ST.t0;
    if (span < 2500000) return;
    /* every window in the self-test; in normal playback only one where the decoder dropped frames,
     * so a two-hour film doesn't write a log line every 2.5 s */
    if (!g_paused && g_frames > 0 && (vid_stats_all || ST.dropped > 0)) {
        double sec = span / 1e6;
        vid_log("  stats %5.1fs: video %3d (%4.1f/s) dropped %d gap %u ms step %u ms | ui %3d frames (%4.1f/s) slowest %u ms | upload avg %.1f max %.1f ms | audio %.1f/s | clock %.2fx | pos %d",
                MS_SINCE_OPEN / 1000.0, ST.vframes, ST.vframes / sec, ST.dropped, (unsigned)ST.gap_max_ms, (unsigned)ST.frame_ms,
                ST.calls, ST.calls / sec, (unsigned)(ST.call_max_us / 1000), ST.vframes ? ST.up_us / 1000.0 / ST.vframes : 0.0,
                ST.up_max_us / 1000.0, (g_audio_frames - ST.audio0) / sec, (g_pos - ST.pos0) / (span / 1000.0), g_pos);
    }
    stats_reset(now);
}

static void stats_frame(uint64_t ts, uint64_t up_us) {
    ST.vframes++;
    ST.up_us += up_us;
    if (up_us > ST.up_max_us) ST.up_max_us = up_us;
    if (ST.last_ts && ts > ST.last_ts) {
        uint32_t d = (uint32_t)(ts - ST.last_ts);
        if (d < 1000 && (!ST.frame_ms || d < ST.frame_ms)) ST.frame_ms = d;
        if (d > ST.gap_max_ms) ST.gap_max_ms = d;
        if (ST.frame_ms && d > ST.frame_ms * 3 / 2 && d < 1000) ST.dropped += (int)((d + ST.frame_ms / 2) / ST.frame_ms) - 1;
    }
    ST.last_ts = ts;
}

/* The decoder's frames sit in uncached memory, where the CPU reads about 86 MB/s: SDL's copy of
 * a 720p frame took 16 ms, nearly a whole 60 Hz frame, every video frame. The DMA engine copies
 * it straight into the texture (SDL's lock hands back the texture's own memory, uncached CDRAM).
 * The first frame of a texture goes through SDL, which also picks the BT.601/709 profile; if the
 * texture's layout isn't the frame's, or the DMA call fails, SDL's copy stays in use. */
static bool g_dma_ok = true, g_tex_primed;
static bool upload_nv12(const uint8_t *y, uint32_t pitch, uint32_t plane_h, int w, int h) {
    const uint8_t *uv = y + (size_t)pitch * plane_h;
    if (g_dma_ok && !vid_knobs.sdl_copy && g_tex_primed && pitch == (uint32_t)w) {
        void *dst; int dpitch;
        if (SDL_LockTexture(g_tex, NULL, &dst, &dpitch) == 0) {
            int ok = dpitch == w ? sceDmacMemcpy(dst, y, (SceSize)w * h) : -1;
            /* SDL keeps the colour plane right after the luma plane, at the texture's pitch */
            if (ok >= 0) ok = sceDmacMemcpy((uint8_t *)dst + (size_t)dpitch * h, uv, (SceSize)w * (h / 2));
            SDL_UnlockTexture(g_tex);
            if (ok >= 0) return true;
            vid_log("  DMA upload failed (%08x, pitch %d/%d): using SDL's copy", (unsigned)ok, dpitch, w);
            g_dma_ok = false;
        }
    }
    bool r = SDL_UpdateNVTexture(g_tex, NULL, y, (int)pitch, uv, (int)pitch) == 0;
    g_tex_primed = r;
    return r;
}

/* HD video is BT.709 and SD is BT.601: SDL's default converts everything as SD, which turns HD
 * skin tones orange-green. Automatic picks by height (over 576 lines is HD), as players do. */
void vid_global_init(void) { vav_global_init(); SDL_SetYUVConversionMode(SDL_YUV_CONVERSION_AUTOMATIC); }

static int audio_thread(SceSize args, void *argp) {
    (void)args; (void)argp;
    int freq = 48000, ch = 2, grain = 1024;
    int port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_BGM, grain, freq, SCE_AUDIO_OUT_MODE_STEREO);
    g_audio_port_rc = port;
    if (port < 0) return 0;
    int applied = -1;
    while (g_audio_run) {
        if (g_volume != applied) {
            applied = g_volume;
            int v = applied * SCE_AUDIO_OUT_MAX_VOL / 100, vols[2] = { v, v };
            sceAudioOutSetVolume(port, SCE_AUDIO_VOLUME_FLAG_L_CH | SCE_AUDIO_VOLUME_FLAG_R_CH, vols);
        }
        if (g_audio_paused) { sceKernelDelayThread(5000); continue; }
        SceAvPlayerFrameInfo f;
        memset(&f, 0, sizeof f);
        if (!sceAvPlayerGetAudioData(g_av, &f) || !f.pData) { sceKernelDelayThread(1000); continue; }
        int nch = f.details.audio.channelCount, nfreq = f.details.audio.sampleRate;
        if (nch < 1 || nch > 2) { sceKernelDelayThread(1000); continue; }
        int ngrain = f.details.audio.size / (2 * nch);
        if (ngrain < 64 || ngrain > 65472 || ngrain % 64) { sceKernelDelayThread(1000); continue; }
        if (nch != ch || nfreq != freq || ngrain != grain) {
            ch = nch; freq = nfreq; grain = ngrain;
            sceAudioOutSetConfig(port, grain, freq, ch == 1 ? SCE_AUDIO_OUT_MODE_MONO : SCE_AUDIO_OUT_MODE_STEREO);
        }
        g_audio_frames++;
        sceAudioOutOutput(port, f.pData);   /* blocks: paces the thread */
    }
    sceAudioOutOutput(port, NULL);
    sceAudioOutReleasePort(port);
    return 0;
}

bool vid_open(const char *path, int start_ms, int dur_hint_ms) {
    vid_close();
    vav_mem_mode(vid_knobs.mem);
    vav_log_free("before open");
    g_av = vav_create(vid_knobs.buffers);
    static const char *mems[] = { "auto", "cdram", "phycont", "uncached", "plain" };
    vid_log("open %s  (buffers=%d audio_thread=%d kick=%d mem=%s) -> handle %08x", path, vid_knobs.buffers,
            vid_knobs.audio_thread, vid_knobs.kick_jump, mems[vid_knobs.mem], (unsigned)g_av);
    if (!VAV_OK(g_av)) { g_av = 0; g_state = VID_FAILED; return false; }
    int rc = sceAvPlayerAddSource(g_av, path);
    if (rc < 0) { vid_log("  AddSource failed %08x", (unsigned)rc); sceAvPlayerClose(g_av); g_av = 0; g_state = VID_FAILED; return false; }
    g_t0 = sceKernelGetProcessTimeWide();
    g_frames = g_audio_frames = 0;
    memset(&ST, 0, sizeof ST);
    sceAvPlayerSetLooping(g_av, SCE_FALSE);
    g_state = VID_LOADING;
    g_paused = false;
    g_has_frame = false;
    g_dur = dur_hint_ms;
    g_pos = 0;
    g_seek_to = start_ms;
    g_seek_hold = start_ms > 0 ? -1 : 0;   /* -1: jump once the player is active */
    g_resuming = start_ms > 0;
    g_seen_active = g_inactive = g_waiting = g_no_picture = 0;
    g_audio_paused = 0;
    g_audio_run = 1;
    g_audio_th = -1;
    if (vid_knobs.audio_thread) {
        g_audio_th = sceKernelCreateThread("cutscene_audio", audio_thread, 0x10000100 - 10, 0x10000, 0, 0, NULL);
        if (g_audio_th >= 0) sceKernelStartThread(g_audio_th, 0, NULL);
        else vid_log("  audio thread create failed %08x", (unsigned)g_audio_th);
    }
    return true;
}

void vid_close(void) {
    if (!g_av) return;
    g_audio_run = 0;
    if (g_paused) sceAvPlayerResume(g_av);
    if (g_audio_th >= 0) { sceKernelWaitThreadEnd(g_audio_th, NULL, NULL); sceKernelDeleteThread(g_audio_th); g_audio_th = -1; }
    /* the renderer may still read the last upload; SDL copied it into its own texture, so the
     * decoder's buffers can go now */
    sceAvPlayerStop(g_av);
    sceAvPlayerClose(g_av);
    g_av = 0;
    g_has_frame = false;
    if (g_state != VID_ENDED) g_state = VID_FAILED;
}

void vid_update(void) {
    if (!g_av) return;
    int active = sceAvPlayerIsActive(g_av);
    if (active) {
        if (!g_seen_active) {
            vid_log("  active at %d ms", MS_SINCE_OPEN);
            if (vid_knobs.kick_jump && g_seek_hold == 0) sceAvPlayerJumpToTime(g_av, 0);
        }
        if (g_inactive) vid_log("  active again at %d ms (was inactive %d frames)", MS_SINCE_OPEN, g_inactive);
        g_seen_active = 1; g_inactive = 0;
    } else if (g_seen_active) {
        if (!g_inactive) vid_log("  inactive at %d ms: frames=%d audio=%d pos=%d dur=%d", MS_SINCE_OPEN, g_frames, g_audio_frames, g_pos, g_dur);
        /* AvPlayer reports inactive for a moment while it seeks or buffers; only a lasting
         * stop counts, and only a stop near the end, after real playback, is "finished" (a
         * short video that dies at once must not be marked watched) */
        if (++g_inactive > 90) {
            int tail = g_dur / 10 < 10000 ? g_dur / 10 : 10000;
            g_state = g_frames > 0 && g_dur && g_pos > 0 && g_pos + tail >= g_dur ? VID_ENDED : VID_FAILED;
            vid_log("  -> %s (frames=%d audio=%d audio_port=%08x pos=%d dur=%d)", g_state == VID_ENDED ? "ENDED" : "FAILED",
                    g_frames, g_audio_frames, (unsigned)g_audio_port_rc, g_pos, g_dur);
            vid_close();
            return;
        }
    } else if (++g_waiting > 60 * 8) { vid_log("  never became active -> FAILED"); g_state = VID_FAILED; vid_close(); return; }
    if (!active) return;
    uint64_t now = sceKernelGetProcessTimeWide();
    if (!ST.t0) stats_reset(now);
    stats_tick(now);
    /* running but never a picture (the decoder couldn't get its memory, say): give up rather
     * than show "Loading" forever */
    if (!g_frames && ++g_no_picture > 60 * 15) {
        vid_log("  active 15 s with no picture (audio=%d) -> FAILED", g_audio_frames);
        g_state = VID_FAILED; vid_close(); return;
    }
    if (!vid_knobs.audio_thread) {   /* drain audio here, as the thumbnail grabber does */
        for (int i = 0; i < 8; i++) {
            SceAvPlayerFrameInfo a;
            memset(&a, 0, sizeof a);
            if (!sceAvPlayerGetAudioData(g_av, &a)) break;
            g_audio_frames++;
        }
    }
    if (!g_paused) sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DEFAULT);
    uint64_t d = vav_duration(g_av);
    if (d) g_dur = (int)d;
    g_pos = (int)sceAvPlayerCurrentTime(g_av);
    /* The start position (resume) is sent once the first frame is out: the console ignores a jump
     * sent the moment the player turns active. A jump that didn't land is sent again (twice). */
    if (g_seek_hold == -1 && g_frames > 0) {
        sceAvPlayerJumpToTime(g_av, (uint64_t)g_seek_to); g_seek_hold = 60; g_seek_retry = 2;
        vid_log("  start at %d", g_seek_to);
    } else if (g_seek_hold > 0 && --g_seek_hold == 0) {
        vid_log("  seek settled: asked %d, now at %d", g_seek_to, g_pos);
        if (abs(g_pos - g_seek_to) > 5000 && g_seek_retry-- > 0) {
            vid_log("  seek missed: sending it again");
            sceAvPlayerJumpToTime(g_av, (uint64_t)g_seek_to);
            g_seek_hold = 60;
        }
    }

    SceAvPlayerFrameInfo vf;
    memset(&vf, 0, sizeof vf);
    if (sceAvPlayerGetVideoData(g_av, &vf) && vf.pData) {
        int w = (int)vf.details.video.width & ~1, h = (int)vf.details.video.height & ~1;
        uint32_t pitch, plane_h;
        vav_frame_layout(vf.pData, vf.details.video.width, vf.details.video.height, &pitch, &plane_h);
        if (!g_tex || g_tw != w || g_th != h) {
            if (g_tex) SDL_DestroyTexture(g_tex);
            g_tex_primed = false;
            /* SceAvPlayer gives NV12 (U before V); NV21 swapped the colours (blue trains came out orange) */
            g_tex = SDL_CreateTexture(as_gfx_renderer(), SDL_PIXELFORMAT_NV12, SDL_TEXTUREACCESS_STREAMING, w, h);
            g_tw = g_tex ? w : 0; g_th = g_tex ? h : 0;
            if (g_tex) { SDL_SetTextureBlendMode(g_tex, SDL_BLENDMODE_NONE); SDL_SetTextureScaleMode(g_tex, SDL_ScaleModeLinear); }
        }
        const uint8_t *y = vf.pData;
        /* the colour plane starts after the whole padded luma plane */
        if (!g_frames) vid_log("  first frame at %d ms: %ux%u pitch %u plane %u ts %llu tex %s", MS_SINCE_OPEN,
                               (unsigned)vf.details.video.width, (unsigned)vf.details.video.height, (unsigned)pitch,
                               (unsigned)plane_h, (unsigned long long)vf.timeStamp, g_tex ? "ok" : SDL_GetError());
        g_frames++;
        /* resuming: the first frames come from the start, before the jump lands; showing them
         * flashes the opening shot, so keep the loading card up until the picture is near the
         * resume point (or the jump has settled, whatever it reached) */
        if (g_resuming && (vf.timeStamp + 5000 >= (uint64_t)g_seek_to || g_seek_hold == 0)) g_resuming = false;
        uint64_t u0 = sceKernelGetProcessTimeWide();
        bool up = g_tex && upload_nv12(y, pitch, plane_h, w, h);
        stats_frame(vf.timeStamp, sceKernelGetProcessTimeWide() - u0);
        if (up && !g_resuming) {
            g_has_frame = true;
            g_state = VID_PLAYING;
        }
    }
}

void vid_pause(bool p) {
    if (!g_av || p == g_paused) return;
    if (p) sceAvPlayerPause(g_av); else sceAvPlayerResume(g_av);
    g_paused = p;
    ST.last_ts = 0; stats_reset(sceKernelGetProcessTimeWide());
    g_audio_paused = p;
}

void vid_seek(int ms) {
    if (!g_av) return;
    g_seek_to = clamp_seek(ms);
    if (g_seek_hold == -1) return;   /* not active yet: the pending jump takes the new target */
    vid_log("  seek %d -> %d", g_pos, g_seek_to);
    sceAvPlayerJumpToTime(g_av, (uint64_t)g_seek_to);
    ST.last_ts = 0; stats_reset(sceKernelGetProcessTimeWide());
    g_seek_hold = 45;
    g_seek_retry = 2;
}

#else
/* ------------------------------------------------------------------ desktop: a test pattern */
static bool g_open;
static double g_clock;

void vid_global_init(void) {}
void vav_mem_mode(int m) { (void)m; }

bool vid_open(const char *path, int start_ms, int dur_hint_ms) {
    (void)path;
    vid_close();
    g_open = true;
    g_dur = dur_hint_ms > 0 ? dur_hint_ms : 5 * 60 * 1000;
    g_clock = clamp_seek(start_ms);
    g_pos = (int)g_clock;
    g_paused = false;
    g_state = VID_PLAYING;
    g_seek_hold = 0;
    if (!g_tex) {
        g_tw = 480; g_th = 270;
        g_tex = SDL_CreateTexture(as_gfx_renderer(), SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STREAMING, g_tw, g_th);
        if (g_tex) SDL_SetTextureScaleMode(g_tex, SDL_ScaleModeLinear);
    }
    g_has_frame = false;
    if (getenv("CUTSCENE_HOLD_LOADING")) g_state = VID_LOADING;   /* screenshots of the loading card */
    return true;
}

void vid_close(void) { if (g_open && g_state != VID_ENDED) g_state = VID_FAILED; g_open = false; g_has_frame = false; }

/* Dusk over water: a sky gradient, a sun and a slow band of light, moving with the clock. */
static void draw_pattern(void) {
    void *px;
    int pitch;
    if (!g_tex || SDL_LockTexture(g_tex, NULL, &px, &pitch) != 0) return;
    float t = (float)(g_clock / 1000.0);
    for (int y = 0; y < g_th; y++) {
        uint8_t *row = (uint8_t *)px + y * pitch;
        float fy = (float)y / g_th;
        for (int x = 0; x < g_tw; x++) {
            float fx = (float)x / g_tw;
            float r, g, b;
            if (fy < 0.55f) { float k = fy / 0.55f; r = 38 + k * 100; g = 48 + k * 42; b = 74 + k * 20; }
            else { float k = (fy - 0.55f) / 0.45f; r = 59 - k * 43; g = 63 - k * 44; b = 92 - k * 61; }
            float dx = fx - (0.3f + 0.05f * sinf(t * 0.2f)), dy = fy - 0.42f;
            float sun = expf(-(dx * dx * 3.2f + dy * dy * 9.f) * 40.f);
            float wave = fy > 0.55f ? 0.5f + 0.5f * sinf(fx * 40.f + t * 1.5f + fy * 30.f) : 0.f;
            float glint = fy > 0.55f ? wave * expf(-dx * dx * 60.f) * 70.f : 0.f;
            r += sun * 200 + glint; g += sun * 170 + glint * 0.8f; b += sun * 120 + glint * 0.6f;
            row[x * 4 + 0] = (uint8_t)AS_CLAMP(r, 0.f, 255.f);
            row[x * 4 + 1] = (uint8_t)AS_CLAMP(g, 0.f, 255.f);
            row[x * 4 + 2] = (uint8_t)AS_CLAMP(b, 0.f, 255.f);
            row[x * 4 + 3] = 255;
        }
    }
    SDL_UnlockTexture(g_tex);
}

void vid_update(void) {
    if (!g_open) return;
    if (!g_paused) g_clock += as_dt() * 1000.0;
    if (g_clock >= g_dur) { g_clock = g_dur; g_state = VID_ENDED; g_open = false; return; }
    g_pos = (int)g_clock;
    /* redraw a few times a second: enough to look alive, cheap to run */
    static int n;
    if (g_state == VID_LOADING) return;
    if (!g_has_frame || (!g_paused && ++n % 4 == 0)) { draw_pattern(); g_has_frame = true; }
}

void vid_pause(bool p) { g_paused = p; }
void vid_seek(int ms) { g_clock = clamp_seek(ms); g_pos = (int)g_clock; }
#endif
