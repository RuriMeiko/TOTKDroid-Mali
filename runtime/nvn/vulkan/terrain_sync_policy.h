#pragma once
// Terrain clipmap/patch tile classification and same-frame dirty-generation policy.
// Shared between runtime/nvn/vulkan/textures.c and host tests (tools/test_terrain_tile_sync.c).
#include <stdbool.h>
#include <stdint.h>

// 260x260 (256 + 4px border) 2D single-layer texture is uniquely a streaming terrain patch tile.
// Strictly scoped to 260x260 so unrelated static textures (including 96x96 icons/materials) stay
// non-dynamic and eligible for TexContentCache.
static inline bool terrain_tile_is_260(bool terrain_tile_sync, uint32_t target, uint32_t layers,
                                       uint32_t width, uint32_t height) {
    return terrain_tile_sync && target == 1 && layers <= 1 && width == 260 && height == 260;
}

static inline bool terrain_tile_mark_dynamic_eager(uint32_t tex_flags, bool is_260) {
    return ((tex_flags & 0x10u) != 0) || is_260;
}

// Same-frame early-return guard: checks dirty signals BEFORE skipping on checked_frame == frame!
// Any CPU-watched texture whose pool flush sequence bumped (cur_flush_seq != flush_seq_seen) or
// whose helper check flagged check_suspect re-checks immediately within the SAME frame.
static inline bool tex_same_frame_can_skip(bool uploaded, uint64_t checked_frame, uint64_t frame,
                                           bool check_suspect, bool pool_maybe_dirty,
                                           uint32_t cur_flush_seq, uint32_t flush_seq_seen,
                                           bool cpu_watched) {
    if (!uploaded || checked_frame != frame) return false;
    if (check_suspect || pool_maybe_dirty) return false;
    if (cpu_watched && cur_flush_seq != flush_seq_seen) return false;
    return true;
}
