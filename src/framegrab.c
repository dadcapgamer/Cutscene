/* Fast thumbnail frames: read the MP4's sample tables, find the keyframe nearest a time, and
 * decode just that access unit (plus a few after it, if the decoder holds frames back for
 * reordering) on the hardware H.264 decoder, straight to RGBA. No SceAvPlayer: that takes
 * ~1.5 s to start and then hands frames out in real time.
 *
 * The MP4 part is portable, so it can be checked on desktop; the decoder part is Vita only. */
#include "framegrab.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Raw file reads: the C library's buffered reads go through the card in small pieces (1.1 MB of
 * index took 430 ms on a Vita); one large read per table is several times faster. */
#ifdef __vita__
#include <psp2/io/fcntl.h>
static int fio_open(const char *p) { int fd = sceIoOpen(p, SCE_O_RDONLY, 0); return fd < 0 ? -1 : fd; }
static void fio_close(int fd) { sceIoClose(fd); }
static int64_t fio_size(int fd) { return sceIoLseek(fd, 0, SCE_SEEK_END); }
static bool fio_read(int fd, uint64_t off, void *b, size_t n) {
    if (sceIoLseek(fd, (SceOff)off, SCE_SEEK_SET) != (SceOff)off) return false;
    for (size_t got = 0; got < n;) { int r = sceIoRead(fd, (uint8_t *)b + got, (SceSize)(n - got)); if (r <= 0) return false; got += (size_t)r; }
    return true;
}
#else
#include <fcntl.h>
#include <unistd.h>
static int fio_open(const char *p) { return open(p, O_RDONLY); }
static void fio_close(int fd) { close(fd); }
static int64_t fio_size(int fd) { return (int64_t)lseek(fd, 0, SEEK_END); }
static bool fio_read(int fd, uint64_t off, void *b, size_t n) {
    if (lseek(fd, (off_t)off, SEEK_SET) != (off_t)off) return false;
    for (size_t got = 0; got < n;) { ssize_t r = read(fd, (uint8_t *)b + got, n - got); if (r <= 0) return false; got += (size_t)r; }
    return true;
}
#endif


static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static uint16_t be16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static uint64_t be64(const uint8_t *p) { return (uint64_t)be32(p) << 32 | be32(p + 4); }

/* A box inside [p, end): fills type/body/len; returns the next box or NULL. */
typedef struct { const uint8_t *body; uint64_t len; char type[5]; } Box;
static const uint8_t *box_next(const uint8_t *p, const uint8_t *end, Box *b) {
    if (end - p < 8) return NULL;
    uint64_t sz = be32(p), hdr = 8;
    memcpy(b->type, p + 4, 4); b->type[4] = 0;
    if (sz == 1) { if (end - p < 16) return NULL; sz = be64(p + 8); hdr = 16; }
    else if (sz == 0) sz = (uint64_t)(end - p);
    if (sz < hdr || sz > (uint64_t)(end - p)) return NULL;
    b->body = p + hdr; b->len = sz - hdr;
    return p + sz;
}
static bool child(const uint8_t *p, uint64_t len, const char *type, Box *out) {
    const uint8_t *end = p + len;
    Box b;
    while (p && (p = box_next(p, end, &b))) if (!memcmp(b.type, type, 4)) { *out = b; return true; }
    return false;
}

/* ---- SPS: just enough to read max_num_ref_frames */
typedef struct { const uint8_t *p; size_t n, bit; } Bits;
static int rbit(Bits *b) { if (b->bit >= b->n * 8) return 0; int v = (b->p[b->bit >> 3] >> (7 - (b->bit & 7))) & 1; b->bit++; return v; }
static uint32_t rbits(Bits *b, int k) { uint32_t v = 0; while (k--) v = v << 1 | (uint32_t)rbit(b); return v; }
static uint32_t ue(Bits *b) { int z = 0; while (!rbit(b) && z < 32) z++; return z ? ((1u << z) - 1 + rbits(b, z)) : 0; }
static int32_t se(Bits *b) { uint32_t k = ue(b); return (k & 1) ? (int32_t)((k + 1) / 2) : -(int32_t)(k / 2); }
static void skip_scaling(Bits *b, int n) { int last = 8, next = 8; for (int j = 0; j < n; j++) { if (next) next = (last + se(b) + 256) % 256; last = next ? next : last; } }

