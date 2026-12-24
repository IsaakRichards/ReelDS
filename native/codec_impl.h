/* The per-frame work, compiled once for any x86-64 / ARM CPU and once for AVX2 (see codec.c).
 *
 * encode_frame() gives byte for byte what FrameEncoder in pc/reelds.py gives. Two things matter
 * for that: colours are looked up the way Pillow does it (nearest to the colour with its low two
 * bits cleared, first palette entry wins a tie), and luma is summed in NumPy's order. Everything
 * else is whole numbers small enough to be exact in float32. */

static int FN(nearest)(const Enc *e, int r, int g, int b)
{
    int32_t d[256], best = INT32_MAX;
    for (int i = 0; i < 256; i++) {
        int32_t x = e->pal32[0][i] - r, y = e->pal32[1][i] - g, z = e->pal32[2][i] - b;
        d[i] = x * x + y * y + z * z;
    }
    for (int i = 0; i < 256; i++)
        best = d[i] < best ? d[i] : best;
    int i = 0;
    while (d[i] != best)
        i++;
    return i;
}

static inline int FN(map)(Enc *e, int r, int g, int b)
{
    int k = (r >> 2) << 12 | (g >> 2) << 6 | b >> 2;
    int v = e->lut[k];
    if (v < 0)
        e->lut[k] = v = FN(nearest)(e, r & ~3, g & ~3, b & ~3);
    return v;
}

static inline int FN(clamp)(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }

/* round(s / n), halves to even */
static inline int FN(rdiv)(int s, int n)
{
    int q = s / n, r2 = 2 * (s - q * n);
    return q + (r2 > n || (r2 == n && (q & 1)));
}

static inline int FN(err1)(const Enc *e, int c, const int16_t *R, const int16_t *G, const int16_t *B)
{
    int s = 0;
    int16_t pr = e->pr[c], pg = e->pg[c], pb = e->pb[c];
    for (int i = 0; i < 16; i++) {
        int x = (int16_t)(pr - R[i]), y = (int16_t)(pg - G[i]), z = (int16_t)(pb - B[i]);
        s += x * x + y * y + z * z;
    }
    return s;
}

