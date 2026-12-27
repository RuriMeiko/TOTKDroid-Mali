// Tests for bc3_to_astc: error against bcdec_bc3 (what the game sees), decoded with astc.c; speed against bc1_to_astc.
#define _POSIX_C_SOURCE 200809L
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define BCDEC_STATIC
#define BCDEC_IMPLEMENTATION
#define BCDEC_BC4BC5_PRECISE
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#include "bcdec.h"
#pragma GCC diagnostic pop
#include "astc.h"
#include "bc1_astc.h"
#include "bc3_astc.h"

static int g_checks, g_failed;
#define CHECK(cond, ...) do { g_checks++; if (!(cond)) { g_failed++; if (g_failed <= 20) { printf("FAIL: " __VA_ARGS__); printf("\n"); } } } while (0)

static uint64_t g_rng = 0x9E3779B97F4A7C15ull;
static uint32_t rnd(void) {  // xorshift64*
    g_rng ^= g_rng >> 12, g_rng ^= g_rng << 25, g_rng ^= g_rng >> 27;
    return (uint32_t)((g_rng * 0x2545F4914F6CDD1Dull) >> 32);
}

typedef struct { double sum[4]; int max[4]; uint64_t texels, rejected, blocks; } Stats;

// kind: 0 random, 1 opaque, 2 mask, 3 smooth: the checks that are exact for the kinds 1 and 2
static void run_block(const uint8_t bc3[16], Stats *st, int kind) {
    uint8_t ref[64], got[64], astc[16];
    bcdec_bc3(bc3, ref, 16);
    bc3_to_astc(bc3, astc, 1);
    bool ok = astc_decode_block(astc, 4, 4, false, got);
    st->blocks++;
    if (!ok) { st->rejected++; CHECK(0, "astc.c rejected a block (kind %d)", kind); return; }
    int amax = 0;
    for (int i = 0; i < 16; i++)
        for (int c = 0; c < 4; c++) {
            int d = abs(ref[4 * i + c] - got[4 * i + c]);
            st->sum[c] += d, st->max[c] = d > st->max[c] ? d : st->max[c];
            if (c == 3) amax = d > amax ? d : amax;
        }
    st->texels += 16;
    if (kind == 1 || kind == 2) CHECK(amax == 0, "alpha not exact (kind %d, a0 %d a1 %d, err %d)", kind, bc3[0], bc3[1], amax);
}

static void report(const char *name, const Stats *s) {
    double n = (double)s->texels, mse_rgb = 0;
    // (PSNR from the mean squared error, so the sum of squares is kept separately by the caller through sq[])
    (void)mse_rgb;
    printf("%-22s blocks %8llu  rejected %llu | RGB mean %.3f max %d / %d / %d | A mean %.3f max %d\n", name,
           (unsigned long long)s->blocks, (unsigned long long)s->rejected, s->sum[0] / n, s->max[0], s->max[1], s->max[2],
           s->sum[3] / n, s->max[3]);
}

// Same loop with squared errors, for the PSNR figures.
static void psnr_run(const char *name, const uint8_t *blocks, uint64_t n) {
    double se_rgb = 0, se_a = 0, ae_rgb = 0, ae_a = 0;
    int mx_rgb = 0, mx_a = 0;
    uint64_t rejected = 0;
    for (uint64_t b = 0; b < n; b++) {
        uint8_t ref[64], got[64], astc[16];
        bcdec_bc3(blocks + 16 * b, ref, 16);
        bc3_to_astc(blocks + 16 * b, astc, 1);
        if (!astc_decode_block(astc, 4, 4, false, got)) { rejected++; continue; }
        for (int i = 0; i < 16; i++)
            for (int c = 0; c < 4; c++) {
                int d = abs(ref[4 * i + c] - got[4 * i + c]);
                if (c < 3) se_rgb += d * d, ae_rgb += d, mx_rgb = d > mx_rgb ? d : mx_rgb;
                else se_a += d * d, ae_a += d, mx_a = d > mx_a ? d : mx_a;
            }
    }
    double t = (double)n * 16;
    double m_rgb = se_rgb / (3 * t), m_a = se_a / t;
    printf("%-22s RGB mean %.3f max %2d PSNR %6.2f dB | alpha mean %.3f max %3d PSNR %6.2f dB | rejected %llu\n", name,
           ae_rgb / (3 * t), mx_rgb, m_rgb > 0 ? 10 * log10(255.0 * 255.0 / m_rgb) : 99.0, ae_a / t, mx_a,
           m_a > 0 ? 10 * log10(255.0 * 255.0 / m_a) : 99.0, (unsigned long long)rejected);
    CHECK(rejected == 0, "%s: %llu rejected blocks", name, (unsigned long long)rejected);
}

static void set_alpha_idx(uint8_t *b, const uint8_t idx[16]) {
    uint64_t v = 0;
    for (int i = 0; i < 16; i++) v |= (uint64_t)(idx[i] & 7) << (3 * i);
    for (int i = 0; i < 6; i++) b[2 + i] = (uint8_t)(v >> (8 * i));
}
static void random_color(uint8_t *b) { for (int i = 0; i < 8; i++) b[8 + i] = (uint8_t)rnd(); }

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + 1e-9 * (double)t.tv_nsec;
}