static int sps_refs(const uint8_t *sps, size_t n) {
    uint8_t rb[256];   /* drop emulation-prevention bytes */
    size_t m = 0;
    for (size_t i = 1; i < n && m < sizeof rb; i++) {
        if (i >= 3 && sps[i] == 3 && sps[i - 1] == 0 && sps[i - 2] == 0) continue;
        rb[m++] = sps[i];
    }
    Bits b = { rb, m, 0 };
    int profile = (int)rbits(&b, 8);
    rbits(&b, 16);   /* constraints, level */
    ue(&b);          /* sps id */
    if (profile == 100 || profile == 110 || profile == 122 || profile == 244 || profile == 44 || profile == 83 ||
        profile == 86 || profile == 118 || profile == 128 || profile == 138 || profile == 139 || profile == 134) {
        uint32_t chroma = ue(&b);
        if (chroma == 3) rbit(&b);
        ue(&b); ue(&b); rbit(&b);
        if (rbit(&b)) for (int i = 0; i < (chroma == 3 ? 12 : 8); i++) if (rbit(&b)) skip_scaling(&b, i < 6 ? 16 : 64);
    }
    ue(&b);   /* log2_max_frame_num */
    uint32_t poc = ue(&b);
    if (poc == 0) ue(&b);
    else if (poc == 1) { rbit(&b); se(&b); se(&b); uint32_t k = ue(&b); for (uint32_t i = 0; i < k && i < 256; i++) se(&b); }
    return (int)ue(&b);
}

/* ---- the video track's tables, read box by box: the whole index is ~1 MB for a TV episode (mostly
 * per-frame sizes and the audio track), but a thumbnail needs a few KB of it. */
/* A table in the file, read 16 KB at a time as it's walked: a VFR episode's stts alone is
 * ~270 KB (an entry per frame), and the walk stops two minutes in. */
#define TBLOCK (16 * 1024)
typedef struct {
    int fd;
    uint64_t pos;            /* first entry */
    uint32_t n, esz;         /* entries, bytes each */
    uint8_t *buf;
    uint32_t first, have;    /* entries [first, first + have) are in buf */
    uint64_t *bytes;         /* running total read, for the log */
} Table;

static bool tbl_open(int fd, uint64_t body, uint64_t len, uint32_t esz, uint64_t *bytes, Table *t) {
    uint8_t h[8];
    memset(t, 0, sizeof *t);
    if (len < 8 || !fio_read(fd, body, h, 8)) return false;
    t->fd = fd; t->pos = body + 8; t->n = be32(h + 4); t->esz = esz; t->bytes = bytes;
    *bytes += 8;
    return 8 + (uint64_t)t->n * esz <= len;
}
static const uint8_t *tbl_at(Table *t, uint32_t i) {
    if (i >= t->n) return NULL;
    if (!t->buf || i < t->first || i - t->first >= t->have) {
        if (!t->buf && !(t->buf = malloc(TBLOCK))) return NULL;
        uint32_t per = TBLOCK / t->esz, n = t->n - i < per ? t->n - i : per;
        if (!fio_read(t->fd, t->pos + (uint64_t)i * t->esz, t->buf, (size_t)n * t->esz)) { t->have = 0; return NULL; }
        t->first = i; t->have = n;
        *t->bytes += (uint64_t)n * t->esz;
    }
    return t->buf + (size_t)(i - t->first) * t->esz;
}
static uint32_t tbl_u32(Table *t, uint32_t i, int word, bool *ok) {
    const uint8_t *e = tbl_at(t, i);
    if (!e) { *ok = false; return 0; }
    return be32(e + 4 * word);
}

