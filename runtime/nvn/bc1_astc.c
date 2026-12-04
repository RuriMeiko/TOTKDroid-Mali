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
static uint8_t g_quint_code[125];

static const uint8_t q_bits[21]   = {1, 0, 2, 0, 1, 3, 1, 2, 4, 2, 3, 5, 3, 4, 6, 4, 5, 7, 5, 6, 8};
static const uint8_t q_trits[21]  = {0, 1, 0, 0, 1, 0, 0, 1, 0, 0, 1, 0, 0, 1, 0, 0, 1, 0, 0, 1, 0};
static const uint8_t q_quints[21] = {0, 0, 0, 1, 0, 0, 1, 0, 0, 1, 0, 0, 1, 0, 0, 1, 0, 0, 1, 0, 0};
enum {
    WQ_4 = 2, WQ_5 = 3, WQ_6 = 4, WQ_8 = 5, WQ_20 = 9, WQ_32 = 11,
    CQ_6 = 4, CQ_8 = 5, CQ_16 = 8, CQ_32 = 11, CQ_48 = 13, CQ_64 = 14, CQ_96 = 16, CQ_192 = 19, CQ_256 = 20
};

static const uint8_t wunq_data[] = {
    0,64,
    0,32,64,
    0,21,43,64,
    0,16,32,48,64,
    0,64,12,52,25,39,
    0,9,18,27,37,46,55,64,
    0,64,7,57,14,50,21,43,28,36,
    0,64,17,47,5,59,23,41,11,53,28,36,
    0,4,8,12,17,21,25,29,35,39,43,47,52,56,60,64,
    0,64,16,48,3,61,19,45,6,58,23,41,9,55,26,38,13,51,29,35,
    0,64,8,56,16,48,24,40,2,62,11,53,19,45,27,37,5,59,13,51,22,42,30,34,
    0,2,4,6,8,10,12,14,16,18,20,22,24,26,28,30,34,36,38,40,42,44,46,48,50,52,54,56,58,60,62,64,
};
static const uint16_t wunq_off[12] = {0,2,5,9,14,20,28,38,50,66,86,110};
static const uint8_t wunq_cnt[12] = {2,3,4,5,6,8,10,12,16,20,24,32};

static const uint8_t cunq_data[] = {
    0,255,51,204,102,153,
    0,36,73,109,146,182,219,255,
    0,255,28,227,56,199,84,171,113,142,
    0,255,69,186,23,232,92,163,46,209,116,139,
    0,17,34,51,68,85,102,119,136,153,170,187,204,221,238,255,
    0,255,67,188,13,242,80,175,27,228,94,161,40,215,107,148,54,201,121,134,
    0,255,33,222,66,189,99,156,11,244,44,211,77,178,110,145,22,233,55,200,88,167,121,134,
    0,8,16,24,33,41,49,57,66,74,82,90,99,107,115,123,132,140,148,156,165,173,181,189,198,206,214,222,
    231,239,247,255,
    0,255,32,223,65,190,97,158,6,249,39,216,71,184,104,151,13,242,45,210,78,177,110,145,19,236,52,203,
    84,171,117,138,26,229,58,197,91,164,123,132,
    0,255,16,239,32,223,48,207,65,190,81,174,97,158,113,142,5,250,21,234,38,217,54,201,70,185,86,169,
    103,152,119,136,11,244,27,228,43,212,59,196,76,179,92,163,108,147,124,131,
    0,4,8,12,16,20,24,28,32,36,40,44,48,52,56,60,65,69,73,77,81,85,89,93,97,101,105,109,113,117,121,125,
    130,134,138,142,146,150,154,158,162,166,170,174,178,182,186,190,195,199,203,207,211,215,219,223,227,
    231,235,239,243,247,251,255,
    0,255,16,239,32,223,48,207,64,191,80,175,96,159,112,143,3,252,19,236,35,220,51,204,67,188,83,172,
    100,155,116,139,6,249,22,233,38,217,54,201,71,184,87,168,103,152,119,136,9,246,25,230,42,213,58,197,
    74,181,90,165,106,149,122,133,13,242,29,226,45,210,61,194,77,178,93,162,109,146,125,130,
    0,255,8,247,16,239,24,231,32,223,40,215,48,207,56,199,64,191,72,183,80,175,88,167,96,159,104,151,
    112,143,120,135,2,253,10,245,18,237,26,229,35,220,43,212,51,204,59,196,67,188,75,180,83,172,91,164,
    99,156,107,148,115,140,123,132,5,250,13,242,21,234,29,226,37,218,45,210,53,202,61,194,70,185,78,177,
    86,169,94,161,102,153,110,145,118,137,126,129,
    0,2,4,6,8,10,12,14,16,18,20,22,24,26,28,30,32,34,36,38,40,42,44,46,48,50,52,54,56,58,60,62,64,66,68,
    70,72,74,76,78,80,82,84,86,88,90,92,94,96,98,100,102,104,106,108,110,112,114,116,118,120,122,124,
    126,129,131,133,135,137,139,141,143,145,147,149,151,153,155,157,159,161,163,165,167,169,171,173,175,
    177,179,181,183,185,187,189,191,193,195,197,199,201,203,205,207,209,211,213,215,217,219,221,223,225,
    227,229,231,233,235,237,239,241,243,245,247,249,251,253,255,
    0,255,8,247,16,239,24,231,32,223,40,215,48,207,56,199,64,191,72,183,80,175,88,167,96,159,104,151,
    112,143,120,135,1,254,9,246,17,238,25,230,33,222,41,214,49,206,57,198,65,190,73,182,81,174,89,166,
    97,158,105,150,113,142,121,134,3,252,11,244,19,236,27,228,35,220,43,212,51,204,59,196,67,188,75,180,
    83,172,91,164,99,156,107,148,115,140,123,132,4,251,12,243,20,235,28,227,36,219,44,211,52,203,60,195,
    68,187,76,179,84,171,92,163,100,155,108,147,116,139,124,131,6,249,14,241,22,233,30,225,38,217,46,
    209,54,201,62,193,70,185,78,177,86,169,94,161,102,153,110,145,118,137,126,129,
    0,255,4,251,8,247,12,243,16,239,20,235,24,231,28,227,32,223,36,219,40,215,44,211,48,207,52,203,56,
    199,60,195,64,191,68,187,72,183,76,179,80,175,84,171,88,167,92,163,96,159,100,155,104,151,108,147,
    112,143,116,139,120,135,124,131,1,254,5,250,9,246,13,242,17,238,21,234,25,230,29,226,33,222,37,218,
    41,214,45,210,49,206,53,202,57,198,61,194,65,190,69,186,73,182,77,178,81,174,85,170,89,166,93,162,
    97,158,101,154,105,150,109,146,113,142,117,138,121,134,125,130,2,253,6,249,10,245,14,241,18,237,22,
    233,26,229,30,225,34,221,38,217,42,213,46,209,50,205,54,201,58,197,62,193,66,189,70,185,74,181,78,
    177,82,173,86,169,90,165,94,161,98,157,102,153,106,149,110,145,114,141,118,137,122,133,126,129,
};
static const uint16_t cunq_off[16] = {0,6,14,24,36,52,72,96,128,168,216,280,360,456,584,744};
static const uint8_t cunq_cnt[16] = {6,8,10,12,16,20,24,32,40,48,64,80,96,128,160,192};

