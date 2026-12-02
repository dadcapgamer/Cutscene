/* The browse screens: Library view (Videos + Home tabs) and Folders view.
 *
 * Home     top bar (tabs + status) y 16..64
 *          hero y 88..232: art 256 x 144 · 32 · kicker 24 / title 36 / meta 24 / 12 / buttons 48
 *          shelves y 256..488, one per 232: section 32 · 8 · covers 168 (art 200 x 112 · 8 · 24 · 24) · 24
 * Videos   chips y 88..128 · grid from y 152: 4 columns of 200, 32 apart, rows 192 (cover 168 + 24)
 * Folders  top bar: the folder path · body: the McBrowser rows */
#include "cutscene.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TH (as_theme())
#define MAX_SHELVES 24
#define SHELF_ITEMS 24
#define SHELF_Y AS_U(32)
#define SHELF_PITCH AS_U(29)                         /* section 32 · 8 · cover 168 · 24 */
#define COVER_FULL_H (COVER_H + AS_U(1) + AS_U(6))  /* art · 8 · title 24 · meta 24 */

enum { TAB_VIDEOS, TAB_HOME };   /* opens on every video: tap one to play */
static const char *const TABS[] = { "Videos", "Home" };
static const char *const CHIPS[] = { "All", "In progress", "Unwatched" };
static const char *const SORTS[] = { "Newest", "A\xE2\x80\x93Z" };

typedef struct { char title[96]; int items[SHELF_ITEMS]; int n; } Shelf;

static struct {
    bool init;
    int tab;
    /* home */
    Shelf shelf[MAX_SHELVES];
    AsList list[MAX_SHELVES];
    int nshelf, row;
    float vscroll, vtarget;
    /* library grid */
    int zone, chip, filter, sort;   /* chip: focused chip (3 = sort) */
    AsGrid grid;
    int *items, nitems;
    /* folders */
    McBrowser br;
    bool br_ready;
    bool peek;                  /* "Show in folder" from the Library view */
    char peek_dir[MC_PATH];
    /* options */
    McMenu menu;
    char menu_path[MC_PATH];
    int menu_kind;              /* menu items in order: see open_menu */
    char focus_path[MC_PATH];   /* re-found after a rebuild */
    char focus_shelf[96];
} B;

/* ------------------------------------------------------------------ helpers */
static AsArt art_for(int vi, char kind, char *keybuf, size_t kn) {
    const Video *v = &L.v[vi];
    thumb_key(keybuf, kn, kind, v->path);
    AsArt a = { 0 };
    a.image = mc_art_get(keybuf);
    a.title = v->title;
    a.mark = as_icon_film;
    a.progress = hist_progress(v->path);
    return a;
}

static void cover_meta(int vi, char *out, size_t n) {
    const Video *v = &L.v[vi];
    Hist *h = hist_get(v->path);
    int dur = v->dur_ms ? v->dur_ms : h ? h->dur_ms : 0;
    if (h && h->watched) { snprintf(out, n, "Watched"); return; }
    if (h && h->pos_ms > 5000 && dur > 0) { char m[32]; fmt_minutes(dur - h->pos_ms, m, sizeof m); snprintf(out, n, "%s left", m); return; }
    if (dur > 0) fmt_minutes(dur, out, n);
    else snprintf(out, n, "%s", v->dir_name);
}

static void play(int vi, bool from_start) {
    if (vi < 0 || vi >= L.n) return;
    player_start(L.v[vi].path, from_start);
}

/* ------------------------------------------------------------------ home shelves */
static void add_shelf(const char *title, const int *items, int n) {
    if (n <= 0 || B.nshelf >= MAX_SHELVES) return;
    Shelf *s = &B.shelf[B.nshelf];
    snprintf(s->title, sizeof s->title, "%s", title);
    s->n = AS_MIN(n, SHELF_ITEMS);
    memcpy(s->items, items, sizeof(int) * (size_t)s->n);
    B.nshelf++;
}

