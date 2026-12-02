/* Settings and the library folder picker.
 *
 * Settings  categories x 32..272 (48 rows, icons on the margin) · 32 · panel x 304..928
 *           Browsing: title y 88..124 · 16 · the two view cards y 140..436, side by side
 *           others:   title y 88..124 · 16 · grouped rows from y 140
 * Picker    back bar · a line saying what to do y 88..112 · 16 · folder rows from y 128 */
#include "cutscene.h"
#include <stdio.h>
#include <string.h>

#define TH (as_theme())

static const char *const CATS[] = { "Browsing", "Library", "Playback", "Appearance", "About" };
static const AsIcon CAT_ICONS[] = { as_icon_grid, as_icon_folder, as_icon_film, as_icon_display, as_icon_info };
enum { CAT_BROWSING, CAT_LIBRARY, CAT_PLAYBACK, CAT_APPEARANCE, CAT_ABOUT, NCAT };
static const int SKIPS[] = { 5, 10, 15, 30 };

static struct { int cat, zone, row; } G;

void settings_enter(void) { G.zone = 0; G.row = 0; }

static int rows_in(int cat) {
    switch (cat) {
    case CAT_BROWSING: return 2;     /* the two cards */
    case CAT_LIBRARY: return 2;
    case CAT_PLAYBACK: return 5;
    case CAT_APPEARANCE: return 4;
    default: return 0;
    }
}

static int next_skip(int cur, int d) {
    int i = 0;
    for (int k = 0; k < 4; k++) if (SKIPS[k] == cur) i = k;
    return SKIPS[(i + 4 + d) % 4];
}

/* d: -1 / +1 from left / right, or +1 from confirm / tap (activate = true). */
static void change(int cat, int row, int d, bool activate) {
    switch (cat) {
    case CAT_BROWSING:
        if (activate || d) { if (activate) S.view = row; }
        break;
    case CAT_LIBRARY:
        if (!activate) return;
        if (row == 0) { go(SC_PICKER); return; }
        lib_scan();
        as_toast_show(AS_TOAST_INFO, "Looking for new videos");
        break;
    case CAT_PLAYBACK:
        switch (row) {
        case 0: if (activate) S.resume = !S.resume; break;
        case 1: if (activate) S.autoplay = !S.autoplay; break;
        case 2: S.skip = next_skip(S.skip, d); break;
        case 3: if (activate) S.double_tap = !S.double_tap; break;
        case 4: if (activate) S.gestures = !S.gestures; break;
        }
        break;
    case CAT_APPEARANCE:
        switch (row) {
        case 0: S.mode = (S.mode + AS_MODE_COUNT + d) % AS_MODE_COUNT; break;
        case 1: S.accent = (S.accent + as_accent_count() + d) % as_accent_count(); break;
        case 2: if (activate) S.reduce_motion = !S.reduce_motion; break;
        case 3: S.clock12 = S.clock12 == 1 ? 0 : 1; break;
        }
        settings_apply();
        break;
    }
    settings_save();
}

static float panel_title(AsRect body, const char *t) {
    as_txt(AS_T_TITLE, t, body.x, body.y, TH->text, AS_AL_LEFT);
    return body.y + as_txt_h(AS_T_TITLE) + AS_U(2);
}

static void about(AsRect body, float y) {
    AsRect card = as_rect(body.x, y, body.w, AS_U(32));
    as_card(card);
    AsRect in = as_inset(card, AS_U(3));
    as_txt(AS_T_HEADING, "Cutscene " CUTSCENE_VERSION, in.x, in.y, TH->text, AS_AL_LEFT);
    float yy = in.y + as_txt_h(AS_T_HEADING) + AS_U(1);
    yy += as_txt_wrap(AS_T_CALLOUT, "A video player for the PS Vita. Copy MP4 videos to your memory card and play them here, "
                      "with the Vita's own hardware decoder.", in.x, yy, in.w, TH->text2, AS_AL_LEFT, 3);
    yy += AS_U(2);
    char line[MC_PATH + 32];
    snprintf(line, sizeof line, "Library: %s  \xC2\xB7  %d videos", S.root, L.n);
    as_txt_fit(AS_T_META, line, in.x, yy, in.w, TH->text3, AS_AL_LEFT);
    yy += as_txt_h(AS_T_META);
    snprintf(line, sizeof line, "Data: %s", mc_data_dir());
    as_txt_fit(AS_T_META, line, in.x, yy, in.w, TH->text3, AS_AL_LEFT);
    yy += as_txt_h(AS_T_META);
    as_txt_fit(AS_T_META, "Built on Astro  \xC2\xB7  Figtree (SIL OFL 1.1)  \xC2\xB7  Mage Icons (Apache 2.0)", in.x, yy, in.w, TH->text3, AS_AL_LEFT);
}

