// PNG → smaller PNG, the way pngquant / compressor.io do it. Uses only the system zlib.
// (libimagequant would do the palette step too, but it is GPL, which this app isn't.)
#include "png_recompress.h"
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

typedef uint8_t u8;
typedef uint32_t u32;

// Use only as many colours as it takes to reach this quality (dB, over the visible pixels)...
#ifndef TARGET_PSNR
#define TARGET_PSNR 42.0
#endif
// ...and until every group of colours merged into one is at least this close on its own, so a
// small detail in a big image (a red dot, a thin edge) keeps its colour.
#ifndef LOCAL_PSNR
#define LOCAL_PSNR 34.0
#endif
// Below this quality 256 colours are too few: stay truecolour.
#ifndef MIN_PSNR
#define MIN_PSNR 32.0
#endif
// Error diffusion strength (0–1): hides banding in gradients at some cost in size.
#ifndef DITHER
#define DITHER 0.8f
#endif
// Rounding errors smaller than this (8-bit levels) aren't diffused, so flat areas stay flat.
#ifndef DITHER_MIN
#define DITHER_MIN 1.0f
#endif
// How much palette space goes to rare colours: 0 = purely by pixel count, 0.5 = strongly favoured.
#ifndef RARE_BIAS
#define RARE_BIAS 0.5
#endif
#ifndef SWAPS
#define SWAPS 16            // palette slots reassigned per round, at most
#endif
#define KMEANS_ROUNDS 10
#define MAX_HIST (1 << 18)
#define HASH_SIZE (1 << 19)
#define MAX_PIXELS 200000000u

// MARK: - Reading

