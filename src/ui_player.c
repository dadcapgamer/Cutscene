/* The player. Video is content, so its chrome always sits in Ink, whatever the app's theme.
 *
 * chrome   top shade + bar (back · title · status) y 16..64
 *          seek y 352..396 · transport y 416..480 (aspect · previous · play · next · options)
 *          hints y 496..536
 * touch    tap: show / hide the chrome · double-tap the left / right third: skip (taps stack)
 *          drag across: seek · drag up / down on the left half: brightness, right half: volume
 * buttons  ✕ play / pause · ← → / L R skip · ↑ ↓ volume · □ next video · △ options · ○ back */
#include "cutscene.h"
#include "video.h"
#include "framegrab.h"
#include <SDL.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#define TH (as_theme())
#define CHROME_IDLE 3.f
#define DOUBLE_TAP 0.30f
#define STREAK 0.70f
#define GESTURE_START 26.f
#define UPNEXT_SECS 8.f

enum { G_NONE, G_SEEK, G_BRIGHT, G_VOL };
enum { HUD_NONE, HUD_VOL, HUD_BRIGHT, HUD_SEEK };

static struct {
    char path[MC_PATH], title[256], next[MC_PATH], next_title[256];
    int next_vi;
    float idle;
    bool chrome;
    /* gestures */
    int gest;
    bool tracking;
    float tx0, ty0, base_level;
    int base_ms, preview_ms;
    float dim;
    int hud;
    float hud_t;
    /* double tap */
    int pending_side, streak_side, skip_side, skip_total;
    float pending_t, streak_t, skip_t;
    /* seek bar scrubbing */
    bool scrubbing;
    int scrub_ms;
    /* resume note */
    float note_t;
    char note[64];
    /* loading card */
    char status[48];
    /* up next */
    bool upnext;
    float upnext_t;
    /* options sheet: row -1 is the action buttons */
    bool opts;
    int opt_row, opt_col;
    float hist_t;
    int dur_hint;
} P;

static void exit_player(void);

/* ------------------------------------------------------------------ actions */
static void open_video(const char *path, bool from_start) {
    snprintf(P.path, sizeof P.path, "%s", path);
    video_title(path, P.title, sizeof P.title);
    int vi = lib_find(path);
    Hist *h = hist_get(path);
    P.dur_hint = vi >= 0 && L.v[vi].dur_ms ? L.v[vi].dur_ms : h ? h->dur_ms : 0;
    int start = 0;
    P.note_t = 0;
    snprintf(P.status, sizeof P.status, "Starting");
    if (!from_start && S.resume && h && !h->watched && h->pos_ms > 5000 && (!h->dur_ms || h->pos_ms < h->dur_ms * 95LL / 100)) {
        start = AS_MAX(0, h->pos_ms - 3000);   /* back up a little for context */
        char t[16];
        as_format_time(t, sizeof t, start / 1000.f);
        snprintf(P.note, sizeof P.note, "Resumed at %s", t);
        snprintf(P.status, sizeof P.status, "Resuming at %s", t);
        P.note_t = 6.f;
    }
    P.idle = 0;
    P.chrome = true;
    P.upnext = false;
    P.opts = false;
    P.gest = G_NONE;
    P.tracking = false;
    P.pending_side = P.streak_side = 0;
    P.skip_t = P.hud_t = 0;
    P.scrubbing = false;
    P.hist_t = 0;
    {   /* past 720p the decoder can't get the memory while the interface runs: it would sit on
         * "Loading" with nothing to show, so say why instead */
        FgKey k;
        char why[64] = "";
        if (!fg_locate(path, &k, why, sizeof why) && !strcmp(why, FG_HEVC)) {
            vid_log("refused %s: HEVC", path);
            as_toast_show(AS_TOAST_ERROR, "This video is H.265 (HEVC), which the Vita can't decode: convert it to H.264");
            exit_player();
            return;
        } else if (why[0] == 0) {
            int w = k.w, hh = k.h;
            fg_free(&k);
            if (w > 1280 || hh > 720) {
                char msg[128];
                snprintf(msg, sizeof msg, "This video is %d\xC3\x97%d. Cutscene plays up to 1280\xC3\x97" "720: convert it first", w, hh);
                vid_log("refused %s: %dx%d is over 720p", path, w, hh);
                as_toast_show(AS_TOAST_ERROR, msg);
                exit_player();
                return;
            }
        }
    }
    if (!vid_open(path, start, P.dur_hint)) {
        as_toast_show(AS_TOAST_ERROR, "This video can't be played");
        exit_player();
    }
}