static void build_shelves(void) {
    B.nshelf = 0;
    int tmp[SHELF_ITEMS];
    int n = hist_continue(tmp, SHELF_ITEMS);
    add_shelf("Continue Watching", tmp, n);
    add_shelf("Recently Added", L.recent, AS_MIN(L.n, SHELF_ITEMS));
    if (L.nc > 1)
        for (int c = 0; c < L.nc; c++) add_shelf(L.c[c].name, L.c[c].items, L.c[c].n);
    /* keep the place: same shelf title, same video */
    int row = 0;
    for (int i = 0; i < B.nshelf; i++) {
        int idx = 0;
        if (!strcmp(B.shelf[i].title, B.focus_shelf)) {
            row = i;
            for (int k = 0; k < B.shelf[i].n; k++) if (!strcmp(L.v[B.shelf[i].items[k]].path, B.focus_path)) idx = k;
        }
        int keep = B.list[i].index;
        float sc = B.list[i].scroll_target;
        memset(&B.list[i], 0, sizeof B.list[i]);
        B.list[i].count = B.shelf[i].n;
        B.list[i].index = !strcmp(B.shelf[i].title, B.focus_shelf) ? idx : AS_MIN(keep, B.shelf[i].n - 1);
        B.list[i].scroll = B.list[i].scroll_target = AS_MIN(sc, (float)AS_MAX(0, B.shelf[i].n - 4));
        as_list_focus(&B.list[i], B.list[i].index, 4.4f);
    }
    B.row = AS_CLAMP(row, 0, AS_MAX(0, B.nshelf - 1));
    B.vtarget = (float)B.row;
}

static int focused_video(void) {
    if (B.nshelf == 0) return -1;
    Shelf *s = &B.shelf[B.row];
    return s->n ? s->items[AS_CLAMP(B.list[B.row].index, 0, s->n - 1)] : -1;
}

static void remember_focus(void) {
    int vi = focused_video();
    if (vi < 0) return;
    snprintf(B.focus_path, sizeof B.focus_path, "%s", L.v[vi].path);
    snprintf(B.focus_shelf, sizeof B.focus_shelf, "%s", B.shelf[B.row].title);
}

/* ------------------------------------------------------------------ library grid */
static int cmp_title(const void *a, const void *b) {
    return mc_natcmp(L.v[*(const int *)a].title, L.v[*(const int *)b].title);
}

static void build_grid(void) {
    free(B.items);
    B.items = malloc(sizeof(int) * (size_t)(L.n ? L.n : 1));
    B.nitems = 0;
    for (int k = 0; k < L.n; k++) {
        int i = L.recent[k];
        const char *p = L.v[i].path;
        if (B.filter == 1 && hist_progress(p) <= 0) continue;
        if (B.filter == 2 && (hist_watched(p) || hist_progress(p) > 0)) continue;
        B.items[B.nitems++] = i;
    }
    if (B.sort == 1 && B.nitems > 1) qsort(B.items, (size_t)B.nitems, sizeof(int), cmp_title);
    B.grid.count = B.nitems;
    B.grid.cols = 4;
    B.grid.index = AS_CLAMP(B.grid.index, 0, AS_MAX(0, B.nitems - 1));
}

/* ------------------------------------------------------------------ folders */
static void folder_row(McBrowser *b, const char *path, const McEntry *e, char *detail, size_t dn,
                       char *value, size_t vn, AsIcon *icon, bool *selected, void *user) {
    (void)b; (void)e; (void)detail; (void)dn; (void)user; (void)selected;
    Hist *h = hist_get(path);
    int vi = lib_find(path);
    int dur = vi >= 0 && L.v[vi].dur_ms ? L.v[vi].dur_ms : h ? h->dur_ms : 0;
    if (h && h->watched) { snprintf(value, vn, "Watched"); *icon = as_icon_check; return; }
    if (h && h->pos_ms > 5000 && dur > 0) {
        char m[32];
        fmt_minutes(dur - h->pos_ms, m, sizeof m);
        snprintf(value, vn, "%s left", m);
        *icon = as_icon_clock;
        return;
    }
    if (dur > 0) fmt_minutes(dur, value, vn);
}