static uint8_t g_wq[12][65];   // nearest raw ISE weight for target w in 0..64
static uint8_t g_cq[17][256];  // nearest raw ISE colour for target v in 0..255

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
    uint8_t qseen[125] = {0};
    for (int Q = 0; Q < 128; Q++) {
        int q[3];
        if ((Q >> 1 & 3) == 3 && (Q >> 5 & 3) == 0) {
            uint32_t q0 = (uint32_t)Q & 1;
            q[2] = (int)(q0 << 2 | (((uint32_t)Q >> 4 & 1) & ~q0 & 1) << 1 | (((uint32_t)Q >> 3 & 1) & ~q0 & 1));
            q[1] = q[0] = 4;
        } else {
            uint32_t C;
            if ((Q >> 1 & 3) == 3) { q[2] = 4; C = ((uint32_t)Q >> 3 & 3) << 3 | (~((uint32_t)Q >> 5) & 3) << 1 | ((uint32_t)Q & 1); }
            else { q[2] = Q >> 5 & 3; C = (uint32_t)Q & 0x1F; }
            if ((C & 7) == 5) { q[1] = 4; q[0] = (int)(C >> 3 & 3); }
            else { q[1] = (int)(C >> 3 & 3); q[0] = (int)(C & 7); }
        }
        int i = q[0] + 5 * q[1] + 25 * q[2];
        if (!qseen[i]) qseen[i] = 1, g_quint_code[i] = (uint8_t)Q;
    }
    for (int q = 0; q < 12; q++) {
        const uint8_t *ut = wunq_data + wunq_off[q];
        int cnt = wunq_cnt[q];
        for (int w = 0; w <= 64; w++) {
            int best = 0, bd = 999;
            for (int k = 0; k < cnt; k++) {
                int d = w > ut[k] ? w - ut[k] : ut[k] - w;
                if (d < bd) bd = d, best = k;
            }
            g_wq[q][w] = (uint8_t)best;
        }
    }
    for (int q = CQ_6; q < CQ_256; q++) {
        const uint8_t *ut = cunq_data + cunq_off[q - CQ_6];
        int cnt = cunq_cnt[q - CQ_6];
        for (int v = 0; v < 256; v++) {
            int best = 0, bd = 999;
            for (int k = 0; k < cnt; k++) {
                int d = v > ut[k] ? v - ut[k] : ut[k] - v;
                if (d < bd) bd = d, best = k;
            }
            g_cq[q - CQ_6][v] = (uint8_t)best;
        }
    }
    for (int v = 0; v < 256; v++) g_cq[CQ_256 - CQ_6][v] = (uint8_t)v;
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

