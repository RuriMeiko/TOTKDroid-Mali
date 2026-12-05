// Host regression test for Weapon Menu Link 7-color rainbow speckle fix (v90c/v90d):
//   - Per-slot self-feedback policy (multi-RT, normalized-UV offsets without uses_rscale, unrelated rscale slot)
//   - Production bidirectional snapshot state machine (in-place -> copy, copy -> in-place -> copy, barrier, reset)
//   - Positive-control VS + FS 1:1 proof & fragment offset rejection (analyze_1to1_gbuf_slots + analyze_frag_1to1_slots)
//   - .smeta VS-identity isolation (prevents VS1 1:1 proof leaking onto UV-shifting VS2 with same vs_out_mask)
//   - Per-job urgency & head promotion in job_queue.h (no global admission-gate bypass for unrelated background jobs)
// Compile & run:
//   cc -std=c11 -O1 -g -Wall -Wextra -pthread -fsanitize=address,undefined -Iruntime/nvn/vulkan tools/test_menu_link_speckles.c -o /tmp/test_menu_link_speckles && /tmp/test_menu_link_speckles
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "nvn/vulkan/fb_fetch_analyze.h"
#include "nvn/vulkan/feedback_policy.h"
#include "nvn/vulkan/job_queue.h"
#include "nvn/vulkan/render_policy.h"
#include "nvn/vulkan/shader_meta_cache.h"

static int g_checks = 0;

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        g_checks++;                                                                      \
        if (!(cond)) {                                                                   \
            fprintf(stderr, "FAIL at %s:%d: %s\n", __FILE__, __LINE__, #cond);           \
            return 1;                                                                    \
        }                                                                                \
    } while (0)

static int test_feedback_policy_cases(void) {
    // Default (out_only_enabled=false): copies ncolor=1 && uses_rscale (Pass 159 + multi-draw Sky/Chasm snapshot reuse)
    CHECK(feedback_needs_copy_for_self_write(true, false, false, true, false, 1, true, 1920, 1080, true) == true);
    CHECK(feedback_needs_copy_for_self_write(true, false, false, true, false, 1, true, 1920, 1080, false) == true);
    CHECK(feedback_needs_copy_for_self_write(true, false, false, true, false, 1, true, 1600, 896, false) == true);
    CHECK(feedback_needs_copy_for_self_write(true, false, false, true, false, 1, true, 400, 224, false) == true);

    // Overworld G-buffer (ncolor=6) / multi-RT (ncolor=2) / non-rscale self-write: default stays IN-PLACE (0 fbcopy!)
    CHECK(feedback_needs_copy_for_self_write(true, false, false, true, false, 6, true, 1920, 1080, true) == false);
    CHECK(feedback_needs_copy_for_self_write(true, false, false, true, false, 2, true, 1920, 1080, true) == false);
    CHECK(feedback_needs_copy_for_self_write(true, false, false, true, false, 1, false, 1920, 1080, true) == false);

    // Opt-in LARECOMP_FEEDBACK_OUT_ONLY=1 (out_only_enabled=true): restricts copy to full-output targets only
    CHECK(feedback_needs_copy_for_self_write(true, false, true, true, false, 1, true, 1920, 1080, true) == true);
    CHECK(feedback_needs_copy_for_self_write(true, false, true, true, false, 1, true, 1920, 1080, false) == true);
    CHECK(feedback_needs_copy_for_self_write(true, false, true, true, false, 1, true, 1280, 720, true) == true);
    CHECK(feedback_needs_copy_for_self_write(true, false, true, true, false, 1, true, 1600, 896, false) == false);
    CHECK(feedback_needs_copy_for_self_write(true, false, true, true, false, 1, true, 800, 448, false) == false);
    CHECK(feedback_needs_copy_for_self_write(true, false, true, true, false, 1, true, 960, 540, true) == false);
    CHECK(feedback_needs_copy_for_self_write(true, false, true, true, false, 1, true, 64, 64, false) == false);

    // Opt-in LARECOMP_FEEDBACK_SELF_ALL_COPY=1: copies any self-written color attachment without hardware fb_fetch
    CHECK(feedback_needs_copy_for_self_write(true, true, true, true, false, 6, false, 1600, 896, false) == true);
    CHECK(feedback_needs_copy_for_self_write(true, true, false, true, false, 1, false, 1600, 896, false) == true);

    // Hardware framebuffer fetch (subpassLoad + ROAA) -> SAFE without copy even with SELF_ALL_COPY=1
    CHECK(feedback_needs_copy_for_self_write(true, true, false, true, true, 1, true, 1920, 1080, true) == false);

    // Read-only attachment (not written by this draw) -> SAFE without copy
    CHECK(feedback_needs_copy_for_self_write(true, true, false, false, false, 1, true, 1920, 1080, true) == false);

    // Kill-switch LARECOMP_FEEDBACK_SELF_RSCALE_COPY=0 -> disabled
    CHECK(feedback_needs_copy_for_self_write(false, true, false, true, false, 1, true, 1920, 1080, true) == false);
    return 0;
}

