#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static inline uint64_t gc_splitmix64(uint64_t z) {
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

// Software reference for ARMv8 __crc32cd (Castagnoli 0x82F63B78) and __crc32d (IEEE 0xEDB88320).
static uint32_t crc32c_tab[256], crc32_tab[256];
static void init_crc_tables(void) {
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i, e = i;
        for (int b = 0; b < 8; b++) {
            c = (c & 1) ? ((c >> 1) ^ 0x82F63B78u) : (c >> 1);
            e = (e & 1) ? ((e >> 1) ^ 0xEDB88320u) : (e >> 1);
        }
        crc32c_tab[i] = c;
        crc32_tab[i] = e;
    }
}

static inline uint32_t sw_crc32cb(uint32_t crc, uint8_t v) { return (crc >> 8) ^ crc32c_tab[(crc ^ v) & 0xFFu]; }
static inline uint32_t sw_crc32b(uint32_t crc, uint8_t v) { return (crc >> 8) ^ crc32_tab[(crc ^ v) & 0xFFu]; }
static inline uint32_t sw_crc32cd(uint32_t crc, uint64_t v) {
    for (int i = 0; i < 8; i++) crc = sw_crc32cb(crc, (uint8_t)(v >> (i * 8)));
    return crc;
}
static inline uint32_t sw_crc32d(uint32_t crc, uint64_t v) {
    for (int i = 0; i < 8; i++) crc = sw_crc32b(crc, (uint8_t)(v >> (i * 8)));
    return crc;
}

static void gc_hash_ubo_crc32_ref(const uint8_t *p, uint64_t size, uint64_t *h1_out, uint64_t *h2_out) {
    uint32_t a = 0x243F6A88u ^ (uint32_t)size, b = 0x13198A2Eu ^ (uint32_t)(size >> 32);
    uint32_t c = 0xA4093822u ^ (uint32_t)size, d = 0x082EFA98u;
    uint64_t s0 = 0x9E3779B97F4A7C15ull ^ size, s1 = 0xC2B2AE3D27D4EB4Full + size;
    while (size >= 32) {
        uint64_t w0, w1, w2, w3;
        memcpy(&w0, p, 8);
        memcpy(&w1, p + 8, 8);
        memcpy(&w2, p + 16, 8);
        memcpy(&w3, p + 24, 8);
        a = sw_crc32cd(a, w0);
        b = sw_crc32cd(b, w1);
        c = sw_crc32d(c, w2);
        d = sw_crc32d(d, w3);
        s0 += w0 + (w1 << 1);
        s1 += w2 ^ (w3 * 0x9E3779B97F4A7C15ull);
        p += 32;
        size -= 32;
    }
    while (size >= 8) {
        uint64_t w;
        memcpy(&w, p, 8);
        a = sw_crc32cd(a, w);
        c = sw_crc32d(c, w);
        s0 = (s0 + w) * 0x9E3779B97F4A7C15ull;
        p += 8;
        size -= 8;
    }
    for (uint64_t i = 0; i < size; i++) {
        uint8_t byte = p[i];
        b = sw_crc32cb(b, byte);
        d = sw_crc32b(d, byte);
        s1 = s1 * 131ull + byte + 1ull;
    }
    uint64_t lo = ((uint64_t)a << 32) | b;
    uint64_t hi = ((uint64_t)c << 32) | d;
    uint64_t h1 = gc_splitmix64(lo ^ s0 ^ (hi * 0x165667B19E3779F9ull));
    uint64_t h2 = gc_splitmix64(hi ^ s1 ^ (lo * 0x85EBCA77C2B2AE63ull) ^ h1);
    *h1_out = h1;
    *h2_out = h2;
}

static void gc_hash_ubo_scalar(const uint8_t *p, uint64_t size, uint64_t *h1_out, uint64_t *h2_out) {
    uint64_t a = 0x243F6A8885A308D3ull ^ size, b = 0x13198A2E03707344ull + size;
    uint64_t c = 0xA4093822299F31D0ull, d = 0x082EFA98EC4E6C89ull;
    while (size >= 32) {
        uint64_t w0, w1, w2, w3;
        memcpy(&w0, p, 8);
        memcpy(&w1, p + 8, 8);
        memcpy(&w2, p + 16, 8);
        memcpy(&w3, p + 24, 8);
        a = (a ^ w0) * 0x9E3779B97F4A7C15ull;
        b = (b + w1) * 0xC2B2AE3D27D4EB4Full;
        c = (c ^ w2) * 0x165667B19E3779F9ull;
        d = (d + w3) * 0x85EBCA77C2B2AE63ull;
        a ^= a >> 29;
        b ^= b >> 31;
        c ^= c >> 27;
        d ^= d >> 33;
        p += 32;
        size -= 32;
    }
    while (size >= 8) {
        uint64_t w;
        memcpy(&w, p, 8);
        a = (a ^ w) * 0x9E3779B97F4A7C15ull;
        b = (b + w) * 0xC2B2AE3D27D4EB4Full;
        a ^= a >> 29;
        b ^= b >> 31;
        p += 8;
        size -= 8;
    }
    for (uint64_t i = 0; i < size; i++) {
        c = (c ^ p[i]) * 0x100000001B3ull;
        d = (d + p[i] + 1ull) * 0x9E3779B97F4A7C15ull;
    }
    a ^= a >> 29;
    b ^= b >> 31;
    c ^= c >> 27;
    d ^= d >> 33;
    uint64_t h1 = gc_splitmix64(a ^ c ^ (b * 0x9E3779B97F4A7C15ull) ^ (d * 0x165667B19E3779F9ull));
    uint64_t h2 = gc_splitmix64(b ^ d ^ (a * 0xC2B2AE3D27D4EB4Full) ^ (c * 0x85EBCA77C2B2AE63ull) ^ h1);
    *h1_out = h1;
    *h2_out = h2;
}

