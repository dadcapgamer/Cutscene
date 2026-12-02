/* The library index (a recursive scan of the library folder, cached in library.tsv) and the
 * watch history (history.tsv). The scan runs on a worker thread and builds a whole new Lib; the
 * main thread swaps it in with lib_poll(), so screens never see a half-built library. */
#include "cutscene.h"
#include <SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <ctype.h>

const char *const CUTSCENE_EXTS[] = { "mp4", "m4v", NULL };

Lib L;
static Lib g_next;
static SDL_mutex *g_mu;
static SDL_Thread *g_th;
static volatile int g_scanning, g_found, g_ready;
static char g_root[MC_PATH];

#define MAX_FILES 3000
#define MAX_DEPTH 6

/* ------------------------------------------------------------------ cache */
typedef struct { char *path, *title; long long size, mtime; int dur; } CacheRow;
static CacheRow *g_cache;
static int g_ncache;

static void clean(char *s) { for (; *s; s++) if (*s == '\t' || *s == '\n' || *s == '\r') *s = ' '; }

static void cache_load(void) {
    char p[MC_PATH];
    mc_data_path(p, sizeof p, "library.tsv");
    char *b = mc_read_file(p, NULL, 8 * 1024 * 1024);
    if (!b) return;
    int cap = 0;
    for (char *line = strtok(b, "\n"); line; line = strtok(NULL, "\n")) {
        char *f[5];
        int n = 0;
        for (char *s = line; n < 5; n++) {
            f[n] = s;
            char *t = strchr(s, '\t');
            if (!t) { n++; break; }
            *t = 0;
            s = t + 1;
        }
        if (n < 5) continue;
        if (g_ncache == cap) { cap = cap ? cap * 2 : 256; g_cache = realloc(g_cache, sizeof(CacheRow) * (size_t)cap); }
        CacheRow *r = &g_cache[g_ncache++];
        r->path = strdup(f[0]);
        r->size = atoll(f[1]);
        r->mtime = atoll(f[2]);
        r->dur = atoi(f[3]);
        r->title = strdup(f[4]);
    }
    free(b);
}

static CacheRow *cache_find(const char *path) {
    for (int i = 0; i < g_ncache; i++) if (!strcmp(g_cache[i].path, path)) return &g_cache[i];
    return NULL;
}

static void cache_save(const Lib *l) {
    size_t cap = 256, n = 0;
    for (int i = 0; i < l->n; i++) cap += strlen(l->v[i].path) + strlen(l->v[i].title) + 64;
    char *b = malloc(cap);
    if (!b) return;
    for (int i = 0; i < l->n; i++) {
        const Video *v = &l->v[i];
        n += (size_t)snprintf(b + n, cap - n, "%s\t%lld\t%lld\t%d\t%s\n", v->path, v->size, v->mtime, v->dur_ms, v->title);
    }
    char p[MC_PATH];
    mc_data_path(p, sizeof p, "library.tsv");
    mc_write_file(p, b, n);
    free(b);
}

/* ------------------------------------------------------------------ titles */
static int not_prefix_ci(const char *s, const char *prefix) {
    for (; *prefix; s++, prefix++) if (tolower((unsigned char)*s) != *prefix) return 1;
    return 0;
}

/* "Breaking.Bad.S01E01" -> "Breaking Bad S01E01"; a bare "S02E01" borrows its folder's name. */
static void tidy_name(const char *path, char *out, size_t n) {
    char t[256];
    mc_pretty_name(path, t, sizeof t, false);
    if (!strchr(t, ' ') && strchr(t, '.')) for (char *p = t; *p; p++) if (*p == '.') *p = ' ';
    if ((t[0] == 'S' || t[0] == 's') && isdigit((unsigned char)t[1])) {
        char d[MC_PATH];
        mc_dirname(path, d, sizeof d);
        /* "Show/Season 1/S01E01.mp4": the show is one folder further up */
        if (!not_prefix_ci(mc_basename(d), "season") || !not_prefix_ci(mc_basename(d), "specials")) {
            char up[MC_PATH];
            mc_dirname(d, up, sizeof up);
            snprintf(d, sizeof d, "%s", up);
        }
        const char *dn = mc_basename(d);
        if (dn[0] && strcmp(d, g_root) && strcmp(d, S.root)) { snprintf(out, n, "%s %s", dn, t); return; }
    }
    snprintf(out, n, "%s", t);
}

