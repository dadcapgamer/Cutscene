/* Cutscene: settings, the screen router and the frame loop. */
#include "cutscene.h"
#include "video.h"
#include <SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __vita__
unsigned int _newlib_heap_size_user = 64 * 1024 * 1024;
/* heap for the system's own libc, which SceAvPlayer allocates from: without this symbol no
 * SceLibc heap is set up and sceAvPlayerInit() fails on the console (Vita3K doesn't mind) */
unsigned int sceLibcHeapSize __attribute__((used)) = 16 * 1024 * 1024;
#endif

Settings S;
static Screen g_screen = SC_BROWSE;

/* ------------------------------------------------------------------ playback self-test
 * If <data>/selftest.txt exists, each line a video path, every path is played for a few seconds
 * in several decoder setups before the app starts, with the results in <data>/cutscene.log. The file
 * is then renamed selftest.done, so the test runs once. A diagnostic for the device. */
static void selftest_screen(const char *line1, const char *line2) {
    if (!as_frame_begin()) return;
    as_backdrop();
    /* the picture, full screen as the player draws it, so the test costs what playback does */
    int vw, vh;
    SDL_Texture *tex = vid_texture(&vw, &vh);
    if (tex && vw > 0 && vh > 0 && vid_has_frame()) {
        as_gfx_flush();
        float sc = SDL_min(960.0f / vw, 544.0f / vh);
        SDL_FRect dst = { (960 - vw * sc) / 2, (544 - vh * sc) / 2, vw * sc, vh * sc };
        SDL_RenderCopyF(as_gfx_renderer(), tex, NULL, &dst);
    }
    const AsTheme *t = as_theme();
    as_text("Playback self-test", 480, 200, 28, AS_W_SEMIBOLD, t->text, AS_AL_CENTER);
    as_text(line1, 480, 252, 20, AS_W_REGULAR, t->text2, AS_AL_CENTER);
    as_text(line2, 480, 284, 20, AS_W_REGULAR, t->text2, AS_AL_CENTER);
    as_frame_end();
}

static void selftest(void) {
    char p[MC_PATH], done[MC_PATH];
    mc_data_path(p, sizeof p, "selftest.txt");
    char *b = mc_read_file(p, NULL, 64 * 1024);
    if (!b) return;
    static const struct { const char *name; VidKnobs k; } V[] = {
        { "default (DMA upload)",          { 2, true, false, VAV_MEM_AUTO, false } },
        { "SDL copy (old)",              { 2, true, false, VAV_MEM_AUTO, true } },
    };
    const int NV = (int)(sizeof V / sizeof V[0]);
    VidKnobs saved = vid_knobs;
    vid_log("==== self-test");
    vid_stats_all = true;
    int npath = 0;
    for (char *line = strtok(b, "\r\n"); line; line = strtok(NULL, "\r\n")) {
        if (!*line || *line == '#') continue;
        npath++;
        for (int v = 0; v < NV; v++) {
            char l1[128], l2[64];
            snprintf(l1, sizeof l1, "%s", strrchr(line, '/') ? strrchr(line, '/') + 1 : line);
            snprintf(l2, sizeof l2, "%s", V[v].name);
            vid_knobs = V[v].k;
            vid_log("-- %s", V[v].name);
            bool ok = vid_open(line, 0, 0);
            uint32_t t0 = SDL_GetTicks();
            int maxpos = 0;
            while (ok && SDL_GetTicks() - t0 < 15000) {   /* long enough to see playback after the first seconds */
                vid_update();
                if (vid_pos_ms() > maxpos) maxpos = vid_pos_ms();
                int st = vid_state();
                if (st == VID_FAILED || st == VID_ENDED) break;
                selftest_screen(l1, l2);
            }
            static const char *names[] = { "loading", "playing", "ended", "failed" };
            vid_log("   RESULT %-38s state=%s frames=%d maxpos=%d dur=%d", V[v].name, names[vid_state()], vid_frames(),
                    maxpos, vid_dur_ms());
            vid_close();
            SDL_Delay(300);
        }
        /* seeking: +5 s, +5 s, -5 s, +60 s from 2 s in; each should land within a keyframe (~2 s) */
        vid_log("-- seeks");
        if (vid_open(line, 0, 0)) {
            static const int steps[] = { 5000, 5000, -5000, 60000 };
            uint32_t t0 = SDL_GetTicks();
            int step = -1;
            int asked = 0;
            while (SDL_GetTicks() - t0 < 2000 + 2500 * 4 && vid_state() != VID_FAILED && vid_state() != VID_ENDED) {
                vid_update();
                int want = (int)(SDL_GetTicks() - t0) < 2000 ? -1 : (int)(SDL_GetTicks() - t0 - 2000) / 2500;
                if (want > step && want < 4) {
                    if (step >= 0) vid_log("   SEEK %+6d: asked %d, at %d 2.5 s later (expect %d)", steps[step], asked, vid_pos_ms(), asked + 2500);
                    step = want;
                    asked = vid_pos_ms() + steps[step];
                    vid_seek(asked);
                }
                selftest_screen(strrchr(line, '/') ? strrchr(line, '/') + 1 : line, "seeking");
            }
            if (step >= 0) vid_log("   SEEK %+6d: asked %d, at %d 2.5 s later (expect %d)", steps[step], asked, vid_pos_ms(), asked + 2500);
            vid_close();
        }
    }
    free(b);
    vid_knobs = saved;
    vid_stats_all = false;
    vav_mem_mode(VAV_MEM_AUTO);
    vid_log("==== self-test done (%d files)", npath);
    mc_data_path(done, sizeof done, "selftest.done");
    remove(done);
    rename(p, done);
}

