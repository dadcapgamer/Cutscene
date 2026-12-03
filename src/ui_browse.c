/* The browse screens: the Library view and the Folders view.
 *
 * Library  top bar: "Library", or ○ + the folder's name inside a folder · status on the right
 *          body (one vertical scroll, in px):
 *            at the top level, when anything is in progress:
 *              section "Continue watching" 32 · 8 · shelf of covers 168 · 24
 *              section (folders / videos) 32 · 8
 *            grid: 4 columns of 200, 32 apart, rows 192 (cover 168 + 24): folders first, then
 *            the videos that sit directly in this folder. A video only ever shows in its own
 *            folder; open a folder (✕) to see what's inside, ○ to go back up.
 * Folders  top bar: the folder path · body: the McBrowser rows
 *
 * Thumbnails load in the background. Until one arrives its tile is a quiet neutral placeholder,
 * and it fades in when it lands, so nothing jumps while you move around. */
#include "cutscene.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TH (as_theme())
#define COLS 4
#define COVER_FULL_H (COVER_H + AS_U(1) + AS_U(6))   /* art · 8 · title 24 · meta 24 */
#define ROW_H        (COVER_FULL_H + AS_U(3))          /* a grid row: cover + 24 */
#define SECTION_H    (AS_U(4) + AS_U(1))               /* section header 32 · 8 */
#define CONT_MAX 24

static const char *const SORTS[] = { "A\xE2\x80\x93Z", "Newest" };

typedef struct {
    bool folder;
    int vi;                 /* a video: its index; a folder: the first video inside (its poster) */
    char dir[MC_PATH];      /* a folder: its path */
    const char *name;       /* a folder: its name (points into dir) */
    int count, watched, started;
    long long newest;
} Item;

static struct {
    bool init;
    char cwd[MC_PATH];      /* the folder the grid shows ("" until the first build) */
    Item *items; int nitems;
    int cont[CONT_MAX]; int ncont;
    AsList shelf;
    AsGrid grid;
    int zone;               /* 0 the Continue shelf, 1 the grid */
    int sort;               /* 0 A-Z, 1 newest */
    float scroll, target;   /* px */
    bool reveal;            /* scroll the focused item into view on the next frame */
    char focus_path[MC_PATH];   /* re-found after a rebuild (a video's path or a folder's dir) */
    /* folders view */
    McBrowser br;
    bool br_ready;
    /* options */
    McMenu menu;
    char menu_path[MC_PATH];
} B;

/* ------------------------------------------------------------------ helpers */
static bool at_top(void) { return !strcmp(B.cwd, S.root); }

/* path is inside dir: returns what follows "dir/" (NULL when it isn't) */
static const char *inside(const char *path, const char *dir) {
    size_t n = strlen(dir);
    if (strncmp(path, dir, n)) return NULL;
    if (n && (dir[n - 1] == '/' || dir[n - 1] == ':')) return path + n;
    return path[n] == '/' ? path + n + 1 : NULL;
}

static AsArt video_art(int vi, char *key, size_t kn) {
    const Video *v = &L.v[vi];
    thumb_key(key, kn, 't', v->path);
    AsArt a = { 0 };
    a.image = mc_art_get_fade(key, &a.fade_in);
    if (a.image && a.fade_in > 0.95f) thumbs_shown(key);
    a.title = v->title;
    a.mark = as_icon_film;
    a.quiet = true;
    a.progress = hist_progress(v->path);
    return a;
}

static AsArt folder_art(const Item *it, char *key, size_t kn) {
    snprintf(key, kn, "f:%s\x1f%s", it->dir, L.v[it->vi].path);
    AsArt a = { 0 };
    a.image = mc_art_get_fade(key, &a.fade_in);
    if (a.image && a.fade_in > 0.95f) thumbs_shown(key);
    a.title = it->name;
    a.mark = as_icon_folder;
    a.quiet = true;
    return a;
}

static void cover_meta(int vi, char *out, size_t n) {
    const Video *v = &L.v[vi];
    Hist *h = hist_get(v->path);
    int dur = v->dur_ms ? v->dur_ms : h ? h->dur_ms : 0;
    if (h && h->watched) { snprintf(out, n, "Watched"); return; }
    if (h && h->pos_ms > 5000 && dur > 0) { char m[32]; fmt_minutes(dur - h->pos_ms, m, sizeof m); snprintf(out, n, "%s left", m); return; }
    if (dur > 0) fmt_minutes(dur, out, n);
    else snprintf(out, n, "Video");
}

