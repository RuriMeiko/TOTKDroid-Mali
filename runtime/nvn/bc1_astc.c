// BC1 -> ASTC 4x4 (bc1_astc.h). A BC1 block is two RGB565 endpoints and a 2-bit index per texel into four colours on
// the line between them (or three, plus transparent black, when c0 <= c1). ASTC 4x4 holds that line as is: one
// partition, the endpoints as 8-bit RGB (CEM 8, LDR RGB direct), a weight per texel - no search, a few bit moves a
// block:
// - 4 colours: weights of 4 levels (0, 21, 43, 64 of 64 for BC1's 0, 1/3, 2/3, 1);
// - 3 colours, none transparent: weights of 3 levels (trits: 0, 32, 64);
// - 3 colours with transparent texels: dual plane - RGBA endpoints (CEM 12, 7-bit), the RGB weights as above and a
//   second plane for alpha (0 or 255).
// Encoding per the Khronos ASTC spec; checked against runtime/nvn/astc.c (bit-exact with ARM's decoder).
#include "bc1_astc.h"

#include <stdbool.h>
#include <pthread.h>
#include <string.h>

typedef struct { uint64_t w[2]; } Bits;
static void put(Bits *b, int pos, int n, uint32_t v) {  // bits [pos, pos + n), LSB first
    for (int i = 0; i < n; i++, pos++)
        if (v >> i & 1) b->w[pos >> 6] |= 1ull << (pos & 63);
}

// Five BC1 texels have 10 index bits. They form one ASTC trit group for RGB,
// or two complete groups when each texel also has an alpha weight.
typedef struct {
    uint8_t rgb[1024], last_rgb[4], last_rgba[4];
    uint16_t rgba[1024];
} WeightCodes;
static WeightCodes g_weights[2];  // indexed by whether the endpoints were swapped

static unsigned trit_index(const uint8_t *w) {
    return w[0] + 3u * w[1] + 9u * w[2] + 27u * w[3] + 81u * w[4];
}