/* ------------------------------------------------------------------ settings */
static const char *default_root(void) {
#ifdef __vita__
    /* not ux0:video: that's the system Video app's folder, and the Vita can refuse its media
     * folders to homebrew on some boots (it has happened with ux0:music). Folders of our own haven't been. */
    return "ux0:data/video";
#else
    const char *e = getenv("CUTSCENE_LIBRARY");
    static char abs_path[MC_PATH];
    if (!realpath(e ? e : "../../Vita touch player/Test Videos", abs_path)) return e ? e : ".";
    return abs_path;
#endif
}

void settings_load(void) {
    char p[MC_PATH];
    mc_data_path(p, sizeof p, "settings.txt");
    mc_conf_load(p);
    S.view = mc_conf_int("view", MC_VIEW_LIBRARY);
    S.chosen = mc_conf_int("chosen", 0);
    snprintf(S.root, sizeof S.root, "%s", mc_conf_str("root", default_root()));
    S.resume = mc_conf_int("resume", 1);
    S.autoplay = mc_conf_int("autoplay", 1);
    S.skip = mc_conf_int("skip", 10);
    S.double_tap = mc_conf_int("double_tap", 1);
    S.gestures = mc_conf_int("gestures", 1);
    S.aspect = AS_CLAMP(mc_conf_int("aspect", ASPECT_FIT), 0, ASPECT_COUNT - 1);
    S.volume = AS_CLAMP(mc_conf_int("volume", 80), 0, 100);
    S.mode = AS_CLAMP(mc_conf_int("mode", AS_MODE_DUSK), 0, AS_MODE_COUNT - 1);
    S.accent = mc_conf_int("accent", AS_ACCENT_SKY);
    S.reduce_motion = mc_conf_int("reduce_motion", 0);
    S.clock12 = mc_conf_int("clock12", -1);
}

void settings_save(void) {
    mc_conf_set_int("view", S.view);
    mc_conf_set_int("chosen", S.chosen);
    mc_conf_set_str("root", S.root);
    mc_conf_set_int("resume", S.resume);
    mc_conf_set_int("autoplay", S.autoplay);
    mc_conf_set_int("skip", S.skip);
    mc_conf_set_int("double_tap", S.double_tap);
    mc_conf_set_int("gestures", S.gestures);
    mc_conf_set_int("aspect", S.aspect);
    mc_conf_set_int("volume", S.volume);
    mc_conf_set_int("mode", S.mode);
    mc_conf_set_int("accent", S.accent);
    mc_conf_set_int("reduce_motion", S.reduce_motion);
    mc_conf_set_int("clock12", S.clock12);
    mc_conf_save();
}