void player_start(const char *path, bool from_start) {
    mc_art_pause(true);   /* the thumbnail grabber needs the decoder: it waits until we're done */
    thumbs_release_decoder();
    go(SC_PLAYER);
    open_video(path, from_start);
}

static void save_position(void) {
    int pos = vid_pos_ms(), dur = vid_dur_ms();
    if (vid_state() == VID_ENDED) hist_update(P.path, dur, dur);
    else if (pos > 5000) hist_update(P.path, pos, dur);
}

static void exit_player(void) {
    save_position();
    vid_close();
    hist_save();
    settings_save();   /* volume */
    mc_art_pause(false);
    go(SC_BROWSE);
}

/* While a video opens: its thumbnail, "Starting" or "Resuming at 12:34", the title and a
 * spinner, centred on black (the EmuStation loading card, in 16:9). Stands in for the picture,
 * so the previous video's last frame never shows. */
static void loading_card(void) {
    char key[MC_PATH + 4];
    thumb_key(key, sizeof key, 't', P.path);
    AsArt a = { 0 };
    a.image = mc_art_get(key);
    a.title = P.title;
    a.mark = as_icon_film;
    a.quiet = true;
    float cx = AS_SCREEN_W * 0.5f, aw = AS_U(32), ah = AS_U(18);
    float block = ah + AS_U(4) + as_txt_h(AS_T_META) + AS_U(1) + as_txt_h(AS_T_TITLE) + AS_U(3) + AS_U(4);
    float y = roundf((AS_SCREEN_H - block) * 0.5f);
    AsRect ar = as_rect(cx - aw * 0.5f, y, aw, ah);
    as_elevation(ar, AS_R_LG, AS_ELEV_3);
    as_art(ar, AS_R_LG, &a);
    y = as_bottom(ar) + AS_U(4);
    as_txt(AS_T_META, P.status, cx, y, TH->text3, AS_AL_CENTER);
    y += as_txt_h(AS_T_META) + AS_U(1);
    as_txt_fit(AS_T_TITLE, P.title, cx, y, AS_SCREEN_W - AS_U(20), TH->text, AS_AL_CENTER);
    y += as_txt_h(AS_T_TITLE) + AS_U(3);
    as_spinner(cx, y + AS_U(2), AS_U(4), TH->text2);
}

static void skip(int delta_ms) {
    int base = P.scrubbing ? P.scrub_ms : vid_pos_ms();
    vid_seek(base + delta_ms);
}

static void change_video(int dir) {
    char p[MC_PATH];
    if (dir < 0 && vid_pos_ms() > 5000) { vid_seek(0); return; }
    if (!(dir > 0 ? lib_next_in_folder(P.path, p, sizeof p) : lib_prev_in_folder(P.path, p, sizeof p))) {
        as_toast_show(AS_TOAST_INFO, dir > 0 ? "This is the last video in the folder" : "This is the first video in the folder");
        return;
    }
    save_position();
    vid_close();
    hist_save();
    open_video(p, false);
}

static void set_volume(int v) { S.volume = AS_CLAMP(v, 0, 100); vid_set_volume(S.volume); P.hud = HUD_VOL; P.hud_t = 1.2f; }

static void start_upnext(void) {
    if (S.autoplay && lib_next_in_folder(P.path, P.next, sizeof P.next)) {
        video_title(P.next, P.next_title, sizeof P.next_title);
        P.next_vi = lib_find(P.next);
        P.upnext = true;
        P.upnext_t = 0;
        P.chrome = false;
    } else exit_player();
}

