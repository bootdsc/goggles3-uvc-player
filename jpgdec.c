// jpgdec — baseline JPEG to NV12. See jpgdec.h.
// Written from the JPEG standard (ITU T.81): Huffman decode per F.2.2, the Annex K default
// tables (UVC cameras and capture cards often leave the tables out), and a Loeffler-style
// integer inverse DCT. Supports 8-bit baseline, 1 or 3 components, chroma 1x1 with luma
// 2x1 (4:2:2), 2x2 (4:2:0), 1x1 (4:4:4) or 1x2, restart intervals.
#include "jpgdec.h"
#include <stdlib.h>
#include <string.h>

static const uint8_t zz[80] = {
     0,  1,  8, 16,  9,  2,  3, 10, 17, 24, 32, 25, 18, 11,  4,  5,
    12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13,  6,  7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
    63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63 };   // padding for bad runs

// ---- Annex K default Huffman tables ----
static const uint8_t k_dc_l_bits[16] = { 0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0 };
static const uint8_t k_dc_c_bits[16] = { 0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0 };
static const uint8_t k_dc_vals[12] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11 };
static const uint8_t k_ac_l_bits[16] = { 0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 0x7d };
static const uint8_t k_ac_l_vals[162] = {
    0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07,
    0x22, 0x71, 0x14, 0x32, 0x81, 0x91, 0xa1, 0x08, 0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52, 0xd1, 0xf0,
    0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0a, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x25, 0x26, 0x27, 0x28,
    0x29, 0x2a, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49,
    0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69,
    0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89,
    0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7,
    0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5,
    0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2,
    0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8,
    0xf9, 0xfa };
static const uint8_t k_ac_c_bits[16] = { 0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 0x77 };
static const uint8_t k_ac_c_vals[162] = {
    0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71,
    0x13, 0x22, 0x32, 0x81, 0x08, 0x14, 0x42, 0x91, 0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33, 0x52, 0xf0,
    0x15, 0x62, 0x72, 0xd1, 0x0a, 0x16, 0x24, 0x34, 0xe1, 0x25, 0xf1, 0x17, 0x18, 0x19, 0x1a, 0x26,
    0x27, 0x28, 0x29, 0x2a, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48,
    0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68,
    0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87,
    0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5,
    0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3,
    0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda,
    0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8,
    0xf9, 0xfa };

static int build_htab(jpg_htab *h, const uint8_t *bits, const uint8_t *vals, int nvals) {
    int k = 0, code = 0;
    memset(h, 0, sizeof *h);
    for (int l = 1; l <= 16; l++) {
        h->delta[l] = k - code;
        for (int i = 0; i < bits[l - 1]; i++, k++, code++) {
            if (k >= nvals || k >= 256) return -1;
            h->vals[k] = vals[k];
            if (l <= JPG_FAST) {
                int sh = JPG_FAST - l;
                for (int j = 0; j < (1 << sh); j++) h->fast[(code << sh) + j] = (uint16_t)((l << 8) | vals[k]);
            }
        }
        if (code > (1 << l)) return -1;
        h->maxcode[l] = bits[l - 1] ? code - 1 : -1;
        code <<= 1;
    }
    h->ok = 1;
    return k;
}

// Short AC codes: code and its value bits both inside the lookahead, decoded in one step.
// Entry = (value << 8) | (run << 4) | total bits; 0 = use the general path.
static void build_fac(const jpg_htab *h, int16_t *fac) {
    for (int i = 0; i < (1 << JPG_FAST); i++) {
        int e = h->fast[i];
        fac[i] = 0;
        if (!e) continue;
        int rs = e & 255, len = e >> 8, run = rs >> 4, mag = rs & 15;
        if (mag && len + mag <= JPG_FAST) {
            int k = ((i << len) & ((1 << JPG_FAST) - 1)) >> (JPG_FAST - mag);
            if (k < (1 << (mag - 1))) k -= (1 << mag) - 1;
            if (k >= -128 && k <= 127) fac[i] = (int16_t)(k * 256 + run * 16 + len + mag);
        }
    }
}

// ---- bit reader: MSB first, 0xFF00 unstuffed, zeros fed once a marker is reached ----
typedef struct { const uint8_t *p, *end; uint64_t buf; int cnt; } bits_t;