typedef struct {
    uint32_t timescale;
    uint64_t duration;
    uint8_t *stsd;           /* small: read whole */
    uint64_t stsd_len;
    Table stts, stss, stsc, stco;
    bool co64, has_stss;
    uint64_t bytes;
    uint32_t n_samples, fixed_size;
    uint64_t stsz_pos;                           /* file offset of the size entries */
    uint32_t sz_base, sz_n, *sz;                 /* the sizes read: samples [sz_base, sz_base + sz_n) */
    const uint8_t *avcc; uint64_t avcc_len;
    int w, h;
    bool hevc;               /* an H.265 track: nothing on the Vita decodes it */
} Track;

static void track_free(Track *t) { free(t->stsd); free(t->stts.buf); free(t->stss.buf); free(t->stsc.buf); free(t->stco.buf); free(t->sz); memset(t, 0, sizeof *t); }

/* The first box of a type among the boxes in [pos, end) of the file. */
static bool fbox(int fd, uint64_t pos, uint64_t end, const char *type, uint64_t *body, uint64_t *len) {
    uint8_t h[16];
    for (int guard = 0; guard < 256 && pos + 8 <= end; guard++) {
        if (!fio_read(fd, pos, h, 8)) return false;
        uint64_t sz = be32(h), hdr = 8;
        if (sz == 1) { if (!fio_read(fd, pos + 8, h + 8, 8)) return false; sz = be64(h + 8); hdr = 16; }
        else if (sz == 0) sz = end - pos;
        if (sz < hdr || pos + sz > end) return false;
        if (!memcmp(h + 4, type, 4)) { *body = pos + hdr; *len = sz - hdr; return true; }
        pos += sz;
    }
    return false;
}
static uint8_t *fbody(int fd, uint64_t pos, uint64_t len, uint64_t max) {
    if (len > max) return NULL;
    uint8_t *b = malloc(len ? (size_t)len : 1);
    if (b && !fio_read(fd, pos, b, (size_t)len)) { free(b); b = NULL; }
    return b;
}

static bool video_track(int fd, uint64_t *index_bytes, Track *t) {
    memset(t, 0, sizeof *t);
    uint64_t moov, ml, pos, bl, x, xl;
    int64_t fsize = fio_size(fd);
    if (fsize <= 0 || !fbox(fd, 0, (uint64_t)fsize, "moov", &moov, &ml)) return false;
    uint64_t at = moov, end = moov + ml, trak, tl;
    while (fbox(fd, at, end, "trak", &trak, &tl)) {
        at = trak + tl;
        uint64_t mdia, mdl, minf, mil, stbl, sl;
        uint8_t hd[12], md[32];
        if (!fbox(fd, trak, trak + tl, "mdia", &mdia, &mdl) || !fbox(fd, mdia, mdia + mdl, "hdlr", &pos, &bl) || bl < 12 ||
            !fio_read(fd, pos, hd, 12) || memcmp(hd + 8, "vide", 4))
            continue;
        if (!fbox(fd, mdia, mdia + mdl, "mdhd", &pos, &bl) || bl < 24 || !fio_read(fd, pos, md, bl < 32 ? (size_t)bl : 32)) return false;
        t->timescale = be32(md + (md[0] == 1 ? 20 : 12));
        t->duration = md[0] == 1 ? (bl >= 32 ? be64(md + 24) : 0) : be32(md + 16);
        if (!fbox(fd, mdia, mdia + mdl, "minf", &minf, &mil) || !fbox(fd, minf, minf + mil, "stbl", &stbl, &sl)) return false;
        uint64_t se = stbl + sl;
        if (!fbox(fd, stbl, se, "stsd", &x, &xl) || xl < 8 + 86 || !(t->stsd = fbody(fd, x, xl, 64 * 1024))) return false;
        t->stsd_len = xl; t->bytes += xl;
        if (!fbox(fd, stbl, se, "stts", &x, &xl) || !tbl_open(fd, x, xl, 8, &t->bytes, &t->stts)) return false;
        if (!fbox(fd, stbl, se, "stsc", &x, &xl) || !tbl_open(fd, x, xl, 12, &t->bytes, &t->stsc) || !t->stsc.n) return false;
        if (fbox(fd, stbl, se, "stco", &x, &xl)) { if (!tbl_open(fd, x, xl, 4, &t->bytes, &t->stco)) return false; }
        else if (fbox(fd, stbl, se, "co64", &x, &xl)) { if (!tbl_open(fd, x, xl, 8, &t->bytes, &t->stco)) return false; t->co64 = true; }
        else return false;
        if (fbox(fd, stbl, se, "stss", &x, &xl)) { if (!tbl_open(fd, x, xl, 4, &t->bytes, &t->stss)) return false; t->has_stss = true; }
        uint8_t zh[12];
        if (!fbox(fd, stbl, se, "stsz", &x, &xl) || xl < 12 || !fio_read(fd, x, zh, 12)) return false;
        t->fixed_size = be32(zh + 4); t->n_samples = be32(zh + 8); t->stsz_pos = x + 12;
        t->bytes += 12;
        if (!t->fixed_size && 12 + (uint64_t)t->n_samples * 4 > xl) return false;
        const uint8_t *e = t->stsd + 8;   /* first sample entry */
        uint32_t esz = be32(e);
        if (!memcmp(e + 4, "hvc1", 4) || !memcmp(e + 4, "hev1", 4)) { t->hevc = true; return false; }
        if ((memcmp(e + 4, "avc1", 4) && memcmp(e + 4, "avc3", 4)) || esz > t->stsd_len - 8 || esz < 86) return false;
        t->w = be16(e + 32); t->h = be16(e + 34);
        Box avcc;
        if (!child(e + 86, esz - 86, "avcC", &avcc) || avcc.len < 7) return false;
        t->avcc = avcc.body; t->avcc_len = avcc.len;
        *index_bytes = t->bytes;
        return t->timescale && t->n_samples && t->stco.n;
    }
    return false;
}