static int test_v91_render_policy_cases(void) {
    // 1. Fullscreen / deferred-lighting / sky / composite draws MUST compile synchronously (prevent dive black flashes)
    CHECK(draw_is_fullscreen_sync_keep(true, false, 1, 1600, 896, 3, 1) == true);
    CHECK(draw_is_fullscreen_sync_keep(true, false, 1, 1600, 896, 4, 1) == true);
    CHECK(draw_is_fullscreen_sync_keep(true, false, 1, 400, 224, 6, 1) == true);
    CHECK(draw_is_fullscreen_sync_keep(true, true, 1, 1920, 1080, 120, 1) == true);
    // Normal 3D meshes / instanced draws / small sub-400x224 targets / depth-only passes stay async
    CHECK(draw_is_fullscreen_sync_keep(true, false, 1, 1600, 896, 24, 1) == false);
    CHECK(draw_is_fullscreen_sync_keep(true, false, 1, 1600, 896, 6, 4) == false);
    CHECK(draw_is_fullscreen_sync_keep(true, false, 1, 256, 256, 3, 1) == false);
    CHECK(draw_is_fullscreen_sync_keep(true, false, 0, 1600, 896, 3, 1) == false);
    CHECK(draw_is_fullscreen_sync_keep(false, true, 1, 1920, 1080, 3, 1) == false);

    // 2. Chasm world-activity tracking: 91 draws + 30 dispatches stays in world; 0-dispatch menu does NOT
    CHECK(world_activity_reached(91, 30) == true);
    CHECK(world_activity_reached(32, 1) == true);
    CHECK(world_activity_reached(31, 30) == false);
    CHECK(world_activity_reached(660, 0) == false);

    // 3. Periodic pipeline cache flush throttle: defer mid-flight (<300s or <=4 MiB), allow on menu/title
    CHECK(pcache_periodic_should_save(true, 60000, 70u << 20, 68u << 20) == false);
    CHECK(pcache_periodic_should_save(true, 300000, (68u << 20) + (2u << 20), 68u << 20) == false);
    CHECK(pcache_periodic_should_save(true, 300000, (68u << 20) + (5u << 20), 68u << 20) == true);
    CHECK(pcache_periodic_should_save(false, 29999, (68u << 20) + (1u << 20), 68u << 20) == false);
    CHECK(pcache_periodic_should_save(false, 30000, (68u << 20) + (1u << 20), 68u << 20) == true);
    CHECK(pcache_periodic_should_save(false, 30000, (68u << 20) + (128u << 10), 68u << 20) == false);
    CHECK(pcache_periodic_should_save(false, 30000, 128u << 10, 0) == true);
    return 0;
}

static uint32_t sim_draw_writes(uint32_t fs_out_mask, uint32_t channel_mask, int ncolor,
                                bool has_depth, uint8_t ds0, uint8_t ds1, uint8_t ds3,
                                uint32_t sm0, uint32_t sm1, bool stencil_non_keep) {
    uint32_t w = 0;
    for (int i = 0; i < ncolor; i++)
        if (((fs_out_mask >> (i * 4)) & 0xFu) && ((channel_mask >> (i * 4)) & 0xFu)) w |= 1u << i;
    if (has_depth && ((ds0 && ds1) || (ds3 && stencil_non_keep && ((sm0 | sm1) & 0xFFu)))) w |= 1u << 8;
    return w;
}

static int test_draw_writes_bitwise_mask_and_stencil(void) {
    // Gate 1d: Matches pipeline cba[i].colorWriteMask (FS outputs R + G channel enabled -> pipeline writes G -> bit 0 set!)
    CHECK(sim_draw_writes(0x1u, 0x2u, 1, false, 0, 0, 0, 0, 0, false) == 1u);
    // FS outputs nothing for RT0 -> bit 0 clear even if channel mask is 0xF
    CHECK(sim_draw_writes(0x0u, 0xFu, 1, false, 0, 0, 0, 0, 0, false) == 0u);
    // Stencil test with ALL ops KEEP and nonzero write mask -> MUST NOT mark bit 8 (avoids spurious overworld copies!)
    CHECK(sim_draw_writes(0u, 0u, 0, true, 1, 0, 1, 0xFFu, 0u, false) == 0u);
    // Stencil test with non-KEEP op and nonzero write mask -> bit 8 MUST be set!
    CHECK(sim_draw_writes(0u, 0u, 0, true, 0, 0, 1, 0xFFu, 0u, true) == (1u << 8));
    // Stencil enabled with zero mask and depth write disabled -> bit 8 clear!
    CHECK(sim_draw_writes(0u, 0u, 0, true, 1, 0, 1, 0u, 0u, true) == 0u);
    return 0;
}