// Old scalar FNV-1a byte hash (hmix) for baseline throughput comparison
static uint64_t old_fnv1a_hash(const uint8_t *p, uint64_t size) {
    uint64_t h = 1469598103934665603ull;
    for (uint64_t i = 0; i < size; i++) {
        h ^= p[i];
        h *= 1099511628211ull;
    }
    return h;
}

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

// Find a 32-bit delta at w[4] that cancels a 64-bit delta at w[0] in a single 32-bit CRC lane.
static uint64_t find_crc_cancel_w4(uint32_t (*crc_fn)(uint32_t, uint64_t), uint32_t init, uint64_t w0, uint64_t w0_alt) {
    // Feed w0 vs w0_alt through 1 step + 0 at w[4], then invert the remaining 4 bytes to cancel low 32 bits.
    // Wait: feeding 64 bits of w[4] resets/shifts the 32-bit CRC by 64 steps; we can simply solve for low 32 bits
    // of w[4] after XORing the linear difference into the first 32 bits of w[4], since CRC(crc0 ^ D, 0) == CRC(crc0, D_aligned).
    // Specifically: crc_fn(c, w) == crc_fn(0, w) ^ crc_fn(c, 0), and feeding first 4 bytes of w4 XORed with (c1 ^ c0) zeroes the state!
    uint32_t c0 = crc_fn(init, w0);
    uint32_t c1 = crc_fn(init, w0_alt);
    uint64_t w4_delta = (uint64_t)(c1 ^ c0);
    // Verify exact cancellation in the CRC lane:
    assert(crc_fn(c1, w4_delta) == crc_fn(c0, 0));
    return w4_delta;
}

typedef void (*HashFn)(const uint8_t *, uint64_t, uint64_t *, uint64_t *);