static void folders_ready(void) {
    if (B.br_ready) return;
    mc_browser_init(&B.br, S.root, CUTSCENE_EXTS, as_icon_film);
    B.br.hide_ext = true;
    B.br.row_fn = folder_row;
    mc_browser_go(&B.br, mc_is_dir(S.root) ? S.root : "");
    B.br_ready = true;
}

void browse_reveal(const char *path) {
    folders_ready();
    char d[MC_PATH];
    mc_dirname(path, d, sizeof d);
    snprintf(B.br.remember, sizeof B.br.remember, "%s", mc_basename(path));
    mc_browser_go(&B.br, d);
}

/* ------------------------------------------------------------------ options menu */
enum { M_RESUME, M_START, M_WATCHED, M_FOLDER };
static int g_menu_map[4];
static void open_menu(const char *path) {
    snprintf(B.menu_path, sizeof B.menu_path, "%s", path);
    char title[192];
    video_title(path, title, sizeof title);
    McMenuItem it[4];
    int n = 0;
    bool prog = hist_progress(path) > 0, watched = hist_watched(path);
    if (prog) { it[n] = (McMenuItem){ as_icon_play, "Resume", NULL, false }; g_menu_map[n++] = M_RESUME; }
    it[n] = (McMenuItem){ prog ? as_icon_refresh : as_icon_play, prog ? "Play from start" : "Play", NULL, false }; g_menu_map[n++] = M_START;
    it[n] = (McMenuItem){ watched ? as_icon_close : as_icon_check, watched ? "Mark as unwatched" : "Mark as watched", NULL, false }; g_menu_map[n++] = M_WATCHED;
    if (S.view == MC_VIEW_LIBRARY && !B.peek) { it[n] = (McMenuItem){ as_icon_folder, "Show in folder", NULL, false }; g_menu_map[n++] = M_FOLDER; }
    mc_menu_open(&B.menu, title, it, n);
}

static void menu_frame(void) {
    int c = mc_menu_frame(&B.menu);
    if (c < 0) return;
    const char *p = B.menu_path;
    switch (g_menu_map[c]) {
    case M_RESUME: player_start(p, false); break;
    case M_START: player_start(p, true); break;
    case M_WATCHED: {
        bool w = !hist_watched(p);
        int vi = lib_find(p);
        hist_set_watched(p, w, vi >= 0 ? L.v[vi].dur_ms : 0);
        hist_save();
        as_toast_show(AS_TOAST_SUCCESS, w ? "Marked as watched" : "Marked as unwatched");
        remember_focus();
        build_shelves();
        build_grid();
        break;
    }
    case M_FOLDER:
        browse_reveal(p);
        B.peek = true;
        mc_dirname(p, B.peek_dir, sizeof B.peek_dir);
        break;
    }
}

/* ------------------------------------------------------------------ lifecycle */
void browse_enter(void) {
    if (!B.init) {
        B.init = true;
        B.zone = 1;
    }
    build_shelves();
    build_grid();
    if (B.br_ready) mc_browser_refresh(&B.br);
}

void browse_root_changed(void) {
    if (B.br_ready) mc_dir_free(&B.br.dir);
    B.br_ready = false;
    B.peek = false;
}

void browse_library_changed(void) {
    remember_focus();
    mc_art_clear();
    build_shelves();
    build_grid();
    if (B.br_ready) mc_browser_refresh(&B.br);
}

static void scan_note(AsRect bar) {
    int found;
    if (!lib_scanning(&found)) return;
    char t[48];
    snprintf(t, sizeof t, "Scanning\xE2\x80\xA6 %d", found);
    float x = as_right(bar) - AS_U(17);
    as_spinner(x - AS_U(2), as_cy(bar), AS_U(2), TH->text3);
    as_txt_mid(AS_T_META, t, as_rect(x - AS_U(2) - AS_U(20), bar.y, AS_U(20) - AS_U(2), bar.h), TH->text3, AS_AL_RIGHT);
}