static int ise_encode(Bits *b, int pos, const uint8_t *vals, int count, int q) {
    int nb = q_bits[q];
    if (q_trits[q]) {
        static const uint8_t tb[5] = {2, 2, 1, 2, 1}, ts[5] = {0, 2, 4, 5, 7};
        for (int i = 0; i < count; i += 5) {
            int k = count - i < 5 ? count - i : 5, idx = 0;
            for (int j = k - 1; j >= 0; j--) idx = idx * 3 + (vals[i + j] >> nb);
            uint32_t T = g_trit_code[idx];
            for (int j = 0; j < k; j++) {
                if (nb) put(b, pos, nb, vals[i + j] & ((1u << nb) - 1)), pos += nb;
                put(b, pos, tb[j], T >> ts[j] & ((1u << tb[j]) - 1)), pos += tb[j];
            }
        }
    } else if (q_quints[q]) {
        static const uint8_t qb[3] = {3, 2, 2}, qs[3] = {0, 3, 5};
        for (int i = 0; i < count; i += 3) {
            int k = count - i < 3 ? count - i : 3, idx = 0;
            for (int j = k - 1; j >= 0; j--) idx = idx * 5 + (vals[i + j] >> nb);
            uint32_t Q = g_quint_code[idx];
            for (int j = 0; j < k; j++) {
                if (nb) put(b, pos, nb, vals[i + j] & ((1u << nb) - 1)), pos += nb;
                put(b, pos, qb[j], Q >> qs[j] & ((1u << qb[j]) - 1)), pos += qb[j];
            }
        }
    } else {
        for (int i = 0; i < count; i++) put(b, pos, nb, vals[i]), pos += nb;
    }
    return pos;
}

static int put_weights_ise(Bits *b, const uint8_t *w, int n, int q) {
    Bits s = {{0, 0}};
    int len = ise_encode(&s, 0, w, n, q);
    b->w[1] |= rbit64(s.w[0]);
    b->w[0] |= rbit64(s.w[1]);
    return len;
}

static inline uint8_t unq_c(int q, uint8_t raw) {
    return q == CQ_256 ? raw : cunq_data[cunq_off[q - CQ_6] + raw];
}
static inline uint8_t unq_w(int q, uint8_t raw) { return wunq_data[wunq_off[q] + raw]; }

static inline void make_void_extent(uint8_t *out, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    uint64_t lo = 0xFFFFFFFFFFFFFDFCull;
    uint64_t hi = (uint64_t)(r * 257u) | (uint64_t)(g * 257u) << 16 |
                  (uint64_t)(b * 257u) << 32 | (uint64_t)(a * 257u) << 48;
    memcpy(out, &lo, 8);
    memcpy(out + 8, &hi, 8);
}

static inline uint32_t mode_4x4(int q, bool dual) {
    // block_mode_2d: wx=4 (b=0), wy=4 (a=2 -> 0x40), (m>>2&3)==0; r = q + 2 - 6*h
    int h = q >= 6 ? 1 : 0, r = q + 2 - 6 * h;
    return (uint32_t)((r >> 1) | ((r & 1) << 4) | (2 << 5) | (h << 9) | ((uint32_t)dual << 10));
}

// Decodes a BC4 UNORM 8-byte block's 8-entry palette and 48-bit index word.
// precise=true matches bcdec_bc4(..., 0); precise=false matches bcdec_bc3 alpha (/7, /5).
static uint64_t decode_bc4_pal(const uint8_t *in, bool precise, uint8_t pal[8], uint8_t tex[16],
                               uint8_t *out_min, uint8_t *out_max) {
    int a0 = in[0], a1 = in[1];
    pal[0] = (uint8_t)a0;
    pal[1] = (uint8_t)a1;
    if (a0 > a1) {
        if (precise) {
            static const int w6[6] = {9363, 18724, 28086, 37450, 46812, 56173};
            for (int k = 0; k < 6; k++) pal[2 + k] = (uint8_t)((w6[5 - k] * a0 + w6[k] * a1 + 32768) >> 16);
        } else {
            for (int k = 1; k <= 6; k++) pal[1 + k] = (uint8_t)(((7 - k) * a0 + k * a1) / 7);
        }
    } else {
        if (precise) {
            static const int w4[4] = {13107, 26215, 39321, 52429};
            for (int k = 0; k < 4; k++) pal[2 + k] = (uint8_t)((w4[3 - k] * a0 + w4[k] * a1 + 32768) >> 16);
        } else {
            for (int k = 1; k <= 4; k++) pal[1 + k] = (uint8_t)(((5 - k) * a0 + k * a1) / 5);
        }
        pal[6] = 0;
        pal[7] = 255;
    }
    uint64_t idx = (uint64_t)in[2] | (uint64_t)in[3] << 8 | (uint64_t)in[4] << 16 |
                   (uint64_t)in[5] << 24 | (uint64_t)in[6] << 32 | (uint64_t)in[7] << 40;
    uint8_t mn = 255, mx = 0;
    for (int i = 0; i < 16; i++) {
        uint8_t v = pal[idx >> (3 * i) & 7];
        tex[i] = v;
        if (v < mn) mn = v;
        if (v > mx) mx = v;
    }
    *out_min = mn;
    *out_max = mx;
    return idx;
}

