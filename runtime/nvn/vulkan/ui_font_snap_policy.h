#pragma once
// Pure policy helpers for nn::font / UI BDA snapshot preparation in runtime/nvn/vulkan/exec.c.
// Kept dependency-free so host ASan/UBSan unit tests (tools/test_ui_font_snap.c) verify the exact
// production logic without Vulkan or Android headers.
#include <stdbool.h>
#include <stdint.h>

// Detects TOTK 1.4.3 nn::font / UI draws that read glyph descriptors from a >16 MiB NVN memory-pool
// slice bound at st.sbuf[0][0] (read-only BDA LDG, no depth attachment), even when rendered off-screen
// or with >8 fragment textures / non-0x10-flagged textures.
static inline bool ui_font_has_sbuf_sig(
    bool vi_uses_gmem,
    bool vi_uses_gmem_store,
    bool has_depth,
    uint64_t sbuf0_addr,
    uint64_t sbuf0_size) {
    return vi_uses_gmem && !vi_uses_gmem_store && !has_depth &&
           sbuf0_addr != 0 && sbuf0_size > (16ull << 20);
}

// Decides whether ui_gmem_prepare() should scan guest uniform slot `slot` (0..14) for embedded
// HEAP_BASE pointers outside [lo, hi).
//   - For TOTK nn::font vertex shaders (`font_like && stage == 0`), the VS only reads cb0[17]
//     (st.sbuf[0][0]); scanning stale 3D UBO slots produces false `outside_ptr` aborts that leave
//     glyph data unsnapshotted under sync_lag=1.
//   - Otherwise, only scan slots actually used by the shader (`cbuf_mask` bit `slot + 3`).
static inline bool ui_font_should_scan_ubuf_slot(
    bool font_like,
    int stage,
    uint32_t cbuf_mask,
    int slot) {
    if (font_like && stage == 0) return false;
    return slot >= 0 && slot < 15 && (cbuf_mask & (1u << (slot + 3))) != 0;
}

// Computes the bounded snapshot window size (bytes) for an nn::font sbuf[0][0] slice given the
// draw's element reach (`base_vertex/first + count`) and instance reach (`base_instance + inst`).
// Clamped to [64 KiB, 512 KiB] so glyph runs never truncate while avoiding multi-hundred-MB copies.
static inline uint64_t ui_font_calc_cap(uint64_t elem_reach, uint64_t inst_reach) {
    uint64_t elem = elem_reach ? elem_reach : 64ull;
    if (elem > 65536ull) elem = 65536ull;
    uint64_t inst = inst_reach ? inst_reach : 1ull;
    if (inst > 4096ull) inst = 4096ull;
    uint64_t cap = (elem + 64ull) * inst * 128ull;
    if (cap < 65536ull) cap = 65536ull;
    if (cap > 524288ull) cap = 524288ull;
    return cap;
}