void settings_frame(void) {
    int nr = rows_in(G.cat);
    if (G.zone == 0) {
        if (as_nav(AS_UP) && G.cat > 0) G.cat--;
        if (as_nav(AS_DOWN) && G.cat < NCAT - 1) G.cat++;
        if ((as_nav(AS_RIGHT) || as_pressed(AS_CONFIRM)) && nr > 0) {
            G.zone = 1;
            G.row = G.cat == CAT_BROWSING ? S.view : 0;
            as_input_consume();
        } else if (as_pressed(AS_BACK) || as_pressed(AS_START)) { settings_save(); go(SC_BROWSE); return; }
    } else {
        if (G.cat == CAT_BROWSING) {
            if (as_nav(AS_LEFT)) { if (G.row == 0) G.zone = 0; else G.row = 0; }
            else if (as_nav(AS_RIGHT)) G.row = 1;
            if (as_pressed(AS_CONFIRM)) change(G.cat, G.row, 1, true);
        } else {
            if (as_nav(AS_UP) && G.row > 0) G.row--;
            if (as_nav(AS_DOWN) && G.row < nr - 1) G.row++;
            int d = as_nav(AS_LEFT) ? -1 : as_nav(AS_RIGHT) ? 1 : 0;
            if (as_pressed(AS_CONFIRM)) change(G.cat, G.row, 1, true);
            else if (d) change(G.cat, G.row, d, false);
        }
        if (as_pressed(AS_BACK)) G.zone = 0;
        else if (as_pressed(AS_START)) { settings_save(); go(SC_BROWSE); return; }
    }
    if (current_screen() != SC_SETTINGS) return;

    as_ambient(as_hexa(0, 0));
    as_backdrop();
    mc_back_bar(S.view == MC_VIEW_FOLDERS ? "Folders" : "Library", "Settings");
    AsRect body = as_frame_body();
    AsRect side = as_cut_left(&body, AS_U(30));
    as_cut_left(&body, AS_U(4));
    for (int i = 0; i < NCAT; i++) {
        AsRowSpec r = { CAT_ICONS[i], CATS[i], NULL, NULL, AS_ACC_NONE, false, false, false, i == G.cat };
        if (as_row(as_idx(as_id("set.cat"), i), as_rect(side.x - AS_U(2), side.y + i * AS_H_ROW_DENSE, side.w + AS_U(2), AS_H_ROW_DENSE),
                   &r, G.zone == 0 && G.cat == i) == AS_G_TAP) { G.cat = i; G.zone = 0; }
    }
    float y = panel_title(body, CATS[G.cat]);
    char path_detail[MC_PATH], count[64], skip[16];
    switch (G.cat) {
    case CAT_BROWSING: {
        int t = mc_view_cards(as_id("set.view"), as_rect(body.x, y, body.w, AS_U(37)), 1, (McView)S.view,
                              G.zone == 1 ? G.row : -1);
        if (t >= 0) { G.zone = 1; G.row = t; change(G.cat, t, 1, true); }
        as_txt(AS_T_META, "Changes apply straight away.", body.x, y + AS_U(37) + AS_U(2), TH->text3, AS_AL_LEFT);
        break;
    }
    case CAT_LIBRARY: {
        snprintf(path_detail, sizeof path_detail, "%s", S.root);
        int found;
        if (lib_scanning(&found)) snprintf(count, sizeof count, "Looking\xE2\x80\xA6 %d found", found);
        else snprintf(count, sizeof count, "%d video%s", L.n, L.n == 1 ? "" : "s");
        AsRowSpec rows[] = {
            { as_icon_folder, "Library folder", path_detail, NULL, AS_ACC_CHEVRON },
            { as_icon_refresh, "Rescan library", count, NULL, AS_ACC_NONE },
        };
        AsHit hit;
        as_group(as_id("set.lib"), body.x, y, body.w, rows, 2, G.zone == 1 ? G.row : -1, &hit);
        if (hit.gesture == AS_G_TAP) { G.zone = 1; G.row = hit.index; change(G.cat, hit.index, 1, true); }
        break;
    }
    case CAT_PLAYBACK: {
        snprintf(skip, sizeof skip, "%d s", S.skip);
        AsRowSpec rows[] = {
            { as_icon_clock, "Resume where I left off", NULL, NULL, AS_ACC_TOGGLE, S.resume },
            { as_icon_next, "Auto-play next video", NULL, NULL, AS_ACC_TOGGLE, S.autoplay },
            { as_icon_refresh, "Skip amount", NULL, skip, AS_ACC_CYCLE },
            { as_icon_chevron_right, "Double-tap to skip", NULL, NULL, AS_ACC_TOGGLE, S.double_tap },
            { as_icon_volume, "Swipe for volume and brightness", NULL, NULL, AS_ACC_TOGGLE, S.gestures },
        };
        AsHit hit;
        as_group(as_id("set.play"), body.x, y, body.w, rows, 5, G.zone == 1 ? G.row : -1, &hit);
        if (hit.gesture == AS_G_TAP) { G.zone = 1; G.row = hit.index; change(G.cat, hit.index, 1, true); }
        break;
    }
    case CAT_APPEARANCE: {
        AsRowSpec rows[] = {
            { as_icon_moon, "Theme", NULL, as_mode_name((AsMode)S.mode), AS_ACC_CYCLE },
            { as_icon_sun, "Accent", NULL, as_accent_name(S.accent), AS_ACC_CYCLE },
            { as_icon_refresh, "Reduce motion", "Animations settle instantly", NULL, AS_ACC_TOGGLE, S.reduce_motion },
            { as_icon_clock, "Clock", NULL, as_clock_24h() ? "24-hour" : "12-hour", AS_ACC_CYCLE },
        };
        AsHit hit;
        as_group(as_id("set.look"), body.x, y, body.w, rows, 4, G.zone == 1 ? G.row : -1, &hit);
        if (hit.gesture == AS_G_TAP) { G.zone = 1; G.row = hit.index; change(G.cat, hit.index, 1, true); }
        break;
    }
    case CAT_ABOUT: about(body, y); break;
    }
    AsHint h[3];
    int n = 0;
    if (G.zone == 0) {
        h[n++] = (AsHint){ AS_UP, AS_DOWN, "Move" };
        if (nr) h[n++] = (AsHint){ AS_CONFIRM, 0, "Select" };
    } else if (G.cat == CAT_BROWSING) {
        h[n++] = (AsHint){ AS_LEFT, AS_RIGHT, "Move" };
        h[n++] = (AsHint){ AS_CONFIRM, 0, "Use this view" };
    } else {
        h[n++] = (AsHint){ AS_LEFT, AS_RIGHT, "Change" };
        h[n++] = (AsHint){ AS_CONFIRM, 0, "Select" };
    }
    h[n++] = (AsHint){ AS_BACK, 0, "Back" };
    as_hints(as_frame_hints(), h, n);
}