static bool empty_library(AsRect body) {
    if (L.n > 0) return false;
    int found;
    if (lib_scanning(&found)) {
        as_spinner(as_cx(body), as_cy(body) - AS_U(2), AS_U(4), TH->text2);
        as_txt(AS_T_CALLOUT, "Looking for videos\xE2\x80\xA6", as_cx(body), as_cy(body) + AS_U(2), TH->text2, AS_AL_CENTER);
    } else {
        char line[MC_PATH + 96];
        snprintf(line, sizeof line, "Copy MP4 videos into %s, or choose another folder in Settings.", S.root);
        as_empty(body, as_icon_film, "No videos yet", line, AS_SQUARE, "Look again");
        if (as_pressed(AS_SQUARE)) lib_scan();
    }
    return true;
}

/* ------------------------------------------------------------------ home */
typedef struct { int row; } ShelfCtx;
static AsHit g_hit;
static int g_hit_row;
static AsGesture shelf_item(int i, AsRect r, bool focused, void *u) {
    ShelfCtx *c = u;
    int vi = B.shelf[c->row].items[i];
    char key[MC_PATH + 4], meta[64];
    AsArt a = art_for(vi, 't', key, sizeof key);
    cover_meta(vi, meta, sizeof meta);
    a.meta = meta;
    return as_cover(as_idx(as_idx(as_id("home.cover"), c->row), i), r, COVER_W / COVER_H, &a, focused);
}

static void hero(int vi) {
    AsRect body = as_frame_body();
    AsRect ar = as_rect(body.x, body.y, HERO_W, HERO_H);
    char key[MC_PATH + 4];
    AsArt a = art_for(vi, 'h', key, sizeof key);
    as_elevation(ar, AS_R_LG, AS_ELEV_2);
    as_art(ar, AS_R_LG, &a);
    as_ambient(as_art_color(&a));
    float x = as_right(ar) + AS_U(4), w = as_right(body) - x, y = body.y;
    const char *kicker = B.shelf[B.row].title;
    as_txt_fit(AS_T_META, kicker, x, y, w, TH->accent_text, AS_AL_LEFT);
    y += 24;
    as_txt_fit(AS_T_TITLE, L.v[vi].title, x, y, w, TH->text, AS_AL_LEFT);
    y += as_txt_h(AS_T_TITLE);
    char meta[256];
    video_meta(vi, meta, sizeof meta);
    as_txt_fit(AS_T_META, meta, x, y, w, TH->text2, AS_AL_LEFT);
    bool prog = hist_progress(L.v[vi].path) > 0;
    AsButtonSpec pb = { prog ? "Resume" : "Play", NULL, AS_CONFIRM, AS_BTN_PRIMARY };
    float by = as_bottom(ar) - AS_H_BUTTON, bw = as_button_w(&pb);
    if (as_button(as_id("home.play"), as_rect(x, by, bw, AS_H_BUTTON), &pb, false) == AS_G_TAP) play(vi, false);
    if (prog) {
        AsButtonSpec sb = { "Start over", NULL, AS_SQUARE, AS_BTN_SECONDARY };
        if (as_button(as_id("home.over"), as_rect(x + bw + AS_U(2), by, as_button_w(&sb), AS_H_BUTTON), &sb, false) == AS_G_TAP) play(vi, true);
    }
}

