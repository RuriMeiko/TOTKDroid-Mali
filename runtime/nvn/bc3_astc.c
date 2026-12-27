// BC3 -> ASTC 4x4 (bc3_astc.h). A BC3 block is an 8-byte alpha block (two endpoints and a 3-bit index per texel into 8
// interpolated values) and a BC1 colour block (always the 4-colour mode). One ASTC block holds the same thing as:
// - one partition, CEM 12 (LDR RGBA direct): endpoints r0 r1 g0 g1 b0 b1 a0 a1;
// - dual plane, colour component selector 3: plane 1 weights RGB, plane 2 weights alpha;
// - a 4x4 weight grid of 4 levels (0, 21, 43, 64 of 64) on both planes: 32 weights x 2 bits = 64 bits.
// Block mode 0x442 (4x4 grid, 2-bit weights, dual plane). That leaves 128 - 17 (mode, partitions, CEM) - 2 (CCS) - 64 =
// 45 bits for the 8 endpoint values, which the decoder reads as QUANT_48 (trits + 4 bits: 8 values = 32 + 13 bits).
// Colour: the BC1 index maps straight to a weight (as bc1_astc.c's map4). Alpha: BC3's 8-entry palette is re-fitted with
// two QUANT_48 endpoints and the nearest of 4 levels per palette entry, by squared error against the exact palette.
// Encoding per the Khronos ASTC spec; checked against runtime/nvn/astc.c (bit-exact with ARM's decoder).
#include "bc3_astc.h"

#include <pthread.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

// QUANT_48 unquantised: the decoder's value for the raw code (trit << 4 | 4 bits), as astc.c's cunq_data (spec C.2.13).
static const uint8_t k_unq48[48] = {
    0,255,16,239,32,223,48,207,65,190,81,174,97,158,113,142,5,250,21,234,38,217,54,201,70,185,86,169,
    103,152,119,136,11,244,27,228,43,212,59,196,76,179,92,163,108,147,124,131,
};

static uint8_t g_trit_code[243];   // five trits -> the 8-bit T of the spec (smallest one: a short group's high bits are 0)
static uint8_t g_sorted_val[48];   // the 48 unquantised values ascending...
static uint8_t g_sorted_code[48];  // ...and their raw codes
static uint8_t g_near_sorted[256]; // a value -> the position in g_sorted_* of the nearest one
static uint8_t g_near_code[256];   // a value -> the raw code of the nearest one
static uint16_t g_cw[2][256];      // four BC1 indices -> four colour weights (4-bit stride), indexed by endpoint swap
static pthread_once_t g_once = PTHREAD_ONCE_INIT;

static void tables_init(void) {
    uint8_t seen[243] = {0};
    for (int T = 0; T < 256; T++) {  // (the spec's C.2.12 decoding, inverted by trying every T; same as bc1_astc.c)
        int t[5], C;
        if ((T >> 2 & 7) == 7) {
            C = (T >> 5 & 7) << 2 | (T & 3);
            t[4] = 2, t[3] = 2;
        } else {
            C = T & 31;
            if ((T >> 5 & 3) == 3) t[4] = 2, t[3] = T >> 7 & 1;
            else t[4] = T >> 7 & 1, t[3] = T >> 5 & 3;
        }
        if ((C & 3) == 3) t[2] = 2, t[1] = C >> 4 & 1, t[0] = (C >> 3 & 1) << 1 | (C >> 2 & 1 & ~(C >> 3) & 1);
        else if ((C >> 2 & 3) == 3) t[2] = 2, t[1] = 2, t[0] = C & 3;
        else t[2] = C >> 4 & 1, t[1] = C >> 2 & 3, t[0] = (C >> 1 & 1) << 1 | (C & 1 & ~(C >> 1) & 1);
        int i = t[0] + 3 * t[1] + 9 * t[2] + 27 * t[3] + 81 * t[4];
        if (!seen[i]) seen[i] = 1, g_trit_code[i] = (uint8_t)T;
    }
    // Sort the codes by value (insertion sort, 48 entries) for the nearest-value search.
    for (int c = 0; c < 48; c++) {
        int j = c;
        while (j > 0 && g_sorted_val[j - 1] > k_unq48[c]) g_sorted_val[j] = g_sorted_val[j - 1], g_sorted_code[j] = g_sorted_code[j - 1], j--;
        g_sorted_val[j] = k_unq48[c], g_sorted_code[j] = (uint8_t)c;
    }
    for (int v = 0; v < 256; v++) {
        int best = 0;
        for (int i = 1; i < 48; i++)
            if (abs(g_sorted_val[i] - v) < abs(g_sorted_val[best] - v)) best = i;
        g_near_sorted[v] = (uint8_t)best, g_near_code[v] = g_sorted_code[best];
    }
    static const uint8_t map4[4] = {0, 3, 1, 2};  // BC1 index -> weight (0, 1/3, 2/3, 1 of the line c0..c1)
    for (int swap = 0; swap < 2; swap++)
        for (int b = 0; b < 256; b++) {
            unsigned v = 0;
            for (int j = 0; j < 4; j++) {
                unsigned q = map4[b >> 2 * j & 3];
                v |= (swap ? 3 - q : q) << 4 * j;
            }
            g_cw[swap][b] = (uint16_t)v;
        }
}

