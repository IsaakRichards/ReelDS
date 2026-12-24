/* ReelDS block encoder: the slow parts of pc/reelds.py in C. Loaded by pc/native.py.
 * Build: native/build.cmd or native/build.sh */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "codec.h"

#ifdef _WIN32
#define API __declspec(dllexport)
#else
#define API __attribute__((visibility("default")))
#endif

#define SUFFIX _base
#include "codec_impl.h"
#undef SUFFIX

#if defined(__x86_64__)
#pragma GCC push_options
#pragma GCC target("avx2,bmi,bmi2,lzcnt,popcnt")
#define SUFFIX _avx2
#include "codec_impl.h"
#undef SUFFIX
#pragma GCC pop_options
static int has_avx2(void) { __builtin_cpu_init(); return __builtin_cpu_supports("avx2"); }
#define PICK(name) (use_avx2 ? name##_avx2 : name##_base)
#else
static int has_avx2(void) { return 0; }
#define PICK(name) name##_base
#endif
static int use_avx2;

API int rds_version(void) { return 1; }
API int rds_simd(int allow) { return use_avx2 = allow && has_avx2(); }

API void rds_free(Enc *e)
{
    if (!e) return;
    free(e->lut); free(e->prev); free(e->mode); free(e->pay); free(e);
}

API Enc *rds_new(int height, double lam, double skip_max, const int *dither)
{
    Enc *e = calloc(1, sizeof *e);
    if (!e) return NULL;
    e->H = height; e->bw = 64; e->bh = height / 4; e->N = e->bw * e->bh;
    e->lam = e->base_lam = lam;
    e->skip_max = skip_max;
    memcpy(e->dith, dither, sizeof e->dith);
    e->lut = malloc(262144 * sizeof *e->lut);
    e->prev = calloc(e->N, 16); e->mode = calloc(e->N, 1); e->pay = calloc(e->N, 16);
    if (!e->lut || !e->prev || !e->mode || !e->pay) { rds_free(e); return NULL; }
    return e;
}

/* c5: 256 colours of three 5-bit values */
API void rds_palette(Enc *e, const uint8_t *c5)
{
    for (int i = 0; i < 256; i++) {
        int v[3];
        for (int k = 0; k < 3; k++) {
            v[k] = c5[i * 3 + k] << 3 | c5[i * 3 + k] >> 2;
            e->pal[i][k] = (uint8_t)v[k];
            e->pal32[k][i] = v[k];
        }
        e->pr[i] = (int16_t)v[0]; e->pg[i] = (int16_t)v[1]; e->pb[i] = (int16_t)v[2];
        int w = c5[i * 3] | c5[i * 3 + 1] << 5 | c5[i * 3 + 2] << 10;
        e->pal555[i * 2] = (uint8_t)w;
        e->pal555[i * 2 + 1] = (uint8_t)(w >> 8);
    }
    memset(e->lut, 0xff, 262144 * sizeof *e->lut);
}

/* Most bytes rds_gop() can write per frame */
API int rds_bound(const Enc *e) { return 4 + 4 + 512 + e->N * 17; }

/* Encode one group of pictures (first one a key frame): each frame as a 32-bit length and its data.
 * lam rises while frames are bigger than budget, so the stream stays within what the SD card feeds. */
API int64_t rds_gop(Enc *e, const uint8_t *frames, int n, double budget, uint8_t *out)
{
    uint8_t *o = out;
    size_t fsize = (size_t)e->H * 256 * 3;
    for (int i = 0; i < n; i++) {
        uint32_t len = (uint32_t)PICK(encode_frame)(e, frames + i * fsize, i == 0, o + 4);
        o[0] = (uint8_t)len; o[1] = (uint8_t)(len >> 8);
        o[2] = (uint8_t)(len >> 16); o[3] = (uint8_t)(len >> 24);
        o += 4 + len;
        if (i && len > budget)
            e->lam = fmin(e->lam * 1.25, e->base_lam * 40);
        else if (i)
            e->lam = fmax(e->base_lam, e->lam * 0.97);
    }
    return o - out;
}

/* ---- palette: 255 colours for a scene ---- */
typedef struct { int s, e, axis; double sse, mean; } Box;

static void measure(Box *b, const float *pts, const float *wt)
{
    double w = 0, s[3] = {0}, q[3] = {0};
    for (int i = b->s; i < b->e; i++) {
        w += wt[i];
        for (int k = 0; k < 3; k++) {
            double v = pts[i * 3 + k];
            s[k] += wt[i] * v;
            q[k] += wt[i] * v * v;
        }
    }
    b->sse = 0; b->axis = 0; b->mean = 0;
    for (int k = 0; k < 3 && w > 0; k++) {
        double v = q[k] - s[k] * s[k] / w;
        if (v > b->sse) { b->sse = v; b->axis = k; b->mean = s[k] / w; }
    }
}