/* ------------------------------------------------------------------ geometry */
static AsRect video_rect(int vw, int vh) {
    const float W = AS_SCREEN_W, H = AS_SCREEN_H;
    float fx = W / vw, fy = H / vh, sx, sy, a = 0;
    switch (S.aspect) {
    case ASPECT_FILL: sx = sy = AS_MAX(fx, fy); break;
    case ASPECT_STRETCH: sx = fx; sy = fy; break;
    case ASPECT_16_9: a = 16.f / 9.f; sx = sy = 1; break;
    case ASPECT_4_3: a = 4.f / 3.f; sx = sy = 1; break;
    case ASPECT_ORIGINAL: sx = sy = 1; break;
    default: sx = sy = AS_MIN(fx, fy); break;
    }
    if (a > 0) {
        float bw = a > W / H ? W : H * a, bh = a > W / H ? W / a : H;
        sx = bw / vw; sy = bh / vh;
    }
    float w = roundf(vw * sx), h = roundf(vh * sy);
    return as_rect(roundf((W - w) * 0.5f), roundf((H - h) * 0.5f), w, h);
}

/* ------------------------------------------------------------------ touch on the picture */
static void picture_touch(void) {
    const AsTouch *t = &as_in()->front;
    float now_dt = as_dt();
    if (t->tapped) {
        /* the chrome's own controls (top bar, seek, transport) keep their touches */
        bool on_chrome = P.chrome && (t->y < AS_U(9) || t->y > AS_U(42));
        P.tracking = !on_chrome && !P.opts && !P.upnext;
        P.gest = G_NONE;
        P.tx0 = t->x; P.ty0 = t->y;
    }
    if (t->down && P.tracking) {
        float dx = t->x - P.tx0, dy = t->y - P.ty0;
        if (P.gest == G_NONE && S.gestures && sqrtf(dx * dx + dy * dy) > GESTURE_START) {
            if (fabsf(dx) > fabsf(dy)) { if (vid_dur_ms() > 0) { P.gest = G_SEEK; P.base_ms = vid_pos_ms(); } }
            else if (P.tx0 < AS_SCREEN_W * 0.5f) { P.gest = G_BRIGHT; P.base_level = P.dim; }
            else { P.gest = G_VOL; P.base_level = (float)S.volume; }
            P.pending_side = 0;
        }
        if (P.gest == G_SEEK) {
            /* the full width is three minutes (or the whole video if shorter) */
            float range = (float)AS_MIN(vid_dur_ms(), 180000);
            P.preview_ms = AS_CLAMP(P.base_ms + (int)(dx * range / AS_SCREEN_W), 0, vid_dur_ms());
            P.hud = HUD_SEEK; P.hud_t = 0.6f;
        } else if (P.gest == G_BRIGHT) {
            P.dim = AS_CLAMP(P.base_level + dy / 300.f, 0.f, 0.8f);
            P.hud = HUD_BRIGHT; P.hud_t = 1.f;
        } else if (P.gest == G_VOL) {
            set_volume((int)(P.base_level - dy / 2.5f));
        }
    }
    if (t->released && P.tracking) {
        if (P.gest == G_SEEK) vid_seek(P.preview_ms);
        P.tracking = false;
        P.gest = G_NONE;
    }
    if (P.pending_side) {
        P.pending_t += now_dt;
        if (P.pending_t >= DOUBLE_TAP) { P.pending_side = 0; P.chrome = !P.chrome; P.idle = 0; }   /* it was a single tap */
    }
    P.streak_t += now_dt;
}

static void picture_tap(float x) {
    int side = x < AS_SCREEN_W / 3.f ? -1 : x >= AS_SCREEN_W * 2.f / 3.f ? 1 : 0;
    if (S.double_tap && side && vid_dur_ms() > 0) {
        bool streak = P.streak_side == side && P.streak_t < STREAK;
        if (streak || (P.pending_side == side && P.pending_t < DOUBLE_TAP)) {
            if (!streak) P.skip_total = 0;
            skip(side * S.skip * 1000);
            P.skip_side = side;
            P.skip_total += S.skip;
            P.skip_t = 0.8f;
            P.streak_side = side;
            P.streak_t = 0;
            P.pending_side = 0;
        } else { P.pending_side = side; P.pending_t = 0; }   /* wait: maybe a second tap */
        return;
    }
    if (P.chrome && !vid_paused()) P.chrome = false;
    else { P.chrome = true; P.idle = 0; }
}

