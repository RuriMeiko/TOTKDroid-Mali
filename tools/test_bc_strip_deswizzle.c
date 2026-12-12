#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nvn/tegra.h"

static int check_strip_deswizzle(uint32_t w, uint32_t h, uint8_t bpb, uint32_t levels) {
    FormatInfo format = {.bpb = bpb, .bw = 4, .bh = 4};
    TexLayout t = {.width = w, .height = h, .depth = 1, .layers = 1, .levels = levels, .fmt = &format};
    tegra_layout_init(&t);
    uint64_t layer_size = tegra_layer_size(&t);
    uint8_t *guest = malloc(layer_size);
    if (!guest) return 1;
    uint32_t seed = 0x12345678u ^ w ^ (h << 8) ^ bpb;
    for (uint64_t i = 0; i < layer_size; i++) {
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
        uint64_t end_off = (mip + 1 < levels) ? tegra_level(&t, mip + 1).offset : layer_size;
        if (l.offset > end_off || (uint64_t)nstrips * strip_sz > end_off - l.offset) {
            fprintf(stderr, "strip bounds mismatch mip %u: %llu > %llu\n", mip,
                    (unsigned long long)((uint64_t)nstrips * strip_sz),
                    (unsigned long long)(end_off - l.offset));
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
    if (check_strip_deswizzle(5120, 5120, 8, 13)) return 1;
    if (check_strip_deswizzle(1028, 772, 16, 8)) return 1;
    if (check_strip_deswizzle(4096, 4096, 8, 12)) return 1;
    printf("test_bc_strip_deswizzle: PASS (5120x5120 BC4 13m, 1028x772 BC5 8m, 4096x4096 BC1 12m)\n");
    return 0;
}