static void folder_meta(const Item *it, char *out, size_t n) {
    if (it->watched == it->count) { snprintf(out, n, "Watched"); return; }
    int left = it->count - it->watched;
    if (it->watched || it->started) snprintf(out, n, "%d of %d to watch", left, it->count);
    else snprintf(out, n, "%d video%s", it->count, it->count == 1 ? "" : "s");
}

static void play(int vi, bool from_start) {
    if (vi < 0 || vi >= L.n) return;
    player_start(L.v[vi].path, from_start);
}

/* ------------------------------------------------------------------ building the grid */
static int cmp_items(const void *pa, const void *pb) {
    const Item *a = pa, *b = pb;
    if (a->folder != b->folder) return a->folder ? -1 : 1;   /* folders first */
    if (B.sort == 1) {
        long long ta = a->folder ? a->newest : L.v[a->vi].mtime, tb = b->folder ? b->newest : L.v[b->vi].mtime;
        if (ta != tb) return ta > tb ? -1 : 1;
    }
    return a->folder ? mc_natcmp(a->name, b->name) : mc_natcmp(mc_basename(L.v[a->vi].path), mc_basename(L.v[b->vi].path));
}

static const char *item_key(const Item *it) { return it->folder ? it->dir : L.v[it->vi].path; }

static void build(void) {
    if (!B.cwd[0] || (!inside(B.cwd, S.root) && !at_top())) snprintf(B.cwd, sizeof B.cwd, "%s", S.root);
    free(B.items);
    B.items = calloc((size_t)(L.n ? L.n : 1), sizeof(Item));
    B.nitems = 0;
    for (int i = 0; i < L.n; i++) {
        const Video *v = &L.v[i];
        if (!strcmp(v->dir, B.cwd)) {
            Item *it = &B.items[B.nitems++];
            it->vi = i;
            continue;
        }
        const char *rest = inside(v->path, B.cwd);
        if (!rest) continue;
        const char *slash = strchr(rest, '/');
        if (!slash) continue;
        char dir[MC_PATH];
        snprintf(dir, sizeof dir, "%.*s", (int)(slash - v->path), v->path);
        Item *it = NULL;
        for (int k = 0; k < B.nitems; k++) if (B.items[k].folder && !strcmp(B.items[k].dir, dir)) { it = &B.items[k]; break; }
        if (!it) {
            it = &B.items[B.nitems++];
            it->folder = true;
            it->vi = i;
            snprintf(it->dir, sizeof it->dir, "%s", dir);
            it->name = mc_basename(it->dir);
        } else if (mc_natcmp(v->path, L.v[it->vi].path) < 0) it->vi = i;   /* the first episode is the poster */
        it->count++;
        if (hist_watched(v->path)) it->watched++;
        else if (hist_progress(v->path) > 0) it->started++;
        if (v->mtime > it->newest) it->newest = v->mtime;
    }
    if (B.nitems > 1) qsort(B.items, (size_t)B.nitems, sizeof(Item), cmp_items);
    B.ncont = at_top() ? hist_continue(B.cont, CONT_MAX) : 0;
    as_list_set(&B.shelf, B.ncont, AS_CLAMP(B.shelf.index, 0, AS_MAX(0, B.ncont - 1)));
    B.grid.cols = COLS;
    B.grid.count = B.nitems;
    B.grid.index = AS_CLAMP(B.grid.index, 0, AS_MAX(0, B.nitems - 1));
    /* keep the place: the same video or folder, wherever it now sits */
    if (B.focus_path[0]) {
        for (int k = 0; k < B.ncont; k++) if (B.zone == 0 && !strcmp(L.v[B.cont[k]].path, B.focus_path)) B.shelf.index = k;
        for (int k = 0; k < B.nitems; k++) if (B.zone == 1 && !strcmp(item_key(&B.items[k]), B.focus_path)) B.grid.index = k;
    }
    if (!B.focus_path[0] && B.ncont) B.zone = 0;   /* nothing chosen yet: start on Continue */
    if (B.zone == 0 && !B.ncont) B.zone = 1;
    if (B.zone == 1 && !B.nitems && B.ncont) B.zone = 0;
    B.reveal = true;
}