static int test_bidirectional_snapshot_state_machine(void) {
    FeedbackSnapSlot s = {0};

    // --- Sequence A: In-place draw (Pass 158) -> Copy draw (Pass 159) -> Copy draw 2 -> Barrier -> Copy draw 3 ---
    // Pass 158: in-place feedback while already in a pass that wrote target -> breaks pass, marks ok=true, is_copy=false
    FeedbackInplaceAction act = feedback_step_inplace(&s, /*in_pass=*/true, /*rt_dirty=*/false,
                                                      /*broke_here=*/false, /*pass_written=*/true,
                                                      /*nobreak=*/false, /*inplace_barrier=*/false);
    CHECK(act == FEEDBACK_INPLACE_BREAK_PASS);
    CHECK(s.ok && !s.is_copy && !s.fb_dirty);
    feedback_mark_fb_dirty(&s);
    CHECK(s.fb_dirty);

    // Second unbarriered in-place draw in same batch: shares pass (no extra break)
    act = feedback_step_inplace(&s, true, false, false, true, false, false);
    CHECK(act == FEEDBACK_INPLACE_NONE);
    CHECK(s.ok && !s.is_copy);

    // Pass 159 (Copy draw): even if an older snapshot image exists, MUST NOT reuse in-place marker!
    bool reused = feedback_step_copy(&s, /*nosnap=*/false, /*has_existing=*/true);
    CHECK(!reused);
    CHECK(s.ok && s.is_copy && !s.fb_dirty);
    feedback_mark_fb_dirty(&s);

    // Second unbarriered copy draw in same feedback batch: intentionally shares draw 1's snapshot copy!
    reused = feedback_step_copy(&s, /*nosnap=*/false, /*has_existing=*/true);
    CHECK(reused);
    CHECK(s.ok && s.is_copy && s.fb_dirty);

    // CMD_BARRIER flushes fb_dirty -> clears ok & is_copy so next copy draw takes a fresh copy
    CHECK(feedback_flush_fb_dirty(&s) == true);
    CHECK(!s.ok && !s.is_copy && !s.fb_dirty);
    reused = feedback_step_copy(&s, false, true);
    CHECK(!reused);
    CHECK(s.ok && s.is_copy);

    // --- Sequence B (Gate 1 P1-4 regression): Copy draw 1 -> In-place draw 2 -> Copy draw 3 WITHOUT barrier ---
    feedback_slot_reset(&s);
    // Draw 1 (Copy): creates fresh snapshot copy, then writes target (pass_written becomes true, fb_dirty=true)
    CHECK(feedback_step_copy(&s, false, false) == false);
    CHECK(s.ok && s.is_copy && !s.fb_dirty);
    feedback_mark_fb_dirty(&s);
    CHECK(s.fb_dirty);

    // Draw 2 (In-place) WITHOUT intervening barrier: MUST NOT skip init!
    // Must break pass so Draw 2 sees Draw 1's writes, AND must transition is_copy -> false!
    act = feedback_step_inplace(&s, /*in_pass=*/true, /*rt_dirty=*/false, /*broke_here=*/false,
                                /*pass_written=*/true, /*nobreak=*/false, /*inplace_barrier=*/false);
    CHECK(act == FEEDBACK_INPLACE_BREAK_PASS);
    CHECK(s.ok && !s.is_copy && !s.fb_dirty);
    feedback_mark_fb_dirty(&s);

    // Draw 3 (Copy) WITHOUT intervening barrier: MUST NOT reuse Draw 1's stale copy!
    reused = feedback_step_copy(&s, /*nosnap=*/false, /*has_existing=*/true);
    CHECK(!reused);
    CHECK(s.ok && s.is_copy && !s.fb_dirty);

    // --- Sequence C: nobreak + inplace_barrier mode on Copy -> In-place transition ---
    act = feedback_step_inplace(&s, true, false, false, true, /*nobreak=*/true, /*inplace_barrier=*/true);
    CHECK(act == FEEDBACK_INPLACE_BARRIER);
    CHECK(s.ok && !s.is_copy);

    // --- Sequence D: vk_exec_reset clears all slot fields ---
    feedback_slot_reset(&s);
    CHECK(!s.ok && !s.is_copy && !s.fb_dirty);
    return 0;
}