/* ------------------------------------------------------------------ scan (worker) */
static void add_video(Lib *l, int *cap, const char *path, long long size, long long mtime) {
    if (l->n >= MAX_FILES) return;
    if (l->n == *cap) { *cap = *cap ? *cap * 2 : 128; l->v = realloc(l->v, sizeof(Video) * (size_t)*cap); }
    Video *v = &l->v[l->n];
    memset(v, 0, sizeof *v);
    v->path = strdup(path);
    v->size = size;
    v->mtime = mtime;
    CacheRow *c = cache_find(path);
    if (c && c->size == size && c->mtime == mtime) {
        v->title = strdup(c->title);
        v->dur_ms = c->dur;
    } else {
        McTags t;
        char title[256] = "";
        if (mc_tags_read(path, &t) && t.title[0]) snprintf(title, sizeof title, "%s", t.title);
        else tidy_name(path, title, sizeof title);
        clean(title);
        v->title = strdup(title);
        v->dur_ms = t.duration_ms;
    }
    char d[MC_PATH];
    mc_dirname(path, d, sizeof d);
    v->dir = strdup(d);
    v->dir_name = mc_basename(v->dir);
    if (!v->dir_name[0]) v->dir_name = v->dir;
    l->n++;
    g_found = l->n;
}

static void walk(Lib *l, int *cap, const char *dir, int depth) {
    if (depth > MAX_DEPTH || l->n >= MAX_FILES) return;
    McDir d;
    if (!mc_dir_read(dir, &d, CUTSCENE_EXTS, false)) return;
    for (int i = 0; i < d.n && l->n < MAX_FILES; i++) {
        char p[MC_PATH];
        mc_path_join(p, sizeof p, dir, d.e[i].name);
        if (d.e[i].dir) {
            /* the app's own data folders hold no videos of yours */
            if (!mc_strcasecmp(d.e[i].name, "data") && mc_is_root(dir)) continue;
            walk(l, cap, p, depth + 1);
        } else add_video(l, cap, p, d.e[i].size, d.e[i].mtime);
    }
    mc_dir_free(&d);
}

static Lib *g_sort_lib;
static int cmp_recent(const void *a, const void *b) {
    const Video *x = &g_sort_lib->v[*(const int *)a], *y = &g_sort_lib->v[*(const int *)b];
    if (x->mtime != y->mtime) return x->mtime > y->mtime ? -1 : 1;
    return mc_natcmp(x->title, y->title);
}
static int cmp_coll(const void *a, const void *b) { return mc_natcmp(((const Coll *)a)->name, ((const Coll *)b)->name); }

static void build_groups(Lib *l) {
    l->recent = malloc(sizeof(int) * (size_t)(l->n ? l->n : 1));
    for (int i = 0; i < l->n; i++) l->recent[i] = i;
    g_sort_lib = l;
    if (l->n > 1) qsort(l->recent, (size_t)l->n, sizeof(int), cmp_recent);
    /* collections: one per folder, in the walk's natural order inside */
    l->c = calloc((size_t)(l->n ? l->n : 1), sizeof(Coll));
    for (int i = 0; i < l->n; i++) {
        Video *v = &l->v[i];
        int k = -1;
        for (int j = 0; j < l->nc; j++) if (!strcmp(l->c[j].dir, v->dir)) { k = j; break; }
        if (k < 0) {
            k = l->nc++;
            l->c[k].dir = v->dir;
            l->c[k].name = v->dir_name;
            l->c[k].items = malloc(sizeof(int) * (size_t)l->n);
        }
        Coll *c = &l->c[k];
        c->items[c->n++] = i;
        if (v->mtime > c->newest) c->newest = v->mtime;
    }
    if (l->nc > 1) qsort(l->c, (size_t)l->nc, sizeof(Coll), cmp_coll);
    for (int j = 0; j < l->nc; j++) for (int k = 0; k < l->c[j].n; k++) l->v[l->c[j].items[k]].coll = j;
}

static void lib_free(Lib *l) {
    for (int i = 0; i < l->n; i++) { free(l->v[i].path); free(l->v[i].title); free(l->v[i].dir); }
    for (int j = 0; j < l->nc; j++) free(l->c[j].items);
    free(l->v); free(l->c); free(l->recent);
    memset(l, 0, sizeof *l);
}

static int scan_thread(void *arg) {
    (void)arg;
    mc_thread_background();
    Lib l;
    memset(&l, 0, sizeof l);
    int cap = 0;
    walk(&l, &cap, g_root, 0);
    build_groups(&l);
    cache_save(&l);
    SDL_LockMutex(g_mu);
    lib_free(&g_next);
    g_next = l;
    g_ready = 1;
    g_scanning = 0;
    SDL_UnlockMutex(g_mu);
    return 0;
}

