#pragma once
// Pure inline runtime policy helpers for Vulkan draw sync-compile, Chasm world-activity tracking,
// and periodic pipeline-cache persistence (runtime/nvn/vulkan/exec.c & device.c).
// Kept dependency-free so host ASan/UBSan unit tests verify the exact production logic.
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Fullscreen / composite / deferred-lighting / sky / post-process draws on color RTs >= 400x224
// (or presented output) compile synchronously instead of skipping on cold shaders, preventing
// single/multi-frame black flashes during Sky / Chasm dives.
static inline bool draw_is_fullscreen_sync_keep(
    bool sync_fs_enabled,
    bool rt0_presented,
    int ncolor,
    uint32_t rt0_w,
    uint32_t rt0_h,
    uint32_t draw_count,
    uint32_t draw_inst) {
    if (!sync_fs_enabled) return false;
    if (rt0_presented) return true;
    return ncolor > 0 && rt0_w >= 400u && rt0_h >= 224u &&
           draw_count > 0u && draw_count <= 6u && draw_inst <= 1u;
}

// Minimum 3D world frame activity after the first RS_SCENE G-buffer pass required to keep
// g_world_frame current. Narrow Chasm dives legitimately emit ~80-99 scene draws alongside
// 20-35 compute dispatches (while menus emit 0 compute dispatches), so >= 32 draws + > 0 dispatches
// prevents false world-leave / reentry pipeline-wait stalls without misclassifying menus.
static inline bool world_activity_reached(uint64_t scene_draws, uint64_t scene_dispatches) {
    return scene_draws >= 32ull && scene_dispatches > 0ull;
}

// Periodic pipeline-cache flush throttle for the Android UI event loop.
// Defers multi-tens-of-MB disk rewrites during active 3D world play (requiring >= 300s AND
// >= 4 MiB growth), while still persisting promptly when on title / menu / loading screens
// (and app background / shutdown always persist unconditionally).
static inline bool pcache_periodic_should_save(
    bool in_world_play,
    uint64_t elapsed_ms,
    size_t cur_sz,
    size_t saved_sz) {
    if (cur_sz <= saved_sz) return false;
    size_t delta = cur_sz - saved_sz;
    if (in_world_play) {
        return elapsed_ms >= 300000ull && delta > (4u << 20);
    }
    size_t min_delta = saved_sz ? (512u << 10) : 65536u;
    return elapsed_ms >= 30000ull && delta > min_delta;
}