static inline void refill(bits_t *b) {
    if (b->cnt > 32) return;
    if (b->end - b->p >= 4) {
        uint32_t w = ((uint32_t)b->p[0] << 24) | ((uint32_t)b->p[1] << 16) | ((uint32_t)b->p[2] << 8) | b->p[3];
        if (!((~w - 0x01010101u) & w & 0x80808080u)) {       // no 0xFF byte among the four
            b->buf |= (uint64_t)w << (32 - b->cnt);
            b->cnt += 32; b->p += 4;
            return;
        }
    }
    while (b->cnt <= 56) {
        unsigned c = 0;
        if (b->p < b->end) {
            c = *b->p;
            if (c == 0xFF) {
                if (b->p + 1 < b->end && b->p[1] == 0) b->p += 2;   // stuffed 0xFF
                else c = 0;                                         // marker: stay on it
            } else b->p++;
        }
        b->buf |= (uint64_t)c << (56 - b->cnt);
        b->cnt += 8;
    }
}
static inline unsigned peekbits(const bits_t *b, int n) { return (unsigned)(b->buf >> (64 - n)); }
static inline void skipbits(bits_t *b, int n) { b->buf <<= n; b->cnt -= n; }
static inline int getvalue(bits_t *b, int s) {      // s magnitude bits -> signed value (F.2.2.1)
    int v = (int)peekbits(b, s);
    skipbits(b, s);
    if (v < (1 << (s - 1))) v -= (1 << s) - 1;
    return v;
}
static inline int huff_sym(bits_t *b, const jpg_htab *h) {
    int e = h->fast[peekbits(b, JPG_FAST)];
    if (e) { skipbits(b, e >> 8); return e & 255; }
    int code = (int)peekbits(b, 16);
    for (int l = JPG_FAST + 1; l <= 16; l++) {
        int c = code >> (16 - l);
        if (c <= h->maxcode[l]) { skipbits(b, l); return h->vals[(c + h->delta[l]) & 255]; }
    }
    return -1;
}

// One 8x8 block: coefficients dequantised into natural order. Returns the index after the
// last coefficient read (1 = DC only), or -1 on a bad code.
static inline int decode_block(bits_t *b, const jpg_htab *dc, const jpg_htab *ac, const int16_t *fac,
                               const uint16_t *q, int *pred, int16_t *blk) {
    refill(b);
    int t = huff_sym(b, dc);
    if (t < 0 || t > 11) return -1;
    if (t) { refill(b); *pred += getvalue(b, t); }
    blk[0] = (int16_t)(*pred * q[0]);
    int k = 1, last = 1;
    do {
        refill(b);
        int r = fac[peekbits(b, JPG_FAST)];
        if (r) {
            k += (r >> 4) & 15;
            skipbits(b, r & 15);
            blk[zz[k]] = (int16_t)((r >> 8) * q[k]);
            last = ++k;
        } else {
            int rs = huff_sym(b, ac);
            if (rs < 0) return -1;
            int s = rs & 15;
            if (!s) { if (rs != 0xF0) break; k += 16; }
            else {
                k += rs >> 4;
                blk[zz[k]] = (int16_t)(getvalue(b, s) * q[k]);
                last = ++k;
            }
        }
    } while (k < 64);
    return last;
}

static inline uint8_t clamp8(int x) { if ((unsigned)x > 255) x = x < 0 ? 0 : 255; return (uint8_t)x; }

#define FIX(x) ((int)((x) * 4096 + 0.5))
#define IDCT_1D(s0, s1, s2, s3, s4, s5, s6, s7) \
    int t0, t1, t2, t3, p1, p2, p3, p4, p5, x0, x1, x2, x3; \
    p2 = s2; p3 = s6; \
    p1 = (p2 + p3) * FIX(0.5411961f); \
    t2 = p1 + p3 * (-FIX(1.847759065f)); \
    t3 = p1 + p2 * FIX(0.765366865f); \
    p2 = s0; p3 = s4; \
    t0 = (p2 + p3) * 4096; t1 = (p2 - p3) * 4096; \
    x0 = t0 + t3; x3 = t0 - t3; x1 = t1 + t2; x2 = t1 - t2; \
    t0 = s7; t1 = s5; t2 = s3; t3 = s1; \
    p3 = t0 + t2; p4 = t1 + t3; p1 = t0 + t3; p2 = t1 + t2; \
    p5 = (p3 + p4) * FIX(1.175875602f); \
    t0 = t0 * FIX(0.298631336f); t1 = t1 * FIX(2.053119869f); \
    t2 = t2 * FIX(3.072711026f); t3 = t3 * FIX(1.501321110f); \
    p1 = p5 + p1 * (-FIX(0.899976223f)); p2 = p5 + p2 * (-FIX(2.562915447f)); \
    p3 = p3 * (-FIX(1.961570560f)); p4 = p4 * (-FIX(0.390180644f)); \
    t3 += p1 + p4; t2 += p2 + p3; t1 += p2 + p4; t0 += p1 + p3;