static inline int astc_lerp8(int e0, int e1, int w) {
    return (e0 * 257 * (64 - w) + e1 * 257 * w + 32) >> 14;
}

// Quantize a target weight w_target (0..64) in weight quant q for endpoints [e0, e1]
static inline uint8_t best_w_for(int val, int e0, int e1, int q) {
    int span = e1 - e0;
    if (span <= 0) return 0;
    int wt = ((val - e0) * 64 + span / 2) / span;
    if (wt < 0) wt = 0;
    if (wt > 64) wt = 64;
    return g_wq[q][wt];
}

// ---- BC4 UNORM -> ASTC 4x4 UNORM ----
// Encodes (R=val, G=0, B=0, A=255) natively inside the ASTC block (using CEM 8 or CEM 6).

static void bc4_one(const uint8_t *in, uint8_t *out) {
    uint8_t a0 = in[0], a1 = in[1];
    uint64_t idx = (uint64_t)in[2] | (uint64_t)in[3] << 8 | (uint64_t)in[4] << 16 |
                   (uint64_t)in[5] << 24 | (uint64_t)in[6] << 32 | (uint64_t)in[7] << 40;
    if (a0 > a1) {
        // 8-level smooth mode: QUANT_8 (3-bit weights) + CEM 8 (exact 8-bit endpoints a1..a0, G=B=0, A=255)
        static const uint8_t map8[8] = {7, 0, 6, 5, 4, 3, 2, 1};
        uint64_t seq = 0;
        for (int i = 0; i < 16; i++) seq |= (uint64_t)map8[idx >> (3 * i) & 7] << (3 * i);
        uint64_t ep = (uint64_t)a1 | (uint64_t)a0 << 8;  // g0=g1=b0=b1=0
        uint64_t lo = (uint64_t)mode_4x4(WQ_8, false) | 8ull << 13 | ep << 17;
        uint64_t hi = rbit64(seq);
        memcpy(out, &lo, 8);
        memcpy(out + 8, &hi, 8);
        return;
    }
    uint8_t pal[8], tex[16], mn, mx;
    decode_bc4_pal(in, true, pal, tex, &mn, &mx);
    if (mn == mx) {
        make_void_extent(out, mn, 0, 0, 255);
        return;
    }
    // Check if all texels fit in [a0, a1] (no 0/255 outside [a0, a1])
    if (mn >= a0 && mx <= a1) {
        // 6-level mode in [a0, a1]: QUANT_20 weights + CEM 6 RGB scale (R1=a1, G1=0, B1=0, s so (a1*s)>>8 == a0)
        // Since mn != mx and a0 <= a1, we have a1 > a0 >= 0, so a1 >= 1.
        static const uint8_t map5_q20[8] = {0, 1, 16, 14, 15, 17, 0, 1};
        uint8_t w[16];
        for (int i = 0; i < 16; i++) {
            uint32_t k = (uint32_t)(idx >> (3 * i) & 7);
            if (k == 6) w[i] = 0;
            else if (k == 7) w[i] = 1;
            else w[i] = map5_q20[k];
        }
        uint32_t s = ((uint32_t)a0 * 256u + (uint32_t)a1 - 1u) / (uint32_t)a1;
        if (s > 255) s = 255;
        Bits b = {{0, 0}};
        put(&b, 0, 11, mode_4x4(WQ_20, false));
        put(&b, 13, 4, 6);
        uint8_t ep[4] = {a1, 0, 0, (uint8_t)s};
        ise_encode(&b, 17, ep, 4, CQ_256);
        put_weights_ise(&b, w, 16, WQ_20);
        memcpy(out, b.w, 16);
        return;
    }
    // Fallback when idx=6 (0) or idx=7 (255) extends beyond [a0, a1]:
    // Compare QUANT_32 + CEM 6 (CQ_192) vs QUANT_20 + CEM 6 (CQ_256) vs QUANT_5 + CEM 8 (CQ_256)
    static const int cand_wq[3] = {WQ_32, WQ_20, WQ_5};
    static const int cand_cem[3] = {6, 6, 8};
    static const int cand_cq[3] = {CQ_192, CQ_256, CQ_256};
    int best_c = 0, best_err = 999;
    uint8_t best_w[16] = {0};
    uint8_t best_ep[6] = {0};
    int best_ep_cnt = 4;
    for (int c = 0; c < 3; c++) {
        int wq = cand_wq[c], cq = cand_cq[c], cem = cand_cem[c];
        uint8_t ep[6] = {0};
        int e0, e1;
        if (cem == 6) {
            uint8_t q_mx = g_cq[cq - CQ_6][mx];
            e1 = unq_c(cq, q_mx);
            if (e1 == 0) e1 = 1;
            uint32_t s_tgt = ((uint32_t)mn * 256u + (uint32_t)e1 / 2u) / (uint32_t)e1;
            if (s_tgt > 255) s_tgt = 255;
            uint8_t q_s = g_cq[cq - CQ_6][s_tgt];
            e0 = (e1 * unq_c(cq, q_s)) >> 8;
            ep[0] = q_mx; ep[1] = 0; ep[2] = 0; ep[3] = q_s;
        } else {
            uint8_t q0 = g_cq[cq - CQ_6][mn], q1 = g_cq[cq - CQ_6][mx];
            e0 = unq_c(cq, q0); e1 = unq_c(cq, q1);
            ep[0] = q0; ep[1] = q1;
        }
        int err = 0;
        uint8_t w[16];
        for (int i = 0; i < 16; i++) {
            uint8_t wi = best_w_for(tex[i], e0, e1, wq);
            w[i] = wi;
            int dec = astc_lerp8(e0, e1, unq_w(wq, wi));
            int d = dec > tex[i] ? dec - tex[i] : tex[i] - dec;
            if (d > err) err = d;
        }
        if (err < best_err) {
            best_err = err;
            best_c = c;
            memcpy(best_w, w, 16);
            memcpy(best_ep, ep, 6);
            best_ep_cnt = cem == 6 ? 4 : 6;
        }
    }
    Bits b = {{0, 0}};
    put(&b, 0, 11, mode_4x4(cand_wq[best_c], false));
    put(&b, 13, 4, (uint32_t)cand_cem[best_c]);
    ise_encode(&b, 17, best_ep, best_ep_cnt, cand_cq[best_c]);
    put_weights_ise(&b, best_w, 16, cand_wq[best_c]);
    memcpy(out, b.w, 16);
}