/* ------------------------------------------------------------------ folder picker */
static McBrowser g_pick;

void picker_enter(void) {
    mc_browser_init(&g_pick, S.root, NULL, as_icon_folder);
    g_pick.dirs_only = true;
    if (mc_is_dir(S.root)) {
        char parent[MC_PATH];
        mc_dirname(S.root, parent, sizeof parent);
        snprintf(g_pick.remember, sizeof g_pick.remember, "%s", mc_basename(S.root));
        mc_browser_go(&g_pick, parent[0] ? parent : "");
    } else mc_browser_go(&g_pick, "");
}

void picker_frame(void) {
    if (as_pressed(AS_SQUARE) && !g_pick.at_roots) {
        snprintf(S.root, sizeof S.root, "%s", g_pick.cwd);
        settings_save();
        browse_root_changed();
        lib_scan();
        char m[MC_PATH + 32];
        snprintf(m, sizeof m, "Library folder: %s", mc_basename(S.root)[0] ? mc_basename(S.root) : S.root);
        as_toast_show(AS_TOAST_SUCCESS, m);
        go(SC_SETTINGS);
        return;
    }
    as_ambient(as_hexa(0, 0));
    as_backdrop();
    char crumb[MC_PATH];
    mc_browser_crumb(&g_pick, crumb, sizeof crumb, AS_U(70));
    mc_back_bar("Settings", crumb);
    AsRect body = as_frame_body();
    AsRect line = as_cut_top(&body, as_txt_h(AS_T_CALLOUT));
    as_txt_fit(AS_T_CALLOUT, g_pick.at_roots ? "Choose a memory card, then the folder that holds your videos."
                                             : "Open the folder that holds your videos, then choose Use this folder.",
               line.x, line.y, line.w, TH->text2, AS_AL_LEFT);
    as_cut_top(&body, AS_U(2));
    int idx;
    McBrowserEvent ev = mc_browser_frame(&g_pick, body, true, &idx);
    if (ev == MC_BR_LEAVE) { go(SC_SETTINGS); return; }
    AsHint h[3];
    int n = 0;
    if (g_pick.list.count) h[n++] = (AsHint){ AS_CONFIRM, 0, "Open" };
    if (!g_pick.at_roots) h[n++] = (AsHint){ AS_SQUARE, 0, "Use this folder" };
    h[n++] = (AsHint){ AS_BACK, 0, g_pick.at_roots ? "Cancel" : "Up" };
    as_hints(as_frame_hints(), h, n);
}