static void home_frame(bool input) {
    AsRect body = as_frame_body();
    if (empty_library(body)) return;
    if (B.nshelf == 0) return;
    if (input) {
        if (as_nav(AS_UP) && B.row > 0) { B.row--; B.vtarget = (float)B.row; }
        if (as_nav(AS_DOWN) && B.row < B.nshelf - 1) { B.row++; B.vtarget = (float)B.row; }
        if (as_nav(AS_LEFT) || as_nav(AS_RIGHT)) as_list_nav(&B.list[B.row], true, 4.4f);
    }
    int vi = focused_video();
    if (vi < 0) return;
    hero(vi);
    if (input) {
        if (as_pressed(AS_CONFIRM)) play(vi, false);
        else if (as_pressed(AS_SQUARE) && hist_progress(L.v[vi].path) > 0) play(vi, true);
        else if (as_pressed(AS_TRIANGLE)) open_menu(L.v[vi].path);
    }
    AsRect view = as_rect(0, SHELF_Y, AS_SCREEN_W, as_bottom(body) - SHELF_Y);
    B.vscroll = as_touch_scroll(as_id("home.v"), view, false, &B.vtarget, SHELF_PITCH, (float)AS_MAX(0, B.nshelf - 1));
    /* a touch scroll that settles on a shelf makes it the focused one */
    if (as_touch_mode()) B.row = AS_CLAMP((int)roundf(B.vscroll), 0, B.nshelf - 1);
    as_clip_push(as_rect(0, SHELF_Y - AS_U(1), AS_SCREEN_W, as_bottom(body) - SHELF_Y + AS_U(1) + AS_HALF));
    int first = AS_MAX(0, (int)floorf(B.vscroll)), last = AS_MIN(B.nshelf - 1, (int)ceilf(B.vscroll + 1.1f));
    g_hit.index = -1;
    for (int i = first; i <= last; i++) {
        float y = roundf(SHELF_Y + (i - B.vscroll) * SHELF_PITCH);
        char n[32];
        snprintf(n, sizeof n, "%d video%s", B.shelf[i].n, B.shelf[i].n == 1 ? "" : "s");
        as_section(as_rect(body.x, y, body.w, AS_U(4)), B.shelf[i].title, n);
        ShelfCtx c = { i };
        AsHit h = as_shelf(as_idx(as_id("home.shelf"), i), as_rect(body.x, y + AS_U(5), body.w, COVER_FULL_H), &B.list[i],
                           COVER_W, AS_U(4), i == B.row, shelf_item, &c);
        if (h.gesture) { g_hit = h; g_hit_row = i; }
    }
    as_clip_pop();
    if (g_hit.gesture == AS_G_TAP) {
        if (g_hit_row == B.row && g_hit.index == B.list[B.row].index) play(B.shelf[B.row].items[g_hit.index], false);
        else { B.row = g_hit_row; B.vtarget = (float)B.row; as_list_focus(&B.list[B.row], g_hit.index, 4.4f); }
    } else if (g_hit.gesture == AS_G_LONG_PRESS) {
        B.row = g_hit_row;
        as_list_focus(&B.list[B.row], g_hit.index, 4.4f);
        open_menu(L.v[B.shelf[g_hit_row].items[g_hit.index]].path);
    }
    remember_focus();
}