void bc4_to_astc(const uint8_t *bc4, uint8_t *astc, uint64_t n) {
    pthread_once(&g_trits_once, trits_init);
    for (uint64_t i = 0; i < n; i++) bc4_one(bc4 + 8 * i, astc + 16 * i);
}

// ---- BC5 UNORM -> ASTC 4x4 UNORM ----
// Encodes R = bc5[0..7] on luminance (L) and G = bc5[8..15] on alpha (A) via CEM 4/5 (dual-plane ccs=3).
// textures.c maps view swizzle (R, G, B, A) -> (R, A, 0, 1) so shaders read exact (R, G, 0, 1).

static void encode_1ch_la(const uint8_t tex[16], uint8_t mn, uint8_t mx, uint8_t const_val, bool const_is_r, uint8_t *out) {
    // WQ_8 (wbits=48 -> cbits=63 -> CQ_256), WQ_20 (wbits=70 -> cbits=41 -> CQ_256),
    // WQ_32 (wbits=80 -> cbits=31 -> CQ_192 since 4*8=32 > 31, while 4*6+7=31 <= 31).
    static const int cands[3][2] = {{WQ_8, CQ_256}, {WQ_20, CQ_256}, {WQ_32, CQ_192}};
    int best_c = 0, best_err = 999;
    uint8_t best_w[16] = {0}, best_ep[4] = {0};
    for (int c = 0; c < 3; c++) {
        int wq = cands[c][0], cq = cands[c][1];
        uint8_t q[4] = {
            g_cq[cq - CQ_6][const_is_r ? const_val : mn],
            g_cq[cq - CQ_6][const_is_r ? const_val : mx],
            g_cq[cq - CQ_6][const_is_r ? mn : const_val],
            g_cq[cq - CQ_6][const_is_r ? mx : const_val]
        };
        int e0 = unq_c(cq, q[const_is_r ? 2 : 0]);
        int e1 = unq_c(cq, q[const_is_r ? 3 : 1]);
        int ec = unq_c(cq, q[const_is_r ? 0 : 2]);
        int cerr = ec > const_val ? ec - const_val : const_val - ec;
        int err = cerr;
        uint8_t w[16];
        for (int i = 0; i < 16; i++) {
            uint8_t wi = best_w_for(tex[i], e0, e1, wq);
            w[i] = wi;
            int dec = astc_lerp8(e0, e1, unq_w(wq, wi));
            int d = dec > tex[i] ? dec - tex[i] : tex[i] - dec;
            if (d > err) err = d;
        }
        if (err < best_err) {
            best_err = err;
            best_c = c;
            memcpy(best_w, w, 16);
            memcpy(best_ep, q, 4);
            if (err <= 1) break;
        }
    }
    Bits b = {{0, 0}};
    put(&b, 0, 11, mode_4x4(cands[best_c][0], false));
    put(&b, 13, 4, 4);  // CEM 4: LA direct
    ise_encode(&b, 17, best_ep, 4, cands[best_c][1]);
    put_weights_ise(&b, best_w, 16, cands[best_c][0]);
    memcpy(out, b.w, 16);
}