void lib_init(void) {
    g_mu = SDL_CreateMutex();
    cache_load();
    /* start from the cache so the library is there at once; a scan then refreshes it */
    int cap = 0;
    Lib l;
    memset(&l, 0, sizeof l);
    for (int i = 0; i < g_ncache; i++) {
        if (strncmp(g_cache[i].path, S.root, strlen(S.root))) continue;
        add_video(&l, &cap, g_cache[i].path, g_cache[i].size, g_cache[i].mtime);
    }
    (void)cap;
    build_groups(&l);
    L = l;
    g_found = 0;
}

void lib_scan(void) {
    if (g_scanning) return;
    if (g_th) { SDL_WaitThread(g_th, NULL); g_th = NULL; }
    snprintf(g_root, sizeof g_root, "%s", S.root);
    g_scanning = 1;
    g_found = 0;
    g_th = SDL_CreateThreadWithStackSize(scan_thread, "cutscene_scan", 128 * 1024, NULL);
    if (!g_th) g_scanning = 0;
}

bool lib_poll(void) {
    if (!g_ready) return false;
    SDL_LockMutex(g_mu);
    lib_free(&L);
    L = g_next;
    memset(&g_next, 0, sizeof g_next);
    g_ready = 0;
    SDL_UnlockMutex(g_mu);
    return true;
}

bool lib_scanning(int *found) { if (found) *found = g_found; return g_scanning; }

int lib_find(const char *path) {
    for (int i = 0; i < L.n; i++) if (!strcmp(L.v[i].path, path)) return i;
    return -1;
}

void video_title(const char *path, char *out, size_t n) {
    int i = lib_find(path);
    if (i >= 0) snprintf(out, n, "%s", L.v[i].title);
    else tidy_name(path, out, n);
}

/* Neighbours in the folder, straight from the disk so it works for any folder. */
static bool neighbour(const char *path, int dir, char *out, size_t n) {
    char d[MC_PATH];
    mc_dirname(path, d, sizeof d);
    McDir ls;
    if (!mc_dir_read(d, &ls, CUTSCENE_EXTS, false)) return false;
    const char *me = mc_basename(path);
    bool ok = false;
    for (int i = 0; i < ls.n; i++) {
        if (ls.e[i].dir || mc_strcasecmp(ls.e[i].name, me)) continue;
        for (int j = i + dir; j >= 0 && j < ls.n; j += dir)
            if (!ls.e[j].dir) { mc_path_join(out, n, d, ls.e[j].name); ok = true; break; }
        break;
    }
    mc_dir_free(&ls);
    return ok;
}
bool lib_next_in_folder(const char *path, char *out, size_t n) { return neighbour(path, 1, out, n); }
bool lib_prev_in_folder(const char *path, char *out, size_t n) { return neighbour(path, -1, out, n); }

/* ------------------------------------------------------------------ history */
static Hist *g_hist;
static int g_nhist, g_hcap;
static bool g_hdirty;

void hist_load(void) {
    char p[MC_PATH];
    mc_data_path(p, sizeof p, "history.tsv");
    char *b = mc_read_file(p, NULL, 4 * 1024 * 1024);
    if (!b) return;
    for (char *line = strtok(b, "\n"); line; line = strtok(NULL, "\n")) {
        char path[MC_PATH];
        int pos, dur, w;
        long long last;
        char *tab = strchr(line, '\t');
        if (!tab) continue;
        snprintf(path, sizeof path, "%.*s", (int)(tab - line), line);
        if (sscanf(tab + 1, "%d\t%d\t%d\t%lld", &pos, &dur, &w, &last) != 4) continue;
        if (g_nhist == g_hcap) { g_hcap = g_hcap ? g_hcap * 2 : 64; g_hist = realloc(g_hist, sizeof(Hist) * (size_t)g_hcap); }
        Hist *h = &g_hist[g_nhist++];
        snprintf(h->path, sizeof h->path, "%s", path);
        h->pos_ms = pos; h->dur_ms = dur; h->watched = w != 0; h->last = last;
    }
    free(b);
}