/* Reads the sizes of samples [first, first + n) (clamped) for sample_size. */
static bool load_sizes(int fd, Track *t, uint32_t first, uint32_t n) {
    if (t->fixed_size) return true;
    if (first >= t->n_samples) return false;
    if (n > t->n_samples - first) n = t->n_samples - first;
    uint8_t *raw = malloc((size_t)n * 4);
    t->sz = malloc((size_t)n * 4);
    if (!raw || !t->sz || !fio_read(fd, t->stsz_pos + 4ull * first, raw, (size_t)n * 4)) { free(raw); return false; }
    for (uint32_t i = 0; i < n; i++) t->sz[i] = be32(raw + 4 * i);
    free(raw);
    t->sz_base = first; t->sz_n = n;
    t->bytes += (uint64_t)n * 4;
    return true;
}
static bool has_size(const Track *t, uint32_t i) { return t->fixed_size || (i >= t->sz_base && i - t->sz_base < t->sz_n); }
static uint32_t sample_size(const Track *t, uint32_t i) { return t->fixed_size ? t->fixed_size : t->sz[i - t->sz_base]; }
static bool chunk_off(Track *t, uint32_t c, uint64_t *off) {
    const uint8_t *e = tbl_at(&t->stco, c);
    if (!e) return false;
    *off = t->co64 ? be64(e) : be32(e);
    return true;
}

/* The chunk holding sample s and that chunk's first sample. */
static bool sample_chunk(Track *t, uint32_t s, uint32_t *chunk, uint32_t *first_in_chunk) {
    uint32_t first = 0;   /* first sample of the current stsc run */
    bool ok = true;
    for (uint32_t e = 0; e < t->stsc.n; e++) {
        uint32_t c0 = tbl_u32(&t->stsc, e, 0, &ok) - 1, per = tbl_u32(&t->stsc, e, 1, &ok);
        uint32_t c1 = e + 1 < t->stsc.n ? tbl_u32(&t->stsc, e + 1, 0, &ok) - 1 : t->stco.n;
        if (!ok || !per || c1 < c0) return false;
        uint64_t run = (uint64_t)(c1 - c0) * per;
        if (s < first + run) {
            uint32_t k = s - first;
            *chunk = c0 + k / per; *first_in_chunk = s - k % per;
            return *chunk < t->stco.n;
        }
        first += (uint32_t)run;
    }
    return false;
}