/* ------------------------------------------------------------------ pieces */
static void draw_hud(void) {
    P.hud_t -= as_dt();
    float k = as_spring(as_id("pl.hud"), P.hud_t > 0 ? 1.f : 0.f, AS_SPRING_SNAP);
    if (k <= 0.01f || P.hud == HUD_NONE) return;
    as_alpha_push(k);
    if (P.hud == HUD_SEEK) {
        char a[16], b[16], d[24];
        as_format_time(a, sizeof a, P.preview_ms / 1000.f);
        as_format_time(b, sizeof b, vid_dur_ms() / 1000.f);
        int delta = (P.preview_ms - P.base_ms) / 1000;
        char dd[16];
        as_format_time(dd, sizeof dd, (float)abs(delta));
        snprintf(d, sizeof d, "%s%s", delta < 0 ? "\xE2\x88\x92" : "+", dd);
        AsRect r = as_rect(AS_SCREEN_W / 2 - AS_U(15), AS_U(26), AS_U(30), AS_U(13));
        as_fill(r, AS_R_LG, as_hexa(0x000000, 0.6f));
        as_txt(AS_T_DISPLAY, a, as_cx(r), r.y + AS_U(2), TH->text, AS_AL_CENTER);
        char line[48];
        snprintf(line, sizeof line, "%s  \xC2\xB7  of %s", d, b);
        as_txt(AS_T_META, line, as_cx(r), r.y + AS_U(2) + as_txt_h(AS_T_DISPLAY), TH->text2, AS_AL_CENTER);
    } else {
        bool vol = P.hud == HUD_VOL;
        float v = vol ? S.volume / 100.f : 1.f - P.dim / 0.8f;
        AsRect r = as_rect(AS_SCREEN_W / 2 - AS_U(18), AS_U(30), AS_U(36), AS_U(8));
        as_fill(r, r.h * 0.5f, as_hexa(0x000000, 0.6f));
        AsRect in = as_inset_xy(r, AS_U(3), 0);
        AsRect ic = as_cut_left(&in, AS_GLYPH);
        (vol ? as_icon_volume : as_icon_sun)(as_cx(ic), as_cy(ic), AS_GLYPH, TH->text);
        as_cut_left(&in, AS_U(2));
        char pct[8];
        snprintf(pct, sizeof pct, "%d%%", (int)roundf(v * 100));
        AsRect pr = as_cut_right(&in, AS_U(6));
        as_txt_mid(AS_T_LABEL, pct, pr, TH->text, AS_AL_RIGHT);
        as_cut_right(&in, AS_U(2));
        as_progress(as_id("pl.hud.bar"), as_center(in, in.w, AS_U(1)), v);
    }
    as_alpha_pop();
}

static void draw_skip(void) {
    P.skip_t -= as_dt();
    float k = AS_CLAMP(P.skip_t / 0.3f, 0.f, 1.f);
    if (k <= 0.01f || !P.skip_side) return;
    float cx = P.skip_side < 0 ? AS_SCREEN_W / 6.f : AS_SCREEN_W * 5.f / 6.f, cy = AS_SCREEN_H * 0.5f;
    as_alpha_push(k);
    as_glow(cx, cy, AS_U(20), AS_U(20), as_hexa(0xFFFFFF, 0.18f));
    (P.skip_side < 0 ? as_icon_prev : as_icon_next)(cx, cy - AS_U(2), AS_U(5), TH->text);
    char s[24];
    snprintf(s, sizeof s, "%s%d s", P.skip_side < 0 ? "\xE2\x88\x92" : "+", P.skip_total);
    as_txt(AS_T_HEADING, s, cx, cy + AS_U(2), TH->text, AS_AL_CENTER);
    as_alpha_pop();
}

/* "Resumed at 12:34" with a way back to the start (□, or tap the button). */
static void draw_note(void) {
    P.note_t -= as_dt();
    float k = as_spring(as_id("pl.note"), P.note_t > 0 ? 1.f : 0.f, AS_SPRING_SOFT);
    if (k <= 0.01f) return;
    AsButtonSpec b = { "Start over", NULL, AS_SQUARE, AS_BTN_SECONDARY, false, true };
    float tw = ceilf(as_txt_w(AS_T_LABEL, P.note)), bw = as_button_w(&b);
    float w = as_ceil8(AS_U(3) + tw + AS_U(2) + bw + AS_U(1)), h = AS_U(7);
    AsRect r = as_rect(roundf((AS_SCREEN_W - w) * 0.5f), AS_U(11) + roundf((1 - k) * -AS_U(2)), w, h);
    as_alpha_push(k);
    as_elevation_f(r, h * 0.5f, 2.5f);
    as_fill(r, h * 0.5f, TH->surface3);
    as_txt_mid(AS_T_LABEL, P.note, as_rect(r.x + AS_U(3), r.y, tw + 1, h), TH->text, AS_AL_LEFT);
    if (as_button(as_id("pl.note.over"), as_rect(as_right(r) - AS_U(1) - bw, r.y + AS_HALF, bw, AS_H_BUTTON_SM), &b, false) == AS_G_TAP ||
        (P.note_t > 0 && as_pressed(AS_SQUARE))) {
        vid_seek(0);
        P.note_t = 0;
        as_input_consume();
    }
    as_alpha_pop();
}

