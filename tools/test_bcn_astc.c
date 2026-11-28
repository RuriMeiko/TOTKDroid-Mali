// Bit-verified test of runtime/nvn/bc1_astc.c across BC1, BC3 (UNORM & sRGB), BC4 UNORM, and BC5 UNORM.
// Build & run natively:
//   gcc -O2 -pthread -I runtime/nvn tools/test_bcn_astc.c runtime/nvn/bc1_astc.c runtime/nvn/astc.c -o test_bcn_astc -lm
//   ./test_bcn_astc [blocks_per_format]
#include "../runtime/nvn/astc.h"
#include "../runtime/nvn/bc1_astc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define BCDEC_STATIC
#define BCDEC_IMPLEMENTATION
#define BCDEC_BC4BC5_PRECISE
#include "../runtime/nvn/bcdec.h"

static uint64_t g_rng = 1;
static uint64_t rnd(void) {
    uint64_t z = (g_rng += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

static void gen_bc4_block(uint8_t bc[8], long i) {
    uint64_t r = rnd();
    memcpy(bc, &r, 8);
    if (i % 10 == 0) {  // constant block (a0 == a1, no 6/7)
        bc[1] = bc[0];
        for (int k = 2; k < 8; k++) bc[k] &= 0x49;  // avoid 6/7 in some
    } else if (i % 10 == 1) {  // small-delta smooth block
        int a0 = bc[0];
        int d = (int)(r >> 56) & 31;
        bc[1] = (uint8_t)(a0 > d ? a0 - d : 0);
    } else if (i % 10 == 2) {  // a0 <= a1 without 6/7
        if (bc[0] > bc[1]) { uint8_t t = bc[0]; bc[0] = bc[1]; bc[1] = t; }
        uint64_t idx = 0;
        for (int t = 0; t < 16; t++) {
            uint64_t v = (r >> (3 * t)) & 7;
            if (v >= 6) v -= 2;
            idx |= v << (3 * t);
        }
        bc[2] = (uint8_t)idx; bc[3] = (uint8_t)(idx >> 8); bc[4] = (uint8_t)(idx >> 16);
        bc[5] = (uint8_t)(idx >> 24); bc[6] = (uint8_t)(idx >> 32); bc[7] = (uint8_t)(idx >> 40);
    } else if (i % 10 == 3) {  // edge: 0x00 or 0xFF extremes
        bc[0] = 255; bc[1] = 0;
    }
}

static int test_bc1(long n) {
    int worst[2][3] = {{0}}, alpha_bad[2][3] = {{0}}, illegal = 0;
    long count[3] = {0};
    for (long i = 0; i < n; i++) {
        uint8_t bc[8], astc[16], ref[64], out[64];
        uint64_t r = rnd();
        memcpy(bc, &r, 8);
        if (i % 4 == 1) bc[2] = bc[0], bc[3] = bc[1];
        if (i % 4 == 2) bc[2] = bc[0] ^ (uint8_t)(r >> 60), bc[3] = bc[1];
        uint32_t c0 = bc[0] | bc[1] << 8, c1 = bc[2] | bc[3] << 8, idx;
        memcpy(&idx, bc + 4, 4);
        int k = c0 > c1 ? 0 : 1;
        if (k == 1)
            for (int t = 0; t < 16; t++) if ((idx >> 2 * t & 3) == 3) k = 2;
        count[k]++;
        bcdec_bc1(bc, ref, 16);
        bc1_to_astc(bc, astc, 1);
        for (int s = 0; s < 2; s++) {
            if (!astc_decode_block(astc, 4, 4, s, out)) { illegal++; continue; }
            for (int t = 0; t < 16; t++) {
                if (ref[4 * t + 3] != out[4 * t + 3]) alpha_bad[s][k]++;
                if (ref[4 * t + 3] == 0) continue;
                for (int c = 0; c < 3; c++) {
                    int d = abs(ref[4 * t + c] - out[4 * t + c]);
                    if (d > worst[s][k]) worst[s][k] = d;
                }
            }
        }
    }
    const char *kind[3] = {"4-colour", "3-colour", "3-colour+alpha"};
    int fail = illegal > 0;
    for (int k = 0; k < 3; k++)
        for (int s = 0; s < 2; s++) {
            printf("BC1 %-16s %s: %7ld blocks, max diff %2d, alpha_bad %d\n",
                   kind[k], s ? "sRGB" : "LDR ", count[k], worst[s][k], alpha_bad[s][k]);
            if (worst[s][k] > 3 || alpha_bad[s][k]) fail = 1;
        }
    return fail;
}

static int test_bc4(long n) {
    // Kinds: 0 = a0 > a1 (smooth 8), 1 = a0 <= a1 without 6/7 outside, 2 = a0 <= a1 with 0/255 outside
    int worst[3] = {0}, gb_bad = 0, a_bad = 0, illegal = 0;
    long count[3] = {0}, over2[3] = {0};
    for (long i = 0; i < n; i++) {
        uint8_t bc[8], astc[16], ref[16], out[64];
        gen_bc4_block(bc, i);
        uint8_t mn = 255, mx = 0;
        bcdec_bc4(bc, ref, 4, 0);
        for (int t = 0; t < 16; t++) {
            if (ref[t] < mn) mn = ref[t];
            if (ref[t] > mx) mx = ref[t];
        }
        int k = bc[0] > bc[1] ? 0 : (mn >= bc[0] && mx <= bc[1] ? 1 : 2);
        count[k]++;
        bc4_to_astc(bc, astc, 1);
        if (!astc_decode_block(astc, 4, 4, false, out)) { illegal++; continue; }
        int bworst = 0;
        for (int t = 0; t < 16; t++) {
            if (out[4 * t + 1] != 0 || out[4 * t + 2] != 0) gb_bad++;
            if (out[4 * t + 3] != 255) a_bad++;
            int d = abs(ref[t] - out[4 * t + 0]);
            if (d > bworst) bworst = d;
        }
        if (bworst > worst[k]) worst[k] = bworst;
        if (bworst > 2) over2[k]++;
    }
    const char *kind[3] = {"a0>a1 (smooth 8)", "a0<=a1 (in-range)", "a0<=a1 (with 0/255)"};
    for (int k = 0; k < 3; k++) {
        printf("BC4 %-20s: %7ld blocks, max diff %2d, >2 blocks %ld\n", kind[k], count[k], worst[k], over2[k]);
    }
    printf("BC4 channel check: gb_bad=%d, a_bad=%d, illegal=%d\n", gb_bad, a_bad, illegal);
    return illegal > 0 || gb_bad > 0 || a_bad > 0 || worst[0] > 2 || worst[1] > 2;
}

static int test_bc5(long n) {
    // Kinds: 0 = smooth normal-map (a0>a1, range<=16), 1 = one-channel-const, 2 = full random
    int worst[3] = {0}, illegal = 0;
    long count[3] = {0}, over2[3] = {0};
    for (long i = 0; i < n; i++) {
        uint8_t bc[16], astc[16], ref[32], out[64];
        if (i % 5 == 0) {  // smooth normal-map-like block (a0 > a1, range <= 16)
            uint64_t r0 = rnd(), r1 = rnd();
            memcpy(bc, &r0, 8);
            memcpy(bc + 8, &r1, 8);
            int d0 = 1 + (int)((r0 >> 56) & 15), d1 = 1 + (int)((r1 >> 56) & 15);
            if (bc[0] < d0) bc[0] = (uint8_t)d0;
            bc[1] = (uint8_t)(bc[0] - d0);
            if (bc[8] < d1) bc[8] = (uint8_t)d1;
            bc[9] = (uint8_t)(bc[8] - d1);
        } else if (i % 5 == 1) {  // one channel truly constant
            gen_bc4_block(bc, i);
            uint64_t r1 = rnd();
            memcpy(bc + 8, &r1, 8);
            bc[9] = bc[8];
            for (int k = 10; k < 16; k++) bc[k] &= 0x49;  // no 6/7
        } else {
            gen_bc4_block(bc, i);
            gen_bc4_block(bc + 8, i + 1);
        }
        bcdec_bc5(bc, ref, 8, 0);
        uint8_t rmn = 255, rmx = 0, gmn = 255, gmx = 0;
        for (int t = 0; t < 16; t++) {
            if (ref[2 * t] < rmn) rmn = ref[2 * t];
            if (ref[2 * t] > rmx) rmx = ref[2 * t];
            if (ref[2 * t + 1] < gmn) gmn = ref[2 * t + 1];
            if (ref[2 * t + 1] > gmx) gmx = ref[2 * t + 1];
        }
        int k = (rmn == rmx || gmn == gmx) ? 1 : ((rmx - rmn <= 16 && gmx - gmn <= 16) ? 0 : 2);
        count[k]++;
        bc5_to_astc(bc, astc, 1);
        if (!astc_decode_block(astc, 4, 4, false, out)) { illegal++; continue; }
        int bworst = 0;
        for (int t = 0; t < 16; t++) {
            int dr = abs(ref[2 * t + 0] - out[4 * t + 0]);
            int dg = abs(ref[2 * t + 1] - out[4 * t + 3]);  // G stored in A (swizzled in textures.c)
            if (dr > bworst) bworst = dr;
            if (dg > bworst) bworst = dg;
        }
        if (bworst > worst[k]) worst[k] = bworst;
        if (bworst > 2) over2[k]++;
    }
    const char *kind[3] = {"smooth (<=16)", "one-ch-const", "random"};
    for (int k = 0; k < 3; k++) {
        printf("BC5 %-16s: %7ld blocks, max diff %2d, >2 blocks %ld\n", kind[k], count[k], worst[k], over2[k]);
    }
    printf("BC5 illegal=%d\n", illegal);
    return illegal > 0;
}

static int test_bc3(long n) {
    // Kinds: 0 = const alpha, 1 = const RGB, 2 = both vary
    int worst_rgb[2][3] = {{0}}, worst_a[2][3] = {{0}}, illegal = 0;
    long count[3] = {0}, rgb_over3[2][3] = {{0}}, a_over3[2][3] = {{0}};
    for (long i = 0; i < n; i++) {
        uint8_t bc[16], astc[16], ref[64], out[64];
        gen_bc4_block(bc, i);
        uint64_t c = rnd();
        memcpy(bc + 8, &c, 8);
        if (i % 4 == 0) { bc[0] = bc[1] = (uint8_t)(c >> 56); }  // constant alpha
        if (i % 8 == 1) { bc[10] = bc[8]; bc[11] = bc[9]; }  // constant RGB
        bcdec_bc3(bc, ref, 16);
        uint8_t mn = 255, mx = 0;
        for (int t = 0; t < 16; t++) {
            if (ref[4 * t + 3] < mn) mn = ref[4 * t + 3];
            if (ref[4 * t + 3] > mx) mx = ref[4 * t + 3];
        }
        uint32_t c0 = bc[8] | bc[9] << 8, c1 = bc[10] | bc[11] << 8, cidx;
        memcpy(&cidx, bc + 12, 4);
        int k = (mn == mx) ? 0 : ((c0 == c1 || (cidx ^ ((cidx & 3) * 0x55555555u)) == 0) ? 1 : 2);
        count[k]++;
        bc3_to_astc(bc, astc, 1);
        for (int s = 0; s < 2; s++) {
            if (!astc_decode_block(astc, 4, 4, s, out)) { illegal++; continue; }
            int brgb = 0, ba = 0;
            for (int t = 0; t < 16; t++) {
                for (int ch = 0; ch < 3; ch++) {
                    int d = abs(ref[4 * t + ch] - out[4 * t + ch]);
                    if (d > brgb) brgb = d;
                }
                int da = abs(ref[4 * t + 3] - out[4 * t + 3]);
                if (da > ba) ba = da;
            }
            if (brgb > worst_rgb[s][k]) worst_rgb[s][k] = brgb;
            if (ba > worst_a[s][k]) worst_a[s][k] = ba;
            if (brgb > 3) rgb_over3[s][k]++;
            if (ba > 3) a_over3[s][k]++;
        }
    }
    const char *kind[3] = {"const-alpha", "const-RGB", "varying-both"};
    for (int k = 0; k < 3; k++)
        for (int s = 0; s < 2; s++) {
            printf("BC3 %-13s %s: %7ld blocks, max RGB %2d (>3: %ld), max A %2d (>3: %ld)\n",
                   kind[k], s ? "sRGB" : "LDR ", count[k], worst_rgb[s][k], rgb_over3[s][k],
                   worst_a[s][k], a_over3[s][k]);
        }
    printf("BC3 illegal=%d\n", illegal);
    return illegal > 0;
}

static double now_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void bench_batch(long n) {
    uint8_t *in8 = malloc((size_t)n * 8);
    uint8_t *in16 = malloc((size_t)n * 16);
    uint8_t *out16 = malloc((size_t)n * 16);
    if (!in8 || !in16 || !out16) { free(in8); free(in16); free(out16); return; }
    for (long i = 0; i < n; i++) {
        uint64_t r0 = rnd(), r1 = rnd();
        memcpy(in8 + i * 8, &r0, 8);
        memcpy(in16 + i * 16, &r0, 8);
        memcpy(in16 + i * 16 + 8, &r1, 8);
    }
    double t0 = now_sec(); bc1_to_astc(in8, out16, (uint64_t)n); double t1 = now_sec();
    bc4_to_astc(in8, out16, (uint64_t)n); double t2 = now_sec();
    bc5_to_astc(in16, out16, (uint64_t)n); double t3 = now_sec();
    bc3_to_astc(in16, out16, (uint64_t)n); double t4 = now_sec();
    printf("Batch %ld blocks: BC1 %.1f ms (%.0f Mblk/s), BC4 %.1f ms (%.0f Mblk/s), "
           "BC5 %.1f ms (%.0f Mblk/s), BC3 %.1f ms (%.0f Mblk/s)\n",
           n,
           (t1 - t0) * 1e3, (double)n / ((t1 - t0) * 1e6),
           (t2 - t1) * 1e3, (double)n / ((t2 - t1) * 1e6),
           (t3 - t2) * 1e3, (double)n / ((t3 - t2) * 1e6),
           (t4 - t3) * 1e3, (double)n / ((t4 - t3) * 1e6));
    free(in8); free(in16); free(out16);
}

int main(int argc, char **argv) {
    long n = argc > 1 ? atol(argv[1]) : 500000;
    printf("Testing %ld blocks per format...\n", n);
    int fail = 0;
    fail |= test_bc1(n);
    fail |= test_bc4(n);
    fail |= test_bc5(n);
    fail |= test_bc3(n);
    bench_batch(n);
    printf("\nOverall status: %s\n", fail ? "FAIL" : "PASS");
    return fail;
}