// The 8-bit code of five trits: the smallest T that the spec's decoding maps to them (C.2.12), so that a short last
// group's missing high bits are zero
static uint8_t g_trit_code[243];
static void trits_init(void) {
    uint8_t seen[243] = {0};
    for (int T = 0; T < 256; T++) {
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
    const uint8_t rgb[2][4] = {{0, 2, 1, 0}, {2, 0, 1, 0}};
    for (unsigned swap = 0; swap < 2; swap++) {
        WeightCodes *table = &g_weights[swap];
        for (unsigned k = 0; k < 4; k++) {
            unsigned alpha = k == 3 ? 0 : 2;
            table->last_rgb[k] = g_trit_code[rgb[swap][k]] & 3;
            table->last_rgba[k] = g_trit_code[rgb[swap][k] + 3 * alpha] & 15;
        }
        for (unsigned group = 0; group < 1024; group++) {
            uint8_t color[5], both[10];
            for (unsigned t = 0; t < 5; t++) {
                unsigned k = (group >> (2 * t)) & 3;
                color[t] = both[2 * t] = rgb[swap][k];
                both[2 * t + 1] = k == 3 ? 0 : 2;
            }
            table->rgb[group] = g_trit_code[trit_index(color)];
            table->rgba[group] = (uint16_t)(g_trit_code[trit_index(both)] | (unsigned)g_trit_code[trit_index(both + 5)] << 8);
        }
    }
}
static pthread_once_t g_trits_once = PTHREAD_ONCE_INIT;

// The weights (n values of 2 bits, or trits when trits) as the spec stores them: the integer sequence, its bits
// reversed from bit 127 down. Returns its length in bits.
static int put_weights(Bits *b, const uint8_t *w, int n, int trits) {
    Bits s = {{0, 0}};
    int len = 0;
    if (!trits) {
        for (int i = 0; i < n; i++) put(&s, len, 2, w[i]), len += 2;
    } else {
        for (int g = 0; g < n; g += 5) {
            int k = n - g < 5 ? n - g : 5, idx = 0;
            for (int j = k - 1; j >= 0; j--) idx = idx * 3 + w[g + j];
            int bits = (8 * k + 4) / 5;  // (8 bits for 5 trits; a short group only the bits it needs)
            put(&s, len, bits, g_trit_code[idx]), len += bits;
        }
    }
    for (int i = 0; i < len; i++)
        if (s.w[i >> 6] >> (i & 63) & 1) b->w[(127 - i) >> 6] |= 1ull << ((127 - i) & 63);
    return len;
}

static int unq7(int q) { return q << 1 | q >> 6; }  // (a 7-bit endpoint back to 8 bits: bit replication)
static int q7(int e) {  // (the nearest 7-bit endpoint)
    int q = e >> 1;
    return q < 127 && unq7(q + 1) - e < e - unq7(q) ? q + 1 : q;
}

static void expand565(uint32_t c, int e[3]) {  // (bcdec's expansion: the colours it decoded before)
    e[0] = (int)(((c >> 11 & 31) * 527 + 23) >> 6);
    e[1] = (int)(((c >> 5 & 63) * 259 + 33) >> 6);
    e[2] = (int)(((c & 31) * 527 + 23) >> 6);
}

static void one(const uint8_t *in, uint8_t *out) {
    uint32_t c0 = in[0] | in[1] << 8, c1 = in[2] | in[3] << 8;
    uint32_t idx = in[4] | in[5] << 8 | in[6] << 16 | (uint32_t)in[7] << 24;
    int e0[3], e1[3];
    expand565(c0, e0);
    expand565(c1, e1);
    bool four = c0 > c1, clear = false;
    if (!four)
        for (int i = 0; i < 16; i++) clear |= (idx >> 2 * i & 3) == 3;
    Bits b = {{0, 0}};
    uint8_t w[32];
    if (!clear) {
        // Index -> weight: 4 colours 0, 3, 1, 2 (of 0..3); 3 colours 0, 2, 1 (of 0..2). The second endpoint's sum must
        // be at least the first's (else the decoder blue-contracts): swapped with the weights mirrored if not.
        static const uint8_t map4[4] = {0, 3, 1, 2}, map3[4] = {0, 2, 1, 0};
        int top = four ? 3 : 2;
        bool swap = e1[0] + e1[1] + e1[2] < e0[0] + e0[1] + e0[2];
        for (int i = 0; i < 16; i++) {
            int q = (four ? map4 : map3)[idx >> 2 * i & 3];
            w[i] = (uint8_t)(swap ? top - q : q);
        }
        put(&b, 0, 11, four ? 0x42 : 0x51);  // (4x4 weights, one plane; 4 levels / 3 levels)
        put(&b, 13, 4, 8);                   // (one partition: bits 11-12 zero; CEM 8)
        const int *a = swap ? e1 : e0, *z = swap ? e0 : e1;
        for (int c = 0; c < 3; c++) put(&b, 17 + 16 * c, 8, (uint32_t)a[c]), put(&b, 25 + 16 * c, 8, (uint32_t)z[c]);
        put_weights(&b, w, 16, !four);
    } else {
        // Dual plane: RGB on plane 1 (a transparent texel on the darker endpoint), alpha on plane 2. 52 weight bits
        // leave 57 for 8 endpoint values: 7 bits each (bit replication back to 8).
        int q0[3], q1[3], u0 = 0, u1 = 0;
        for (int c = 0; c < 3; c++) {
            q0[c] = q7(e0[c]), q1[c] = q7(e1[c]);
            u0 += unq7(q0[c]), u1 += unq7(q1[c]);
        }
        bool swap = u1 < u0;
        static const uint8_t map3[3] = {0, 2, 1};
        for (int i = 0; i < 16; i++) {
            int k = idx >> 2 * i & 3;
            int q = k == 3 ? (u0 <= u1 ? 0 : 2) : map3[k];
            w[2 * i] = (uint8_t)(swap ? 2 - q : q);
            w[2 * i + 1] = k == 3 ? 0 : 2;
        }
        put(&b, 0, 11, 0x451);  // (4x4 weights, two planes, 3 levels)
        put(&b, 13, 4, 12);     // (CEM 12: RGBA direct)
        const int *a = swap ? q1 : q0, *z = swap ? q0 : q1;
        for (int c = 0; c < 3; c++) put(&b, 17 + 14 * c, 7, (uint32_t)a[c]), put(&b, 24 + 14 * c, 7, (uint32_t)z[c]);
        put(&b, 59, 7, 0), put(&b, 66, 7, 127);  // (alpha 0 .. 255)
        int len = put_weights(&b, w, 32, 1);
        put(&b, 128 - len - 2, 2, 3);  // (the second plane's component: alpha)
    }
    memcpy(out, b.w, 16);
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

// one() without its bit-at-a-time put(): the same 128 bits for the blocks without transparent texels (all but a few),
// built a word at a time. The menus' close reloads the world's textures, and on a Mali every BC1 one comes through
// here on the render thread: one() took ~75% of an 820 ms hitch closing TOTK's inventory (Find X8, simpleperf,
// 2026-11-18). Checked bit for bit against one() (tests/test_bc1_astc_fast.c).
static void one_fast(const uint8_t *in, uint8_t *out) {
    uint32_t c0 = in[0] | in[1] << 8, c1 = in[2] | in[3] << 8;
    uint32_t idx = in[4] | in[5] << 8 | in[6] << 16 | (uint32_t)in[7] << 24;
    bool four = c0 > c1;
    // (3 colours: an index 3 is a transparent texel - one()'s dual-plane block)
    int e0[3], e1[3];
    expand565(c0, e0);
    expand565(c1, e1);
    if (!four && ((idx & idx >> 1) & 0x55555555u)) {
        // Dual plane (one()'s else): 7-bit RGBA endpoints from bit 17 (a0 z0 a1 z1 a2 z2, alpha 0 and 127), 32 trits
        // (RGB and alpha weights interleaved): 6 groups of 5 in 8 bits and one of 2 in 4 - 52 bits - and the second
        // plane's component (alpha: 3) in the 2 bits below them
        int q0[3], q1[3], u0 = 0, u1 = 0;
        for (int c = 0; c < 3; c++) {
            q0[c] = q7(e0[c]), q1[c] = q7(e1[c]);
            u0 += unq7(q0[c]), u1 += unq7(q1[c]);
        }
        bool swap = u1 < u0;
        const int *a = swap ? q1 : q0, *z = swap ? q0 : q1;
        uint64_t ep = (uint64_t)a[0] | (uint64_t)z[0] << 7 | (uint64_t)a[1] << 14 | (uint64_t)z[1] << 21 |
                      (uint64_t)a[2] << 28 | (uint64_t)z[2] << 35 | 127ull << 49;
        const WeightCodes *t = &g_weights[swap];
        uint64_t seq = t->rgba[idx & 1023] | (uint64_t)t->rgba[(idx >> 10) & 1023] << 16 |
                       (uint64_t)t->rgba[(idx >> 20) & 1023] << 32 | (uint64_t)t->last_rgba[idx >> 30] << 48;
        uint64_t lo = 0x451u | 12u << 13 | ep << 17;
        uint64_t hi = ep >> 47 | 3ull << 10 | rbit64(seq);
        memcpy(out, &lo, 8);
        memcpy(out + 8, &hi, 8);
        return;
    }
    bool swap = e1[0] + e1[1] + e1[2] < e0[0] + e0[1] + e0[2];
    const int *a = swap ? e1 : e0, *z = swap ? e0 : e1;
    uint64_t ep = (uint64_t)a[0] | (uint64_t)z[0] << 8 | (uint64_t)a[1] << 16 | (uint64_t)z[1] << 24 |
                  (uint64_t)a[2] << 32 | (uint64_t)z[2] << 40;
    uint64_t seq;  // (the weights' integer sequence, LSB first, put_weights' s)
    if (four) {
        // index -> weight 0, 3, 1, 2: low bit b0 ^ b1, high bit b0; mirrored (3 - q): both bits flipped
        uint32_t lo = (idx ^ idx >> 1) & 0x55555555u, hi = (idx & 0x55555555u) << 1;
        uint32_t q = lo | hi;
        seq = swap ? (uint32_t)~q : q;
    } else {
        const WeightCodes *t = &g_weights[swap];
        seq = t->rgb[idx & 1023] | (uint32_t)t->rgb[(idx >> 10) & 1023] << 8 |
              (uint32_t)t->rgb[(idx >> 20) & 1023] << 16 | (uint32_t)t->last_rgb[idx >> 30] << 24;
    }
    uint64_t lo = (four ? 0x42u : 0x51u) | 8u << 13 | ep << 17;
    uint64_t hi = ep >> 47 | rbit64(seq);
    memcpy(out, &lo, 8);
    memcpy(out + 8, &hi, 8);
}

void bc1_to_astc_ref(const uint8_t *bc1, uint8_t *astc, uint64_t n) {
    pthread_once(&g_trits_once, trits_init);
    for (uint64_t i = 0; i < n; i++) one(bc1 + 8 * i, astc + 16 * i);
}

void bc1_to_astc(const uint8_t *bc1, uint8_t *astc, uint64_t n) {
    pthread_once(&g_trits_once, trits_init);
    for (uint64_t i = 0; i < n; i++) one_fast(bc1 + 8 * i, astc + 16 * i);
}