// Up to five endpoint values (raw codes: trit << 4 | 4 bits) as one ISE group: the 4-bit parts with the 8 trit bits T
// spread between them (2, 2, 1, 2, 1 bits after the 1st..5th), 28 bits; a group of three values only fills 17.
static uint64_t ise_group(const uint8_t *v, int n) {
    unsigned idx = 0, mul = 1;
    uint64_t m[5] = {0, 0, 0, 0, 0};
    for (int i = 0; i < n; i++) idx += (v[i] >> 4) * mul, mul *= 3, m[i] = v[i] & 15u;
    unsigned T = g_trit_code[idx];
    return m[0] | (uint64_t)(T & 3) << 4 | m[1] << 6 | (uint64_t)(T >> 2 & 3) << 10 | m[2] << 12 |
           (uint64_t)(T >> 4 & 1) << 16 | m[3] << 17 | (uint64_t)(T >> 5 & 3) << 21 | m[4] << 23 | (uint64_t)(T >> 7 & 1) << 27;
}

static uint64_t rbit64(uint64_t v) {
#if defined(__aarch64__)
    __asm__("rbit %0, %1" : "=r"(v) : "r"(v));
    return v;
#else
    v = (v >> 1 & 0x5555555555555555ull) | (v & 0x5555555555555555ull) << 1;
    v = (v >> 2 & 0x3333333333333333ull) | (v & 0x3333333333333333ull) << 2;
    v = (v >> 4 & 0x0F0F0F0F0F0F0F0Full) | (v & 0x0F0F0F0F0F0F0F0Full) << 4;
    return __builtin_bswap64(v);
#endif
}

static void expand565(unsigned c, int e[3]) {  // (bcdec's expansion: the colours it decoded)
    e[0] = (int)(((c >> 11 & 31) * 527 + 23) >> 6);
    e[1] = (int)(((c >> 5 & 63) * 259 + 33) >> 6);
    e[2] = (int)(((c & 31) * 527 + 23) >> 6);
}

// What the decoder makes of alpha endpoints lo, hi at weight levels 0, 21, 43, 64 (astc.c: 16-bit endpoints, top 8 bits).
static void levels(int lo, int hi, int out[4]) {
    static const int w[4] = {0, 21, 43, 64};
    for (int k = 0; k < 4; k++) out[k] = (lo * 257 * (64 - w[k]) + hi * 257 * w[k] + 32) >> 6 >> 8;
}

// The squared error (weighted by texel count) of the palette entries at the nearest of the 4 levels of codes l, h
// (positions in value order); sel gets each entry's level.
static inline int fit(const int *pal, const uint8_t *count, int l, int h, uint8_t *sel) {
    int lv[4], err = 0;
    levels(g_sorted_val[l], g_sorted_val[h], lv);
    int m0 = lv[0] + lv[1], m1 = lv[1] + lv[2], m2 = lv[2] + lv[3];
    for (int k = 0; k < 8; k++) {  // (unused entries have count 0: all 8 run, branch free)
        // (the levels ascend, so the nearest one comes from the midpoints; a tie goes to the lower, as a scan would)
        int p2 = 2 * pal[k];
        int bk = (p2 > m0) + (p2 > m1) + (p2 > m2);
        int d = pal[k] - lv[bk];
        sel[k] = (uint8_t)bk;
        err += d * d * count[k];
    }
    return err;
}

