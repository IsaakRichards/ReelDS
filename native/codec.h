#ifndef REELDS_CODEC_H
#define REELDS_CODEC_H
#include <stdint.h>
#include <stddef.h>

typedef struct {
    int H, bw, bh, N;
    double lam, base_lam, skip_max;
    int dith[16];               /* rounded ordered-dither offset for each pixel of a 4x4 block */
    uint8_t pal[256][4];        /* 8-bit r,g,b */
    int16_t pr[256], pg[256], pb[256];
    int32_t pal32[3][256];
    uint8_t pal555[512];
    int16_t *lut;               /* 64^3 nearest-colour table, filled in as colours turn up; -1 = unknown */
    uint8_t *prev;              /* N*16 palette indices on screen */
    uint8_t *mode, *pay;        /* N, N*16 */
} Enc;

#define CAT_(a, b) a##b
#define CAT(a, b) CAT_(a, b)
#define FN(name) CAT(name, SUFFIX)
#endif