static void options_change(int row, int d, bool activate) {
    static const int SK[] = { 5, 10, 15, 30 };
    switch (row) {
    case 0: S.aspect = (S.aspect + ASPECT_COUNT + d) % ASPECT_COUNT; break;
    case 1: { int i = 0; for (int k = 0; k < 4; k++) if (SK[k] == S.skip) i = k; S.skip = SK[(i + 4 + d) % 4]; break; }
    case 2: if (activate) S.autoplay = !S.autoplay; break;
    case 3: if (activate) S.double_tap = !S.double_tap; break;
    case 4: if (activate) S.gestures = !S.gestures; break;
    }
    settings_save();
}

static void draw_options(void) {
    float open = as_spring(as_id("pl.opts"), P.opts ? 1.f : 0.f, AS_SPRING_GLIDE);
    if (open <= 0.01f) return;
    static const char *const ACT[] = { "Start over", "Previous", "Next video" };
    static const AsIcon ACT_IC[] = { as_icon_refresh, as_icon_prev, as_icon_next };
    if (P.opts) {
        if (P.opt_row < 0) {
            if (as_nav(AS_LEFT) && P.opt_col > 0) P.opt_col--;
            if (as_nav(AS_RIGHT) && P.opt_col < 2) P.opt_col++;
            if (as_nav(AS_DOWN)) P.opt_row = 0;
        } else {
            if (as_nav(AS_UP)) P.opt_row--;
            if (as_nav(AS_DOWN) && P.opt_row < 4) P.opt_row++;
            int d = as_nav(AS_LEFT) ? -1 : as_nav(AS_RIGHT) ? 1 : 0;
            if (d && P.opt_row >= 0) options_change(P.opt_row, d, false);
        }
        if (as_pressed(AS_CONFIRM)) {
            if (P.opt_row >= 0) options_change(P.opt_row, 1, true);
            else {
                P.opts = false;
                if (P.opt_col == 0) vid_seek(0); else change_video(P.opt_col == 1 ? -1 : 1);
            }
        }
        if (as_pressed(AS_BACK) || as_pressed(AS_TRIANGLE)) P.opts = false;
    }
    char skip[16];
    snprintf(skip, sizeof skip, "%d s", S.skip);
    AsRowSpec rows[] = {
        { as_icon_display, "Picture size", NULL, aspect_name(S.aspect), AS_ACC_CYCLE },
        { as_icon_refresh, "Skip amount", NULL, skip, AS_ACC_CYCLE },
        { as_icon_next, "Auto-play next video", NULL, NULL, AS_ACC_TOGGLE, S.autoplay },
        { as_icon_chevron_right, "Double-tap to skip", NULL, NULL, AS_ACC_TOGGLE, S.double_tap },
        { as_icon_volume, "Swipe for volume and brightness", NULL, NULL, AS_ACC_TOGGLE, S.gestures },
    };
    as_scrim(open * 0.7f);
    if (as_touch_block(as_id("pl.opts.scrim"), as_screen()) == AS_G_TAP && P.opts) P.opts = false;
    const float w = AS_U(76);
    float gh = as_group_h(rows, 5);
    float h = AS_U(4) + as_txt_h(AS_T_TITLE) + AS_U(2) + AS_H_BUTTON_SM + AS_U(2) + gh + AS_U(4);
    AsRect r = as_rect(roundf((AS_SCREEN_W - w) * 0.5f), roundf((AS_SCREEN_H - h) * 0.5f / 8) * 8, w, h);
    as_alpha_push(AS_CLAMP(open * 1.4f, 0.f, 1.f));
    AsRect in = as_sheet(r, open, true);
    as_txt(AS_T_TITLE, "Playback options", in.x, in.y, TH->text, AS_AL_LEFT);
    float y = in.y + as_txt_h(AS_T_TITLE) + AS_U(2), x = in.x;
    for (int i = 0; i < 3; i++) {
        AsButtonSpec b = { ACT[i], ACT_IC[i], 0, AS_BTN_SECONDARY, false, true };
        float bw = as_button_w(&b);
        if (as_button(as_idx(as_id("pl.opts.act"), i), as_rect(x, y, bw, AS_H_BUTTON_SM), &b, P.opts && P.opt_row < 0 && P.opt_col == i) == AS_G_TAP && P.opts) {
            P.opts = false;
            if (i == 0) vid_seek(0); else change_video(i == 1 ? -1 : 1);
        }
        x += bw + AS_U(2);
    }
    y += AS_H_BUTTON_SM + AS_U(2);
    AsHit hit;
    as_group(as_id("pl.opts.rows"), in.x, y, in.w, rows, 5, P.opts && P.opt_row >= 0 ? P.opt_row : -1, &hit);
    if (P.opts && hit.gesture == AS_G_TAP) { P.opt_row = hit.index; options_change(hit.index, 1, true); }
    as_alpha_pop();
    if (P.opts) as_input_consume();
}