/* ------------------------------------------------------------------ library grid */
static void library_frame(bool input) {
    AsRect body = as_frame_body();
    if (empty_library(body)) return;
    const float cw = COVER_W, gap = AS_U(4), rh = COVER_FULL_H + AS_U(3);
    AsRect area = as_rect(body.x, body.y + AS_H_CHIP + AS_U(3), body.w, as_bottom(body) - (body.y + AS_H_CHIP + AS_U(3)));
    float vis = area.h / rh;
    if (input) {
        if (B.zone == 0) {
            if (as_nav(AS_LEFT) && B.chip > 0) B.chip--;
            if (as_nav(AS_RIGHT) && B.chip < 3) B.chip++;
            if (as_nav(AS_DOWN) && B.nitems) { B.zone = 1; as_input_consume(); }
            if (as_pressed(AS_CONFIRM)) {
                if (B.chip == 3) B.sort ^= 1; else B.filter = B.chip;
                build_grid();
            }
        } else {
            if (as_nav(AS_UP) && as_grid_row(&B.grid) == 0) { B.zone = 0; B.chip = B.filter; as_input_consume(); }
            else if (as_nav(AS_UP) || as_nav(AS_DOWN) || as_nav(AS_LEFT) || as_nav(AS_RIGHT)) as_grid_nav(&B.grid, vis);
        }
    }
    /* chips: the filter, then the sort on the right */
    float x = body.x;
    for (int i = 0; i < 3; i++) {
        float w = as_chip_w(CHIPS[i]);
        if (as_chip(as_idx(as_id("lib.chip"), i), as_rect(x, body.y, w, AS_H_CHIP), CHIPS[i], i == B.filter,
                    B.zone == 0 && B.chip == i) == AS_G_TAP) { B.chip = B.filter = i; B.zone = 0; build_grid(); }
        x += w + AS_U(1);
    }
    char sl[32];
    snprintf(sl, sizeof sl, "Sort: %s", SORTS[B.sort]);
    float sw = as_chip_w(sl);
    if (as_chip(as_id("lib.sort"), as_rect(as_right(body) - sw, body.y, sw, AS_H_CHIP), sl, false, B.zone == 0 && B.chip == 3) == AS_G_TAP) {
        B.sort ^= 1; B.zone = 0; B.chip = 3; build_grid();
    }
    if (B.nitems == 0) {
        static const char *const T[] = { "", "Nothing in progress", "You've watched everything" };
        static const char *const D[] = { "", "Videos you stop part-way through show up here.", "Every video here is watched or started." };
        as_empty(area, as_icon_film, T[B.filter], D[B.filter], AS_NO_BTN, NULL);
        return;
    }
    int rows = (B.nitems + 3) / 4;
    B.grid.scroll = as_touch_scroll(as_id("lib.v"), as_rect(0, area.y, AS_SCREEN_W, area.h), false, &B.grid.scroll_target, rh,
                                    AS_MAX(0.f, rows - vis));
    as_clip_push(as_rect(0, area.y - AS_U(2), AS_SCREEN_W, area.h + AS_U(2)));
    int first = AS_MAX(0, (int)floorf(B.grid.scroll)) * 4, last = AS_MIN(B.nitems - 1, ((int)ceilf(B.grid.scroll + vis) + 1) * 4 - 1);
    for (int pass = 0; pass < 2; pass++)
        for (int i = first; i <= last; i++) {
            bool f = B.zone == 1 && i == B.grid.index;
            if ((pass == 1) != f) continue;
            int r = i / 4, c = i % 4, vi = B.items[i];
            char key[MC_PATH + 4], meta[64];
            AsArt a = art_for(vi, 't', key, sizeof key);
            cover_meta(vi, meta, sizeof meta);
            a.meta = meta;
            AsGesture g = as_cover(as_idx(as_id("lib.cover"), vi), as_rect(area.x + c * (cw + gap), roundf(area.y + (r - B.grid.scroll) * rh), cw, COVER_FULL_H),
                                   COVER_W / COVER_H, &a, f);
            if (g == AS_G_TAP) {
                if (B.zone == 1 && i == B.grid.index) play(vi, false);
                else { B.zone = 1; as_grid_focus(&B.grid, i, vis); }
            } else if (g == AS_G_LONG_PRESS) { B.zone = 1; B.grid.index = i; open_menu(L.v[vi].path); }
        }
    as_clip_pop();
    if (B.zone == 1) {
        int vi = B.items[B.grid.index];
        char key[MC_PATH + 4];
        AsArt a = art_for(vi, 't', key, sizeof key);
        as_ambient(as_art_color(&a));
        if (input) {
            if (as_pressed(AS_CONFIRM)) play(vi, false);
            else if (as_pressed(AS_SQUARE) && hist_progress(L.v[vi].path) > 0) play(vi, true);
            else if (as_pressed(AS_TRIANGLE)) open_menu(L.v[vi].path);
        }
    } else as_ambient(as_hexa(0, 0));
}

