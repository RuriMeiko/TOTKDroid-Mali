#pragma once
// TOTK 1.4.3: keeps a text's blurred shadow (fs 7234786660b77508, its matrix in cb3 f[8..23]) with its text (cb3 f[0..15]).
//
// The game draws each shadow right before its text: 1144 of 1144 shadows in Find X8 pane logs (HUD, map, Scope: 12 runs)
// were followed directly by a text draw, always from one of the two shaders in ui_text_shadow_fs, and every
// shadow's constants were 0x100 bytes. cbuf_info moves the two apart from each other, though: the shadow by its centre
// (f[11], f[15]), the text by its origin (f[3], f[7]). A label with one on each side of a HUD limit (widescreen.c
// HUD_TOP_X / HUD_TOP_Y, the 200 units of widescreen_hud_shift_143) had only one of the two moved.
//
// So a shadow's transient constants are remembered (moved or not: ui_text_shadow_record), and the text drawn after it, in
// the same command buffer, gives it its own displacement (ui_text_shadow_reconcile). Only writes to the transient memory
// (write-combined): the original values are kept here.
//   text_x(px)   = (f0*px + f3) / g + dx
//   shadow_x(qx) = (f8*qx + f11) / g + dx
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
    return size == 0x100 && f[8] > 0 && f[9] == 0 && f[10] == 0 && f[12] == 0 && f[13] > 0 && f[14] == 0 &&
           f[20] == 0 && f[21] == 0 && f[22] == 0 && f[23] == 1.0f;
}

// The text shaders a shadow is drawn for. Other draws taking the text branch (aa23c00593bd3652, 541c3f6c644a6d2a, ...)
// never followed a shadow, and must not take one.
static inline bool ui_text_shadow_fs(uint64_t fs_hash) {
    return fs_hash == 0xa8f8133c589f63d1ull || fs_hash == 0x71e00f0f7ae905c2ull;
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

// Gives the nearest shadow still without a text this text's displacement (orig_f3/orig_f7 -> final_m3/final_m7, narrowed
// by g_text), and only that one: with shadow A, shadow B, text A, text B, text A must leave B's shadow alone. Shadows at
// the same place (a shadow drawn in more than one pass) go together. Returns the number of shadow draws taken.
static inline int ui_text_shadow_reconcile(UiTextShadowRing *r, uint64_t frame, uint64_t pending_seq,
                                           uint64_t draw_seq, float orig_f3, float orig_f7,
                                           float final_m3, float final_m7, float g_text) {
    if (!r) return 0;
    float gt = g_text > 1.001f ? g_text : 1.0f;
    float tx = orig_f3 * 960.0f, ty = orig_f7 * 540.0f;
    float dx_ndc = final_m3 - (orig_f3 / gt);
    float dy_ndc = final_m7 - orig_f7;
    UiTextShadowSlot *hit[UI_TEXT_SHADOW_RING], *best = NULL;
    int nhit = 0, patched = 0;
    float best_d = 0;
    for (uint32_t k = 1; k <= UI_TEXT_SHADOW_RING; k++) {  // (the last one drawn first: it wins a tie)
        UiTextShadowSlot *s = &r->slots[(r->next - k) & (UI_TEXT_SHADOW_RING - 1u)];
        if (!s->m_ptr || s->matched) continue;
        if (s->frame != frame || s->pending_seq != pending_seq) continue;
        if (draw_seq < s->draw_seq || draw_seq - s->draw_seq > 6u) continue;
        float ex = fabsf(tx - s->cx), ey = fabsf(ty - s->cy);
        if (ex > s->span_x + 128.0f || ey > s->span_y + 96.0f) continue;
        hit[nhit++] = s;
        if (!best || ex * ex + ey * ey < best_d) best = s, best_d = ex * ex + ey * ey;
    }
    for (int i = 0; i < nhit; i++) {
        UiTextShadowSlot *s = hit[i];
        if (fabsf(s->cx - best->cx) > 1.0f || fabsf(s->cy - best->cy) > 1.0f) continue;
        float want_m11 = s->orig_f11 / s->g + dx_ndc;
        float want_m15 = s->orig_f15 + dy_ndc;
        if (fabsf(want_m11 - s->applied_m11) > 1e-5f) s->m_ptr[11] = s->applied_m11 = want_m11;
        if (fabsf(want_m15 - s->applied_m15) > 1e-5f) s->m_ptr[15] = s->applied_m15 = want_m15;
        s->matched = true;
        patched++;
    }
    return patched;
}