static bool sample_offset(Track *t, uint32_t s, uint64_t *off) {
    uint32_t c, j0;
    if (!sample_chunk(t, s, &c, &j0)) return false;
    uint64_t o;
    if (!chunk_off(t, c, &o)) return false;
    for (uint32_t j = j0; j < s; j++) { if (!has_size(t, j)) return false; o += sample_size(t, j); }
    *off = o;
    return true;
}

void fg_free(FgKey *k) { if (k->fd > 0) fio_close(k->fd); memset(k, 0, sizeof *k); }

bool fg_locate(const char *path, FgKey *out, char *why, size_t wn) {
    memset(out, 0, sizeof *out);
    int f = fio_open(path);
    if (f < 0) { snprintf(why, wn, "open"); return false; }
    uint64_t ilen = 0;
    Track t;
    bool ok = false;
    if (!video_track(f, &ilen, &t)) { snprintf(why, wn, "%s", t.hevc ? FG_HEVC : "no avc track"); goto done; }
    /* parameter sets */
    const uint8_t *a = t.avcc;
    const uint8_t *aend = a + t.avcc_len;
    int nls = (a[4] & 3) + 1;
    uint8_t ps[1024];
    size_t psn = 0;
    const uint8_t *q = a + 5;
    for (int pass = 0; pass < 2; pass++) {
        if (q >= aend) break;
        int cnt = pass ? *q : (*q & 31);
        q++;
        for (int i = 0; i < cnt; i++) {
            if (aend - q < 2) break;
            uint16_t l = be16(q); q += 2;
            if (l > aend - q || psn + 4 + l > sizeof ps) break;
            if (!pass && !out->refs) out->refs = sps_refs(q, l);
            memcpy(ps + psn, "\0\0\0\1", 4); memcpy(ps + psn + 4, q, l); psn += 4 + (size_t)l; q += l;
        }
    }
    if (!psn) { snprintf(why, wn, "no sps"); goto done; }
    /* the sample at target, then the keyframe at or before it */
    uint64_t tt = t.duration / 10, acc = 0;   /* 10% in, at most two minutes */
    if (tt > 120ull * t.timescale) tt = 120ull * t.timescale;
    out->target_ms = (uint32_t)(tt * 1000 / t.timescale);
    uint32_t s = 0;
    bool tok = true;
    for (uint32_t e = 0; e < t.stts.n && tok; e++) {
        uint32_t cnt = tbl_u32(&t.stts, e, 0, &tok), d = tbl_u32(&t.stts, e, 1, &tok);
        if (d && acc + (uint64_t)cnt * d > tt) { s += (uint32_t)((tt - acc) / d); break; }
        acc += (uint64_t)cnt * d; s += cnt;
    }
    if (s >= t.n_samples) s = t.n_samples - 1;
    uint32_t key = 0;
    if (!tok) { snprintf(why, wn, "stts"); goto done; }
    if (t.has_stss) {
        for (uint32_t i = 0; i < t.stss.n; i++) {
            uint32_t k = tbl_u32(&t.stss, i, 0, &tok) - 1;
            if (!tok) { snprintf(why, wn, "stss"); goto done; }
            if (k <= s) key = k; else break;
        }
    } else key = s;
    out->sample = key;
    {   /* sizes from the start of the keyframe's chunk to the last frame we might feed */
        uint32_t c, j0;
        if (!sample_chunk(&t, key, &c, &j0) || !load_sizes(f, &t, j0, key - j0 + FG_AUS)) { snprintf(why, wn, "sizes"); goto done; }
    }
    /* where the keyframe and the few after it are; they're read only when the decoder wants them */
    for (uint32_t i = key; i < t.n_samples && out->n_au < FG_AUS; i++) {
        uint64_t off;
        if (!has_size(&t, i)) break;
        uint32_t sz = sample_size(&t, i);
        if (!sample_offset(&t, i, &off) || sz + psn > FG_MAX_ES / 2) break;
        out->au_pos[out->n_au] = off; out->au_size[out->n_au] = sz; out->n_au++;
    }
    memcpy(out->ps, ps, psn); out->ps_len = psn;
    out->nls = nls;
    out->moov_kb = (uint32_t)((t.bytes + 1023) / 1024);
    out->w = t.w; out->h = t.h;
    if (out->refs <= 0 || out->refs > 16) out->refs = 4;
    ok = out->n_au > 0 && out->w > 0 && out->h > 0;
    if (!ok) snprintf(why, wn, "keyframe too big or unreadable");
done:
    track_free(&t);
    if (ok) out->fd = f;
    else { fio_close(f); fg_free(out); }
    return ok;
}