static int test_1to1_prover_positive_and_negative_controls(void) {
    // Positive-control vertex shader that strictly satisfies analyze_1to1_gbuf_slots() VS proof:
    //   gl_Position = (r0, r1, r2, r3)
    //   v0.w = r3, v0.x = (r3 + r0) * 0.5, v0.y = (r3 - r1) * 0.5
    static const char *k_vs_valid_1to1 =
        "void main() {\n"
        "  gl_Position[0] = uintBitsToFloat(r0);\n"
        "  gl_Position[1] = uintBitsToFloat(r1);\n"
        "  gl_Position[2] = uintBitsToFloat(r2);\n"
        "  gl_Position[3] = uintBitsToFloat(r3);\n"
        "  r4 = floatBitsToUint((uintBitsToFloat(r3) + uintBitsToFloat(r0)));\n"
        "  r5 = floatBitsToUint((uintBitsToFloat(r4) * uintBitsToFloat(0x3f000000u)));\n"
        "  r6 = floatBitsToUint((uintBitsToFloat(r3) + (-uintBitsToFloat(r1))));\n"
        "  r7 = floatBitsToUint((uintBitsToFloat(r6) * uintBitsToFloat(0x3f000000u)));\n"
        "  v0[0] = uintBitsToFloat(r5);\n"
        "  v0[1] = uintBitsToFloat(r7);\n"
        "  v0[3] = uintBitsToFloat(r3);\n"
        "}\n";

    // Positive-control FS: reads t0 with exact 1:1 (v0.x / v0.w, v0.y / v0.w)
    static const char *k_fs_exact_1to1 =
        "void main() {\n"
        "  r1 = as_u(v0[0]);\n"
        "  r2 = as_u(v0[1]);\n"
        "  r3 = as_u(v0[3]);\n"
        "  r4 = floatBitsToUint((1.0f / uintBitsToFloat(r3)));\n"
        "  r10 = floatBitsToUint((uintBitsToFloat(r1) * uintBitsToFloat(r4)));\n"
        "  r11 = floatBitsToUint((uintBitsToFloat(r2) * uintBitsToFloat(r4)));\n"
        "  { vec4 t = texture(t0, vec2(uintBitsToFloat(r10), uintBitsToFloat(r11))); }\n"
        "}\n";

    // Negative control 1 (EXACT same positive-control VS!): adding FXAA AOFFI neighbor offset on t0
    // exercises the FRAGMENT analyzer (not early VS exit!) and MUST reject t0.
    static const char *k_fs_fxaa_aoffi =
        "void main() {\n"
        "  r1 = as_u(v0[0]);\n"
        "  r2 = as_u(v0[1]);\n"
        "  r3 = as_u(v0[3]);\n"
        "  r4 = floatBitsToUint((1.0f / uintBitsToFloat(r3)));\n"
        "  r10 = floatBitsToUint((uintBitsToFloat(r1) * uintBitsToFloat(r4)));\n"
        "  r11 = floatBitsToUint((uintBitsToFloat(r2) * uintBitsToFloat(r4)));\n"
        "  { vec4 t = texture(t0, (vec2(uintBitsToFloat(r10), uintBitsToFloat(r11)) + vec2(ivec2(int(r20 << 28) >> 28, int(r20 << 24) >> 28)) * rscale[1].xy / vec2(tsize0(0).xy))); }\n"
        "}\n";

    // Negative control 2 (EXACT same positive-control VS!): normalized-UV offset WITHOUT uses_rscale/AOFFI!
    static const char *k_fs_norm_uv_offset =
        "void main() {\n"
        "  r1 = as_u(v0[0]);\n"
        "  r2 = as_u(v0[1]);\n"
        "  r3 = as_u(v0[3]);\n"
        "  r4 = floatBitsToUint((1.0f / uintBitsToFloat(r3)));\n"
        "  r10 = floatBitsToUint((uintBitsToFloat(r1) * uintBitsToFloat(r4)));\n"
        "  r11 = floatBitsToUint((uintBitsToFloat(r2) * uintBitsToFloat(r4)));\n"
        "  r12 = floatBitsToUint((uintBitsToFloat(r10) + uintBitsToFloat(cb1[0][0])));\n"
        "  { vec4 t = texture(t0, vec2(uintBitsToFloat(r12), uintBitsToFloat(r11))); }\n"
        "}\n";

    // Per-slot isolation: t0 is 1:1 current-pixel, unrelated t1 uses rscale[2] AOFFI -> ONLY bit 0 proven!
    static const char *k_fs_mixed_slots =
        "void main() {\n"
        "  r1 = as_u(v0[0]);\n"
        "  r2 = as_u(v0[1]);\n"
        "  r3 = as_u(v0[3]);\n"
        "  r4 = floatBitsToUint((1.0f / uintBitsToFloat(r3)));\n"
        "  r10 = floatBitsToUint((uintBitsToFloat(r1) * uintBitsToFloat(r4)));\n"
        "  r11 = floatBitsToUint((uintBitsToFloat(r2) * uintBitsToFloat(r4)));\n"
        "  { vec4 t = texture(t0, vec2(uintBitsToFloat(r10), uintBitsToFloat(r11))); }\n"
        "  { vec4 s = texture(t1, (vec2(uintBitsToFloat(r10), uintBitsToFloat(r11)) + vec2(ivec2(1, 0)) * rscale[2].xy / vec2(tsize1(0).xy))); }\n"
        "}\n";

    // Gate 1c Codex counterexample: changing X multiplier from 0.5 (0x3f000000u) to 0.25 (0x3e800000u)
    // MUST be rejected (previous sscanf without %n accepted it because both %d matched before the literal!).
    static const char *k_vs_quarter_scale =
        "void main() {\n"
        "  gl_Position[0] = uintBitsToFloat(r0);\n"
        "  gl_Position[1] = uintBitsToFloat(r1);\n"
        "  gl_Position[2] = uintBitsToFloat(r2);\n"
        "  gl_Position[3] = uintBitsToFloat(r3);\n"
        "  r4 = floatBitsToUint((uintBitsToFloat(r3) + uintBitsToFloat(r0)));\n"
        "  r5 = floatBitsToUint((uintBitsToFloat(r4) * uintBitsToFloat(0x3e800000u)));\n"
        "  r6 = floatBitsToUint((uintBitsToFloat(r3) + (-uintBitsToFloat(r1))));\n"
        "  r7 = floatBitsToUint((uintBitsToFloat(r6) * uintBitsToFloat(0x3f000000u)));\n"
        "  v0[0] = uintBitsToFloat(r5);\n"
        "  v0[1] = uintBitsToFloat(r7);\n"
        "  v0[3] = uintBitsToFloat(r3);\n"
        "}\n";

    // Nonzero textureLod MUST be rejected; 0.0f textureLod accepted.
    static const char *k_fs_lod_nonzero =
        "void main() {\n"
        "  r1 = as_u(v0[0]);\n"
        "  r2 = as_u(v0[1]);\n"
        "  r3 = as_u(v0[3]);\n"
        "  r4 = floatBitsToUint((1.0f / uintBitsToFloat(r3)));\n"
        "  r10 = floatBitsToUint((uintBitsToFloat(r1) * uintBitsToFloat(r4)));\n"
        "  r11 = floatBitsToUint((uintBitsToFloat(r2) * uintBitsToFloat(r4)));\n"
        "  { vec4 t = textureLod(t0, vec2(uintBitsToFloat(r10), uintBitsToFloat(r11)), 2.0f); }\n"
        "}\n";

    static const char *k_fs_lod_zero =
        "void main() {\n"
        "  r1 = as_u(v0[0]);\n"
        "  r2 = as_u(v0[1]);\n"
        "  r3 = as_u(v0[3]);\n"
        "  r4 = floatBitsToUint((1.0f / uintBitsToFloat(r3)));\n"
        "  r10 = floatBitsToUint((uintBitsToFloat(r1) * uintBitsToFloat(r4)));\n"
        "  r11 = floatBitsToUint((uintBitsToFloat(r2) * uintBitsToFloat(r4)));\n"
        "  { vec4 t = textureLod(t0, vec2(uintBitsToFloat(r10), uintBitsToFloat(r11)), 0.0f); }\n"
        "}\n";

    // Gate 1d Codex P1-6 counterexample 1: VS overwrites proved varying with literal 0u AFTER valid calc -> MUST reject!
    static const char *k_vs_overwrite_literal =
        "void main() {\n"
        "  gl_Position[0] = uintBitsToFloat(r0);\n"
        "  gl_Position[1] = uintBitsToFloat(r1);\n"
        "  gl_Position[2] = uintBitsToFloat(r2);\n"
        "  gl_Position[3] = uintBitsToFloat(r3);\n"
        "  r4 = floatBitsToUint((uintBitsToFloat(r3) + uintBitsToFloat(r0)));\n"
        "  r5 = floatBitsToUint((uintBitsToFloat(r4) * uintBitsToFloat(0x3f000000u)));\n"
        "  r6 = floatBitsToUint((uintBitsToFloat(r3) + (-uintBitsToFloat(r1))));\n"
        "  r7 = floatBitsToUint((uintBitsToFloat(r6) * uintBitsToFloat(0x3f000000u)));\n"
        "  v0[0] = uintBitsToFloat(r5);\n"
        "  v0[1] = uintBitsToFloat(r7);\n"
        "  v0[3] = uintBitsToFloat(r3);\n"
        "  v0[0] = uintBitsToFloat(0u);\n"
        "}\n";

    // Gate 1d Codex P1-6 counterexample 2: texelFetchOffset on proved slot -> MUST reject!
    static const char *k_fs_texel_fetch_offset =
        "void main() {\n"
        "  r1 = as_u(v0[0]);\n"
        "  r2 = as_u(v0[1]);\n"
        "  r3 = as_u(v0[3]);\n"
        "  r4 = floatBitsToUint((1.0f / uintBitsToFloat(r3)));\n"
        "  r10 = floatBitsToUint((uintBitsToFloat(r1) * uintBitsToFloat(r4)));\n"
        "  r11 = floatBitsToUint((uintBitsToFloat(r2) * uintBitsToFloat(r4)));\n"
        "  { vec4 t = texture(t0, vec2(uintBitsToFloat(r10), uintBitsToFloat(r11))); }\n"
        "  { vec4 u = texelFetchOffset(t0, ivec2(0, 0), 0, ivec2(1, 0)); }\n"
        "}\n";

    // Gate 1d Codex P1-6 counterexample 3: two texture calls on ONE line -> second call MUST reject!
    static const char *k_fs_two_calls_one_line =
        "void main() {\n"
        "  r1 = as_u(v0[0]);\n"
        "  r2 = as_u(v0[1]);\n"
        "  r3 = as_u(v0[3]);\n"
        "  r4 = floatBitsToUint((1.0f / uintBitsToFloat(r3)));\n"
        "  r10 = floatBitsToUint((uintBitsToFloat(r1) * uintBitsToFloat(r4)));\n"
        "  r11 = floatBitsToUint((uintBitsToFloat(r2) * uintBitsToFloat(r4)));\n"
        "  { vec4 t = texture(t0, vec2(uintBitsToFloat(r10), uintBitsToFloat(r11))) + textureOffset(t0, vec2(uintBitsToFloat(r10), uintBitsToFloat(r11)), ivec2(1, 0)); }\n"
        "}\n";

    // Gate 1d Codex P2-3 counterexample: reg-number overflow / >=256 / tab before '=' -> fail closed!
    static const char *k_fs_reg_overflow =
        "void main() {\n"
        "  r1 = as_u(v0[0]);\n"
        "  r2 = as_u(v0[1]);\n"
        "  r3 = as_u(v0[3]);\n"
        "  r4 = floatBitsToUint((1.0f / uintBitsToFloat(r3)));\n"
        "  r10 = floatBitsToUint((uintBitsToFloat(r1) * uintBitsToFloat(r4)));\n"
        "  r11 = floatBitsToUint((uintBitsToFloat(r2) * uintBitsToFloat(r4)));\n"
        "  r999999999999 = 0u;\n"
        "  { vec4 t = texture(t0, vec2(uintBitsToFloat(r10), uintBitsToFloat(r11))); }\n"
        "}\n";

    static const char *k_fs_tab_clobber =
        "void main() {\n"
        "  r1 = as_u(v0[0]);\n"
        "  r2 = as_u(v0[1]);\n"
        "  r3 = as_u(v0[3]);\n"
        "  r4 = floatBitsToUint((1.0f / uintBitsToFloat(r3)));\n"
        "  r10 = floatBitsToUint((uintBitsToFloat(r1) * uintBitsToFloat(r4)));\n"
        "  r11 = floatBitsToUint((uintBitsToFloat(r2) * uintBitsToFloat(r4)));\n"
        "  r10\t= 0u;\n"
        "  { vec4 t = texture(t0, vec2(uintBitsToFloat(r10), uintBitsToFloat(r11))); }\n"
        "}\n";

    // Gate 1e Codex P1-6 + P2-3 counterexamples:
    //   1) flat / noperspective varyings MUST be rejected!
    static const char *k_fs_flat_varying =
        "layout(location = 0) flat in vec4 v0;\n"
        "void main() {\n"
        "  r1 = as_u(v0[0]);\n"
        "  r2 = as_u(v0[1]);\n"
        "  r3 = as_u(v0[3]);\n"
        "  r4 = floatBitsToUint((1.0f / uintBitsToFloat(r3)));\n"
        "  r10 = floatBitsToUint((uintBitsToFloat(r1) * uintBitsToFloat(r4)));\n"
        "  r11 = floatBitsToUint((uintBitsToFloat(r2) * uintBitsToFloat(r4)));\n"
        "  { vec4 t = texture(t0, vec2(uintBitsToFloat(r10), uintBitsToFloat(r11))); }\n"
        "}\n";
    static const char *k_fs_nopersp_varying =
        "layout(location = 0) noperspective in vec4 v0;\n"
        "void main() {\n"
        "  r1 = as_u(v0[0]);\n"
        "  r2 = as_u(v0[1]);\n"
        "  r3 = as_u(v0[3]);\n"
        "  r4 = floatBitsToUint((1.0f / uintBitsToFloat(r3)));\n"
        "  r10 = floatBitsToUint((uintBitsToFloat(r1) * uintBitsToFloat(r4)));\n"
        "  r11 = floatBitsToUint((uintBitsToFloat(r2) * uintBitsToFloat(r4)));\n"
        "  { vec4 t = texture(t0, vec2(uintBitsToFloat(r10), uintBitsToFloat(r11))); }\n"
        "}\n";
    //   2) Same-line coord overwrite BEFORE texture() MUST reject, while post-texture store MUST still pass!
    static const char *k_fs_sameline_pre_clobber =
        "void main() {\n"
        "  r1 = as_u(v0[0]);\n"
        "  r2 = as_u(v0[1]);\n"
        "  r3 = as_u(v0[3]);\n"
        "  r4 = floatBitsToUint((1.0f / uintBitsToFloat(r3)));\n"
        "  r10 = floatBitsToUint((uintBitsToFloat(r1) * uintBitsToFloat(r4)));\n"
        "  r11 = floatBitsToUint((uintBitsToFloat(r2) * uintBitsToFloat(r4)));\n"
        "  { r10 = 0u; vec4 t = texture(t0, vec2(uintBitsToFloat(r10), uintBitsToFloat(r11))); }\n"
        "}\n";
    static const char *k_fs_sameline_post_store =
        "void main() {\n"
        "  r1 = as_u(v0[0]);\n"
        "  r2 = as_u(v0[1]);\n"
        "  r3 = as_u(v0[3]);\n"
        "  r4 = floatBitsToUint((1.0f / uintBitsToFloat(r3)));\n"
        "  r10 = floatBitsToUint((uintBitsToFloat(r1) * uintBitsToFloat(r4)));\n"
        "  r11 = floatBitsToUint((uintBitsToFloat(r2) * uintBitsToFloat(r4)));\n"
        "  { vec4 t = texture(t0, vec2(uintBitsToFloat(r10), uintBitsToFloat(r11))); r10 = floatBitsToUint(t.x); }\n"
        "}\n";
    //   3) Oversized decimal sampler token (e.g. t4294967296 wraps to 0 under %d!) MUST fail closed!
    static const char *k_fs_sampler_overflow =
        "void main() {\n"
        "  r1 = as_u(v0[0]);\n"
        "  r2 = as_u(v0[1]);\n"
        "  r3 = as_u(v0[3]);\n"
        "  r4 = floatBitsToUint((1.0f / uintBitsToFloat(r3)));\n"
        "  r10 = floatBitsToUint((uintBitsToFloat(r1) * uintBitsToFloat(r4)));\n"
        "  r11 = floatBitsToUint((uintBitsToFloat(r2) * uintBitsToFloat(r4)));\n"
        "  { vec4 t = texture(t4294967296, vec2(uintBitsToFloat(r10), uintBitsToFloat(r11))); }\n"
        "}\n";

    // Gate 1f Codex P2-3 counterexample: max_val=3 with digit '4'..'9' underflowed (max_val - d)!
    // Must reject cleanly without OOB write into pos_v[4] under ASan/UBSan!
    {
        const char *s4 = "4", *s9 = "9", *s3 = "3", *s30 = "30", *s0 = "0";
        int out = -1;
        CHECK(fb_parse_u32_bound(&s4, 3u, &out) == false);
        CHECK(fb_parse_u32_bound(&s9, 3u, &out) == false);
        CHECK(fb_parse_u32_bound(&s30, 3u, &out) == false);
        CHECK(fb_parse_u32_bound(&s3, 3u, &out) == true && out == 3);
        CHECK(fb_parse_u32_bound(&s0, 3u, &out) == true && out == 0);
    }
    static const char *k_vs_oob_pos_comp =
        "void main() {\n"
        "  gl_Position[0] = uintBitsToFloat(r0);\n"
        "  gl_Position[1] = uintBitsToFloat(r1);\n"
        "  gl_Position[2] = uintBitsToFloat(r2);\n"
        "  gl_Position[3] = uintBitsToFloat(r3);\n"
        "  gl_Position[9] = uintBitsToFloat(r0);\n"
        "  r4 = floatBitsToUint((uintBitsToFloat(r3) + uintBitsToFloat(r0)));\n"
        "  r5 = floatBitsToUint((uintBitsToFloat(r4) * uintBitsToFloat(0x3f000000u)));\n"
        "  r6 = floatBitsToUint((uintBitsToFloat(r3) + (-uintBitsToFloat(r1))));\n"
        "  r7 = floatBitsToUint((uintBitsToFloat(r6) * uintBitsToFloat(0x3f000000u)));\n"
        "  v0[0] = uintBitsToFloat(r5);\n"
        "  v0[1] = uintBitsToFloat(r7);\n"
        "  v0[3] = uintBitsToFloat(r3);\n"
        "}\n";

    CHECK(analyze_1to1_gbuf_slots(k_vs_valid_1to1, k_fs_exact_1to1, false, false) == (1u << 0));
    CHECK(analyze_1to1_gbuf_slots(k_vs_oob_pos_comp, k_fs_exact_1to1, false, false) == (1u << 0));  // safe no-op, zero OOB write!
    CHECK(analyze_1to1_gbuf_slots(k_vs_quarter_scale, k_fs_exact_1to1, false, false) == 0u);
    CHECK(analyze_1to1_gbuf_slots(k_vs_overwrite_literal, k_fs_exact_1to1, false, false) == 0u);
    CHECK(analyze_1to1_gbuf_slots(k_vs_valid_1to1, k_fs_lod_nonzero, false, false) == 0u);
    CHECK(analyze_1to1_gbuf_slots(k_vs_valid_1to1, k_fs_lod_zero, false, false) == (1u << 0));
    CHECK(analyze_1to1_gbuf_slots(k_vs_valid_1to1, k_fs_fxaa_aoffi, false, false) == 0u);
    CHECK(analyze_1to1_gbuf_slots(k_vs_valid_1to1, k_fs_norm_uv_offset, false, false) == 0u);
    CHECK(analyze_1to1_gbuf_slots(k_vs_valid_1to1, k_fs_mixed_slots, false, false) == (1u << 0));
    CHECK(analyze_1to1_gbuf_slots(k_vs_valid_1to1, k_fs_texel_fetch_offset, false, false) == 0u);
    CHECK(analyze_1to1_gbuf_slots(k_vs_valid_1to1, k_fs_two_calls_one_line, false, false) == 0u);
    CHECK(analyze_1to1_gbuf_slots(k_vs_valid_1to1, k_fs_reg_overflow, false, false) == 0u);
    CHECK(analyze_1to1_gbuf_slots(k_vs_valid_1to1, k_fs_tab_clobber, false, false) == 0u);
    CHECK(analyze_1to1_gbuf_slots(k_vs_valid_1to1, k_fs_flat_varying, false, false) == 0u);
    CHECK(analyze_1to1_gbuf_slots(k_vs_valid_1to1, k_fs_nopersp_varying, false, false) == 0u);
    CHECK(analyze_1to1_gbuf_slots(k_vs_valid_1to1, k_fs_sameline_pre_clobber, false, false) == 0u);
    CHECK(analyze_1to1_gbuf_slots(k_vs_valid_1to1, k_fs_sameline_post_store, false, false) == (1u << 0));
    CHECK(analyze_1to1_gbuf_slots(k_vs_valid_1to1, k_fs_sampler_overflow, false, false) == 0u);
    return 0;
}