void hist_save(void) {
    if (!g_hdirty) return;
    size_t cap = (size_t)g_nhist * (MC_PATH + 64) + 1, n = 0;
    char *b = malloc(cap);
    if (!b) return;
    for (int i = 0; i < g_nhist; i++) {
        const Hist *h = &g_hist[i];
        n += (size_t)snprintf(b + n, cap - n, "%s\t%d\t%d\t%d\t%lld\n", h->path, h->pos_ms, h->dur_ms, h->watched, h->last);
    }
    char p[MC_PATH];
    mc_data_path(p, sizeof p, "history.tsv");
    if (mc_write_file(p, b, n)) g_hdirty = false;
    free(b);
}

Hist *hist_get(const char *path) {
    for (int i = 0; i < g_nhist; i++) if (!strcmp(g_hist[i].path, path)) return &g_hist[i];
    return NULL;
}

static Hist *hist_touch(const char *path) {
    Hist *h = hist_get(path);
    if (!h) {
        if (g_nhist == g_hcap) { g_hcap = g_hcap ? g_hcap * 2 : 64; g_hist = realloc(g_hist, sizeof(Hist) * (size_t)g_hcap); }
        h = &g_hist[g_nhist++];
        memset(h, 0, sizeof *h);
        snprintf(h->path, sizeof h->path, "%s", path);
    }
    g_hdirty = true;
    return h;
}

void hist_update(const char *path, int pos_ms, int dur_ms) {
    Hist *h = hist_touch(path);
    h->pos_ms = pos_ms;
    if (dur_ms > 0) h->dur_ms = dur_ms;
    h->last = (long long)time(NULL);
    /* the last 5% counts as watched (credits) */
    if (h->dur_ms > 0 && pos_ms >= h->dur_ms * 95LL / 100) { h->watched = true; h->pos_ms = 0; }
    else if (pos_ms > 5000) h->watched = false;
}

void hist_set_watched(const char *path, bool watched, int dur_ms) {
    Hist *h = hist_touch(path);
    h->watched = watched;
    h->pos_ms = 0;
    if (dur_ms > 0) h->dur_ms = dur_ms;
    if (watched) h->last = (long long)time(NULL);
}

float hist_progress(const char *path) {
    Hist *h = hist_get(path);
    if (!h || h->watched || h->pos_ms <= 5000 || h->dur_ms <= 0) return 0;
    return AS_CLAMP((float)h->pos_ms / h->dur_ms, 0.02f, 1.f);
}
bool hist_watched(const char *path) { Hist *h = hist_get(path); return h && h->watched; }

static int cmp_last(const void *a, const void *b) {
    long long x = hist_get(L.v[*(const int *)a].path)->last, y = hist_get(L.v[*(const int *)b].path)->last;
    return x > y ? -1 : x < y ? 1 : 0;
}
int hist_continue(int *out, int max) {
    int *all = malloc(sizeof(int) * (size_t)(L.n ? L.n : 1)), n = 0;
    if (!all) return 0;
    for (int i = 0; i < L.n; i++) if (hist_progress(L.v[i].path) > 0) all[n++] = i;
    if (n > 1) qsort(all, (size_t)n, sizeof(int), cmp_last);
    n = AS_MIN(n, max);
    memcpy(out, all, sizeof(int) * (size_t)n);
    free(all);
    return n;
}

/* ------------------------------------------------------------------ text */
void fmt_minutes(int ms, char *out, size_t n) {
    int m = (ms + 30000) / 60000;
    if (ms <= 0) { out[0] = 0; return; }
    if (m < 1) snprintf(out, n, "%d s", ms / 1000);
    else if (m < 60) snprintf(out, n, "%d min", m);
    else snprintf(out, n, "%d h %d min", m / 60, m % 60);
}

void video_meta(int vi, char *out, size_t n) {
    const Video *v = &L.v[vi];
    Hist *h = hist_get(v->path);
    int dur = v->dur_ms ? v->dur_ms : h ? h->dur_ms : 0;
    char d[32] = "", left[48] = "";
    fmt_minutes(dur, d, sizeof d);
    if (h && !h->watched && h->pos_ms > 5000 && dur > 0) {
        char m[32];
        fmt_minutes(dur - h->pos_ms, m, sizeof m);
        snprintf(left, sizeof left, "%s left", m);
    } else if (h && h->watched) snprintf(left, sizeof left, "Watched");
    size_t k = (size_t)snprintf(out, n, "%s", v->dir_name);
    if (d[0] && k < n) k += (size_t)snprintf(out + k, n - k, "  \xC2\xB7  %s", d);
    if (left[0] && k < n) snprintf(out + k, n - k, "  \xC2\xB7  %s", left);
}