size_t fg_au(FgKey *k, int i, uint8_t *dst, size_t cap) {
    if (i < 0 || i >= k->n_au || k->fd <= 0) return 0;
    uint32_t sz = k->au_size[i];
    uint8_t *raw = malloc(sz ? sz : 1);
    if (!raw) return 0;
    size_t w = 0;
    if (!fio_read(k->fd, k->au_pos[i], raw, sz)) { free(raw); return 0; }
    if (i == 0) { if (k->ps_len > cap) { free(raw); return 0; } memcpy(dst, k->ps, k->ps_len); w = k->ps_len; }
    for (uint32_t p = 0; p + (uint32_t)k->nls <= sz;) {   /* length prefixes -> start codes */
        uint32_t l = 0;
        for (int j = 0; j < k->nls; j++) l = l << 8 | raw[p + j];
        p += (uint32_t)k->nls;
        if (l > sz - p || w + 4 + l > cap) break;
        memcpy(dst + w, "\0\0\0\1", 4); memcpy(dst + w + 4, raw + p, l); w += 4 + l; p += l;
    }
    free(raw);
    return w;
}

/* ------------------------------------------------------------------ Vita decoder */
#ifdef __vita__
#include <psp2/kernel/sysmem.h>
#include <psp2/sysmodule.h>
#include <psp2/videodec.h>
#include <psp2/kernel/processmgr.h>

static uint32_t ms_now(void) { return (uint32_t)(sceKernelGetProcessTimeWide() / 1000); }

#define ALIGN_UP(x, a) (((x) + ((a) - 1)) & ~((a) - 1))

static inline uint32_t mb_size(uint32_t v) { return ALIGN_UP(v, 16); }

/* One decoder kept open between grabs (setting it up costs more than decoding a frame); it's
 * recreated when the size changes and released before playback or when the pass is done. */
static struct {
    bool lib, made;
    SceUID blk;
    SceAvcdecCtrl dec;
    uint32_t W, H, refs;
    uint8_t *pic, *es;
    uint32_t pts;
} D = { .blk = -1 };

void fg_release(void) {
    if (D.made) sceAvcdecDeleteDecoder(&D.dec);
    if (D.blk >= 0) sceKernelFreeMemBlock(D.blk);
    if (D.lib) sceVideodecTermLibrary(SCE_VIDEODEC_TYPE_HW_AVCDEC);
    memset(&D, 0, sizeof D);
    D.blk = -1;
}

/* One decoder for every size up to 720p (reopening one costs ~400 ms, and libraries mix sizes),
 * unless the decoder turns out not to take a smaller stream than it was made for: then each
 * size gets its own, as before. */
static bool g_exact;

static bool fits(uint32_t W, uint32_t H, uint32_t refs) {
    if (!D.made) return false;
    if (g_exact) return D.W == W && D.H == H && D.refs == refs;
    return D.W >= W && D.H >= H && D.refs >= refs;
}