static void remember_focus(void) {
    if (B.zone == 0 && B.ncont) snprintf(B.focus_path, sizeof B.focus_path, "%s", L.v[B.cont[B.shelf.index]].path);
    else if (B.nitems) snprintf(B.focus_path, sizeof B.focus_path, "%s", item_key(&B.items[B.grid.index]));
}

/* Open a folder of the library. focus: the video or folder path to land on ("" for the first). */
static void open_dir(const char *dir, const char *focus) {
    snprintf(B.cwd, sizeof B.cwd, "%s", dir);
    snprintf(B.focus_path, sizeof B.focus_path, "%s", focus ? focus : "");
    B.zone = 1;
    B.grid.index = 0;
    B.shelf.index = 0;
    build();
    if (!B.focus_path[0] && B.ncont) B.zone = 0;   /* back at the top: Continue first */
    B.scroll = B.target = 0;
    as_input_consume();
}

static void go_up(void) {
    if (at_top()) return;
    char up[MC_PATH], from[MC_PATH];
    snprintf(from, sizeof from, "%s", B.cwd);
    mc_dirname(B.cwd, up, sizeof up);
    if (!inside(up, S.root) && strcmp(up, S.root)) snprintf(up, sizeof up, "%s", S.root);
    open_dir(up, from);
}

/* ------------------------------------------------------------------ folders view */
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
    char d[MC_PATH];
    mc_dirname(path, d, sizeof d);
    if (S.view == MC_VIEW_LIBRARY) { open_dir(d, path); return; }
    folders_ready();
    snprintf(B.br.remember, sizeof B.br.remember, "%s", mc_basename(path));
    mc_browser_go(&B.br, d);
}

/* ------------------------------------------------------------------ options menu */
enum { M_RESUME, M_START, M_WATCHED, M_FOLDER };
static int g_menu_map[4];
static void open_menu(const char *path, bool show_folder) {
    snprintf(B.menu_path, sizeof B.menu_path, "%s", path);
    char title[192];
    video_title(path, title, sizeof title);
    McMenuItem it[4];
    int n = 0;
    bool prog = hist_progress(path) > 0, watched = hist_watched(path);
    if (prog) { it[n] = (McMenuItem){ as_icon_play, "Resume", NULL, false }; g_menu_map[n++] = M_RESUME; }
    it[n] = (McMenuItem){ prog ? as_icon_refresh : as_icon_play, prog ? "Play from start" : "Play", NULL, false }; g_menu_map[n++] = M_START;
    it[n] = (McMenuItem){ watched ? as_icon_close : as_icon_check, watched ? "Mark as unwatched" : "Mark as watched", NULL, false }; g_menu_map[n++] = M_WATCHED;
    if (show_folder) { it[n] = (McMenuItem){ as_icon_folder, "Go to folder", NULL, false }; g_menu_map[n++] = M_FOLDER; }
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
        build();
        break;
    }
    case M_FOLDER: browse_reveal(p); break;
    }
}

/* ------------------------------------------------------------------ lifecycle */
void browse_enter(void) {
    if (!B.init) { B.init = true; B.zone = 0; }
    remember_focus();
    build();
    if (B.br_ready) mc_browser_refresh(&B.br);
}

void browse_root_changed(void) {
    if (B.br_ready) mc_dir_free(&B.br.dir);
    B.br_ready = false;
    B.cwd[0] = 0;
    B.focus_path[0] = 0;
}

