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

int main(void) {
    return check_mips(260, 260, 2, 9) || check_mips(20, 11, 4, 1) ||
           check_mips(512, 512, 4, 10) || check_mips(192, 192, 1, 8) || check_mips(1, 1, 1, 1) ||
           check_strip_deswizzle(5120, 5120, 8, 13) || check_strip_deswizzle(1028, 772, 16, 8);
}
