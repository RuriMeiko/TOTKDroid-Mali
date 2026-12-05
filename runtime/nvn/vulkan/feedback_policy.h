#pragma once
// Self-feedback snapshot policy and slot state machine for Vulkan render-target reads in exec.c.
// Kept in a standalone header so host unit tests (tools/test_menu_link_speckles.c) exercise the
// exact production policy and bidirectional snapshot transitions without Vulkan/Android deps.
#include <stdbool.h>
#include <stdint.h>

// Per-target snapshot state slot (mirrors exec.c snap_slot[]).
typedef struct {
    bool ok;        // slot currently holds an initialized feedback state (either copy or in-place)
    bool is_copy;   // true: snaps[k].copy holds a real vkCmdCopyImage snapshot; false: in-place marker only
    bool fb_dirty;  // target has been written by a feedback draw since ok was set
} FeedbackSnapSlot;

typedef enum {
    FEEDBACK_INPLACE_NONE = 0,
    FEEDBACK_INPLACE_BREAK_PASS = 1,
    FEEDBACK_INPLACE_BARRIER = 2,
} FeedbackInplaceAction;

// Scoped self-feedback copy policy (v91b):
//   - Default ON (self_rscale_copy_on && !self_all_copy_on && !out_only_enabled): copies single-color-RT
//     neighbor-sampling passes (ncolor == 1 && uses_rscale && !uses_fb_fetch) on a color target (caller
//     guarantees bit < (1u << 8)). Weapon Menu Pass 159 36-tap FXAA (fs 2ff14a7f89d94c6e, 1920x1080/3f,
//     ncolor=1, d0x34 bound, uses_rscale=1) keeps its exact 1/frame copy (0 Link rainbow speckles), AND
//     multi-draw Sky/Chasm single-RT batches reuse draw 1's snapshot (avoiding Mali TBDR pass breaks
//     brk_max 8->66 that slowed Sky 30.5->25.6 & Chasm 29.7->16.8 FPS in v91), while overworld multi-RT
//     G-buffer/decal passes (ncolor == 6) stay in-place (0 G-buffer fbcopy).
//   - Opt-in LARECOMP_FEEDBACK_OUT_ONLY=1 (out_only_enabled): restricts default copy to full-output targets
//     ((rt_w >= 1920 && rt_h >= 1080) || (is_out_scale && rt_w >= 1280 && rt_h >= 720)).
//   - Opt-in LARECOMP_FEEDBACK_SELF_ALL_COPY=1 (self_all_copy_on): copies every self-written attachment without fb_fetch.
static inline bool feedback_needs_copy_for_self_write(
    bool self_copy_enabled,
    bool self_all_copy_enabled,
    bool out_only_enabled,
    bool draw_writes_target,
    bool uses_fb_fetch,
    int ncolor,
    bool uses_rscale,
    uint32_t rt_w,
    uint32_t rt_h,
    bool is_out_scale) {
    if (!self_copy_enabled || !draw_writes_target || uses_fb_fetch) return false;
    if (self_all_copy_enabled) return true;
    if (!(ncolor == 1 && uses_rscale)) return false;
    if (!out_only_enabled) return true;
    return (rt_w >= 1920u && rt_h >= 1080u) || (is_out_scale && rt_w >= 1280u && rt_h >= 720u);
}

// Returns true only when an existing snapshot copy image (snaps[k].copy) was populated by the
// copy path (is_copy == true) and is still valid (ok == true). An entry marked ok by the in-place
// path (is_copy == false) must never be reused as a copy snapshot, while draws 2..N in the same
// unbarriered copy-feedback batch intentionally share draw 1's snapshot until barrier / rt-change /
// frame-end flushes or an intervening in-place draw transitions is_copy -> false.
static inline bool feedback_can_reuse_copy_snap(
    bool nosnap,
    bool snap_ok,
    bool snap_is_copy,
    bool has_existing) {
    return !nosnap && snap_ok && snap_is_copy && has_existing;
}

// Handles an in-place feedback read transition on `s` (for read-only-in-this-draw targets written
// earlier in the pass, or when self_copy_enabled == false).
// If `s` was previously initialized by the COPY path (`s->is_copy == true`), we MUST re-initialize
// (evaluate pass break / barrier and clear `s->is_copy = false`) so:
//   1. An in-place draw following a copy draw sees the copy draw's writes via a pass break/barrier.
//   2. A subsequent copy draw after the in-place draw cannot reuse the stale first copy!
static inline FeedbackInplaceAction feedback_step_inplace(
    FeedbackSnapSlot *s,
    bool in_pass,
    bool rt_dirty,
    bool broke_here,
    bool pass_written_bit,
    bool nobreak,
    bool inplace_barrier) {
    FeedbackInplaceAction act = FEEDBACK_INPLACE_NONE;
    if (!s->ok || s->is_copy) {
        if (in_pass && (!rt_dirty || broke_here) && pass_written_bit) {
            if (!nobreak) act = FEEDBACK_INPLACE_BREAK_PASS;
            else if (inplace_barrier && !broke_here) act = FEEDBACK_INPLACE_BARRIER;
        }
        s->ok = true;
        s->is_copy = false;
        s->fb_dirty = false;
    }
    return act;
}

// Handles a copy-feedback read transition on `s`.
// Returns true if an existing copy snapshot can be reused without issuing vkCmdCopyImage.
// Returns false if the caller must take a fresh snapshot copy (and updates `s` to copy-valid state).
static inline bool feedback_step_copy(
    FeedbackSnapSlot *s,
    bool nosnap,
    bool has_existing) {
    if (feedback_can_reuse_copy_snap(nosnap, s->ok, s->is_copy, has_existing))
        return true;
    s->ok = true;
    s->is_copy = true;
    s->fb_dirty = false;
    return false;
}

static inline void feedback_mark_fb_dirty(FeedbackSnapSlot *s) {
    if (s->ok) s->fb_dirty = true;
}

static inline bool feedback_flush_fb_dirty(FeedbackSnapSlot *s) {
    if (!s->fb_dirty) return false;
    s->fb_dirty = false;
    bool was_ok = s->ok;
    s->ok = false;
    s->is_copy = false;
    return was_ok;
}

static inline void feedback_slot_reset(FeedbackSnapSlot *s) {
    s->ok = false;
    s->is_copy = false;
    s->fb_dirty = false;
}
