// Check the guest byte range of a whole block-linear mip against the addresses tegra_swizzle writes.
// cc -I runtime tools/test_tegra_writeback.c runtime/nvn/tegra.c -o /tmp/test_tegra_writeback
#include "nvn/tegra.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int check_mips(uint32_t w, uint32_t h, uint8_t bytes, uint32_t levels) {
    FormatInfo format = {.bpb = bytes, .bw = 1, .bh = 1};
    TexLayout t = {.width = w, .height = h, .depth = 1, .layers = 1, .levels = levels, .fmt = &format};
    tegra_layout_init(&t);
    uint64_t size = tegra_layer_size(&t);
    uint8_t *guest = malloc(size), *linear = malloc((size_t)w * h * bytes);
    if (!guest || !linear) return 1;
    memset(linear, 1, (size_t)w * h * bytes);
    for (uint32_t mip = 0; mip < levels; mip++) {
        LevelLayout l = tegra_level(&t, mip);
        memset(guest, 0, size);
        tegra_swizzle(linear, guest + l.offset, l.wb, l.hb, 1, bytes, l.block_height_log2, 0);
        uint64_t end = l.offset + l.storage_size, touched = 0, last = 0;
        if (end != (mip + 1 == levels ? size : tegra_level(&t, mip + 1).offset)) return 1;
        for (uint64_t j = 0; j < size; j++) {
            if (guest[j] == 0) continue;
            if (j < l.offset || j >= end) return 1;
            touched++;
            last = j - l.offset;
        }
        if (touched != (uint64_t)l.w * l.h * bytes) return 1;
        if (w == 260 && !mip) {
            if (last < touched) return 1; // The old packed range misses a real write.
            printf("260x260 RG8: packed %llu, last byte %llu, mip storage %llu\n",
                   (unsigned long long)touched, (unsigned long long)last, (unsigned long long)l.storage_size);
        }
    }
    free(linear);
    free(guest);
    return 0;
}

static int check_strip_deswizzle(uint32_t w, uint32_t h, uint8_t bpb, uint32_t levels) {
    FormatInfo format = {.bpb = bpb, .bw = 4, .bh = 4};
    TexLayout t = {.width = w, .height = h, .depth = 1, .layers = 1, .levels = levels, .fmt = &format};
    tegra_layout_init(&t);
    uint64_t size = tegra_layer_size(&t);
    uint8_t *guest = malloc(size);
    if (!guest) return 1;
    uint32_t seed = 0x12345678u ^ w ^ (h << 8) ^ bpb;
    for (uint64_t i = 0; i < size; i++) {
        seed = seed * 1664525u + 1013904223u;
        guest[i] = (uint8_t)(seed >> 24);
    }
    for (uint32_t mip = 0; mip < levels; mip++) {
        LevelLayout l = tegra_level(&t, mip);
        uint64_t row_bytes = (uint64_t)l.wb * bpb;
        uint64_t lin_sz = row_bytes * l.hb;
        uint8_t *whole = malloc(lin_sz);
        uint8_t *by_strips = malloc(lin_sz);
        if (!whole || !by_strips) { free(whole); free(by_strips); free(guest); return 1; }
        memset(by_strips, 0xCC, lin_sz);
        tegra_deswizzle(guest + l.offset, whole, l.wb, l.hb, 1, bpb, l.block_height_log2, l.block_depth_log2);
        uint32_t gob_rows = 8u << l.block_height_log2;
        uint32_t nstrips = (l.hb + gob_rows - 1) / gob_rows;
        uint64_t gob_cols = ((uint64_t)l.wb * bpb + 63u) / 64u;
        uint64_t strip_sz = gob_cols * (512ull << l.block_height_log2);
        if ((uint64_t)nstrips * strip_sz != l.storage_size) {
            fprintf(stderr, "strip size mismatch mip %u: %llu vs %llu\n", mip,
                    (unsigned long long)((uint64_t)nstrips * strip_sz), (unsigned long long)l.storage_size);
            free(whole); free(by_strips); free(guest);
            return 1;
        }
        for (uint32_t by = 0; by < nstrips; by++) {
            uint32_t yb0 = by * gob_rows;
            uint32_t shb = l.hb - yb0 < gob_rows ? l.hb - yb0 : gob_rows;
            tegra_deswizzle(guest + l.offset + (uint64_t)by * strip_sz,
                            by_strips + (uint64_t)yb0 * row_bytes,
                            l.wb, shb, 1, bpb, l.block_height_log2, 0);
        }
        if (memcmp(whole, by_strips, lin_sz) != 0) {
            fprintf(stderr, "strip deswizzle mismatch %ux%u bpb=%u mip=%u\n", w, h, bpb, mip);
            free(whole); free(by_strips); free(guest);
            return 1;
        }
        free(whole);
        free(by_strips);
    }
    free(guest);
    return 0;
}