void browse_library_changed(void) {
    remember_focus();
    build();
    if (B.br_ready) mc_browser_refresh(&B.br);
    thumbs_prefetch();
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

/* ------------------------------------------------------------------ library */
static AsHit g_shelf_hit;
static AsGesture shelf_item(int i, AsRect r, bool focused, void *u) {
    (void)u;
    int vi = B.cont[i];
    char key[MC_PATH + 4], meta[64];
    AsArt a = video_art(vi, key, sizeof key);
    cover_meta(vi, meta, sizeof meta);
    a.meta = meta;
    return as_cover(as_idx(as_id("lib.cont"), i), r, COVER_W / COVER_H, &a, focused);
}

/* the focused item's art, for the ambient light (only once a real image has loaded) */
static void ambient_for_focus(void) {
    char key[MC_PATH * 2 + 8];
    AsArt a;
    if (B.zone == 0 && B.ncont) a = video_art(B.cont[B.shelf.index], key, sizeof key);
    else if (B.nitems) {
        const Item *it = &B.items[B.grid.index];
        a = it->folder ? folder_art(it, key, sizeof key) : video_art(it->vi, key, sizeof key);
    } else return;
    as_ambient(a.image ? as_art_color(&a) : as_hexa(0, 0));   /* no art yet: let the light fade */
}

static void activate(int k) {
    const Item *it = &B.items[k];
    if (it->folder) { char d[MC_PATH]; snprintf(d, sizeof d, "%s", it->dir); open_dir(d, ""); }
    else play(it->vi, false);
}

static void library_top(AsRect bar) {
    if (at_top()) {
        as_txt_fit(AS_T_HEADING, "Library", bar.x, roundf(as_cy(bar) - as_txt_h(AS_T_HEADING) * 0.5f), as_right(bar) - bar.x - AS_U(20),
                   TH->text, AS_AL_LEFT);
    } else {
        AsRect back = as_rect(bar.x, bar.y, AS_GLYPH + AS_U(2), bar.h);
        as_glyph(AS_BACK, bar.x + AS_GLYPH * 0.5f, as_cy(bar), AS_GLYPH);
        if (as_touch_item(as_id("lib.back"), back, 0) == AS_G_TAP) go_up();
        float tx = bar.x + AS_GLYPH + AS_U(2);
        as_txt_fit(AS_T_HEADING, mc_basename(B.cwd), tx, roundf(as_cy(bar) - as_txt_h(AS_T_HEADING) * 0.5f),
                   as_right(bar) - tx - AS_U(20), TH->text, AS_AL_LEFT);
    }
    scan_note(bar);
    as_status(as_right(bar), as_cy(bar));
}

static void library_frame(bool input) {
    AsRect body = as_frame_body();
    if (empty_library(body)) return;
    const float gap = AS_U(4);
    const bool cont = B.ncont > 0;
    const float cont_h = cont ? SECTION_H + COVER_FULL_H + AS_U(3) : 0;
    const float head_h = cont && B.nitems ? SECTION_H : 0;
    const float grid_y = cont_h + head_h;
    const int rows = (B.nitems + COLS - 1) / COLS;
    const float content_h = grid_y + rows * ROW_H;
    AsRect area = body;
    float max = AS_MAX(0.f, content_h - area.h);

    const int pz = B.zone, pg = B.grid.index;
    if (input) {
        if (as_pressed(AS_SELECT)) {
            remember_focus();
            B.sort ^= 1;
            build();
            as_toast_show(AS_TOAST_INFO, B.sort ? "Newest first" : "A\xE2\x80\x93Z");
        }
        if (B.zone == 0) {
            if (as_nav(AS_LEFT) || as_nav(AS_RIGHT)) as_list_nav(&B.shelf, true, 4.4f);
            if (as_nav(AS_DOWN) && B.nitems) { B.zone = 1; B.grid.index = AS_MIN(B.grid.index, COLS - 1); as_input_consume(); }
        } else if (B.nitems) {
            if (as_nav(AS_UP) && as_grid_row(&B.grid) == 0) { if (cont) { B.zone = 0; as_input_consume(); } }
            else if (as_nav(AS_UP) || as_nav(AS_DOWN) || as_nav(AS_LEFT) || as_nav(AS_RIGHT)) as_grid_nav(&B.grid, 2.f);
        }
        if (as_pressed(AS_BACK) && !at_top()) { go_up(); return; }
    }
    /* keep the focused row on screen when focus moves by button (or lands after a rebuild) */
    if (B.zone != pz || B.grid.index != pg || B.reveal) {
        B.reveal = false;
        {
            if (B.zone == 0) B.target = 0;
            else {
                int r = as_grid_row(&B.grid);
                float top = grid_y + r * ROW_H, bot = top + COVER_FULL_H;
                if (r == 0) B.target = bot > area.h - AS_U(2) ? cont_h : 0;   /* the section header at the top, never half a shelf */
                else {
                    if (top < B.target + AS_U(1)) B.target = top - AS_U(1);
                    if (bot > B.target + area.h - AS_U(2)) B.target = bot - area.h + AS_U(2);
                }
            }
        }
    }
    B.target = AS_CLAMP(B.target, 0, max);
    B.scroll = as_touch_scroll(as_id("lib.v"), as_rect(0, area.y, AS_SCREEN_W, area.h), false, &B.target, 1.f, max);
    float y0 = area.y - B.scroll;

    as_clip_push(as_rect(0, area.y - AS_U(2), AS_SCREEN_W, area.h + AS_U(2) + AS_HALF));
    int tapped = -1, held = -1;
    if (cont) {
        char n[16];
        snprintf(n, sizeof n, "%d", B.ncont);
        as_section(as_rect(area.x, roundf(y0), area.w, AS_U(4)), "Continue watching", n);
        AsHit h = as_shelf(as_id("lib.shelf"), as_rect(area.x, roundf(y0 + SECTION_H), area.w, COVER_FULL_H), &B.shelf,
                           COVER_W, gap, B.zone == 0, shelf_item, NULL);
        g_shelf_hit = h;
        if (head_h) {
            int nf = 0;
            for (int k = 0; k < B.nitems; k++) nf += B.items[k].folder;
            const char *t = nf == B.nitems ? "Folders" : nf ? "Folders and videos" : "Videos";
            as_section(as_rect(area.x, roundf(y0 + cont_h), area.w, AS_U(4)), t, SORTS[B.sort]);
        }
    } else g_shelf_hit = (AsHit){ 0 };
    int first = AS_MAX(0, (int)floorf((B.scroll - grid_y) / ROW_H)) * COLS;
    int last = AS_MIN(B.nitems - 1, ((int)ceilf((B.scroll - grid_y + area.h) / ROW_H) + 1) * COLS - 1);
    for (int pass = 0; pass < 2; pass++)   /* the focused cover last, so its lift draws on top */
        for (int k = first; k <= last; k++) {
            bool f = B.zone == 1 && k == B.grid.index;
            if ((pass == 1) != f) continue;
            const Item *it = &B.items[k];
            int r = k / COLS, c = k % COLS;
            char key[MC_PATH * 2 + 8], meta[64];
            AsArt a;
            if (it->folder) { a = folder_art(it, key, sizeof key); folder_meta(it, meta, sizeof meta); }
            else { a = video_art(it->vi, key, sizeof key); cover_meta(it->vi, meta, sizeof meta); }
            a.meta = meta;
            AsRect rr = as_rect(area.x + c * (COVER_W + gap), roundf(y0 + grid_y + r * ROW_H), COVER_W, COVER_FULL_H);
            AsGesture g = as_cover(as_idx(as_id("lib.item"), mc_hash(item_key(it))), rr, COVER_W / COVER_H, &a, f);
            if (g == AS_G_TAP) tapped = k;
            else if (g == AS_G_LONG_PRESS) held = k;
        }
    as_clip_pop();

    if (B.nitems == 0 && !cont) {
        as_empty(area, as_icon_folder, "Nothing here", "This folder has no videos.", AS_NO_BTN, NULL);
        return;
    }
    /* touch */
    if (g_shelf_hit.gesture == AS_G_TAP) {
        if (B.zone == 0 && g_shelf_hit.index == B.shelf.index) play(B.cont[g_shelf_hit.index], false);
        else { B.zone = 0; as_list_focus(&B.shelf, g_shelf_hit.index, 4.4f); }
    } else if (g_shelf_hit.gesture == AS_G_LONG_PRESS) {
        B.zone = 0;
        as_list_focus(&B.shelf, g_shelf_hit.index, 4.4f);
        open_menu(L.v[B.cont[g_shelf_hit.index]].path, true);
    }
    if (tapped >= 0) {
        if (B.zone == 1 && tapped == B.grid.index) { activate(tapped); return; }
        B.zone = 1;
        B.grid.index = tapped;
    } else if (held >= 0) {
        B.zone = 1;
        B.grid.index = held;
        if (!B.items[held].folder) open_menu(L.v[B.items[held].vi].path, false);
    }
    ambient_for_focus();
    /* buttons on the focused item */
    if (input) {
        if (B.zone == 0 && B.ncont) {
            int vi = B.cont[B.shelf.index];
            if (as_pressed(AS_CONFIRM)) play(vi, false);
            else if (as_pressed(AS_SQUARE)) play(vi, true);
            else if (as_pressed(AS_TRIANGLE)) open_menu(L.v[vi].path, true);
        } else if (B.nitems) {
            const Item *it = &B.items[B.grid.index];
            if (as_pressed(AS_CONFIRM)) activate(B.grid.index);
            else if (!it->folder && as_pressed(AS_SQUARE) && hist_progress(L.v[it->vi].path) > 0) play(it->vi, true);
            else if (!it->folder && as_pressed(AS_TRIANGLE)) open_menu(L.v[it->vi].path, false);
        }
    }
    remember_focus();
}

/* ------------------------------------------------------------------ folders view */
static void folders_frame(bool input) {
    folders_ready();
    AsRect bar = as_frame_top();
    char crumb[MC_PATH];
    mc_browser_crumb(&B.br, crumb, sizeof crumb, as_right(bar) - bar.x - AS_U(20));
    as_txt_fit(AS_T_HEADING, crumb, bar.x, roundf(as_cy(bar) - as_txt_h(AS_T_HEADING) * 0.5f), as_right(bar) - bar.x - AS_U(20), TH->text, AS_AL_LEFT);
    as_status(as_right(bar), as_cy(bar));
    as_ambient(as_hexa(0, 0));
    int idx;
    McBrowserEvent ev = mc_browser_frame(&B.br, as_frame_body(), input, &idx);
    char path[MC_PATH];
    if (ev == MC_BR_OPEN) { mc_browser_path(&B.br, idx, path, sizeof path); player_start(path, false); }
    else if (ev == MC_BR_OPTIONS && !B.br.at_roots && idx < B.br.dir.n && !B.br.dir.e[idx].dir) {
        mc_browser_path(&B.br, idx, path, sizeof path);
        open_menu(path, false);
    }
}

/* ------------------------------------------------------------------ frame */
void browse_frame(void) {
    bool menu = mc_menu_active(&B.menu);
    bool input = !menu;
    bool folders = S.view == MC_VIEW_FOLDERS;
    if (input && as_pressed(AS_START)) { go(SC_SETTINGS); return; }
    as_backdrop();
    if (folders) folders_frame(input);
    else {
        library_top(as_frame_top());
        library_frame(input);
    }
    /* hints */
    AsHint h[6];
    int n = 0;
    if (folders) {
        bool file = !B.br.at_roots && B.br.list.index < B.br.dir.n && B.br.dir.n && !B.br.dir.e[B.br.list.index].dir;
        h[n++] = (AsHint){ AS_CONFIRM, 0, file ? "Play" : "Open" };
        if (file) h[n++] = (AsHint){ AS_TRIANGLE, 0, "Options" };
        if (!B.br.at_roots) h[n++] = (AsHint){ AS_BACK, 0, "Up" };
    } else if (L.n) {
        bool folder = B.zone == 1 && B.nitems && B.items[B.grid.index].folder;
        int vi = B.zone == 0 && B.ncont ? B.cont[B.shelf.index] : (B.nitems && !folder ? B.items[B.grid.index].vi : -1);
        bool prog = vi >= 0 && hist_progress(L.v[vi].path) > 0;
        if (folder) h[n++] = (AsHint){ AS_CONFIRM, 0, "Open" };
        else if (vi >= 0) {
            h[n++] = (AsHint){ AS_CONFIRM, 0, prog ? "Resume" : "Play" };
            if (prog) h[n++] = (AsHint){ AS_SQUARE, 0, "Start over" };
            h[n++] = (AsHint){ AS_TRIANGLE, 0, "Options" };
        }
        if (!at_top()) h[n++] = (AsHint){ AS_BACK, 0, "Back" };
        h[n++] = (AsHint){ AS_SELECT, 0, B.sort ? "Sort: Newest" : "Sort: A\xE2\x80\x93Z" };
    }
    h[n++] = (AsHint){ AS_START, 0, "Settings" };
    as_hints(as_frame_hints(), h, n);
    menu_frame();
}