static int test_smeta_vs_identity_isolation(void) {
    const char *tmpdir = getenv("TMPDIR");
    if (!tmpdir || !*tmpdir) tmpdir = "/tmp";
    char tmpl[256];
    int tn = snprintf(tmpl, sizeof tmpl, "%s/totk_smeta_test_XXXXXX", tmpdir);
    CHECK(tn > 0 && (size_t)tn < sizeof tmpl);
    char *dir = mkdtemp(tmpl);
    CHECK(dir != NULL);

    ShaderInfo si;
    memset(&si, 0, sizeof si);
    si.stage = STAGE_FRAGMENT;
    si.ntex = 2;
    si.fb_fetch_cand_mask = 1u << 0;  // proven with VS1

    uint64_t fs_h1 = 0x1122334455667788ull, fs_h2 = 0x8877665544332211ull;
    uint64_t fs_zero_h1 = 0x2233445566778899ull, fs_zero_h2 = 0x9988776655443322ull;
    uint64_t vs1_h1 = 0xAAAAAAAAAAAAAAAAull, vs1_h2 = 0xBBBBBBBBBBBBBBBBull;
    uint64_t vs2_h1 = 0xCCCCCCCCCCCCCCCCull, vs2_h2 = 0xDDDDDDDDDDDDDDDDull;

    CHECK(mw_meta_store(dir, fs_h1, fs_h2, STAGE_FRAGMENT, &si, 0xCAFEBABEull, 128, false, 1, vs1_h1, vs1_h2));

    uint64_t spv_h = 0;
    size_t spv_nw = 0;
    uint8_t gather = 0;
    bool vs_mismatch = false;

    // 1. Same VS1 -> restores fb_fetch_cand_mask (VS1+FS) and sets vs_mismatch = false
    ShaderInfo *loaded_same = mw_meta_load_ex(dir, fs_h1, fs_h2, STAGE_FRAGMENT, &spv_h, &spv_nw, NULL, &gather,
                                              vs1_h1, vs1_h2, &vs_mismatch);
    CHECK(loaded_same != NULL);
    CHECK(loaded_same->fb_fetch_cand_mask == (1u << 0));
    CHECK(vs_mismatch == false);
    free(loaded_same);

    // 2. Different VS2 (e.g. UV-shifting VS sharing same vs_out_mask!) -> clears mask & flags vs_mismatch=true
    ShaderInfo *loaded_diff = mw_meta_load_ex(dir, fs_h1, fs_h2, STAGE_FRAGMENT, &spv_h, &spv_nw, NULL, &gather,
                                              vs2_h1, vs2_h2, &vs_mismatch);
    CHECK(loaded_diff != NULL);
    CHECK(loaded_diff->fb_fetch_cand_mask == 0u);
    CHECK(vs_mismatch == true);
    free(loaded_diff);

    // 3. Missing VS identity (0, 0) -> conservatively clears fb_fetch_cand_mask & flags vs_mismatch=true
    ShaderInfo *loaded_zero = mw_meta_load_ex(dir, fs_h1, fs_h2, STAGE_FRAGMENT, &spv_h, &spv_nw, NULL, &gather,
                                              0, 0, &vs_mismatch);
    CHECK(loaded_zero != NULL);
    CHECK(loaded_zero->fb_fetch_cand_mask == 0u);
    CHECK(vs_mismatch == true);
    free(loaded_zero);

    // 4. Gate 1d P2-2: Cached NEGATIVE proof (cand_mask=0 with VS2) paired with valid VS1 MUST flag vs_mismatch=true!
    si.fb_fetch_cand_mask = 0;
    CHECK(mw_meta_store(dir, fs_zero_h1, fs_zero_h2, STAGE_FRAGMENT, &si, 0xDEADBEEFull, 128, false, 1, vs2_h1, vs2_h2));
    ShaderInfo *loaded_neg_same = mw_meta_load_ex(dir, fs_zero_h1, fs_zero_h2, STAGE_FRAGMENT, &spv_h, &spv_nw, NULL, &gather,
                                                  vs2_h1, vs2_h2, &vs_mismatch);
    CHECK(loaded_neg_same != NULL && vs_mismatch == false);
    free(loaded_neg_same);
    ShaderInfo *loaded_neg_diff = mw_meta_load_ex(dir, fs_zero_h1, fs_zero_h2, STAGE_FRAGMENT, &spv_h, &spv_nw, NULL, &gather,
                                                  vs1_h1, vs1_h2, &vs_mismatch);
    CHECK(loaded_neg_diff != NULL && vs_mismatch == true);
    free(loaded_neg_diff);

    char path[512];
    snprintf(path, sizeof path, "%s/%016llx.smeta", dir, (unsigned long long)fs_h1);
    unlink(path);
    snprintf(path, sizeof path, "%s/%016llx.smeta", dir, (unsigned long long)fs_zero_h1);
    unlink(path);
    rmdir(dir);
    return 0;
}