static void one(const uint8_t *in, uint8_t *out) {
    // ---- alpha: bcdec's palette, then the best two endpoints and a level per palette entry ----
    int pal[8];
    pal[0] = in[0], pal[1] = in[1];
    if (pal[0] > pal[1]) {
        for (int k = 1; k < 7; k++) pal[k + 1] = ((7 - k) * pal[0] + k * pal[1]) / 7;
    } else {
        for (int k = 1; k < 5; k++) pal[k + 1] = ((5 - k) * pal[0] + k * pal[1]) / 5;
        pal[6] = 0, pal[7] = 255;
    }
    uint64_t aidx = (uint64_t)in[2] | (uint64_t)in[3] << 8 | (uint64_t)in[4] << 16 | (uint64_t)in[5] << 24 |
                    (uint64_t)in[6] << 32 | (uint64_t)in[7] << 40;
    // Texels per palette entry (only the used ones are fitted, weighted by their number), as eight byte lanes of one
    // register: no read-modify-write of memory per texel
    uint64_t lanes = 0;
    for (int i = 0; i < 16; i++) lanes += 1ull << (8 * (aidx >> 3 * i & 7));
    uint8_t count[8];
    for (int k = 0; k < 8; k++) count[k] = (uint8_t)(lanes >> 8 * k);
    int used[8], nused = 0, amin = 255, amax = 0;
    for (int k = 0; k < 8; k++)
        if (count[k]) {
            used[nused++] = k;
            amin = pal[k] < amin ? pal[k] : amin;
            amax = pal[k] > amax ? pal[k] : amax;
        }
    // Candidates: the nearest codes to the extremes and their neighbours in value order (a code's rounding error is
    // up to 3, and a neighbour can fit the in-between entries better). Opaque and 0/255 blocks hit error 0 at once.
    int lo_i = g_near_sorted[amin], hi_i = g_near_sorted[amax];
    uint8_t wsel[8] = {0};  // palette entry -> level 0..3
    int best_err = 1 << 30, best_lo = lo_i, best_hi = hi_i;
    if (amin == amax && g_sorted_val[lo_i] == amin) {
        best_err = 0;  // one value the codes hold exactly (all of an opaque block): level 0 of lo == hi, no search
    } else if (amin == 0 && amax == 255 && nused == 2) {
        // exactly the two extremes used (a 0/255 mask): both are codes, level 0 and level 3
        best_err = 0, best_lo = lo_i, best_hi = hi_i;
        for (int u = 0; u < nused; u++) wsel[used[u]] = pal[used[u]] ? 3 : 0;
    } else {
        // Coordinate descent from the nearest codes: lo +-1 with hi fixed, then hi +-1 with the best lo (5 fits instead
        // of the 9 of the full neighbourhood, within 0.1 dB of it on random blocks, in less than half the time).
        best_err = fit(pal, count, lo_i, hi_i, wsel);
        for (int pass = 0; pass < 2 && best_err; pass++) {
            int cl = best_lo, ch = best_hi;
            for (int d = -1; d <= 1; d += 2) {
                int l = pass ? cl : cl + d, h = pass ? ch + d : ch;
                if (l < 0 || h > 47 || l > h) continue;
                uint8_t sel[8];
                int err = fit(pal, count, l, h, sel);
                if (err < best_err) best_err = err, best_lo = l, best_hi = h, memcpy(wsel, sel, sizeof wsel);
            }
        }
    }
    uint8_t alo = g_sorted_code[best_lo], ahi = g_sorted_code[best_hi];

    // ---- colour: the two RGB565 endpoints as QUANT_48 codes ----
    unsigned c0 = in[8] | in[9] << 8, c1 = in[10] | in[11] << 8;
    int e0[3], e1[3];
    expand565(c0, e0);
    expand565(c1, e1);
    uint8_t q0[3], q1[3];
    int s0 = 0, s1 = 0;
    for (int c = 0; c < 3; c++) {
        q0[c] = g_near_code[e0[c]], q1[c] = g_near_code[e1[c]];
        s0 += k_unq48[q0[c]], s1 += k_unq48[q1[c]];
    }
    // The decoder blue-contracts RGBA direct endpoints when the second one's r+g+b is below the first's (the sums of the
    // unquantised values it sees): swap both endpoint sets and mirror every weight (3 - w) instead.
    unsigned swap = s1 < s0;
    const uint8_t *a = swap ? q1 : q0, *z = swap ? q0 : q1;
    uint8_t ev[8] = {a[0], z[0], a[1], z[1], a[2], z[2], swap ? ahi : alo, swap ? alo : ahi};
    uint64_t ep = ise_group(ev, 5) | ise_group(ev + 5, 3) << 28;

    // Weights: 16 texels x (colour, alpha) x 2 bits, interleaved (plane 1 low), as the integer sequence LSB first; the
    // block stores it reversed from bit 127 down.
    const uint16_t *cw = g_cw[swap];
    uint64_t seq = cw[in[12]] | (uint64_t)cw[in[13]] << 16 | (uint64_t)cw[in[14]] << 32 | (uint64_t)cw[in[15]] << 48;
    // (the palette entry -> level map in 16 bits, mirrored by xor 3 per entry; a texel takes its 2 bits by shifting)
    uint32_t pack = 0;
    for (int k = 0; k < 8; k++) pack |= (uint32_t)wsel[k] << 2 * k;
    if (swap) pack ^= 0xFFFFu;
    for (int i = 0; i < 16; i++) seq |= (uint64_t)(pack >> 2 * (aidx >> 3 * i & 7) & 3) << (4 * i + 2);

    uint64_t lo = 0x442u | 12u << 13 | ep << 17 | 3ull << 62;  // (mode; one partition, CEM 12; endpoints; CCS = alpha)
    uint64_t hi = rbit64(seq);
    memcpy(out, &lo, 8);
    memcpy(out + 8, &hi, 8);
}

void bc3_to_astc(const uint8_t *bc3, uint8_t *astc, uint64_t n) {
    pthread_once(&g_once, tables_init);
    for (uint64_t i = 0; i < n; i++) one(bc3 + 16 * i, astc + 16 * i);
}
