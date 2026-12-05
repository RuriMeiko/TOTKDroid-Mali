// Host regression test for v90m nn::font / UI BDA snapshot policy (runtime/nvn/vulkan/ui_font_snap_policy.h).
// Verifies sbuf[0][0] signature detection, stale-UBO outside_ptr scan filtering, and draw reach cap clamping.
// Compile & run:
//   cc -std=c11 -O2 -Wall -Wextra -fsanitize=address,undefined -Iruntime tools/test_ui_font_snap.c -o /tmp/test_ui_font_snap && /tmp/test_ui_font_snap
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "nvn/vulkan/ui_font_snap_policy.h"

static int g_checks = 0;

#define CHECK(cond)                                                            \
    do {                                                                       \
        g_checks++;                                                            \
        if (!(cond)) {                                                         \
            fprintf(stderr, "FAIL at %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            return 1;                                                          \
        }                                                                      \
    } while (0)

static int test_sbuf_sig(void) {
    const uint64_t addr = 0x1000000000ull;
    const uint64_t big = (16ull << 20) + 1ull;
    const uint64_t exact16m = (16ull << 20);

    // Valid TOTK 1.4.3 nn::font signature: read-only VS gmem, no depth, >16 MiB sbuf[0][0]
    CHECK(ui_font_has_sbuf_sig(true, false, false, addr, big) == true);
    CHECK(ui_font_has_sbuf_sig(true, false, false, addr, 703ull << 20) == true);

    // Must reject when VS does not use gmem, writes gmem, has depth, null addr, or <=16 MiB
    CHECK(ui_font_has_sbuf_sig(false, false, false, addr, big) == false);
    CHECK(ui_font_has_sbuf_sig(true, true, false, addr, big) == false);
    CHECK(ui_font_has_sbuf_sig(true, false, true, addr, big) == false);
    CHECK(ui_font_has_sbuf_sig(true, false, false, 0, big) == false);
    CHECK(ui_font_has_sbuf_sig(true, false, false, addr, exact16m) == false);
    CHECK(ui_font_has_sbuf_sig(true, false, false, addr, 4096ull) == false);
    return 0;
}

static int test_ubuf_scan_filter(void) {
    // Font-like VS (stage 0): NEVER scan any UBO slot (prevents stale 3D UBOs causing outside_ptr abort!)
    for (int slot = -1; slot <= 18; slot++) {
        CHECK(ui_font_should_scan_ubuf_slot(true, 0, 0xFFFFFFFFu, slot) == false);
    }

    // Font-like FS (stage 1) or non-font VS (stage 0): scan ONLY active guest slots 0..14 (cbuf_mask bit slot+3)
    uint32_t mask_s0_s5_s14 = (1u << 3) | (1u << 8) | (1u << 17);
    CHECK(ui_font_should_scan_ubuf_slot(true, 1, mask_s0_s5_s14, 0) == true);
    CHECK(ui_font_should_scan_ubuf_slot(true, 1, mask_s0_s5_s14, 1) == false);
    CHECK(ui_font_should_scan_ubuf_slot(true, 1, mask_s0_s5_s14, 5) == true);
    CHECK(ui_font_should_scan_ubuf_slot(true, 1, mask_s0_s5_s14, 14) == true);
    CHECK(ui_font_should_scan_ubuf_slot(true, 1, mask_s0_s5_s14, -1) == false);
    CHECK(ui_font_should_scan_ubuf_slot(true, 1, mask_s0_s5_s14, 15) == false);
    CHECK(ui_font_should_scan_ubuf_slot(true, 1, mask_s0_s5_s14, 17) == false);

    // Driver/compiler constant bits (0..2) must NEVER enable guest slot scans
    CHECK(ui_font_should_scan_ubuf_slot(false, 0, 0x7u, 0) == false);
    CHECK(ui_font_should_scan_ubuf_slot(false, 0, 0x7u, 1) == false);
    CHECK(ui_font_should_scan_ubuf_slot(false, 0, 0x7u, 2) == false);
    CHECK(ui_font_should_scan_ubuf_slot(false, 0, (1u << 3), 0) == true);
    CHECK(ui_font_should_scan_ubuf_slot(false, 0, (1u << 17), 14) == true);
    CHECK(ui_font_should_scan_ubuf_slot(false, 0, 0xFFFFFFFFu, 15) == false);
    return 0;
}

static int test_calc_cap(void) {
    // Zero inputs default to elem=64, inst=1 -> (64+64)*1*128 = 16384 -> clamped up to 65536 (64 KiB)
    CHECK(ui_font_calc_cap(0, 0) == 65536ull);
    CHECK(ui_font_calc_cap(6, 1) == 65536ull);
    CHECK(ui_font_calc_cap(448, 1) == 65536ull);

    // Mid-range draws scale linearly between 64 KiB and 512 KiB
    CHECK(ui_font_calc_cap(500, 1) == (500ull + 64ull) * 128ull);
    CHECK(ui_font_calc_cap(1000, 2) == (1000ull + 64ull) * 2ull * 128ull);
    CHECK(ui_font_calc_cap(100, 8) == (100ull + 64ull) * 8ull * 128ull);

    // Large draws / huge base_vertex or inst_reach clamp cleanly to 524288 (512 KiB) without overflow
    CHECK(ui_font_calc_cap(4032, 1) == 524288ull);
    CHECK(ui_font_calc_cap(5000, 1) == 524288ull);
    CHECK(ui_font_calc_cap(65536, 4096) == 524288ull);
    CHECK(ui_font_calc_cap(UINT64_MAX, UINT64_MAX) == 524288ull);
    return 0;
}

int main(void) {
    if (test_sbuf_sig()) return 1;
    if (test_ubuf_scan_filter()) return 1;
    if (test_calc_cap()) return 1;
    printf("test_ui_font_snap: PASS (%d checks)\n", g_checks);
    return 0;
}