void settings_apply(void) {
    S.accent = AS_CLAMP(S.accent, 0, as_accent_count() - 1);
    as_theme_set((AsMode)S.mode, S.accent);
    as_motion_enable(!S.reduce_motion);
    as_set_clock_24h(S.clock12 < 0 ? -1 : !S.clock12);
    vid_set_volume(S.volume);
}

const char *aspect_name(int a) {
    static const char *const N[] = { "Fit", "Fill", "Stretch", "16:9", "4:3", "Original" };
    return N[AS_CLAMP(a, 0, ASPECT_COUNT - 1)];
}

/* ------------------------------------------------------------------ router */
void go(Screen s) {
    g_screen = s;
    switch (s) {
    case SC_BROWSE: browse_enter(); break;
    case SC_SETTINGS: settings_enter(); break;
    case SC_PICKER: picker_enter(); break;
    default: break;
    }
    as_input_consume();
}
Screen current_screen(void) { return g_screen; }

static void astro_log(const char *line) { vid_log("%s", line); }

int main(int argc, char **argv) {
    (void)argc; (void)argv;
    mc_set_data_dir("Cutscene");
    settings_load();
    AsAppConfig cfg = { .title = "Cutscene", .mode = (AsMode)S.mode, .accent = S.accent };
    as_set_log(astro_log);   /* Astro's font loads and failures, in our log */
    if (!as_app_init(&cfg)) return 1;
    mc_shot_init();
    /* screenshots start from a known state: CUTSCENE_SCREEN=first|browse|settings|folders */
    const char *start = getenv("CUTSCENE_SCREEN");
    if (start) {
        if (!strcmp(start, "first")) S.chosen = 0;
        else { S.chosen = 1; S.view = strcmp(start, "folders") ? MC_VIEW_LIBRARY : MC_VIEW_FOLDERS; }
    }
    settings_apply();
#ifdef __vita__
    mc_mkdirs(S.root);
#endif
    vid_global_init();
    selftest();
    hist_load();
    lib_init();
    thumbs_init();
    thumbs_prefetch();   /* from the cached index; again after each scan */
    lib_scan();
    g_screen = S.chosen ? SC_BROWSE : SC_FIRST;
    if (g_screen == SC_BROWSE) browse_enter();
    if (start && !strcmp(start, "settings")) go(SC_SETTINGS);
    int first_focus = 0;
    /* screenshots of the player: CUTSCENE_PLAY=<n> plays the n-th newest video once the library is in;
     * CUTSCENE_UPNEXT=1 jumps to its last second, so the Up next card shows */
    const char *autoplay = getenv("CUTSCENE_PLAY");

    while (as_frame_begin()) {
        mc_art_pump();
        if (lib_poll()) browse_library_changed();
        if (autoplay && L.n > 0 && !lib_scanning(NULL)) {
            int i = AS_CLAMP(atoi(autoplay), 0, L.n - 1);
            player_start(L.v[L.recent[i]].path, true);
            if (getenv("CUTSCENE_UPNEXT")) vid_seek(1 << 30);
            autoplay = NULL;
        }
        switch (g_screen) {
        case SC_FIRST: {
            int c = mc_view_first_run(1, "Cutscene", &first_focus);
            if (c >= 0) { S.view = c; S.chosen = 1; settings_save(); go(SC_BROWSE); }
            break;
        }
        case SC_BROWSE: browse_frame(); break;
        case SC_SETTINGS: settings_frame(); break;
        case SC_PICKER: picker_frame(); break;
        case SC_PLAYER: player_frame(); break;
        }
        if (!mc_shot_tick()) break;
        as_frame_end();
    }
    vid_close();
    hist_save();
    settings_save();
    mc_art_shutdown();
    as_app_shutdown();
    return 0;
}