static void bc5_one(const uint8_t *in, uint8_t *out) {
    uint8_t pr[8], pg[8], r[16], g[16], r_min, r_max, g_min, g_max;
    uint64_t ridx = decode_bc4_pal(in, true, pr, r, &r_min, &r_max);
    uint64_t gidx = decode_bc4_pal(in + 8, true, pg, g, &g_min, &g_max);
    if (r_min == r_max && g_min == g_max) {
        make_void_extent(out, r_min, 0, 0, g_min);
        return;
    }
    if (r_min == r_max) { encode_1ch_la(g, g_min, g_max, r_min, true, out); return; }
    if (g_min == g_max) { encode_1ch_la(r, r_min, r_max, g_min, false, out); return; }

    // Dual-plane CEM 4 / CEM 5 (ccs=3: L=R on plane 0, A=G on plane 1).
    // Compare WQ_8 (CQ_8), WQ_6 (CQ_64 CEM 4 & CEM 5 when delta <= 30), WQ_5 (CQ_256).
    static const int cands[3][2] = {{WQ_8, CQ_8}, {WQ_6, CQ_64}, {WQ_5, CQ_256}};
    uint32_t r_used = 0, g_used = 0;
    for (int i = 0; i < 16; i++) {
        r_used |= 1u << (ridx >> (3 * i) & 7);
        g_used |= 1u << (gidx >> (3 * i) & 7);
    }
    int best_c = 0, best_cem = 4, best_err = 999;
    uint8_t best_wr[8] = {0}, best_wg[8] = {0}, best_ep[4] = {0};

    // Check CEM 5 first when delta <= 30 (often hits <= 2 immediately on smooth normal maps)
    if (r_max - r_min <= 30 && g_max - g_min <= 30) {
        int dr = r_max - r_min, dg = g_max - g_min;
        uint8_t qr0 = g_cq[CQ_64 - CQ_6][(r_min & 127) << 1];
        uint8_t qr1 = g_cq[CQ_64 - CQ_6][(r_min >= 128 ? 128 : 0) | (dr << 1)];
        uint8_t qg0 = g_cq[CQ_64 - CQ_6][(g_min & 127) << 1];
        uint8_t qg1 = g_cq[CQ_64 - CQ_6][(g_min >= 128 ? 128 : 0) | (dg << 1)];
        int vr0 = unq_c(CQ_64, qr0), vr1 = unq_c(CQ_64, qr1);
        int vg0 = unq_c(CQ_64, qg0), vg1 = unq_c(CQ_64, qg1);
        if ((vr1 & 0x40) == 0 && (vg1 & 0x40) == 0) {
            int er0 = (vr0 | ((vr1 & 0x80) << 1)) >> 1, er1 = er0 + ((vr1 & 0x7F) >> 1);
            int eg0 = (vg0 | ((vg1 & 0x80) << 1)) >> 1, eg1 = eg0 + ((vg1 & 0x7F) >> 1);
            if (er1 <= 255 && eg1 <= 255) {
                int err = 0;
                uint8_t wr[8], wg[8];
                for (int k = 0; k < 8; k++) {
                    if (r_used >> k & 1) {
                        wr[k] = best_w_for(pr[k], er0, er1, WQ_6);
                        int d = astc_lerp8(er0, er1, unq_w(WQ_6, wr[k])) - pr[k];
                        if (d < 0) d = -d;
                        if (d > err) err = d;
                    }
                    if (g_used >> k & 1) {
                        wg[k] = best_w_for(pg[k], eg0, eg1, WQ_6);
                        int d = astc_lerp8(eg0, eg1, unq_w(WQ_6, wg[k])) - pg[k];
                        if (d < 0) d = -d;
                        if (d > err) err = d;
                    }
                }
                best_err = err;
                best_c = 1;
                best_cem = 5;
                memcpy(best_wr, wr, 8);
                memcpy(best_wg, wg, 8);
                best_ep[0] = qr0; best_ep[1] = qr1; best_ep[2] = qg0; best_ep[3] = qg1;
            }
        }
    }
    if (best_err > 2) {
        for (int c = 0; c < 3; c++) {
            int wq = cands[c][0], cq = cands[c][1];
            uint8_t q[4] = {g_cq[cq - CQ_6][r_min], g_cq[cq - CQ_6][r_max],
                            g_cq[cq - CQ_6][g_min], g_cq[cq - CQ_6][g_max]};
            int er0 = unq_c(cq, q[0]), er1 = unq_c(cq, q[1]);
            int eg0 = unq_c(cq, q[2]), eg1 = unq_c(cq, q[3]);
            int err = 0;
            uint8_t wr[8], wg[8];
            for (int k = 0; k < 8; k++) {
                if (r_used >> k & 1) {
                    wr[k] = best_w_for(pr[k], er0, er1, wq);
                    int d = astc_lerp8(er0, er1, unq_w(wq, wr[k])) - pr[k];
                    if (d < 0) d = -d;
                    if (d > err) err = d;
                }
                if (g_used >> k & 1) {
                    wg[k] = best_w_for(pg[k], eg0, eg1, wq);
                    int d = astc_lerp8(eg0, eg1, unq_w(wq, wg[k])) - pg[k];
                    if (d < 0) d = -d;
                    if (d > err) err = d;
                }
            }
            if (err < best_err) {
                best_err = err;
                best_c = c;
                best_cem = 4;
                memcpy(best_wr, wr, 8);
                memcpy(best_wg, wg, 8);
                memcpy(best_ep, q, 4);
                if (err <= 2) break;
            }
        }
    }
    uint8_t w[32];
    for (int i = 0; i < 16; i++) {
        w[2 * i]     = best_wr[ridx >> (3 * i) & 7];
        w[2 * i + 1] = best_wg[gidx >> (3 * i) & 7];
    }
    int wq = cands[best_c][0], cq = cands[best_c][1];
    Bits b = {{0, 0}};
    put(&b, 0, 11, mode_4x4(wq, true));
    put(&b, 13, 4, (uint32_t)best_cem);
    ise_encode(&b, 17, best_ep, 4, cq);
    int len = put_weights_ise(&b, w, 32, wq);
    put(&b, 128 - len - 2, 2, 3);  // second plane: alpha (G)
    memcpy(out, b.w, 16);
}