static void idct_put(const int16_t *d, uint8_t *out, int stride) {
    int v[64];
    for (int i = 0; i < 8; i++) {
        const int16_t *s = d + i; int *o = v + i;
        if (!(s[8] | s[16] | s[24] | s[32] | s[40] | s[48] | s[56])) {
            int dc = s[0] * 4;
            o[0] = o[8] = o[16] = o[24] = o[32] = o[40] = o[48] = o[56] = dc;
        } else {
            IDCT_1D(s[0], s[8], s[16], s[24], s[32], s[40], s[48], s[56])
            x0 += 512; x1 += 512; x2 += 512; x3 += 512;
            o[0] = (x0 + t3) >> 10; o[56] = (x0 - t3) >> 10;
            o[8] = (x1 + t2) >> 10; o[48] = (x1 - t2) >> 10;
            o[16] = (x2 + t1) >> 10; o[40] = (x2 - t1) >> 10;
            o[24] = (x3 + t0) >> 10; o[32] = (x3 - t0) >> 10;
        }
    }
    for (int i = 0; i < 8; i++, out += stride) {
        const int *s = v + i * 8;
        IDCT_1D(s[0], s[1], s[2], s[3], s[4], s[5], s[6], s[7])
        const int bias = 65536 + (128 << 17);
        x0 += bias; x1 += bias; x2 += bias; x3 += bias;
        out[0] = clamp8((x0 + t3) >> 17); out[7] = clamp8((x0 - t3) >> 17);
        out[1] = clamp8((x1 + t2) >> 17); out[6] = clamp8((x1 - t2) >> 17);
        out[2] = clamp8((x2 + t1) >> 17); out[5] = clamp8((x2 - t1) >> 17);
        out[3] = clamp8((x3 + t0) >> 17); out[4] = clamp8((x3 - t0) >> 17);
    }
}
static inline void block_put(const int16_t *blk, int last, uint8_t *out, int stride) {
    if (last <= 1) {                                    // DC only: flat block
        uint8_t v = clamp8(((blk[0] + 4) >> 3) + 128);
        for (int i = 0; i < 8; i++, out += stride) memset(out, v, 8);
    } else idct_put(blk, out, stride);
}

void jpg_init(jpg_dec *d) { memset(d, 0, sizeof *d); }
void jpg_free(jpg_dec *d) { free(d->y); free(d->uv); d->y = d->uv = NULL; d->ycap = d->uvcap = 0; }

static void default_tables(jpg_dec *d) {
    build_htab(&d->dc[0], k_dc_l_bits, k_dc_vals, 12);
    build_htab(&d->dc[1], k_dc_c_bits, k_dc_vals, 12);
    build_htab(&d->ac[0], k_ac_l_bits, k_ac_l_vals, 162);
    build_htab(&d->ac[1], k_ac_c_bits, k_ac_c_vals, 162);
    build_fac(&d->ac[0], d->fac[0]);
    build_fac(&d->ac[1], d->fac[1]);
}

#define FAIL(msg) do { d->err = (msg); return -1; } while (0)