static u32 be32(const u8 *p) { return (u32)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static void put32(u8 *p, u32 v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
static int is(const u8 *type, const char *name) { return memcmp(type, name, 4) == 0; }

static int paeth(int a, int b, int c) {
    int p = a + b - c, pa = abs(p - a), pb = abs(p - b), pc = abs(p - c);
    return pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
}

static int predict(int filter, int a, int b, int c) {
    switch (filter) {
        case 1: return a;
        case 2: return b;
        case 3: return (a + b) / 2;
        case 4: return paeth(a, b, c);
        default: return 0;
    }
}

/// Undoes the row filters in place. Returns 0 if a filter type is invalid.
static int unfilter(u8 *raw, u32 h, size_t stride, int bpp) {
    for (u32 y = 0; y < h; y++) {
        u8 *row = raw + y * (stride + 1) + 1, *up = y ? row - stride - 1 : NULL;
        int f = row[-1];
        if (f > 4) return 0;
        if (f == 0) continue;
        for (size_t i = 0; i < stride; i++) {
            int left = i >= (size_t)bpp;
            row[i] += predict(f, left ? row[i - bpp] : 0, up ? up[i] : 0, left && up ? up[i - bpp] : 0);
        }
    }
    return 1;
}

// MARK: - Writing

typedef struct { u8 *data; size_t len, cap; int failed; } Buf;

static void put(Buf *b, const void *p, size_t n) {
    if (b->failed) return;
    if (b->len + n > b->cap) {
        size_t cap = (b->len + n) * 2;
        u8 *grown = realloc(b->data, cap);
        if (!grown) { b->failed = 1; return; }
        b->data = grown; b->cap = cap;
    }
    if (n) memcpy(b->data + b->len, p, n);
    b->len += n;
}

static void put_chunk(Buf *b, const char *type, const u8 *data, size_t n) {
    u8 word[4];
    put32(word, (u32)n); put(b, word, 4);
    put(b, type, 4);
    uLong crc = crc32(crc32(0, (const Bytef *)type, 4), data, (uInt)n);
    if (n == 0) crc = crc32(0, (const Bytef *)type, 4);
    if (n) put(b, data, n);
    put32(word, (u32)crc); put(b, word, 4);
}

/// Deflates with the strategies that tend to win on images and keeps the smallest.
static u8 *deflate_best(const u8 *raw, size_t n, size_t *out_len) {
    static const int strategies[] = { Z_DEFAULT_STRATEGY, Z_FILTERED, Z_RLE };
    u8 *best = NULL;
    size_t cap = compressBound(n);
    for (int i = 0; i < 3; i++) {
        z_stream z = {0};
        u8 *buf = malloc(cap);
        if (!buf) break;
        if (deflateInit2(&z, 9, Z_DEFLATED, 15, 9, strategies[i]) != Z_OK) { free(buf); break; }
        z.next_in = (Bytef *)raw; z.avail_in = (uInt)n;
        z.next_out = buf; z.avail_out = (uInt)cap;
        int rc = deflate(&z, Z_FINISH);
        size_t len = z.total_out;
        deflateEnd(&z);
        if (rc == Z_STREAM_END && (!best || len < *out_len)) { free(best); best = buf; *out_len = len; }
        else free(buf);
    }
    return best;
}

// MARK: - Colour space for comparing colours
//
// The error between two RGBA colours is measured as seen on a black and on a white background,
// added up. That happens to equal plain squared distance between these 4 numbers, so
// everything below can treat a colour as a point: {√2(c·α − α/2) for r, g, b, √1.5·α}.

#define SCALE 8.0f
#define KC (1.41421356f * SCALE)
#define KA (1.22474487f * SCALE)

static void to_point(const float c[4], float x[4]) {
    for (int k = 0; k < 3; k++) x[k] = KC * (c[k] * c[3] / 255 - c[3] / 2);
    x[3] = KA * c[3];
}

static void to_colour(const float x[4], int opaque, u8 c[4]) {
    float a = opaque ? 255 : fminf(254, fmaxf(1, x[3] / KA));
    for (int k = 0; k < 3; k++) {
        float v = (x[k] / KC + a / 2) * 255 / a;
        c[k] = (u8)lrintf(fminf(255, fmaxf(0, v)));
    }
    c[3] = (u8)lrintf(a);
}

/// Squared distance (in 8-bit levels, per channel) → comparable to an ordinary image MSE.
static double to_mse(double d) { return d / (SCALE * SCALE * 6); }
static double psnr_to_mse(double db) { return 255.0 * 255.0 / pow(10, db / 10); }

// MARK: - Palette

typedef struct { float x[4]; float w; int opaque; } Entry;       // one distinct colour
typedef struct { int lo, hi, opaque; double w, var, mean[4]; int axis; } Box;

typedef struct {
    int first[2], count[2];       // palette range for translucent [0] and opaque [1] colours
    int32_t x[4][256];            // as points
    u8 rgba[256][4];
    int n;
} Palette;

static u32 hash(u32 key) { return (key * 2654435761u) >> 13; }

/// Counts distinct colours, merging near-identical ones if there are too many. Skips fully
/// transparent pixels. *exact is set if nothing was merged.
static Entry *histogram(const u8 *px, size_t npx, int *count, int *exact) {
    typedef struct { u32 key; u32 n; uint64_t sum[4]; } Slot;
    Slot *slots = malloc(HASH_SIZE * sizeof(Slot));
    Entry *entries = NULL;
    if (!slots) return NULL;
    for (int shift = 0; shift < 8; shift++) {
        u8 mask = (u8)(0xFF << shift);
        int n = 0;
        memset(slots, 0, HASH_SIZE * sizeof(Slot));
        size_t i = 0;
        for (; i < npx; i++) {
            const u8 *p = px + i * 4;
            if (p[3] == 0) continue;
            u8 alpha = p[3] == 255 ? 255 : p[3] & mask;     // opaque never merges with translucent
            u32 key = (u32)(p[0] & mask) << 24 | (p[1] & mask) << 16 | (p[2] & mask) << 8 | alpha;
            u32 at = hash(key);
            while (slots[at].n && slots[at].key != key) at = (at + 1) & (HASH_SIZE - 1);
            if (!slots[at].n) {
                if (n == MAX_HIST) break;
                slots[at].key = key; n++;
            }
            slots[at].n++;
            for (int k = 0; k < 4; k++) slots[at].sum[k] += p[k];
        }
        if (i < npx) continue;      // too many colours: retry with coarser merging

        entries = malloc((size_t)(n ? n : 1) * sizeof(Entry));
        if (!entries) break;
        int e = 0;
        for (int s = 0; s < HASH_SIZE; s++) {
            if (!slots[s].n) continue;
            float c[4];
            for (int k = 0; k < 4; k++) c[k] = (float)((double)slots[s].sum[k] / slots[s].n);
            to_point(c, entries[e].x);
            entries[e].opaque = (slots[s].key & 0xFF) == 255;
            entries[e++].w = slots[s].n;
        }
        *count = n; *exact = shift == 0;
        break;
    }
    free(slots);
    return entries;
}

static void measure(const Entry *e, Box *b) {
    double w = 0, sum[4] = {0}, sq[4] = {0}, best = -1;
    for (int i = b->lo; i < b->hi; i++) {
        w += e[i].w;
        for (int k = 0; k < 4; k++) { sum[k] += e[i].w * e[i].x[k]; sq[k] += (double)e[i].w * e[i].x[k] * e[i].x[k]; }
    }
    b->w = w; b->var = 0;
    for (int k = 0; k < 4; k++) {
        b->mean[k] = sum[k] / w;
        double v = fmax(0, sq[k] - sum[k] * b->mean[k]);
        b->var += v;
        if (v > best) { best = v; b->axis = k; }
    }
    if (b->hi - b->lo < 2) b->var = 0;
}

/// Which box to split next: the one with most error, tilted towards small groups of odd colours.
static double priority(const Box *b) { return b->var / pow(b->w, RARE_BIAS); }

static int partition(Entry *e, int lo, int hi, int axis, float at) {
    while (lo < hi) {
        if (e[lo].x[axis] <= at) lo++;
        else { Entry t = e[lo]; e[lo] = e[--hi]; e[hi] = t; }
    }
    return lo;
}

/// Nearest palette colour of the same kind (opaque or not), so solid areas stay solid.
static int nearest(const Palette *p, const int32_t x[4], int opaque, int32_t *dist) {
    int32_t d[256], best = INT32_MAX;
    int first = p->first[opaque], n = p->count[opaque];
    for (int i = 0; i < n; i++) {
        int32_t a = p->x[0][first + i] - x[0], b = p->x[1][first + i] - x[1];
        int32_t c = p->x[2][first + i] - x[2], e = p->x[3][first + i] - x[3];
        d[i] = a * a + b * b + c * c + e * e;
    }
    for (int i = 0; i < n; i++) best = d[i] < best ? d[i] : best;
    *dist = best;
    for (int i = 0; i < n; i++) if (d[i] == best) return first + i;
    return first;
}

static void set_colour(Palette *p, int i, const float x[4], int opaque) {
    float c[4], rounded[4];
    to_colour(x, opaque, p->rgba[i]);
    for (int k = 0; k < 4; k++) c[k] = p->rgba[i][k];
    to_point(c, rounded);
    for (int k = 0; k < 4; k++) p->x[k][i] = (int32_t)lrintf(rounded[k]);
}

/// When the palette is full, plain k-means sacrifices small vivid details (purple flowers in a
/// green garden turn grey). So: merge near-duplicate colours and give their slots to the colours
/// that came out worst. Judged by error⁴, which weighs a few bad pixels above many slight ones.
static int reassign_slots(Palette *p, const Entry *e, int reserve, const double *w, double *bad, const int *worst) {
    int swaps = 0;
    char moved[256] = {0};
    while (swaps < SWAPS) {
        int to = -1, from = -1;
        double least = INFINITY;
        for (int i = reserve; i < p->n; i++) if (worst[i] >= 0 && !moved[i] && (to < 0 || bad[i] > bad[to])) to = i;
        if (to < 0) break;
        for (int i = reserve; i < p->n; i++) {
            int o = i >= p->first[1];
            if (i == to || moved[i] || o != e[worst[to]].opaque) continue;
            double near = INFINITY;
            for (int j = p->first[o]; j < p->first[o] + p->count[o]; j++) {
                double d = 0;
                if (j == i) continue;
                for (int k = 0; k < 4; k++) d += (double)(p->x[k][i] - p->x[k][j]) * (p->x[k][i] - p->x[k][j]);
                if (d < near) near = d;
            }
            if (w[i] * near * near + bad[i] < least) { least = w[i] * near * near + bad[i]; from = i; }
        }
        if (from < 0 || least >= bad[to]) break;
        set_colour(p, from, e[worst[to]].x, e[worst[to]].opaque);
        moved[from] = moved[to] = 1;
        swaps++;
    }
    return swaps;
}

/// Median cut (always split the box with the most error) followed by k-means refinement.
/// Slot 0 is reserved for fully transparent if needed. Returns the mean error (MSE).
static double build_palette(Entry *e, int n, int exact, int reserve, Palette *p) {
    Box boxes[256];
    int nb = 0, max = 256 - reserve;
    int split = 0;
    for (int i = 0; i < n; i++)      // translucent colours first, opaque after
        if (!e[i].opaque) { Entry t = e[i]; e[i] = e[split]; e[split++] = t; }
    if (split > 0) { boxes[nb] = (Box){ .lo = 0, .hi = split, .opaque = 0 }; measure(e, &boxes[nb++]); }
    if (split < n) { boxes[nb] = (Box){ .lo = split, .hi = n, .opaque = 1 }; measure(e, &boxes[nb++]); }
    while (nb < max) {
        int pick = -1;
        double w = 0, var = 0;
        for (int i = 0; i < nb; i++) {
            w += boxes[i].w; var += boxes[i].var;
            if (boxes[i].var > 0 && (pick < 0 || priority(&boxes[i]) > priority(&boxes[pick]))) pick = i;
        }
        if (pick < 0) break;
        if (!(exact && n <= max) && to_mse(var / w) <= psnr_to_mse(TARGET_PSNR)) {
            // Good enough overall; carry on only for groups that are still too mixed.
            pick = -1;
            for (int i = 0; i < nb; i++)
                if (to_mse(boxes[i].var / boxes[i].w) > psnr_to_mse(LOCAL_PSNR) &&
                    (pick < 0 || boxes[i].var > boxes[pick].var)) pick = i;
            if (pick < 0) break;
        }
        Box b = boxes[pick];
        int mid = partition(e, b.lo, b.hi, b.axis, (float)b.mean[b.axis]);
        if (mid == b.lo || mid == b.hi) { boxes[pick].var = 0; continue; }
        Box l = b, r = b;
        l.hi = mid; r.lo = mid;
        measure(e, &l); measure(e, &r);
        boxes[pick] = l; boxes[nb++] = r;
    }

    // Lay the palette out as [transparent] [translucent...] [opaque...].
    memset(p, 0, sizeof *p);
    p->n = reserve;
    for (int o = 0; o < 2; o++) {
        p->first[o] = p->n;
        for (int i = 0; i < nb; i++) {
            if (boxes[i].opaque != o) continue;
            float x[4]; for (int k = 0; k < 4; k++) x[k] = (float)boxes[i].mean[k];
            set_colour(p, p->n++, x, o);
        }
        p->count[o] = p->n - p->first[o];
    }
    if (exact && n <= max) return 0;

    double err = 0, prev = INFINITY;
    for (int round = 0; round <= KMEANS_ROUNDS; round++) {
        double sum[256][4] = {{0}}, w[256] = {0}, bad[256] = {0}, peak[256] = {0}, total = 0;
        int worst[256];
        for (int c = 0; c < 256; c++) worst[c] = -1;
        err = 0;
        for (int i = 0; i < n; i++) {
            int32_t x[4], d;
            for (int k = 0; k < 4; k++) x[k] = (int32_t)lrintf(e[i].x[k]);
            int c = nearest(p, x, e[i].opaque, &d);
            err += (double)d * e[i].w; total += e[i].w; w[c] += e[i].w;
            bad[c] += (double)d * d * e[i].w;
            if ((double)d * e[i].w > peak[c]) { peak[c] = (double)d * e[i].w; worst[c] = i; }
            for (int k = 0; k < 4; k++) sum[c][k] += (double)e[i].w * e[i].x[k];
        }
        err = to_mse(err / total);
        int swapping = p->n == 256 && round < KMEANS_ROUNDS - 3;    // leave rounds to settle
        if (round == KMEANS_ROUNDS || (!swapping && err > prev * 0.995)) break;
        prev = err;
        for (int c = reserve; c < p->n; c++) {
            if (w[c] == 0) continue;
            float x[4]; for (int k = 0; k < 4; k++) x[k] = (float)(sum[c][k] / w[c]);
            set_colour(p, c, x, c >= p->first[1]);
        }
        if (swapping) reassign_slots(p, e, reserve, w, bad, worst);
    }
    return err;
}

/// Maps every pixel to a palette index, diffusing part of the rounding error to its neighbours.
static int map_pixels(const u8 *px, u32 w, u32 h, const Palette *p, float dither, u8 *idx) {
    // Within this distance of a palette colour, no other colour can be closer: skip the search.
    int32_t safe[256];
    for (int o = 0; o < 2; o++)
        for (int i = p->first[o]; i < p->first[o] + p->count[o]; i++) {
            safe[i] = INT32_MAX;
            for (int j = p->first[o]; j < p->first[o] + p->count[o]; j++) {
                if (i == j) continue;
                int32_t d = 0;
                for (int k = 0; k < 4; k++) d += (p->x[k][i] - p->x[k][j]) * (p->x[k][i] - p->x[k][j]);
                if (d / 4 < safe[i]) safe[i] = d / 4;
            }
        }
    float (*rows)[4] = calloc((size_t)(w + 2) * 2, sizeof *rows);
    if (!rows) return 0;
    const float min_err = DITHER_MIN * DITHER_MIN * SCALE * SCALE * 6;
    const float limit = 24 * SCALE;
    for (u32 y = 0; y < h; y++) {
        float (*cur)[4] = rows + (y & 1) * (w + 2) + 1, (*next)[4] = rows + (~y & 1) * (w + 2) + 1;
        memset(next - 1, 0, (w + 2) * sizeof *next);
        int dir = y & 1 ? -1 : 1, last[2] = { p->first[0], p->first[1] };
        for (u32 i = 0; i < w; i++) {
            ptrdiff_t at = dir > 0 ? (ptrdiff_t)i : (ptrdiff_t)(w - 1 - i);
            const u8 *q = px + ((size_t)y * w + at) * 4;
            u8 *o = idx + (size_t)y * w + at;
            if (q[3] == 0) { *o = 0; continue; }
            int opaque = q[3] == 255;
            float c[4] = { q[0], q[1], q[2], q[3] }, x[4];
            int32_t xi[4], d = 0;
            to_point(c, x);
            for (int k = 0; k < 4; k++) {
                x[k] += fminf(limit, fmaxf(-limit, cur[at][k]));
                xi[k] = (int32_t)lrintf(x[k]);
            }
            int best = last[opaque];
            for (int k = 0; k < 4; k++) d += (p->x[k][best] - xi[k]) * (p->x[k][best] - xi[k]);
            if (d > safe[best]) best = nearest(p, xi, opaque, &d);
            last[opaque] = best;
            *o = (u8)best;
            if (dither > 0 && d > min_err)
                for (int k = 0; k < (opaque ? 3 : 4); k++) {
                    float e = (x[k] - p->x[k][best]) * dither / 16;
                    cur[at + dir][k] += e * 7;
                    next[at - dir][k] += e * 3;
                    next[at][k] += e * 5;
                    next[at + dir][k] += e;
                }
        }
    }
    free(rows);
    return 1;
}

// MARK: - Encoding

/// Palette image data (PNG recommends no filtering here), packed to 1/2/4 bits if possible.
static u8 *pack_indexed(const u8 *idx, u32 w, u32 h, int depth, size_t *len) {
    size_t stride = ((size_t)w * depth + 7) / 8;
    u8 *raw = calloc(h, stride + 1);
    if (!raw) return NULL;
    for (u32 y = 0; y < h; y++) {
        u8 *row = raw + y * (stride + 1) + 1;
        for (u32 x = 0; x < w; x++)
            row[(size_t)x * depth / 8] |= idx[(size_t)y * w + x] << (8 - depth - (x * (u32)depth) % 8);
    }
    *len = h * (stride + 1);
    return raw;
}

/// Truecolour image data, choosing each row's filter by the usual smallest-sum rule.
static u8 *filter_truecolour(const u8 *px, u32 w, u32 h, int bpp, size_t *len) {
    size_t stride = (size_t)w * bpp;
    u8 *raw = malloc(h * (stride + 1)), *row = calloc(2, stride);
    if (!raw || !row) { free(raw); free(row); return NULL; }
    for (u32 y = 0; y < h; y++) {
        u8 *cur = row + (y & 1) * stride, *up = row + (~y & 1) * stride, *dst = raw + y * (stride + 1);
        for (u32 x = 0; x < w; x++) memcpy(cur + (size_t)x * bpp, px + ((size_t)y * w + x) * 4, bpp);
        uint64_t best = UINT64_MAX;
        int pick = 0;
        for (int f = 0; f <= 5; f++) {         // pass 5 writes the winner
            uint64_t sum = 0;
            int use = f == 5 ? pick : f;
            for (size_t i = 0; i < stride; i++) {
                int left = i >= (size_t)bpp;
                u8 v = cur[i] - predict(use, left ? cur[i - bpp] : 0, up[i], left ? up[i - bpp] : 0);
                if (f == 5) dst[i + 1] = v; else sum += v < 128 ? v : 256 - v;
            }
            if (f < 5 && sum < best) { best = sum; pick = f; }
        }
        dst[0] = (u8)pick;
    }
    free(row);
    *len = h * (stride + 1);
    return raw;
}

static int keep_chunk(const u8 *type, const u8 *data, u32 n) {
    static const char xmp[] = "XML:com.adobe.xmp";
    if (is(type, "iTXt")) return !(n >= sizeof xmp && memcmp(data, xmp, sizeof xmp) == 0);
    static const char *keep[] = { "iCCP", "sRGB", "gAMA", "cHRM", "cICP", "pHYs", "eXIf", "tEXt", "zTXt" };
    for (size_t i = 0; i < sizeof keep / sizeof *keep; i++) if (is(type, keep[i])) return 1;
    return 0;
}

#define FAIL(msg) do { snprintf(err, err_len, "%s", msg); rc = -1; goto done; } while (0)

int png_recompress(const unsigned char *in, size_t in_len,
                   unsigned char **out, size_t *out_len, char *err, size_t err_len) {
    static const u8 sig[8] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n' };
    int rc = 1, have_idat = 0, ended = 0, inflating = 0;
    u8 *raw = NULL, *px = NULL, *idx = NULL, *body = NULL, *z = NULL;
    Entry *hist = NULL;
    Buf meta = {0}, file = {0};
    z_stream s = {0};

    if (in_len < 33 || memcmp(in, sig, 8) || !is(in + 12, "IHDR") || be32(in + 8) != 13) return 1;
    u32 w = be32(in + 16), h = be32(in + 20);
    int type = in[25], bpp = type == 6 ? 4 : type == 2 ? 3 : type == 4 ? 2 : 0;
    if (in[24] != 8 || !bpp || in[28] != 0 || !w || !h || (uint64_t)w * h > MAX_PIXELS) return 1;
    size_t npx = (size_t)w * h, stride = (size_t)w * bpp, raw_len = h * (stride + 1);
    if (raw_len > 0xF0000000u) return 1;

    if (!(raw = malloc(raw_len))) FAIL("not enough memory");
    if (inflateInit(&s) != Z_OK) FAIL("not enough memory");
    inflating = 1;
    s.next_out = raw; s.avail_out = (uInt)raw_len;

    int zrc = Z_OK;
    for (size_t p = 8; !ended;) {
        if (in_len - p < 12) FAIL("file is incomplete");
        u32 n = be32(in + p);
        const u8 *t = in + p + 4, *d = t + 4;
        if (n > in_len - p - 12) FAIL("file is incomplete");
        if ((u32)crc32(crc32(0, t, 4), d, n) != be32(d + n) && n) FAIL("file is damaged");
        if (is(t, "acTL") || is(t, "tRNS")) { rc = 1; goto done; }
        if (is(t, "iCCP") && type == 4) { rc = 1; goto done; }   // a grey profile can't go on a palette
        if (is(t, "IDAT")) {
            have_idat = 1;
            s.next_in = (Bytef *)d; s.avail_in = n;
            if (n && zrc == Z_OK) zrc = inflate(&s, Z_NO_FLUSH);
            if (zrc != Z_OK && zrc != Z_STREAM_END && zrc != Z_BUF_ERROR) FAIL("file is damaged");
            if (zrc == Z_BUF_ERROR) zrc = Z_OK;
        } else if (is(t, "IEND")) ended = 1;
        else if (keep_chunk(t, d, n)) put(&meta, in + p, (size_t)n + 12);
        p += (size_t)n + 12;
    }
    if (!have_idat || zrc != Z_STREAM_END || s.avail_out) FAIL("file is incomplete");
    if (!unfilter(raw, h, stride, bpp)) FAIL("file is damaged");

    if (!(px = malloc(npx * 4))) FAIL("not enough memory");
    int transparent = 0, has_alpha = 0;
    for (u32 y = 0; y < h; y++) {
        const u8 *r = raw + y * (stride + 1) + 1;
        u8 *q = px + (size_t)y * w * 4;
        for (u32 x = 0; x < w; x++, r += bpp, q += 4) {
            q[0] = r[0]; q[1] = bpp == 2 ? r[0] : r[1]; q[2] = bpp == 2 ? r[0] : r[2];
            q[3] = bpp == 2 ? r[1] : bpp == 4 ? r[3] : 255;
            if (q[3] < 255) has_alpha = 1;
            if (q[3] == 0) { transparent = 1; memset(q, 0, 4); }   // drop invisible colour
        }
    }
    free(raw); raw = NULL;

    int count = 0, exact = 0;
    if (!(hist = histogram(px, npx, &count, &exact))) FAIL("not enough memory");
    Palette pal;
    double mse = build_palette(hist, count, exact, transparent, &pal);
    int lossless = mse == 0;
    int indexed = mse <= psnr_to_mse(MIN_PSNR);
#ifdef PNG_DEBUG
    fprintf(stderr, "colours=%d exact=%d palette=%d (translucent %d, opaque %d) psnr=%.1f indexed=%d\n", count, exact,
            pal.n, pal.count[0], pal.count[1], mse > 0 ? 10 * log10(65025 / mse) : 99, indexed);
#endif

    size_t body_len = 0, z_len = 0;
    u8 ihdr[13];
    put32(ihdr, w); put32(ihdr + 4, h);
    ihdr[10] = ihdr[11] = ihdr[12] = 0;
    if (indexed) {
        if (!(idx = malloc(npx)) || !map_pixels(px, w, h, &pal, lossless ? 0 : DITHER, idx)) FAIL("not enough memory");
        int depth = pal.n <= 2 ? 1 : pal.n <= 4 ? 2 : pal.n <= 16 ? 4 : 8;
        ihdr[8] = (u8)depth; ihdr[9] = 3;
        body = pack_indexed(idx, w, h, depth, &body_len);
    } else {
        ihdr[8] = 8; ihdr[9] = has_alpha ? 6 : 2;
        body = filter_truecolour(px, w, h, has_alpha ? 4 : 3, &body_len);
    }
    if (!body || !(z = deflate_best(body, body_len, &z_len))) FAIL("not enough memory");

    put(&file, sig, 8);
    put_chunk(&file, "IHDR", ihdr, 13);
    if (meta.len) put(&file, meta.data, meta.len);
    if (indexed) {
        u8 plte[768], trns[256];
        for (int i = 0; i < pal.n; i++) { memcpy(plte + i * 3, pal.rgba[i], 3); trns[i] = pal.rgba[i][3]; }
        put_chunk(&file, "PLTE", plte, (size_t)pal.n * 3);
        if (pal.first[1] > 0) put_chunk(&file, "tRNS", trns, (size_t)pal.first[1]);  // opaque ones are implied
    }
    put_chunk(&file, "IDAT", z, z_len);
    put_chunk(&file, "IEND", NULL, 0);
    if (meta.failed || file.failed) FAIL("not enough memory");
    *out = file.data; *out_len = file.len;
    file.data = NULL;
    rc = 0;

done:
    if (inflating) inflateEnd(&s);
    free(raw); free(px); free(idx); free(body); free(z); free(hist); free(meta.data); free(file.data);
    return rc;
}