static void test_hash_impl(const char *name, HashFn fn) {
    uint8_t raw[4128];
    for (size_t i = 0; i < sizeof raw; i++) raw[i] = (uint8_t)(i * 37u + 13u);

    // 1. Single-bit sensitivity across sizes and unaligned offsets
    const uint64_t sizes[] = {1, 4, 7, 8, 15, 16, 31, 32, 64, 128, 256, 512, 1024, 4096};
    for (size_t si = 0; si < sizeof sizes / sizeof *sizes; si++) {
        uint64_t sz = sizes[si];
        uint8_t *buf = raw + (si % 7); // test unaligned buffers too
        uint64_t b1, b2;
        fn(buf, sz, &b1, &b2);
        for (uint64_t off = 0; off < sz; off += (sz > 256 ? 17 : 1)) {
            for (int bit = 0; bit < 8; bit += (sz > 256 ? 3 : 1)) {
                buf[off] ^= (uint8_t)(1u << bit);
                uint64_t p1, p2;
                fn(buf, sz, &p1, &p2);
                assert(p1 != b1 && p2 != b2);
                buf[off] ^= (uint8_t)(1u << bit);
            }
        }
    }

    // 2. Size sensitivity on all-zero buffers
    uint8_t zeros[1024] = {0};
    uint64_t z1[256], z2[256];
    for (int sz = 1; sz <= 256; sz++) {
        fn(zeros, (uint64_t)sz, &z1[sz - 1], &z2[sz - 1]);
        for (int prev = 0; prev < sz - 1; prev++) {
            assert(!(z1[sz - 1] == z1[prev] && z2[sz - 1] == z2[prev]));
        }
    }

    // 3. Linear-cancellation tests
    uint64_t blk[16];
    for (int i = 0; i < 16; i++) blk[i] = 0x0123456789ABCDEFull * (uint64_t)(i + 1);
    uint64_t ref1, ref2;
    fn((const uint8_t *)blk, 128, &ref1, &ref2);

    // 3a. Equal deltas in pairs of lanes & all 4 lanes (shared UI quad corner deltas)
    const uint64_t deltas[] = {1ull, 0x3F8000003F800000ull, 0xFFFFFFFFFFFFFFFFull, 0x0001000000010000ull};
    for (size_t di = 0; di < sizeof deltas / sizeof *deltas; di++) {
        uint64_t d = deltas[di];
        int pairs[5][4] = {{0, 1, -1, -1}, {0, 2, -1, -1}, {1, 3, -1, -1}, {2, 3, -1, -1}, {0, 1, 2, 3}};
        for (int pi = 0; pi < 5; pi++) {
            uint64_t tmp[16];
            memcpy(tmp, blk, sizeof tmp);
            for (int k = 0; k < 4; k++) if (pairs[pi][k] >= 0) tmp[pairs[pi][k]] ^= d;
            uint64_t h1, h2;
            fn((const uint8_t *)tmp, 128, &h1, &h2);
            assert(!(h1 == ref1 && h2 == ref2));
        }
    }

    // 3b. Intra-lane exact algebraic CRC cancellation on lane a (Castagnoli) and lane c (IEEE)
    {
        uint64_t tmp[16];
        memcpy(tmp, blk, sizeof tmp);
        uint32_t init_a = 0x243F6A88u ^ 128u;
        uint32_t init_c = 0xA4093822u ^ 128u;
        uint64_t w0_alt = blk[0] ^ 0x1122334455667788ull;
        uint64_t w4_delta = find_crc_cancel_w4(sw_crc32cd, init_a, blk[0], w0_alt);
        tmp[0] = w0_alt;
        tmp[4] = blk[4] ^ w4_delta; // exact cancellation in lane a!
        uint64_t h1, h2;
        fn((const uint8_t *)tmp, 128, &h1, &h2);
        assert(!(h1 == ref1 && h2 == ref2));

        // Now cancel lane c simultaneously as well!
        uint64_t w2_alt = blk[2] ^ 0xCAFEBABEDEADBEEFull;
        uint64_t w6_delta = find_crc_cancel_w4(sw_crc32d, init_c, blk[2], w2_alt);
        tmp[2] = w2_alt;
        tmp[6] = blk[6] ^ w6_delta;
        fn((const uint8_t *)tmp, 128, &h1, &h2);
        assert(!(h1 == ref1 && h2 == ref2));
    }

    // 4. Avalanche quality check
    uint64_t total_bits = 0;
    uint8_t av_buf[256];
    for (int i = 0; i < 256; i++) av_buf[i] = (uint8_t)(i * 19 + 7);
    fn(av_buf, 256, &ref1, &ref2);
    for (int t = 0; t < 256; t++) {
        av_buf[t] ^= 0x80u;
        uint64_t h1, h2;
        fn(av_buf, 256, &h1, &h2);
        total_bits += (uint64_t)__builtin_popcountll(h1 ^ ref1) + (uint64_t)__builtin_popcountll(h2 ^ ref2);
        av_buf[t] ^= 0x80u;
    }
    double avg_flips = (double)total_bits / 256.0;
    assert(avg_flips > 50.0 && avg_flips < 78.0);
    printf("[PASS] %s: single-bit/size/linear-cancel/avalanche (avg flips=%.2f/128)\n", name, avg_flips);
}

int main(void) {
    init_crc_tables();
    test_hash_impl("gc_hash_ubo_crc32_ref", gc_hash_ubo_crc32_ref);
    test_hash_impl("gc_hash_ubo_scalar", gc_hash_ubo_scalar);

    // Throughput benchmark (256B, 512B, 1024B, 4096B)
    uint8_t *buf = aligned_alloc(64, 4096);
    for (int i = 0; i < 4096; i++) buf[i] = (uint8_t)(i * 53 + 1);
    const uint64_t bsizes[] = {256, 512, 1024, 4096};
    volatile uint64_t sink = 0;
    for (size_t si = 0; si < sizeof bsizes / sizeof *bsizes; si++) {
        uint64_t sz = bsizes[si];
        int iters = (int)(64 * 1024 * 1024 / sz);
        uint64_t t0 = now_ns();
        for (int i = 0; i < iters; i++) sink ^= old_fnv1a_hash(buf, sz);
        uint64_t dt_fnv = now_ns() - t0;

        t0 = now_ns();
        for (int i = 0; i < iters; i++) {
            uint64_t h1, h2;
            gc_hash_ubo_scalar(buf, sz, &h1, &h2);
            sink ^= h1 ^ h2;
        }
        uint64_t dt_scalar = now_ns() - t0;

        double mb = (double)iters * (double)sz / (1024.0 * 1024.0);
        printf("[BENCH] size=%4llu B: old_fnv1a=%.2f ms (%.2f GB/s) | gc_scalar=%.2f ms (%.2f GB/s) | speedup=%.2fx\n",
               (unsigned long long)sz, dt_fnv / 1e6, (mb / 1024.0) / (dt_fnv / 1e9),
               dt_scalar / 1e6, (mb / 1024.0) / (dt_scalar / 1e9),
               (double)dt_fnv / (double)dt_scalar);
    }
    free(buf);
    (void)sink;
    return 0;
}