/* Samples up to 8 frames at half size, splits their colours into 255 boxes (always the one with
 * the most spread, at its mean), then refines with k-means. c5: 256 x 3 5-bit values, first black. */
API int rds_build_palette(const uint8_t *frames, int n, int height, uint8_t *c5)
{
    typedef struct { uint32_t n, r, g, b; } Cell;
    Cell *cells = calloc(262144, sizeof *cells);
    int step = n / 8 > 1 ? n / 8 : 1, used = 0;
    int cap = 8 * 128 * (height / 2);
    float *pts = malloc(cap * 3 * sizeof *pts), *wt = malloc(cap * sizeof *wt);
    uint8_t *lab = calloc(cap, 1);
    if (!cells || !pts || !wt || !lab) { free(cells); free(pts); free(wt); free(lab); return -1; }
    for (int f = 0, c = 0; f < n && c < 8; f += step, c++) {
        const uint8_t *p = frames + (size_t)f * height * 768;
        for (int y = 0; y + 1 < height; y += 2)
            for (int x = 0; x < 256; x += 2) {
                const uint8_t *a = p + y * 768 + x * 3, *b = a + 768;
                int r = (a[0] + a[3] + b[0] + b[3] + 2) >> 2;
                int g = (a[1] + a[4] + b[1] + b[4] + 2) >> 2;
                int u = (a[2] + a[5] + b[2] + b[5] + 2) >> 2;
                Cell *q = cells + ((r >> 2) << 12 | (g >> 2) << 6 | u >> 2);
                q->n++; q->r += r; q->g += g; q->b += u;
            }
    }
    double total = 0;
    for (int i = 0; i < 262144; i++)
        if (cells[i].n) {
            float w = (float)cells[i].n;
            pts[used * 3] = cells[i].r / w; pts[used * 3 + 1] = cells[i].g / w; pts[used * 3 + 2] = cells[i].b / w;
            wt[used++] = w;
            total += w;
        }
    free(cells);

    Box box[255] = {{0, used, 0, 0, 0}};
    int k = 1;
    measure(box, pts, wt);
    while (k < 255) {
        int w = 0;
        for (int i = 1; i < k; i++)
            if (box[i].sse > box[w].sse) w = i;
        Box *b = box + w;
        if (b->sse <= 1e-3) break;
        int i = b->s, j = b->e;
        while (i < j) {
            if (pts[i * 3 + b->axis] <= b->mean) { i++; continue; }
            j--;
            for (int c = 0; c < 3; c++) { float t = pts[i * 3 + c]; pts[i * 3 + c] = pts[j * 3 + c]; pts[j * 3 + c] = t; }
            float t = wt[i]; wt[i] = wt[j]; wt[j] = t;
        }
        if (i == b->s || i == b->e) { b->sse = 0; continue; }
        box[k] = (Box){i, b->e, 0, 0, 0};
        b->e = i;
        measure(b, pts, wt);
        measure(box + k++, pts, wt);
    }
    float cr[256], cg[256], cb[256];
    for (int i = 0; i < 256; i++) cr[i] = cg[i] = cb[i] = 1e9f;
    for (int i = 0; i < k; i++)
        for (int j = box[i].s; j < box[i].e; j++) lab[j] = (uint8_t)i;
    for (int it = 0; it <= 40; it++) {
        double s[256][4] = {{0}};
        for (int i = 0; i < used; i++) {
            double *q = s[lab[i]], w = wt[i];
            q[0] += w * pts[i * 3]; q[1] += w * pts[i * 3 + 1]; q[2] += w * pts[i * 3 + 2]; q[3] += w;
        }
        for (int i = 0; i < k; i++)
            if (s[i][3] > 0) {
                cr[i] = (float)(s[i][0] / s[i][3]); cg[i] = (float)(s[i][1] / s[i][3]); cb[i] = (float)(s[i][2] / s[i][3]);
            }
        if (it == 40 || PICK(assign)(pts, wt, used, cr, cg, cb, k, lab) <= total * 0.001) break;
    }
    memset(c5, 0, 768);
    for (int i = 0; i < k; i++) {
        c5[i * 3 + 3] = (uint8_t)(((int)(cr[i] + 0.5f) * 31 + 127) / 255);
        c5[i * 3 + 4] = (uint8_t)(((int)(cg[i] + 0.5f) * 31 + 127) / 255);
        c5[i * 3 + 5] = (uint8_t)(((int)(cb[i] + 0.5f) * 31 + 127) / 255);
    }
    free(pts); free(wt); free(lab);
    return k;
}