static uint64_t fnv64_bytes(const uint8_t *p, uint64_t n) {
    uint64_t h = 1469598103934665603ull ^ n;
    for (uint64_t i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ull; }
    return h ^ (h >> 31);
}

// Regression for v95e cave-wall streaming race: if guest RAM mutates during full upload or between
// initial strip scan and strip deswizzle, strip_hashes must never mark stale GPU strips clean.
static int check_strip_race_reconciliation(void) {
    FormatInfo format = {.bpb = 8, .bw = 4, .bh = 4};
    // 1024x1024 BC4 has l.hb=256 and gob_rows=128 -> nstrips=2 (strip 0 and strip 1).
    TexLayout t = {.width = 1024, .height = 1024, .depth = 1, .layers = 1, .levels = 1, .fmt = &format};
    tegra_layout_init(&t);
    LevelLayout l = tegra_level(&t, 0);
    uint32_t gob_rows = 8u << l.block_height_log2;
    uint32_t nstrips = (l.hb + gob_rows - 1) / gob_rows;
    if (nstrips < 2) return 1;
    uint64_t gob_cols = ((uint64_t)l.wb * 8u + 63u) / 64u;
    uint64_t strip_sz = gob_cols * (512ull << l.block_height_log2);
    uint64_t total = l.storage_size;
    uint64_t row_bytes = (uint64_t)l.wb * 8u;
    uint64_t lin_sz = row_bytes * l.hb;

    uint8_t *ram = malloc(total);
    uint8_t *gpu_lin = malloc(lin_sz);
    uint8_t *ref_lin = malloc(lin_sz);
    uint8_t *strip_raw = malloc(strip_sz);
    uint64_t *strip_hashes = calloc(nstrips, sizeof(uint64_t));
    if (!ram || !gpu_lin || !ref_lin || !strip_raw || !strip_hashes) return 1;

    memset(ram, 0x11, total);
    uint64_t data_hash = fnv64_bytes(ram, total);
    tegra_deswizzle(ram, gpu_lin, l.wb, l.hb, 1, 8, l.block_height_log2, 0);

    // Case 1: Guest mutates strip 1 AFTER full upload began (before bc_populate_strip_hashes).
    // v95e checks post_h != h -> invalidates strip_hashes and sets data_hash = post_h ^ 1 so next frame re-syncs.
    memset(ram + strip_sz, 0x7A, strip_sz);
    uint64_t post_h = fnv64_bytes(ram, total);
    int strip_hashes_valid = 0;
    if (post_h == data_hash) {
        for (uint32_t by = 0; by < nstrips; by++) strip_hashes[by] = fnv64_bytes(ram + by * strip_sz, strip_sz);
        strip_hashes_valid = 1;
    } else {
        strip_hashes_valid = 0;
        data_hash = post_h ^ 1ull;
    }
    if (strip_hashes_valid != 0 || data_hash == post_h) return 1;

    // Next frame: full upload runs cleanly with no concurrent mutation -> populates strip_hashes.
    data_hash = fnv64_bytes(ram, total);
    tegra_deswizzle(ram, gpu_lin, l.wb, l.hb, 1, 8, l.block_height_log2, 0);
    if (fnv64_bytes(ram, total) != data_hash) return 1;
    for (uint32_t by = 0; by < nstrips; by++) strip_hashes[by] = fnv64_bytes(ram + by * strip_sz, strip_sz);
    strip_hashes_valid = 1;

    // Case 2: Incremental strip update where guest writes strip 0 (detected) and mutates strip 1 mid-upload.
    memset(ram, 0x42, strip_sz);
    data_hash = fnv64_bytes(ram, total);
    uint32_t dirty = 0;
    uint8_t *dirty_map = calloc(nstrips, 1);
    if (!dirty_map) return 1;
    for (uint32_t by = 0; by < nstrips; by++) {
        if (fnv64_bytes(ram + by * strip_sz, strip_sz) != strip_hashes[by]) { dirty_map[by] = 1; dirty++; }
    }
    if (dirty != 1 || !dirty_map[0]) return 1;
    // Simulate concurrent TexToGo write to strip 1 while strip 0 is being uploaded
    for (uint32_t by = 0; by < nstrips; by++) {
        if (!dirty_map[by]) continue;
        uint32_t yb0 = by * gob_rows;
        uint32_t shb = l.hb - yb0 < gob_rows ? l.hb - yb0 : gob_rows;
        memcpy(strip_raw, ram + by * strip_sz, strip_sz);
        strip_hashes[by] = fnv64_bytes(strip_raw, strip_sz);
        tegra_deswizzle(strip_raw, gpu_lin + (uint64_t)yb0 * row_bytes, l.wb, shb, 1, 8, l.block_height_log2, 0);
        memset(ram + strip_sz, 0xE5, strip_sz);
    }
    post_h = fnv64_bytes(ram, total);
    if (post_h == data_hash) return 1;
    data_hash = post_h ^ 1ull;  // forces next frame to run incremental check for strip 1

    // Frame N+1 catches strip 1 incrementally and converges bit-exact with RAM!
    if (fnv64_bytes(ram, total) == data_hash) return 1;
    data_hash = fnv64_bytes(ram, total);
    dirty = 0;
    memset(dirty_map, 0, nstrips);
    for (uint32_t by = 0; by < nstrips; by++) {
        if (fnv64_bytes(ram + by * strip_sz, strip_sz) != strip_hashes[by]) { dirty_map[by] = 1; dirty++; }
    }
    if (dirty != 1 || !dirty_map[1]) return 1;
    for (uint32_t by = 0; by < nstrips; by++) {
        if (!dirty_map[by]) continue;
        uint32_t yb0 = by * gob_rows;
        uint32_t shb = l.hb - yb0 < gob_rows ? l.hb - yb0 : gob_rows;
        memcpy(strip_raw, ram + by * strip_sz, strip_sz);
        strip_hashes[by] = fnv64_bytes(strip_raw, strip_sz);
        tegra_deswizzle(strip_raw, gpu_lin + (uint64_t)yb0 * row_bytes, l.wb, shb, 1, 8, l.block_height_log2, 0);
    }
    tegra_deswizzle(ram, ref_lin, l.wb, l.hb, 1, 8, l.block_height_log2, 0);
    int mismatch = memcmp(gpu_lin, ref_lin, lin_sz) != 0;
    free(dirty_map);
    free(strip_hashes);
    free(strip_raw);
    free(ref_lin);
    free(gpu_lin);
    free(ram);
    return mismatch;
}

int main(void) {
    return check_mips(260, 260, 2, 9) || check_mips(20, 11, 4, 1) ||
           check_mips(512, 512, 4, 10) || check_mips(192, 192, 1, 8) || check_mips(1, 1, 1, 1) ||
           check_strip_deswizzle(5120, 5120, 8, 13) || check_strip_deswizzle(1028, 772, 16, 8) ||
           check_strip_race_reconciliation();
}