static void draw_upnext(void) {
    P.upnext_t += as_dt();
    float left = UPNEXT_SECS - P.upnext_t;
    bool go_now = left <= 0 || as_pressed(AS_CONFIRM), cancel = as_pressed(AS_BACK);
    as_scrim(0.55f);
    const float w = AS_U(72), h = AS_U(26);
    AsRect r = as_rect((AS_SCREEN_W - w) * 0.5f, roundf((AS_SCREEN_H - h) * 0.5f / 8) * 8, w, h);
    AsRect in = as_sheet(r, 1.f, true);
    AsRect top = as_cut_top(&in, AS_U(9));
    AsRect ar = as_cut_left(&top, AS_U(16));
    char key[MC_PATH + 4];
    thumb_key(key, sizeof key, 't', P.next);
    AsArt a = { mc_art_get(key), P.next_title, NULL, { 0 }, as_icon_film };
    as_art(as_rect(ar.x, ar.y, ar.w, AS_U(9)), AS_R_SM, &a);
    as_cut_left(&top, AS_U(3));
    AsRect ring = as_cut_right(&top, AS_U(7));
    as_cut_right(&top, AS_U(2));
    char kicker[64] = "Up next";
    if (P.next_vi >= 0 && L.v[P.next_vi].dur_ms) {
        char m[32];
        fmt_minutes(L.v[P.next_vi].dur_ms, m, sizeof m);
        snprintf(kicker, sizeof kicker, "Up next  \xC2\xB7  %s", m);
    }
    as_txt_fit(AS_T_META, kicker, top.x, top.y, top.w, TH->accent_text, AS_AL_LEFT);
    as_txt_wrap(AS_T_LABEL, P.next_title, top.x, top.y + as_txt_h(AS_T_META), top.w, TH->text, AS_AL_LEFT, 2);
    float cx = as_cx(ring), cy = top.y + AS_U(3) + AS_HALF, rr = AS_U(3);
    as_ring(cx, cy, rr, 4, as_alpha(TH->text3, 0.3f));
    as_arc(cx, cy, rr, 4, 0, AS_CLAMP(left / UPNEXT_SECS, 0.f, 1.f), TH->accent);
    char sec[8];
    snprintf(sec, sizeof sec, "%d", (int)ceilf(AS_MAX(left, 0.f)));
    as_txt_mid(AS_T_LABEL, sec, as_rect(cx - rr, cy - rr, rr * 2, rr * 2), TH->text, AS_AL_CENTER);
    as_cut_top(&in, AS_U(3));
    AsButtonSpec pb = { "Play now", NULL, AS_CONFIRM, AS_BTN_PRIMARY }, cb = { "Cancel", NULL, AS_BACK, AS_BTN_QUIET };
    float pw = as_button_w(&pb);
    if (as_button(as_id("pl.next.play"), as_rect(in.x, in.y, pw, AS_H_BUTTON), &pb, false) == AS_G_TAP) go_now = true;
    if (as_button(as_id("pl.next.cancel"), as_rect(in.x + pw + AS_U(2), in.y, as_button_w(&cb), AS_H_BUTTON), &cb, false) == AS_G_TAP) cancel = true;
    if (cancel) { exit_player(); return; }
    if (go_now) {
        char p[MC_PATH];
        snprintf(p, sizeof p, "%s", P.next);
        open_video(p, false);
    }
}