int jpg_decode(jpg_dec *d, const uint8_t *data, size_t len) {
    const uint8_t *p = data, *end = data + len;
    int w = 0, h = 0, nc = 0, ri = 0;
    int cid[3] = {0}, chv[3] = {0}, ctq[3] = {0}, cdc[3] = {0}, cac[3] = {0};
    d->err = NULL;
    if (len < 4 || p[0] != 0xFF || p[1] != 0xD8) FAIL("no SOI");
    p += 2;
    if (!d->have_dht) default_tables(d);        // replaced by any DHT in the stream
    for (;;) {
        while (p < end && *p != 0xFF) p++;
        while (p < end && *p == 0xFF) p++;
        if (p >= end) FAIL("no SOS");
        int m = *p++;
        if (m == 0xD9) FAIL("EOI before SOS");
        if (m == 0x01 || (m >= 0xD0 && m <= 0xD7)) continue;
        if (end - p < 2) FAIL("short segment");
        size_t L = ((size_t)p[0] << 8) | p[1];
        if (L < 2 || L > (size_t)(end - p)) FAIL("bad segment length");
        const uint8_t *s = p + 2; size_t sl = L - 2;
        p += L;
        if (m == 0xDB) {
            while (sl > 0) {
                int pq = s[0] >> 4, tq = s[0] & 15;
                size_t n = pq ? 128 : 64;
                if (tq > 3 || sl < 1 + n) FAIL("bad DQT");
                for (int i = 0; i < 64; i++)
                    d->q[tq][i] = pq ? (uint16_t)((s[1 + 2 * i] << 8) | s[2 + 2 * i]) : s[1 + i];
                s += 1 + n; sl -= 1 + n;
            }
        } else if (m == 0xC0 || m == 0xC1) {
            if (sl < 6 || s[0] != 8) FAIL("not 8-bit");
            h = (s[1] << 8) | s[2]; w = (s[3] << 8) | s[4]; nc = s[5];
            if ((nc != 1 && nc != 3) || sl < (size_t)(6 + 3 * nc)) FAIL("bad SOF");
            for (int i = 0; i < nc; i++) { cid[i] = s[6 + 3 * i]; chv[i] = s[7 + 3 * i]; ctq[i] = s[8 + 3 * i] & 3; }
        } else if (m == 0xC2 || (m >= 0xC5 && m <= 0xCF && m != 0xC8 && m != 0xCC)) {
            FAIL("not baseline JPEG");
        } else if (m == 0xC4) {
            while (sl >= 17) {
                int tc = s[0] >> 4, th = s[0] & 15, n = 0;
                for (int i = 0; i < 16; i++) n += s[1 + i];
                if (tc > 1 || th > 3 || n > 256 || sl < (size_t)(17 + n)) FAIL("bad DHT");
                jpg_htab *t = tc ? &d->ac[th] : &d->dc[th];
                if (build_htab(t, s + 1, s + 17, n) < 0) FAIL("bad DHT codes");
                if (tc) build_fac(t, d->fac[th]);
                d->have_dht = 1;
                s += 17 + n; sl -= 17 + n;
            }
        } else if (m == 0xDD) {
            if (sl < 2) FAIL("bad DRI");
            ri = (s[0] << 8) | s[1];
        } else if (m == 0xDA) {
            if (!w || !h) FAIL("SOS before SOF");
            if (sl < 1 || s[0] != nc || sl < (size_t)(1 + 2 * nc)) FAIL("bad SOS");
            for (int i = 0; i < nc; i++) {
                int id = s[1 + 2 * i], t = s[2 + 2 * i], j;
                for (j = 0; j < nc && cid[j] != id; j++) ;
                if (j == nc) FAIL("bad SOS component");
                cdc[j] = (t >> 4) & 3; cac[j] = t & 3;
            }
            break;
        }
    }
    int hs = chv[0] >> 4, vs = chv[0] & 15;
    if (nc == 1) hs = vs = 1;
    else if (chv[1] != 0x11 || chv[2] != 0x11 || hs < 1 || hs > 2 || vs < 1 || vs > 2) FAIL("unsupported sampling");
    for (int i = 0; i < nc; i++)
        if (!d->dc[cdc[i]].ok || !d->ac[cac[i]].ok) FAIL("missing Huffman table");
    if (w < 16 || h < 16 || w > 4096 || h > 4096) FAIL("bad size");

    int mw = 8 * hs, mh = 8 * vs;
    int mx = (w + mw - 1) / mw, my = (h + mh - 1) / mh;
    int stride = mx * mw, yh = my * mh, uvh = yh / 2;
    size_t yneed = (size_t)stride * yh, uvneed = (size_t)stride * uvh;
    if (d->ycap < yneed) { free(d->y); d->y = malloc(yneed); d->ycap = d->y ? yneed : 0; }
    if (d->uvcap < uvneed) { free(d->uv); d->uv = malloc(uvneed); d->uvcap = d->uv ? uvneed : 0; }
    if (!d->y || !d->uv) FAIL("out of memory");
    if (nc == 1) memset(d->uv, 128, uvneed);

    bits_t b = { p, end, 0, 0 };
    int pred[3] = { 0, 0, 0 };
    int16_t blk[64];
    uint8_t cb[64], cr[64];
    const uint16_t *qy = d->q[ctq[0]], *qb = d->q[ctq[1]], *qr = d->q[ctq[2]];
    const jpg_htab *dcy = &d->dc[cdc[0]], *acy = &d->ac[cac[0]];
    const int16_t *facy = d->fac[cac[0]];
    int cw = mw / 2, ch = mh / 2;           // chroma samples per MCU in the 4:2:0 output
    int todo = ri;
    for (int j = 0; j < my; j++) {
        uint8_t *yrow = d->y + (size_t)j * mh * stride;
        uint8_t *uvrow = d->uv + (size_t)j * ch * stride;
        for (int i = 0; i < mx; i++) {
            for (int by = 0; by < vs; by++)
                for (int bx = 0; bx < hs; bx++) {
                    memset(blk, 0, sizeof blk);
                    int last = decode_block(&b, dcy, acy, facy, qy, &pred[0], blk);
                    if (last < 0) FAIL("bad Huffman code");
                    block_put(blk, last, yrow + (size_t)by * 8 * stride + i * mw + bx * 8, stride);
                }
            if (nc == 3) {
                memset(blk, 0, sizeof blk);
                int last = decode_block(&b, &d->dc[cdc[1]], &d->ac[cac[1]], d->fac[cac[1]], qb, &pred[1], blk);
                if (last < 0) FAIL("bad Huffman code");
                block_put(blk, last, cb, 8);
                memset(blk, 0, sizeof blk);
                last = decode_block(&b, &d->dc[cdc[2]], &d->ac[cac[2]], d->fac[cac[2]], qr, &pred[2], blk);
                if (last < 0) FAIL("bad Huffman code");
                block_put(blk, last, cr, 8);
                uint8_t *o = uvrow + i * mw;        // cw pairs = mw bytes per MCU
                if (hs == 2 && vs == 1) {           // 4:2:2 -> average each pair of rows
                    for (int y = 0; y < 4; y++, o += stride)
                        for (int x = 0; x < 8; x++) {
                            o[2 * x] = (uint8_t)((cb[16 * y + x] + cb[16 * y + 8 + x] + 1) >> 1);
                            o[2 * x + 1] = (uint8_t)((cr[16 * y + x] + cr[16 * y + 8 + x] + 1) >> 1);
                        }
                } else if (hs == 2 && vs == 2) {    // 4:2:0 -> as is
                    for (int y = 0; y < 8; y++, o += stride)
                        for (int x = 0; x < 8; x++) { o[2 * x] = cb[8 * y + x]; o[2 * x + 1] = cr[8 * y + x]; }
                } else {
                    int sx = hs == 2 ? 1 : 2, sy = vs == 2 ? 1 : 2;
                    for (int y = 0; y < ch; y++, o += stride)
                        for (int x = 0; x < cw; x++) {
                            int a = 0, c = 0;
                            for (int yy = 0; yy < sy; yy++)
                                for (int xx = 0; xx < sx; xx++) {
                                    a += cb[8 * (y * sy + yy) + x * sx + xx];
                                    c += cr[8 * (y * sy + yy) + x * sx + xx];
                                }
                            int n = sx * sy;
                            o[2 * x] = (uint8_t)((a + n / 2) / n);
                            o[2 * x + 1] = (uint8_t)((c + n / 2) / n);
                        }
                }
            }
            if (ri && --todo == 0 && !(j == my - 1 && i == mx - 1)) {
                // restart: the reader never passes a marker, so it sits on (or before) RSTn
                const uint8_t *q = b.p;
                while (q + 1 < end && !(q[0] == 0xFF && q[1] >= 0xD0 && q[1] <= 0xD7)) q++;
                b.p = q + 1 < end ? q + 2 : end;
                b.buf = 0; b.cnt = 0;
                pred[0] = pred[1] = pred[2] = 0;
                todo = ri;
            }
        }
    }
    d->w = w; d->h = h; d->stride = stride; d->hs = hs; d->vs = vs;
    return 0;
}
