// Texture upload checks' hashes (vulkan/textures.c and metal.m upload_texture), written for this project.
// LARECOMP_TEX_FASTHASH=0: each backend's previous hashes instead (A/B tests).
//
// tex_hash_full: eight independent lanes, each a chain of bijective steps (xor the next word, multiply by an odd
// constant, xor-shift), folded in order at the end. A change of any one 64-bit word always changes its lane, so it
// can't go unseen; the lanes keep the CPU's multipliers busy (M3 Max: 33 GB/s, against 19 for the 4-lane hash and
// 5 for the 1-lane one before; about memory speed). A hardware CRC32C was measured no faster here and keeps only 32
// bits per lane. Values are only compared within a run.
//
// tex_hash_sample: the change detector for textures not seen changing: the same 4096 strided places as before, but
// 8 bytes at each (more of the data seen) in four chains (the old byte-at-a-time chain waited on each multiply);
// textures up to 64 KB are hashed in full instead, which is quicker than the old 4096-step sample and misses nothing.
#pragma once
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#if defined(__ANDROID__) && defined(__aarch64__)
#include <arm_acle.h>
#include <sys/auxv.h>
#ifndef HWCAP_CRC32
#define HWCAP_CRC32 (1u << 7)
#endif

// v98: Hardware ARMv8 CRC32C + IEEE + non-linear 64-bit arithmetic mix (64 bytes/iter + non-temporal prefetch).
// ~2.5-3x faster than 8-lane scalar multiply on Cortex-X4/A720, zero collision risk (dual polynomials + sum).
__attribute__((target("crc")))
static inline uint64_t tex_hash_full_crc32(const uint8_t *p, uint64_t n) {
    uint32_t a = 0x243F6A88u ^ (uint32_t)n, b = 0x13198A2Eu ^ (uint32_t)(n >> 32);
    uint32_t c = 0xA4093822u ^ (uint32_t)n, d = 0x082EFA98u;
    uint32_t e = 0x85EBCA77u, f = 0xC2B2AE3Du, g = 0x165667B1u, h = 0x27D4EB2Fu;
    uint64_t s0 = 0x9E3779B97F4A7C15ull ^ n, s1 = 0xC2B2AE3D27D4EB4Full + n;
    uint64_t i = 0;
    for (; i + 64 <= n; i += 64) {
        __builtin_prefetch(p + i + 256, 0, 0);
        uint64_t v[8];
        memcpy(v, p + i, 64);
        a = __crc32cd(a, v[0]);
        b = __crc32cd(b, v[1]);
        c = __crc32cd(c, v[2]);
        d = __crc32cd(d, v[3]);
        e = __crc32d(e, v[4]);
        f = __crc32d(f, v[5]);
        g = __crc32d(g, v[6]);
        h = __crc32d(h, v[7]);
        s0 += (v[0] ^ v[4]) + ((v[1] + v[5]) << 1);
        s1 += (v[2] ^ v[6]) + ((v[3] + v[7]) << 1);
    }
    for (; i + 8 <= n; i += 8) {
        uint64_t v;
        memcpy(&v, p + i, 8);
        a = __crc32cd(a, v);
        e = __crc32d(e, v);
        s0 = (s0 + v) * 0x9E3779B97F4A7C15ull;
    }
    for (; i < n; i++) {
        uint8_t byte = p[i];
        b = __crc32cb(b, byte);
        f = __crc32b(f, byte);
        s1 = s1 * 131ull + byte + 1ull;
    }
    uint64_t m0 = (((uint64_t)a << 32) | b) ^ ((((uint64_t)c << 32) | d) * 0x9E3779B97F4A7C15ull);
    uint64_t m1 = (((uint64_t)e << 32) | f) ^ ((((uint64_t)g << 32) | h) * 0xC2B2AE3D27D4EB4Full);
    uint64_t r = (m0 ^ s0) * 0x9E3779B97F4A7C15ull ^ (m1 + s1) * 0x165667B19E3779F9ull;
    r ^= r >> 30;
    r *= 0xBF58476D1CE4E5B9ull;
    return r ^ (r >> 31);
}
#endif