/* ------------------------------------------------------------------ folders */
static void folders_frame(bool input) {
    folders_ready();
    AsRect bar = as_frame_top();
    char crumb[MC_PATH];
    float tx = bar.x;
    if (B.peek) {
        as_glyph(AS_BACK, bar.x + AS_GLYPH * 0.5f, as_cy(bar), AS_GLYPH);
        tx += AS_GLYPH + AS_U(2);
    }
    mc_browser_crumb(&B.br, crumb, sizeof crumb, as_right(bar) - tx - AS_U(20));
    as_txt_fit(AS_T_HEADING, crumb, tx, roundf(as_cy(bar) - as_txt_h(AS_T_HEADING) * 0.5f), as_right(bar) - tx - AS_U(20), TH->text, AS_AL_LEFT);
    as_status(as_right(bar), as_cy(bar));
    as_ambient(as_hexa(0, 0));
    /* peeking from the Library: ○ in the starting folder goes back to it */
    if (B.peek && input && as_pressed(AS_BACK) && !strcmp(B.br.cwd, B.peek_dir)) { B.peek = false; as_input_consume(); return; }
    int idx;
    McBrowserEvent ev = mc_browser_frame(&B.br, as_frame_body(), input, &idx);
    char path[MC_PATH];
    if (ev == MC_BR_OPEN) { mc_browser_path(&B.br, idx, path, sizeof path); player_start(path, false); }
    else if (ev == MC_BR_OPTIONS && !B.br.at_roots && idx < B.br.dir.n && !B.br.dir.e[idx].dir) {
        mc_browser_path(&B.br, idx, path, sizeof path);
        open_menu(path);
    } else if (ev == MC_BR_LEAVE && B.peek) B.peek = false;
}

/* ------------------------------------------------------------------ frame */
void browse_frame(void) {
    bool menu = mc_menu_active(&B.menu);
    bool input = !menu;
    bool folders = S.view == MC_VIEW_FOLDERS || B.peek;
    if (input && as_pressed(AS_START)) { go(SC_SETTINGS); return; }
    if (!folders && input) {
        int d = as_tabs_nav(&B.tab, 2, false);
        if (d) as_input_consume();
    }
    as_backdrop();
    if (folders) folders_frame(input);
    else {
        AsRect bar = as_frame_top();
        int t = as_tabs(as_id("browse.tabs"), bar, TABS, 2, B.tab);
        if (t >= 0) B.tab = t;
        scan_note(bar);
        as_status(as_right(bar), as_cy(bar));
        if (B.tab == TAB_HOME) home_frame(input);
        else library_frame(input);
    }
    /* hints */
    AsHint h[5];
    int n = 0;
    if (folders) {
        bool file = !B.br.at_roots && B.br.list.index < B.br.dir.n && B.br.dir.n && !B.br.dir.e[B.br.list.index].dir;
        h[n++] = (AsHint){ AS_CONFIRM, 0, file ? "Play" : "Open" };
        if (file) h[n++] = (AsHint){ AS_TRIANGLE, 0, "Options" };
        if (!B.br.at_roots) h[n++] = (AsHint){ AS_BACK, 0, B.peek && !strcmp(B.br.cwd, B.peek_dir) ? "Library" : "Up" };
    } else if (L.n) {
        if (B.tab == TAB_VIDEOS && B.zone == 0) h[n++] = (AsHint){ AS_CONFIRM, 0, B.chip == 3 ? "Change sort" : "Filter" };
        else {
            int vi = B.tab == TAB_HOME ? focused_video() : (B.nitems ? B.items[B.grid.index] : -1);
            bool prog = vi >= 0 && hist_progress(L.v[vi].path) > 0;
            h[n++] = (AsHint){ AS_CONFIRM, 0, prog ? "Resume" : "Play" };
            if (prog) h[n++] = (AsHint){ AS_SQUARE, 0, "Start over" };
            h[n++] = (AsHint){ AS_TRIANGLE, 0, "Options" };
        }
    }
    h[n++] = (AsHint){ AS_START, 0, "Settings" };
    as_hints(as_frame_hints(), h, n);
    menu_frame();
}