static size_t FN(encode_frame)(Enc *e, const uint8_t *rgb, int key, uint8_t *out)
{
    const float lam1 = (float)e->lam, lam4 = (float)(e->lam * 4), lam16 = (float)(e->lam * 16);
    const int stride = e->bw * 12;
    int n = 0;
    for (int by = 0; by < e->bh; by++)
        for (int bx = 0; bx < e->bw; bx++, n++) {
            const uint8_t *src = rgb + (size_t)by * 4 * stride + bx * 12;
            uint8_t *prev = e->prev + n * 16, *pay = e->pay + n * 16;
            int16_t R[16], G[16], B[16];
            for (int y = 0; y < 4; y++)
                for (int x = 0; x < 4; x++) {
                    const uint8_t *p = src + y * stride + x * 3;
                    R[y * 4 + x] = p[0];
                    G[y * 4 + x] = p[1];
                    B[y * 4 + x] = p[2];
                }

            float best = INFINITY;
            int mode = 0;
            if (!key) {
                int16_t Q[3][16];
                int32_t d[16], mx = 0, sum = 0;
                for (int i = 0; i < 16; i++) {
                    const uint8_t *p = e->pal[prev[i]];
                    Q[0][i] = p[0]; Q[1][i] = p[1]; Q[2][i] = p[2];
                }
                for (int i = 0; i < 16; i++) {
                    int x = (int16_t)(Q[0][i] - R[i]), y = (int16_t)(Q[1][i] - G[i]),
                        z = (int16_t)(Q[2][i] - B[i]);
                    d[i] = x * x + y * y + z * z;
                }
                for (int i = 0; i < 16; i++) {
                    mx = d[i] > mx ? d[i] : mx;
                    sum += d[i];
                }
                if (mx <= e->skip_max)
                    best = (float)sum;
                if (best <= lam1) {         /* every other mode costs at least lam */
                    e->mode[n] = 0;
                    continue;
                }
            }

            /* FILL: one colour */
            int sr = 0, sg = 0, sb = 0;
            for (int i = 0; i < 16; i++) { sr += R[i]; sg += G[i]; sb += B[i]; }
            int fc = FN(map)(e, FN(rdiv)(sr, 16), FN(rdiv)(sg, 16), FN(rdiv)(sb, 16));
            float c = (float)FN(err1)(e, fc, R, G, B) + lam1;
            if (c < best) { best = c; mode = 1; }

            /* TWO-COLOUR: split on luma. Costs at least 4 lam. */
            unsigned mask = 0;
            int m[16], c0 = fc, c1 = fc;
            if (best > lam4) {
                float L[16], h[8];
                for (int i = 0; i < 16; i++)
                    L[i] = ((float)R[i] * 0.299f + (float)G[i] * 0.587f) + (float)B[i] * 0.114f;
                for (int i = 0; i < 8; i++)
                    h[i] = L[i] + L[i + 8];
                float mean = (((h[0] + h[1]) + (h[2] + h[3])) + ((h[4] + h[5]) + (h[6] + h[7]))) / 16.0f;
                int n1 = 0, r1 = 0, g1 = 0, b1 = 0;
                for (int i = 0; i < 16; i++)
                    m[i] = -(L[i] > mean);
                for (int i = 0; i < 16; i++) {
                    n1 -= m[i];
                    r1 += R[i] & m[i];
                    g1 += G[i] & m[i];
                    b1 += B[i] & m[i];
            }
            for (int i = 0; i < 16; i++)
                mask |= (unsigned)(m[i] & 1) << i;
            int n0 = 16 - n1;
            if (n0)
                c0 = FN(map)(e, FN(rdiv)(sr - r1, n0), FN(rdiv)(sg - g1, n0), FN(rdiv)(sb - b1, n0));
            if (n1)
                c1 = FN(map)(e, FN(rdiv)(r1, n1), FN(rdiv)(g1, n1), FN(rdiv)(b1, n1));
            int tc = 0;
            for (int i = 0; i < 16; i++) {
                int x = (e->pr[c0] ^ ((e->pr[c0] ^ e->pr[c1]) & m[i])) - R[i];
                int y = (e->pg[c0] ^ ((e->pg[c0] ^ e->pg[c1]) & m[i])) - G[i];
                int z = (e->pb[c0] ^ ((e->pb[c0] ^ e->pb[c1]) & m[i])) - B[i];
                tc += x * x + y * y + z * z;
            }
            c = (float)tc + lam4;
            if (c < best) { best = c; mode = 3; }
            }

            /* RAW: every pixel, with ordered dither. Costs at least 16 lam, so often not worth trying;
             * it wins a tie against two-colour, but not against the others. */
            uint8_t ib[16];
            if (mode == 3 ? best >= lam16 : best > lam16) {
                int raw = 0;
                for (int i = 0; i < 16; i++) {
                    int t = e->dith[i];
                    int v = FN(map)(e, FN(clamp)(R[i] + t), FN(clamp)(G[i] + t), FN(clamp)(B[i] + t));
                    const uint8_t *p = e->pal[v];
                    int x = p[0] - R[i], y = p[1] - G[i], z = p[2] - B[i];
                    raw += x * x + y * y + z * z;
                    ib[i] = (uint8_t)v;
            }
            c = (float)raw + lam16;
            if (mode == 3 ? c <= best : c < best) { best = c; mode = 2; }
            }

            e->mode[n] = (uint8_t)mode;
            if (mode == 1) {
                pay[0] = (uint8_t)fc;
                memset(prev, fc, 16);
            } else if (mode == 2) {
                memcpy(pay, ib, 16);
                memcpy(prev, ib, 16);
            } else if (mode == 3) {
                pay[0] = (uint8_t)c0; pay[1] = (uint8_t)c1;
                pay[2] = (uint8_t)mask; pay[3] = (uint8_t)(mask >> 8);
                for (int i = 0; i < 16; i++)
                    prev[i] = (uint8_t)(m[i] ? c1 : c0);
            }
        }

    static const int size[4] = {0, 1, 16, 4};
    uint8_t *o = out;
    *o++ = key ? 3 : 0;         /* FRAME_KEY | FRAME_PAL */
    *o++ = 0; *o++ = 0; *o++ = 0;
    if (key) {
        memcpy(o, e->pal555, 512);
        o += 512;
    }
    int last = e->N;            /* trailing skips are implicit */
    while (last > 0 && e->mode[last - 1] == 0)
        last--;
    for (int s = 0; s < last;) {
        int md = e->mode[s], k = 1;
        while (k < 64 && s + k < last && e->mode[s + k] == md)
            k++;
        *o++ = (uint8_t)(md << 6 | (k - 1));
        if (md)
            for (int i = 0; i < k; i++) {
                memcpy(o, e->pay + (s + i) * 16, size[md]);
                o += size[md];
            }
        s += k;
    }
    return (size_t)(o - out);
}

/* One round of k-means: put every colour with its nearest centre. Returns the pixels that moved. */
static int64_t FN(assign)(const float *pts, const float *wt, int n, const float *cr, const float *cg,
                          const float *cb, int k, uint8_t *lab)
{
    int64_t moved = 0;
    for (int i = 0; i < n; i++) {
        float d[256], r = pts[i * 3], g = pts[i * 3 + 1], b = pts[i * 3 + 2], best = INFINITY;
        for (int j = 0; j < 256; j++) {
            float x = cr[j] - r, y = cg[j] - g, z = cb[j] - b;
            d[j] = x * x + y * y + z * z;
        }
        float lo[8] = {INFINITY, INFINITY, INFINITY, INFINITY, INFINITY, INFINITY, INFINITY, INFINITY};
        for (int j = 0; j < 256; j += 8)
            for (int q = 0; q < 8; q++)
                lo[q] = d[j + q] < lo[q] ? d[j + q] : lo[q];
        for (int q = 0; q < 8; q++)
            best = lo[q] < best ? lo[q] : best;
        int j = lab[i];
        if (d[j] != best) {
            j = 0;
            while (d[j] != best)
                j++;
            moved += (int64_t)wt[i];
            lab[i] = (uint8_t)j;
        }
    }
    (void)k;
    return moved;
}