/* ------------------------------------------------------------------ frame */
void player_frame(void) {
    AsMode saved = as_theme_mode();
    as_theme_set(AS_MODE_INK, as_theme_accent());
    vid_update();
    int st = vid_state();
    if (!P.upnext) {
        if (st == VID_ENDED) { save_position(); hist_save(); start_upnext(); }
        else if (st == VID_FAILED) { as_toast_show(AS_TOAST_ERROR, "Playback stopped: this video can't be played"); exit_player(); }
    }
    if (current_screen() != SC_PLAYER) { as_theme_set(saved, as_theme_accent()); return; }

    /* history: in memory every few seconds, on disk when leaving */
    if ((P.hist_t += as_dt()) > 5.f && st == VID_PLAYING) { P.hist_t = 0; if (vid_pos_ms() > 5000) hist_update(P.path, vid_pos_ms(), vid_dur_ms()); }

    bool overlay = P.opts || P.upnext;
    if (!overlay) {
        bool any = as_pressed(AS_CONFIRM) || as_nav(AS_LEFT) || as_nav(AS_RIGHT) || as_nav(AS_UP) || as_nav(AS_DOWN) ||
                   as_nav(AS_L) || as_nav(AS_R) || as_pressed(AS_SQUARE);
        if (any) { P.chrome = true; P.idle = 0; }
        if (as_pressed(AS_BACK)) { as_theme_set(saved, as_theme_accent()); exit_player(); return; }
        if (as_pressed(AS_CONFIRM)) vid_pause(!vid_paused());
        /* one skip per press: menu-style auto-repeat (14 a second) turned a held 5 s skip into a minute */
        if (as_pressed(AS_LEFT)) skip(-S.skip * 1000);
        if (as_pressed(AS_RIGHT)) skip(S.skip * 1000);
        if (as_pressed(AS_L)) skip(-S.skip * 1000);   /* the shoulders follow the Skip amount too */
        if (as_pressed(AS_R)) skip(S.skip * 1000);
        if (as_nav(AS_UP)) set_volume(S.volume + 5);
        if (as_nav(AS_DOWN)) set_volume(S.volume - 5);
        if (as_pressed(AS_SQUARE) && P.note_t <= 0) change_video(1);
        if (as_pressed(AS_TRIANGLE)) { P.opts = true; P.opt_row = 0; P.opt_col = 0; P.chrome = true; as_input_consume(); }
    }
    if (!vid_paused() && !P.tracking && !overlay && !P.scrubbing) P.idle += as_dt();
    if (vid_paused()) P.idle = 0;
    if (P.idle > CHROME_IDLE) P.chrome = false;

    /* the picture */
    as_fill(as_screen(), 0, as_hex(0x000000));
    int vw, vh;
    SDL_Texture *tex = vid_texture(&vw, &vh);
    if (tex && vw > 0 && vh > 0 && vid_has_frame()) {   /* never the last video's frame */
        AsRect d = video_rect(vw, vh);
        as_gfx_flush();
        SDL_Rect src = { 0, 0, vw, vh };
        SDL_FRect dst = { d.x, d.y, d.w, d.h };
        SDL_RenderCopyF(as_gfx_renderer(), tex, &src, &dst);
    }
    if (!vid_has_frame() && st == VID_LOADING) loading_card();
    if (P.dim > 0.01f) as_fill(as_screen(), 0, as_hexa(0x000000, P.dim));

    /* every touch on the bare picture: registered first, so the chrome's controls win */
    picture_touch();
    if (as_touch_block(as_id("pl.picture"), as_screen()) == AS_G_TAP && !overlay) picture_tap(P.tx0);

    draw_skip();
    float show = as_spring(as_id("pl.show"), P.chrome && !P.upnext ? 1.f : 0.f, AS_SPRING_SOFT);
    if (show > 0.01f) {
        as_alpha_push(show);
        as_fill_v(as_rect(0, 0, AS_SCREEN_W, AS_U(16)), 0, as_hexa(0x000000, 0.72f), as_hexa(0x000000, 0));
        as_fill_v(as_rect(0, AS_SCREEN_H - AS_U(30), AS_SCREEN_W, AS_U(30)), 0, as_hexa(0x000000, 0), as_hexa(0x000000, 0.88f));
        AsRect bar = as_frame_top();
        as_glyph(AS_BACK, bar.x + AS_GLYPH * 0.5f, as_cy(bar), AS_GLYPH);
        float tx = bar.x + AS_GLYPH + AS_U(2);
        as_txt_fit(AS_T_HEADING, P.title, tx, roundf(as_cy(bar) - as_txt_h(AS_T_HEADING) * 0.5f), as_right(bar) - tx - AS_U(17), TH->text, AS_AL_LEFT);
        as_status(as_right(bar), as_cy(bar));
        if (as_touch_item(as_id("pl.back"), as_rect(bar.x, bar.y, AS_U(6), bar.h), 0) == AS_G_TAP && !overlay) as_input_inject(AS_BACK);

        int dur = vid_dur_ms();
        float shown_s = (P.scrubbing ? P.scrub_ms : P.gest == G_SEEK ? P.preview_ms : vid_pos_ms()) / 1000.f;
        float np = as_seek(as_id("pl.seek"), as_rect(AS_MARGIN, AS_U(44), AS_SCREEN_W - AS_MARGIN * 2, AS_U(3) + as_txt_h(AS_T_META)),
                           shown_s, dur / 1000.f, false);
        if (fabsf(np - shown_s) > 0.01f && !overlay) { P.scrubbing = true; P.scrub_ms = (int)(np * 1000); P.idle = 0; }
        if (P.scrubbing && !as_in()->front.down) { vid_seek(P.scrub_ms); P.scrubbing = false; }

        const float cy = AS_U(56), cx = AS_SCREEN_W * 0.5f;
        struct { float x, d; AsIcon ic; } B[5] = {
            { AS_MARGIN + AS_U(3), AS_U(6), as_icon_display }, { cx - AS_U(12), AS_U(6), as_icon_prev },
            { cx, AS_U(8), vid_paused() ? as_icon_play : as_icon_pause }, { cx + AS_U(12), AS_U(6), as_icon_next },
            { AS_SCREEN_W - AS_MARGIN - AS_U(3), AS_U(6), as_icon_more },
        };
        for (int i = 0; i < 5; i++)
            if (as_icon_button(as_idx(as_id("pl.btn"), i), B[i].x, cy, B[i].d, B[i].ic, i == 2, false) == AS_G_TAP && !overlay) {
                P.idle = 0;
                switch (i) {
                case 0: {
                    S.aspect = (S.aspect + 1) % ASPECT_COUNT;
                    settings_save();
                    char m[48];
                    snprintf(m, sizeof m, "Picture size: %s", aspect_name(S.aspect));
                    as_toast_show(AS_TOAST_INFO, m);
                    break;
                }
                case 1: change_video(-1); break;
                case 2: vid_pause(!vid_paused()); break;
                case 3: change_video(1); break;
                case 4: P.opts = true; P.opt_row = 0; P.opt_col = 0; break;
                }
            }
        char sk[24];
        snprintf(sk, sizeof sk, "Skip %d s", S.skip);
        AsHint h[] = { { AS_CONFIRM, 0, vid_paused() ? "Play" : "Pause" }, { AS_LEFT, AS_RIGHT, sk }, { AS_SQUARE, 0, "Next" },
                       { AS_TRIANGLE, 0, "Options" }, { AS_BACK, 0, "Back" } };
        as_hints(as_frame_hints(), h, 5);
        as_alpha_pop();
    } else if (vid_paused()) {
        as_circle(AS_SCREEN_W - AS_MARGIN - AS_U(3), AS_U(5), AS_U(3), as_hexa(0x000000, 0.6f));
        as_icon_pause(AS_SCREEN_W - AS_MARGIN - AS_U(3), AS_U(5), AS_U(3), TH->text);
    }
    draw_note();
    draw_hud();
    draw_options();
    if (P.upnext) draw_upnext();
    as_theme_set(saved, as_theme_accent());
}