void bc5_to_astc(const uint8_t *bc5, uint8_t *astc, uint64_t n) {
    pthread_once(&g_trits_once, trits_init);
    for (uint64_t i = 0; i < n; i++) bc5_one(bc5 + 16 * i, astc + 16 * i);
}

// ---- BC3 UNORM / sRGB -> ASTC 4x4 UNORM / sRGB ----

static void bc3_one(const uint8_t *in, uint8_t *out) {
    uint8_t pa[8], a[16], a_min, a_max;
    uint64_t aidx = decode_bc4_pal(in, false, pa, a, &a_min, &a_max);

    uint32_t c0 = in[8] | in[9] << 8, c1 = in[10] | in[11] << 8;
    uint32_t cidx = in[12] | in[13] << 8 | in[14] << 16 | (uint32_t)in[15] << 24;
    int e0[3], e1[3];
    expand565(c0, e0);
    expand565(c1, e1);
    static const uint8_t map4[4] = {0, 3, 1, 2};

    if (a_min == a_max) {
        // Constant alpha: single-plane WQ_4 + CEM 12 (CQ_256 exact 8-bit RGBA endpoints)
        bool swap = e1[0] + e1[1] + e1[2] < e0[0] + e0[1] + e0[2];
        const int *p0 = swap ? e1 : e0, *p1 = swap ? e0 : e1;
        uint64_t seq = 0;
        for (int i = 0; i < 16; i++) {
            uint32_t q = map4[cidx >> (2 * i) & 3];
            if (swap) q = 3 - q;
            seq |= (uint64_t)q << (2 * i);
        }
        uint64_t ep = (uint64_t)p0[0] | (uint64_t)p1[0] << 8 |
                      (uint64_t)p0[1] << 16 | (uint64_t)p1[1] << 24 |
                      (uint64_t)p0[2] << 32 | (uint64_t)p1[2] << 40;
        uint64_t lo = (uint64_t)mode_4x4(WQ_4, false) | 12ull << 13 | ep << 17;
        uint64_t hi = (ep >> 47) | ((uint64_t)a_min << 1) | ((uint64_t)a_min << 9) | rbit64(seq);
        memcpy(out, &lo, 8);
        memcpy(out + 8, &hi, 8);
        return;
    }

    // Constant RGB check (all texels share the same RGB index or c0 == c1)
    uint32_t k0 = cidx & 3;
    uint32_t same_rgb = cidx ^ (k0 * 0x55555555u);
    if (c0 == c1 || same_rgb == 0) {
        int rgb[3];
        static const uint8_t bc1_w[4] = {0, 64, 21, 43};
        int w0 = bc1_w[k0];
        for (int c = 0; c < 3; c++) rgb[c] = (e0[c] * (64 - w0) + e1[c] * w0 + 32) >> 6;
        // Compare WQ_8 (CEM 12, CQ_192) vs WQ_20 (CEM 10 RGB scale + 2 alphas, CQ_96) for alpha accuracy
        int best_wq = WQ_8, best_cq = CQ_192, best_cem = 12, best_ep_cnt = 8, best_err = 999;
        uint8_t best_w[16] = {0}, best_ep[8] = {0};
        for (int pass = 0; pass < 2; pass++) {
            int wq = pass == 0 ? WQ_8 : WQ_20;
            int cq = pass == 0 ? CQ_192 : CQ_96;
            int cem = pass == 0 ? 12 : 10;
            uint8_t ep[8] = {0};
            int ea0, ea1, err = 0;
            if (cem == 12) {
                for (int c = 0; c < 3; c++) {
                    ep[2 * c] = ep[2 * c + 1] = g_cq[cq - CQ_6][rgb[c]];
                    int d = unq_c(cq, ep[2 * c]) - rgb[c];
                    if (d < 0) d = -d;
                    if (d > err) err = d;
                }
                ep[6] = g_cq[cq - CQ_6][a_min];
                ep[7] = g_cq[cq - CQ_6][a_max];
                ea0 = unq_c(cq, ep[6]);
                ea1 = unq_c(cq, ep[7]);
            } else {
                for (int c = 0; c < 3; c++) {
                    ep[c] = g_cq[cq - CQ_6][rgb[c]];
                    int d = unq_c(cq, ep[c]) - rgb[c];
                    if (d < 0) d = -d;
                    if (d > err) err = d;
                }
                ep[3] = g_cq[cq - CQ_6][255];  // scale=255 -> ~rgb
                ep[4] = g_cq[cq - CQ_6][a_min];
                ep[5] = g_cq[cq - CQ_6][a_max];
                ea0 = unq_c(cq, ep[4]);
                ea1 = unq_c(cq, ep[5]);
            }
            uint8_t w[16];
            for (int i = 0; i < 16; i++) {
                uint8_t wi = best_w_for(a[i], ea0, ea1, wq);
                w[i] = wi;
                int da = astc_lerp8(ea0, ea1, unq_w(wq, wi)) - a[i];
                if (da < 0) da = -da;
                if (da > err) err = da;
            }
            if (err < best_err) {
                best_err = err;
                best_wq = wq; best_cq = cq; best_cem = cem; best_ep_cnt = cem == 12 ? 8 : 6;
                memcpy(best_w, w, 16);
                memcpy(best_ep, ep, 8);
                if (err <= 2) break;
            }
        }
        Bits b = {{0, 0}};
        put(&b, 0, 11, mode_4x4(best_wq, false));
        put(&b, 13, 4, (uint32_t)best_cem);
        ise_encode(&b, 17, best_ep, best_ep_cnt, best_cq);
        put_weights_ise(&b, best_w, 16, best_wq);
        memcpy(out, b.w, 16);
        return;
    }

    // Dual-plane (ccs=3: plane 0 = RGB, plane 1 = Alpha), CEM 12 (8 RGBA endpoints)
    // WQ_4 (4 RGB weights 0/21/43/64) + CQ_48 (max RGB diff <= 3)
    uint8_t q0[3], q1[3];
    int u0[3], u1[3], s0 = 0, s1 = 0;
    for (int ch = 0; ch < 3; ch++) {
        q0[ch] = g_cq[CQ_48 - CQ_6][e0[ch]];
        q1[ch] = g_cq[CQ_48 - CQ_6][e1[ch]];
        u0[ch] = unq_c(CQ_48, q0[ch]);
        u1[ch] = unq_c(CQ_48, q1[ch]);
        s0 += u0[ch];
        s1 += u1[ch];
    }
    bool swap = s1 < s0;
    uint8_t qa0 = g_cq[CQ_48 - CQ_6][a_min], qa1 = g_cq[CQ_48 - CQ_6][a_max];
    int ua0 = unq_c(CQ_48, qa0), ua1 = unq_c(CQ_48, qa1);
    uint8_t ep[8];
    for (int ch = 0; ch < 3; ch++) {
        ep[2 * ch]     = swap ? q1[ch] : q0[ch];
        ep[2 * ch + 1] = swap ? q0[ch] : q1[ch];
    }
    ep[6] = qa0;
    ep[7] = qa1;
    uint8_t wa_map[8];
    for (int k = 0; k < 8; k++) wa_map[k] = best_w_for(pa[k], ua0, ua1, WQ_4);
    uint64_t seq = 0;
    for (int i = 0; i < 16; i++) {
        uint32_t q = map4[cidx >> (2 * i) & 3];
        if (swap) q = 3 - q;
        uint32_t wa = wa_map[aidx >> (3 * i) & 7];
        seq |= ((uint64_t)q | (uint64_t)wa << 2) << (4 * i);
    }
    Bits b = {{0, 0}};
    put(&b, 0, 11, mode_4x4(WQ_4, true));
    put(&b, 13, 4, 12);  // CEM 12: RGBA direct
    ise_encode(&b, 17, ep, 8, CQ_48);
    b.w[0] |= 3ull << 62;  // second plane: alpha (ccs=3 at bits 62..63)
    b.w[1] = rbit64(seq);  // 32 x 2-bit weights = bits 64..127
    memcpy(out, b.w, 16);
}

void bc3_to_astc(const uint8_t *bc3, uint8_t *astc, uint64_t n) {
    pthread_once(&g_trits_once, trits_init);
    for (uint64_t i = 0; i < n; i++) bc3_one(bc3 + 16 * i, astc + 16 * i);
}