static bool open_dec(uint32_t W, uint32_t H, uint32_t refs, char *why, size_t wn) {
    if (fits(W, H, refs)) return true;
    fg_release();
    if (!g_exact) {
        if (W < 1280) W = 1280;
        if (H < 720) H = 720;
        if (refs < 4) refs = 4;
    }
    static bool loaded;
    if (!loaded) { sceSysmoduleLoadModule(SCE_SYSMODULE_AVCDEC); loaded = true; }
    SceVideodecQueryInitInfoHwAvcdec ii;
    memset(&ii, 0, sizeof ii);
    ii.size = sizeof ii; ii.horizontal = W; ii.vertical = H; ii.numOfRefFrames = refs; ii.numOfStreams = 1;
    int rc = sceVideodecInitLibrary(SCE_VIDEODEC_TYPE_HW_AVCDEC, &ii);
    if (rc < 0) { snprintf(why, wn, "init %08x for %ux%u refs %u", (unsigned)rc, (unsigned)W, (unsigned)H, (unsigned)refs); return false; }
    D.lib = true;
    SceAvcdecQueryDecoderInfo q = { W, H, refs };
    SceAvcdecDecoderInfo di = { 0 };
    if ((rc = sceAvcdecQueryDecoderMemSize(SCE_VIDEODEC_TYPE_HW_AVCDEC, &q, &di)) < 0) { snprintf(why, wn, "query %08x", (unsigned)rc); fg_release(); return false; }
    /* one physically contiguous block: decoder memory, the RGBA picture, the stream */
    uint32_t fm = ALIGN_UP(di.frameMemSize, 1024 * 1024), pic = ALIGN_UP(W * H * 4, 4096);
    uint32_t total = ALIGN_UP(fm + pic + FG_MAX_ES, 1024 * 1024);
    D.blk = sceKernelAllocMemBlock("cutscene_fg", SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW, total, NULL);
    if (D.blk < 0) { snprintf(why, wn, "alloc %u: %08x", (unsigned)total, (unsigned)D.blk); fg_release(); return false; }
    uint8_t *base = NULL;
    sceKernelGetMemBlockBase(D.blk, (void **)&base);
    D.pic = base + fm; D.es = base + fm + pic;
    D.dec.frameBuf.pBuf = base; D.dec.frameBuf.size = fm;
    if ((rc = sceAvcdecCreateDecoder(SCE_VIDEODEC_TYPE_HW_AVCDEC, &D.dec, &q)) < 0) { snprintf(why, wn, "create %08x", (unsigned)rc); fg_release(); return false; }
    D.made = true;
    D.W = W; D.H = H; D.refs = refs;
    return true;
}

/* Feeds the keyframe until it comes out. The decoder holds several pictures back for reordering
 * and hands them out on later calls; each call here takes everything it's ready to give (up to
 * OUTS), so nothing piles up from one video to the next. They all go to the same buffer: the
 * held ones come out in order, older stamps (the previous video) first, and everything of ours is
 * this keyframe, so whatever lands last is the picture we want once any of ours has come out. */
#define OUTS 16
static int g_outs = OUTS;   /* pictures per call the decoder accepts (found on the first grab) */
static bool feed(FgKey *k, uint32_t W, uint32_t H, FgStats *st, char *why, size_t wn) {
    size_t n = fg_au(k, 0, D.es, FG_MAX_ES);
    if (!n) { snprintf(why, wn, "read keyframe"); return false; }
    static SceAvcdecPicture pics[OUTS];
    SceAvcdecPicture *pp[OUTS];
    uint32_t first = D.pts + 1;   /* anything older is left over from the previous video */
    for (int i = 0; i < 24; i++) {
        st->aus = i + 1;
        SceAvcdecAu au;
        memset(&au, 0, sizeof au);
        au.pts.lower = au.dts.lower = ++D.pts;
        au.es.pBuf = D.es; au.es.size = (uint32_t)n;
        for (int j = 0; j < OUTS; j++) {
            SceAvcdecPicture *p = &pics[j];
            memset(p, 0, sizeof *p);
            p->size = sizeof *p;
            p->frame.pixelType = SCE_AVCDEC_PIXELFORMAT_RGBA8888;
            p->frame.framePitch = W; p->frame.frameWidth = W; p->frame.frameHeight = H;
            p->frame.opt.rgba.alpha = 255;
            p->frame.pPicture[0] = D.pic;
            pp[j] = p;
        }
        SceAvcdecArrayPicture arr = { 0, (uint32_t)g_outs, pp };
        int rc = sceAvcdecDecode(&D.dec, &au, &arr);
        /* the decoder turns down more pictures per call than it allows (80620002, nothing
         * decoded): ask for fewer, and keep what it takes for the next grabs */
        while (rc == (int)SCE_AVCDEC_ERROR_INVALID_PARAM && g_outs > 1) {
            g_outs /= 2;
            arr.numOfOutput = 0; arr.numOfElm = (uint32_t)g_outs;
            rc = sceAvcdecDecode(&D.dec, &au, &arr);
        }
        st->max_outs = g_outs;
        if (rc < 0 && i == 0) { snprintf(why, wn, "decode %08x", (unsigned)rc); return false; }
        st->outs += (int)arr.numOfOutput;
        bool ours = false;
        for (uint32_t j = 0; j < arr.numOfOutput && j < (uint32_t)g_outs; j++)
            /* (a stamp of 0 means the decoder didn't pass ours through: take it) */
            if (pics[j].info.pts.lower >= first || pics[j].info.pts.lower == 0) ours = true;
        if (ours) return true;
    }
    snprintf(why, wn, "no output after 24 calls");
    return false;
}

