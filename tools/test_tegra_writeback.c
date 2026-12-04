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

int main(void) {
    return check_mips(260, 260, 2, 9) || check_mips(20, 11, 4, 1) ||
           check_mips(512, 512, 4, 10) || check_mips(192, 192, 1, 8) || check_mips(1, 1, 1, 1);
}
