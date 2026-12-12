#pragma once
// Pure 20:9 widescreen & HUD-top alignment reconciler for TOTK 1.4.3 blurred text drop-shadows
// (fs 7234786660b77508, NDC transform in cb3 f[8..23]) paired with their immediately following
// crisp nn::font text draws (cb3 f[0..15]).
//
// Root cause (verified in 02_title_load.log f900 & ground89g_map/game.log f1320):
// TOTK draws each text's blurred drop-shadow quad (centered at f[11]*960, f[15]*540) immediately
// BEFORE the crisp nn::font glyphs (anchored at left/top origin f[3]*960, f[7]*540).
// Computing HUD/loading/map shifts independently from quad center vs text origin caused crisp text
// and its blurred shadow to straddle threshold boundaries (load_ui 0.25, HUD_TOP_X 430, HUD_TOP_Y -210,
// hud_inner_min 500, |y| 210, or hud_recent box), splitting blurry shadow and crisp text by +-227 px X
// or +740 px Y.
//
// Fix: Every patched 7234786660b77508 shadow records its host-mapped transient ring pointer (m_ptr),
// original unpatched f[11]/f[15], scale factor g, and layout bounding box into a 4-slot ring. When its
// paired crisp text draw executes immediately afterward in the SAME unsubmitted command buffer (same
// frame & pending_seq, draw gap <= 6, text origin inside the shadow quad bounds), it writes the crisp
// text's exact NDC translation delta (dx_ndc = final_m3 - orig_f3/g, dy_ndc = final_m7 - orig_f7)
// directly into m_ptr[11] and m_ptr[15] (write-only to WC memory, using L1-cached orig_f11/orig_f15).
// Identity:
//   text_x(px)   = (f0*px + f3)/g + dx_ndc
//   shadow_x(qx) = (f8*qx + orig_f11)/g + dx_ndc
//   -> shadow_x - text_x = (16:9 blur offset)/g uniformly across HUD, loading, map, scope, and menus!
#include <math.h>
#include <stdbool.h>
#include <stdint.h>

enum { UI_TEXT_SHADOW_RING = 4 };

typedef struct {
    uint64_t frame;
    uint64_t pending_seq;
    uint64_t draw_seq;
    float *m_ptr;          // host-mapped transient ring UBO (write-only, WC-safe)
    float orig_f11;        // original unpatched shadow X translation (NDC)
    float orig_f15;        // original unpatched shadow Y translation (NDC)
    float applied_m11;     // last written m_ptr[11] (avoids redundant WC writes)
    float applied_m15;     // last written m_ptr[15]
    float g;               // widescreen factor applied to f[8..11] (>= 1.0f)
    float cx, cy;          // shadow quad center in 1920x1080 layout units
    float span_x, span_y;  // shadow quad layout extents (|f[8]|*960, |f[13]|*540)
    bool matched;
} UiTextShadowSlot;

typedef struct {
    UiTextShadowSlot slots[UI_TEXT_SHADOW_RING];
    uint32_t next;
} UiTextShadowRing;

static inline bool ui_text_shadow_match_cbuf(uint64_t size, const float *f) {
    return size >= 0x60 && size <= 0x200 &&
           f[8] != 0.0f && f[9] == 0.0f && f[10] == 0.0f &&
           f[12] == 0.0f && f[13] != 0.0f && f[14] == 0.0f &&
           f[20] == 0.0f && f[21] == 0.0f && f[22] == 0.0f && f[23] == 1.0f;
}

static inline void ui_text_shadow_record(UiTextShadowRing *r, uint64_t frame, uint64_t pending_seq,
                                         uint64_t draw_seq, float *m_ptr, const float *orig_f,
                                         float applied_m11, float applied_m15, float g) {
    if (!r || !m_ptr || !orig_f) return;
    UiTextShadowSlot *s = &r->slots[r->next++ & (UI_TEXT_SHADOW_RING - 1u)];
    s->frame = frame;
    s->pending_seq = pending_seq;
    s->draw_seq = draw_seq;
    s->m_ptr = m_ptr;
    s->orig_f11 = orig_f[11];
    s->orig_f15 = orig_f[15];
    s->applied_m11 = applied_m11;
    s->applied_m15 = applied_m15;
    s->g = g > 1.001f ? g : 1.0f;
    s->cx = orig_f[11] * 960.0f;
    s->cy = orig_f[15] * 540.0f;
    s->span_x = fabsf(orig_f[8]) * 960.0f;
    s->span_y = fabsf(orig_f[13]) * 540.0f;
    s->matched = false;
}

// Reconcile any immediately preceding unmatched 7234786660b77508 shadow(s) with this crisp text draw's
// final NDC matrix (orig_f3/orig_f7 -> final_m3/final_m7, narrowed by g_text).
// Returns number of shadow draws reconciled.
static inline int ui_text_shadow_reconcile(UiTextShadowRing *r, uint64_t frame, uint64_t pending_seq,
                                           uint64_t draw_seq, float orig_f3, float orig_f7,
                                           float final_m3, float final_m7, float g_text) {
    if (!r) return 0;
    float gt = g_text > 1.001f ? g_text : 1.0f;
    float tx = orig_f3 * 960.0f, ty = orig_f7 * 540.0f;
    float dx_ndc = final_m3 - (orig_f3 / gt);
    float dy_ndc = final_m7 - orig_f7;
    int patched = 0;
    for (uint32_t k = 1; k <= UI_TEXT_SHADOW_RING; k++) {
        UiTextShadowSlot *s = &r->slots[(r->next - k) & (UI_TEXT_SHADOW_RING - 1u)];
        if (!s->m_ptr || s->matched) break;
        if (s->frame != frame || s->pending_seq != pending_seq) continue;
        if (draw_seq < s->draw_seq || draw_seq - s->draw_seq > 6u) continue;
        if (fabsf(tx - s->cx) > s->span_x + 128.0f || fabsf(ty - s->cy) > s->span_y + 96.0f) continue;
        float want_m11 = s->orig_f11 / s->g + dx_ndc;
        float want_m15 = s->orig_f15 + dy_ndc;
        if (fabsf(want_m11 - s->applied_m11) > 1e-5f) {
            s->m_ptr[11] = want_m11;
            s->applied_m11 = want_m11;
        }
        if (fabsf(want_m15 - s->applied_m15) > 1e-5f) {
            s->m_ptr[15] = want_m15;
            s->applied_m15 = want_m15;
        }
        s->matched = true;
        patched++;
    }
    return patched;
}