int main(void) {
    enum { N = 200000 };
    uint8_t *blk = malloc((size_t)N * 16);
    uint8_t idx[16];

    // ---- random blocks ----
    for (int i = 0; i < N * 16; i++) blk[i] = (uint8_t)rnd();
    psnr_run("random", blk, N);

    // ---- structured: exactness checks (opaque, 0/255 masks) ----
    Stats st_opq, st_mask;
    memset(&st_opq, 0, sizeof st_opq), memset(&st_mask, 0, sizeof st_mask);
    for (int i = 0; i < 20000; i++) {
        uint8_t b[16];
        random_color(b);
        // opaque: both modes, every index selecting a 255 entry
        b[0] = 255, b[1] = (uint8_t)(i % 3 == 0 ? 255 : i % 3 == 1 ? 0 : 7);  // a0 > a1 or equal
        for (int k = 0; k < 16; k++) idx[k] = (uint8_t)(b[1] == 255 ? rnd() % 6 : 0);
        if (b[1] != 255) { b[1] = 255; for (int k = 0; k < 16; k++) idx[k] = (uint8_t)(rnd() % 6); }  // a0 == a1: entries 0..5 are 255
        set_alpha_idx(b, idx);
        run_block(b, &st_opq, 1);
        // a0 > a1, all indices 0
        b[0] = 255, b[1] = (uint8_t)(rnd() % 255);
        memset(idx, 0, 16), set_alpha_idx(b, idx);
        run_block(b, &st_opq, 1);
        // a0 <= a1 mode: entry 7 is 255, entry 6 is 0
        b[0] = (uint8_t)(rnd() % 256), b[1] = 255;
        if (b[0] == 255) b[0] = 0;
        memset(idx, 7, 16), set_alpha_idx(b, idx);
        run_block(b, &st_opq, 1);
        // 0/255 masks: a0 > a1 (255, 0) entries 0/1; a0 <= a1 (0, 255) entries 0/1 and 6/7; (255, 255) entries 6/7
        uint8_t m[16];
        random_color(m);
        int v = i % 4;
        m[0] = (uint8_t)(v == 0 ? 255 : v == 1 ? 0 : v == 2 ? 0 : 255);
        m[1] = (uint8_t)(v == 0 ? 0 : 255);
        for (int k = 0; k < 16; k++) {
            int bit = (int)(rnd() & 1);
            idx[k] = (uint8_t)(v == 0 ? bit : v == 1 ? bit : v == 2 ? 6 + bit : 6 + bit);
        }
        set_alpha_idx(m, idx);
        run_block(m, &st_mask, 2);
    }
    report("opaque (exact)", &st_opq);
    report("0/255 mask (exact)", &st_mask);

    // ---- structured: smooth gradients, equal colour endpoints, extremes ----
    uint8_t *s = malloc((size_t)N * 16);
    for (int i = 0; i < N; i++) {
        uint8_t *b = s + 16 * i;
        random_color(b);
        b[0] = (uint8_t)rnd(), b[1] = (uint8_t)rnd();
        int mode = i & 1;  // 0: a0 > a1 (swap the pair if needed), 1: a0 <= a1
        if ((b[0] > b[1]) != (mode == 0)) { uint8_t t = b[0]; b[0] = b[1]; b[1] = t; }
        // smooth: indices rising along the block (a ramp across the palette)
        for (int k = 0; k < 16; k++) idx[k] = (uint8_t)(((k % 4) + (k / 4)) * 7 / 6 % 8);
        set_alpha_idx(b, idx);
        int kind = (i >> 1) % 4;
        if (kind == 1) { b[10] = b[8], b[11] = b[9]; }                                    // equal colour endpoints
        if (kind == 2) { b[8] = b[9] = 0; b[10] = b[11] = 0xFF; }                          // black .. white
        if (kind == 3) { b[8] = b[9] = 0xFF; b[10] = b[11] = 0; }                          // white .. black
    }
    psnr_run("structured gradients", s, N);

    // pure colour extremes with random alpha: all-black, all-white
    {
        uint8_t b[16];
        memset(b, 0, 16);
        b[0] = 255, b[1] = 255;
        Stats st;
        memset(&st, 0, sizeof st);
        run_block(b, &st, 1);
        memset(b + 8, 0xFF, 8);
        run_block(b, &st, 1);
        for (int i = 0; i < 8; i++) b[8 + i] = (uint8_t)rnd();
        b[8] = b[9] = b[10] = b[11] = 0, b[12] = b[13] = b[14] = b[15] = 0x1B;
        run_block(b, &st, 1);
        CHECK(st.rejected == 0, "extremes rejected");
    }

    // ---- speed ----
    uint8_t *out = malloc((size_t)N * 16);
    bc3_to_astc(blk, out, N);  // (warms the tables)
    double t0 = now();
    for (int r = 0; r < 10; r++) bc3_to_astc(blk, out, N);
    double t1 = now();
    for (int r = 0; r < 10; r++) bc1_to_astc(blk, out, N);  // (the same count of blocks; BC1 reads 8 bytes of them)
    double t2 = now();
    printf("speed: bc3_to_astc %.2f Mblocks/s (random), bc1_to_astc %.2f Mblocks/s\n", 10.0 * N / (t1 - t0) / 1e6,
           10.0 * N / (t2 - t1) / 1e6);
    t0 = now();
    for (int r = 0; r < 10; r++) bc3_to_astc(s, out, N);
    t1 = now();
    printf("speed: bc3_to_astc %.2f Mblocks/s (structured)\n", 10.0 * N / (t1 - t0) / 1e6);

    printf("%d checks, %d failed\n", g_checks, g_failed);
    free(blk), free(s), free(out);
    return g_failed != 0;
}