static void dummy_job_fn(void *arg) { (void)arg; }

static int test_per_job_urgency_admission(void) {
    pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
    MwJob *head = NULL, *tail = NULL;
    int bg_a = 1, urg_b = 2, bg_c = 3;

    CHECK(mw_job_push(&lk, &cv, &head, &tail, dummy_job_fn, &bg_a, false));
    CHECK(mw_job_push(&lk, &cv, &head, &tail, dummy_job_fn, &urg_b, false));
    CHECK(mw_job_push(&lk, &cv, &head, &tail, dummy_job_fn, &bg_c, false));

    // Promote ONLY urg_b: must move to head with urgent=true while bg_a and bg_c remain urgent=false!
    CHECK(mw_job_promote(&lk, &cv, &head, &tail, &urg_b) == true);
    CHECK(head != NULL && head->arg == &urg_b && head->urgent == true);
    CHECK(head->next != NULL && head->next->arg == &bg_a && head->next->urgent == false);
    CHECK(head->next->next != NULL && head->next->next->arg == &bg_c && head->next->next->urgent == false);
    CHECK(tail == head->next->next);

    // Promote bg_c to head too, then demote bg_c: MUST move past urgent urg_b so urg_b becomes head!
    CHECK(mw_job_promote(&lk, &cv, &head, &tail, &bg_c) == true);
    CHECK(head != NULL && head->arg == &bg_c && head->urgent == true);
    CHECK(head->next != NULL && head->next->arg == &urg_b && head->next->urgent == true);
    mw_job_demote(&lk, &head, &tail, &bg_c);
    CHECK(head != NULL && head->arg == &urg_b && head->urgent == true);
    CHECK(head->next != NULL && head->next->arg == &bg_c && head->next->urgent == false);

    // Demote urg_b on wait_built_budget timeout -> clears urgent=false so it no longer bypasses compile gate!
    mw_job_demote(&lk, &head, &tail, &urg_b);
    CHECK(head != NULL && head->arg == &urg_b && head->urgent == false);

    // Re-promote and steal urg_b: remaining head bg_c (followed by bg_a) has urgent=false so gated workers obey g_gate_slots!
    CHECK(mw_job_promote(&lk, &cv, &head, &tail, &urg_b) == true);
    MwJob *j = mw_job_steal(&lk, &head, &tail, &urg_b);
    CHECK(j != NULL && j->arg == &urg_b && j->urgent == true);
    free(j);
    CHECK(head != NULL && head->arg == &bg_c && head->urgent == false);
    CHECK(head->next != NULL && head->next->arg == &bg_a && head->next->urgent == false);

    // Drain remaining jobs cleanly for ASan leak check
    while (head) {
        MwJob *n = head->next;
        free(head);
        head = n;
    }
    tail = NULL;
    return 0;
}

int main(void) {
    if (test_feedback_policy_cases()) return 1;
    if (test_v91_render_policy_cases()) return 1;
    if (test_draw_writes_bitwise_mask_and_stencil()) return 1;
    if (test_bidirectional_snapshot_state_machine()) return 1;
    if (test_1to1_prover_positive_and_negative_controls()) return 1;
    if (test_smeta_vs_identity_isolation()) return 1;
    if (test_per_job_urgency_admission()) return 1;
    printf("test_menu_link_speckles: PASS (%d checks)\n", g_checks);
    return 0;
}