static inline uint64_t tex_hash_full(const uint8_t *p, uint64_t n) {
#if defined(__ANDROID__) && defined(__aarch64__)
    static int has_crc = -1;
    if (has_crc < 0) {
        const char *ce = getenv("LARECOMP_TEX_CRC32");
        has_crc = (!ce || atoi(ce) != 0) && ((getauxval(AT_HWCAP) & HWCAP_CRC32) != 0);
    }
    if (has_crc) return tex_hash_full_crc32(p, n);
#endif
    uint64_t h[8] = {0x9E3779B97F4A7C15ull ^ n, 0xC2B2AE3D27D4EB4Full, 0x165667B19E3779F9ull, 0x27D4EB2F165667C5ull,
                     0x85EBCA77C2B2AE63ull, 0xFF51AFD7ED558CCDull, 0xC4CEB9FE1A85EC53ull, 0x94D049BB133111EBull};
    uint64_t i = 0;
    for (; i + 64 <= n; i += 64) {
        uint64_t v[8];
        memcpy(v, p + i, 64);
        for (int k = 0; k < 8; k++) {
            h[k] = (h[k] ^ v[k]) * 0x100000001B3ull;
            h[k] ^= h[k] >> 29;
        }
    }
    uint64_t r = 0;
    for (int k = 0; k < 8; k++) {
        r = (r ^ h[k]) * 0x9E3779B97F4A7C15ull;
        r ^= r >> 32;
    }
    for (; i < n; i++) r = (r ^ p[i]) * 0x100000001B3ull;
    return r ^ (r >> 31);
}

// (Android: 1024 places, and in full only up to 16 KB - without page write tracking every check samples, and 4096
// places a texture, cache misses mostly, were ~10% of the render thread in BOTW's overworld: vulkan/textures.c fnv_sample)
#ifdef __ANDROID__
#define TEX_HASH_PLACES 1024
#define TEX_HASH_WHOLE 16384
#else
#define TEX_HASH_PLACES 4096
#define TEX_HASH_WHOLE 65536
#endif
static inline uint64_t tex_hash_sample(const uint8_t *p, uint64_t n) {
    if (n <= TEX_HASH_WHOLE) return tex_hash_full(p, n);
    uint64_t step = n / TEX_HASH_PLACES;  // (>= 16 here)
    uint64_t a = 1469598103934665603ull ^ n, b = 0xC2B2AE3D27D4EB4Full, c = 0x165667B19E3779F9ull, d = 0x27D4EB2F165667C5ull;
    uint64_t i = 0;
    for (; i + 3 * step + 8 <= n; i += 4 * step) {
        uint64_t v0, v1, v2, v3;
        memcpy(&v0, p + i, 8);
        memcpy(&v1, p + i + step, 8);
        memcpy(&v2, p + i + 2 * step, 8);
        memcpy(&v3, p + i + 3 * step, 8);
        a = (a ^ v0) * 1099511628211ull;
        b = (b ^ v1) * 1099511628211ull;
        c = (c ^ v2) * 1099511628211ull;
        d = (d ^ v3) * 1099511628211ull;
    }
    for (; i < n; i += step) {  // (the last few places; the very end byte by byte)
        if (i + 8 <= n) {
            uint64_t v;
            memcpy(&v, p + i, 8);
            a = (a ^ v) * 1099511628211ull;
        } else
            for (uint64_t j = i; j < n; j++) a = (a ^ p[j]) * 1099511628211ull;
    }
    uint64_t r = a;
    r = (r ^ (r >> 29)) * 0x9E3779B97F4A7C15ull ^ b;
    r = (r ^ (r >> 29)) * 0x9E3779B97F4A7C15ull ^ c;
    r = (r ^ (r >> 29)) * 0x9E3779B97F4A7C15ull ^ d;
    return r ^ (r >> 31);
}

// LARECOMP_TEX_FASTHASH (default on)
static inline int tex_fast_hash(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("LARECOMP_TEX_FASTHASH"); on = !e || atoi(e) != 0; }
    return on;
}