uint8_t *fg_decode(FgKey *k, int ow, int oh, FgStats *st, char *why, size_t wn) {
    uint32_t W = mb_size((uint32_t)k->w), H = mb_size((uint32_t)k->h);
    memset(st, 0, sizeof *st);
    st->opened = !fits(W, H, (uint32_t)k->refs);
    uint32_t t = ms_now();
    if (!open_dec(W, H, (uint32_t)k->refs, why, wn)) return NULL;
    st->open_ms = (int)(ms_now() - t);
    if (!feed(k, W, H, st, why, wn)) {
        bool bigger = D.W != W || D.H != H;
        fg_release();
        if (!bigger || g_exact) return NULL;
        /* the shared decoder didn't take this size: one per size from now on */
        g_exact = true;
        st->exact = true;
        t = ms_now();
        char first[64];
        snprintf(first, sizeof first, "%s", why);
        bool ok = open_dec(W, H, (uint32_t)k->refs, why, wn);
        st->opened = true;
        st->open_ms = (int)(ms_now() - t);
        if (ok) ok = feed(k, W, H, st, why, wn);
        if (!ok) {   /* it wasn't the size: this file is the problem, keep sharing */
            fg_release();
            g_exact = false;
            st->exact = false;
            snprintf(why, wn, "%s", first);
            return NULL;
        }
    }
    /* crop to 16:9 from the visible area and sample down (reading uncached memory: rows once) */
    uint8_t *out = malloc((size_t)ow * oh * 4), *row = malloc((size_t)W * 4);
    if (!out || !row) { free(out); free(row); snprintf(why, wn, "oom"); return NULL; }
    float sw = (float)k->w, sh = (float)k->h, ta = (float)ow / oh, cx = 0, cy = 0, cw = sw, ch = sh;
    if (sw / sh > ta) { cw = sh * ta; cx = (sw - cw) / 2; } else { ch = sw / ta; cy = (sh - ch) / 2; }
    for (int y = 0; y < oh; y++) {
        int iy = (int)(cy + (y + 0.5f) * ch / oh);
        if (iy >= k->h) iy = k->h - 1;
        memcpy(row, D.pic + (size_t)iy * W * 4, (size_t)k->w * 4);
        for (int x = 0; x < ow; x++) {
            int ix = (int)(cx + (x + 0.5f) * cw / ow);
            if (ix >= k->w) ix = k->w - 1;
            uint8_t *o = out + ((size_t)y * ow + x) * 4, *s = row + (size_t)ix * 4;
            o[0] = s[0]; o[1] = s[1]; o[2] = s[2]; o[3] = 255;
        }
    }
    free(row);
    /* if pictures still pile up in the decoder, start over before the delay grows long */
    if (st->aus >= 12) {
        /* only the decoder itself: the library and the memory block stay (much cheaper) */
        uint32_t t = ms_now();
        sceAvcdecDeleteDecoder(&D.dec);
        D.made = false;
        SceAvcdecQueryDecoderInfo q = { D.W, D.H, D.refs };
        if (sceAvcdecCreateDecoder(SCE_VIDEODEC_TYPE_HW_AVCDEC, &D.dec, &q) >= 0) D.made = true;
        else fg_release();
        st->restarted = true;
        st->restart_ms = (int)(ms_now() - t);
    }
    return out;
}
#endif
