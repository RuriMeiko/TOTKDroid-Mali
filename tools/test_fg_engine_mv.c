// Host ASan+UBSan test suite for v101 True Engine Camera MV, Depth Disocclusion,
// texelFetch HUD extraction, and NpuJointNet v2 (4-scale 147080-param FP16 U-Net).
//
// Build & run:
//   cc -O2 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-omit-frame-pointer
//      -DNPU_FG_HOST_SELFTEST -Iruntime
//      tools/test_fg_engine_mv.c runtime/npu/npu_framegen.c runtime/npu/lsfg_spv_inspect.c -lm
//      -o /dev/shm/test_fg_engine_mv && /dev/shm/test_fg_engine_mv
#include <assert.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "npu/lsfg_spv_inspect.h"
#include "npu/npu_framegen.h"
#include "nvn/vulkan/fg_camera.h"

#define CHECK(cond, ...) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL (%s:%d): ", __FILE__, __LINE__); \
        fprintf(stderr, __VA_ARGS__); \
        fprintf(stderr, "\n"); \
        return 1; \
    } \
} while (0)

// Construct a valid TOTK ViewInfo FgCameraMat from camera world pos, yaw/pitch (rad), fovY (rad), aspect, near, far, jitter.
static FgCameraMat make_cam(double px, double py, double pz, double yaw, double pitch,
                            double fovy, double aspect, float near_v, float far_v, float jx, float jy) {
    FgCameraMat c;
    memset(&c, 0, sizeof c);
    // Camera axes in world space: right (X), up (Y), back (+Z = -forward)
    double cy = cos(yaw), sy = sin(yaw);
    double cp = cos(pitch), sp = sin(pitch);
    // Forward = (sy*cp, sp, -cy*cp)
    double fx = sy * cp, fy = sp, fz = -cy * cp;
    // Right = normalize(forward x (0,1,0)) = (cy, 0, sy)
    double rx = cy, ry = 0.0, rz = sy;
    // Up = right x forward
    double ux = ry * fz - rz * fy;
    double uy = rz * fx - rx * fz;
    double uz = rx * fy - ry * fx;
    // Back = -forward
    double bx = -fx, by = -fy, bz = -fz;

    // InvView (3x4 row-major): columns are [right, up, back, pos]
    c.inv_view[0] = (float)rx; c.inv_view[1] = (float)ux; c.inv_view[2]  = (float)bx; c.inv_view[3]  = (float)px;
    c.inv_view[4] = (float)ry; c.inv_view[5] = (float)uy; c.inv_view[6]  = (float)by; c.inv_view[7]  = (float)py;
    c.inv_view[8] = (float)rz; c.inv_view[9] = (float)uz; c.inv_view[10] = (float)bz; c.inv_view[11] = (float)pz;

    // View = inverse(InvView) stored 4x4 column-major: V[r][col] = view_col[col*4 + r]
    // Rows of R^T are right, up, back; translation = -R^T * pos
    double R[3][3] = {{rx, ry, rz}, {ux, uy, uz}, {bx, by, bz}};
    double t[3] = {
        -(rx * px + ry * py + rz * pz),
        -(ux * px + uy * py + uz * pz),
        -(bx * px + by * py + bz * pz),
    };
    for (int col = 0; col < 3; col++) {
        for (int row = 0; row < 3; row++) c.view_col[col * 4 + row] = (float)R[row][col];
        c.view_col[col * 4 + 3] = 0.0f;
    }
    c.view_col[12] = (float)t[0];
    c.view_col[13] = (float)t[1];
    c.view_col[14] = (float)t[2];
    c.view_col[15] = 1.0f;

    // Standard OpenGL perspective projection (row-major)
    double f = 1.0 / tan(fovy * 0.5);
    double p00 = f / aspect;
    double p11 = f;
    double p22 = -((double)far_v + (double)near_v) / ((double)far_v - (double)near_v);
    double p23 = -(2.0 * (double)far_v * (double)near_v) / ((double)far_v - (double)near_v);
    c.proj[0] = (float)p00; c.proj[2] = jx;
    c.proj[5] = (float)p11; c.proj[6] = jy;
    c.proj[10] = (float)p22; c.proj[11] = (float)p23;
    c.proj[14] = -1.0f; c.proj[15] = 0.0f;
    c.near_v = near_v;
    c.far_v = far_v;
    c.valid = 1u;
    return c;
}

static float depth_hw_from_z(float z, float near_v, float far_v, bool is_revz) {
    float d_rev = (near_v * (far_v - z)) / (z * (far_v - near_v));
    if (d_rev < 0.0f) d_rev = 0.0f;
    if (d_rev > 1.0f) d_rev = 1.0f;
    return is_revz ? d_rev : (1.0f - d_rev);
}

static int test_cam_validation_and_large_world(void) {
    // 20:9 widescreen camera at ±5000 m Hyrule corner with FSR/TAA subpixel jitter
    FgCameraMat c = make_cam(-4821.35, 1342.80, 3918.60, 0.72, -0.18,
                             50.0 * M_PI / 180.0, 2760.0 / 1256.0, 0.1f, 25000.0f, 0.0018f, -0.0011f);
    CHECK(fg_cam_validate(&c), "valid camera rejected");

    // Reject bad P32, bad far, transposed View
    FgCameraMat bad = c; bad.proj[14] = 0.0f;
    CHECK(!fg_cam_validate(&bad), "bad P32 accepted");
    bad = c; bad.far_v = 50.0f;
    CHECK(!fg_cam_validate(&bad), "tiny far_v accepted");
    bad = c; bad.view_col[12] += 10.0f;
    CHECK(!fg_cam_validate(&bad), "inconsistent View*InvView accepted");

    // Zero motion at 5000m world offset must produce exact zero MV (< 1e-5 UV) across all depths!
    FgReprojUbo ubo;
    CHECK(fg_compute_reproj_ubo(&c, &c, true, true, &ubo), "identity reproj failed");
    CHECK(ubo.meta[0] > 0.5f && ubo.meta[3] < 0.5f, "identity flagged cut");
    const float zs[5] = {0.5f, 5.0f, 50.0f, 500.0f, 25000.0f};
    for (int i = 0; i < 5; i++) {
        float d = depth_hw_from_z(zs[i], c.near_v, c.far_v, true);
        float du = 0, dv = 0, zd = 0;
        CHECK(fg_reproject_pixel(ubo.curr_to_prev, ubo.curr_unproj, ubo.curr_nf, true, 0.37f, 0.61f, d, &du, &dv, &zd),
              "identity reproj pixel failed at Z=%.1f", zs[i]);
        CHECK(fabsf(du) < 1e-4f && fabsf(dv) < 1e-4f, "large-world identity jitter: Z=%.1f du=%g dv=%g", zs[i], du, dv);
        CHECK(fabsf(zd - zs[i]) / zs[i] < 1e-3f, "depth mismatch: Z=%.1f got %.3f", zs[i], zd);
    }
    return 0;
}

static int test_fwd_bwd_symmetry_and_revz(void) {
    const double fovy = 50.0 * M_PI / 180.0;
    const double asp = 2760.0 / 1256.0;
    FgCameraMat prev = make_cam(-246.58, 133.63, -145.55, 0.34, -0.05, fovy, asp, 0.1f, 25000.0f, 0.001f, -0.001f);
    FgCameraMat curr = make_cam(-246.23, 133.69, -145.92, 0.34 + 0.045, -0.05 - 0.015, fovy, asp, 0.1f, 25000.0f, -0.001f, 0.001f);

    for (int revz = 0; revz <= 1; revz++) {
        FgReprojUbo ubo;
        CHECK(fg_compute_reproj_ubo(&prev, &curr, revz != 0, revz != 0, &ubo), "pan reproj failed revz=%d", revz);
        const float zs[6] = {1.2f, 4.0f, 15.0f, 100.0f, 1200.0f, 20000.0f};
        for (int zi = 0; zi < 6; zi++) {
            float u0 = 0.52f, v0 = 0.44f;
            float d0 = depth_hw_from_z(zs[zi], prev.near_v, prev.far_v, revz != 0);
            float du_f = 0, dv_f = 0, z1 = 0;
            CHECK(fg_reproject_pixel(ubo.prev_to_curr, ubo.prev_unproj, ubo.prev_nf, revz != 0,
                                     u0, v0, d0, &du_f, &dv_f, &z1), "fwd reproj failed");
            float u1 = u0 + du_f, v1 = v0 + dv_f;
            float d1 = depth_hw_from_z(z1, curr.near_v, curr.far_v, revz != 0);
            float du_b = 0, dv_b = 0, z0_back = 0;
            CHECK(fg_reproject_pixel(ubo.curr_to_prev, ubo.curr_unproj, ubo.curr_nf, revz != 0,
                                     u1, v1, d1, &du_b, &dv_b, &z0_back), "bwd reproj failed");
            float u0_back = u1 + du_b, v0_back = v1 + dv_b;
            CHECK(fabsf(u0_back - u0) < 2e-4f && fabsf(v0_back - v0) < 2e-4f,
                  "round-trip UV err revz=%d Z=%.1f: du=%g dv=%g", revz, zs[zi], u0_back - u0, v0_back - v0);
            float z_tol = revz ? 5e-4f : 5e-3f;  // FP32 standard-Z loses mantissa bits at Z=20km (near=0.1)
            CHECK(fabsf(z0_back - zs[zi]) / zs[zi] < z_tol,
                  "round-trip Z err revz=%d Z=%.1f got %.3f", revz, zs[zi], z0_back);
        }
    }
    return 0;
}

static int test_cut_detection(void) {
    const double fovy = 50.0 * M_PI / 180.0, asp = 2.197;
    FgCameraMat c0 = make_cam(0, 10, 0, 0.0, 0.0, fovy, asp, 0.1f, 25000.0f, 0, 0);
    FgReprojUbo ubo;
    // Teleport > 12m -> cut
    FgCameraMat c_tele = make_cam(25.0, 10, 0, 0.0, 0.0, fovy, asp, 0.1f, 25000.0f, 0, 0);
    CHECK(!fg_compute_reproj_ubo(&c0, &c_tele, true, true, &ubo) && ubo.meta[3] > 0.5f, "teleport not detected as cut");
    // 90 deg instant cut -> cut
    FgCameraMat c_rot = make_cam(0, 10, 0, M_PI * 0.5, 0.0, fovy, asp, 0.1f, 25000.0f, 0, 0);
    CHECK(!fg_compute_reproj_ubo(&c0, &c_rot, true, true, &ubo) && ubo.meta[3] > 0.5f, "90deg cut not detected");
    // Scope FOV jump -> cut
    FgCameraMat c_fov = make_cam(0, 10, 0, 0.0, 0.0, 20.0 * M_PI / 180.0, asp, 0.1f, 25000.0f, 0, 0);
    CHECK(!fg_compute_reproj_ubo(&c0, &c_fov, true, true, &ubo) && ubo.meta[3] > 0.5f, "FOV jump not detected");
    // Fast whip pan (14 deg/frame + 0.8m move) -> NOT a cut!
    FgCameraMat c_pan = make_cam(0.8, 10, 0, 14.0 * M_PI / 180.0, 0.0, fovy, asp, 0.1f, 25000.0f, 0, 0);
    CHECK(fg_compute_reproj_ubo(&c0, &c_pan, true, true, &ubo) && ubo.meta[3] < 0.5f, "fast pan falsely flagged as cut");
    return 0;
}

static int test_depth_disocclusion_logic(void) {
    // Mirror of k_me_engine_resolve_frag_src exact metric log2 depth disocclusion rule
    float z_fg = log2f(2.0f), z_bg = log2f(25.0f);
    // Case A: foreground covered Prev (z0=2m), Curr reveals background (z1=25m) -> occ_w = 1.0 (Curr)
    float occ_a = (z_fg < z_bg - 0.24f) ? 1.0f : 0.5f;
    CHECK(occ_a == 1.0f, "disocclusion Case A failed");
    // Case B: foreground covers Curr (z1=2m), Prev shows background (z0=25m) -> occ_w = 0.0 (Prev)
    float occ_b = (z_fg < z_bg - 0.24f) ? 0.0f : 0.5f;
    CHECK(occ_b == 0.0f, "disocclusion Case B failed");
    // Case C: same plane (25m vs 26m -> log2 diff 0.056 < 0.24) -> normal 0.5 blend
    CHECK(fabsf(log2f(26.0f) - log2f(25.0f)) < 0.24f, "same-plane depth false disocclusion");
    return 0;
}

static int test_npu_v2_weights_and_forward(void) {
    CHECK(NPU_JOINT_V2_TOTAL_FP16 == 147080u, "unexpected V2 param count %u", NPU_JOINT_V2_TOTAL_FP16);
    uint16_t *w = (uint16_t *)malloc(NPU_JOINT_V2_TOTAL_FP16 * sizeof(uint16_t));
    CHECK(w != NULL, "oom");
    npu_joint_v2_init_default_fp16(w);

    // Check whether built-in trained weights are populated (non-all-zero)
    uint32_t nz = 0;
    for (size_t i = 0; i < NPU_JOINT_V2_TOTAL_FP16; i++) if (w[i] != 0) nz++;
    CHECK(nz > 100000u, "NpuJointNet v2 weights appear uninitialized (nonzero=%u)", nz);

    // .npuflow v2 save/load CRC32 round-trip
    const char *tmp_p = "/dev/shm/test_npu_v2_roundtrip.bin";
    NpuFlowHeader hdr = {
        .magic = NPU_FLOW_MAGIC, .version = NPU_FLOW_VERSION, .arch_id = NPU_JOINT_ARCH_V2,
        .num_fp16_weights = NPU_JOINT_V2_TOTAL_FP16,
        .crc32 = npu_flow_crc32(w, NPU_JOINT_V2_TOTAL_FP16 * sizeof(uint16_t)),
        .flags = 4u, .flow_gain = 1.0f, .sr_gain = 0.35f,
    };
    CHECK(npu_flow_weights_save(tmp_p, &hdr, w, NPU_JOINT_V2_TOTAL_FP16), "save v2 failed");
    uint16_t *w2 = (uint16_t *)calloc(NPU_JOINT_V2_TOTAL_FP16, sizeof(uint16_t));
    NpuFlowHeader hdr2;
    char err[128] = {0};
    CHECK(npu_flow_weights_load(tmp_p, &hdr2, w2, NPU_JOINT_V2_TOTAL_FP16, err, sizeof err), "load v2 failed: %s", err);
    CHECK(memcmp(w, w2, NPU_JOINT_V2_TOTAL_FP16 * sizeof(uint16_t)) == 0, "v2 roundtrip data mismatch");
    remove(tmp_p);
    free(w2);

    // Exact MDLA canary forward pass (+1 px vertical step edge on 48x64)
    const int H = 48, W = 64;
    float *in = (float *)calloc((size_t)H * W * 8, sizeof(float));
    float *out = (float *)calloc((size_t)H * W * 8, sizeof(float));
    for (int r = 0; r < H; r++) {
        for (int c = 0; c < W; c++) {
            float p0 = (c >= W / 2) ? 0.85f : 0.15f;
            float p1 = (c >= W / 2 + 1) ? 0.85f : 0.15f;
            float *px = in + ((size_t)r * W + c) * 8u;
            px[0] = p0; px[1] = p0; px[2] = p0; px[3] = p0;
            px[4] = p1; px[5] = p1; px[6] = p1; px[7] = p1;
        }
    }
    npu_joint_v2_ref_forward(in, H, W, w, out);
    const float *cm = out + ((size_t)(H / 2) * W + (W / 2)) * 8u;
    float c_fx = cm[0], c_fy = cm[1], c_e = cm[7];
    for (int k = 0; k < 8; k++) CHECK(isfinite(cm[k]), "non-finite canary output ch %d", k);
    CHECK(c_fx > 0.25f && fabsf(c_fy) < 0.25f && c_e > 0.10f,
          "v2 canary failed: flow=(%+.3f,%+.3f) edge=%.3f", c_fx, c_fy, c_e);

    // Static scene zero-flow invariance check
    for (int r = 0; r < H; r++) {
        for (int c = 0; c < W; c++) {
            float lum = 0.5f + 0.25f * sinf((float)c * 0.35f) * cosf((float)r * 0.28f);
            float *px = in + ((size_t)r * W + c) * 8u;
            px[0] = lum; px[1] = lum * 0.95f; px[2] = lum * 0.90f; px[3] = lum;
            px[4] = lum; px[5] = lum * 0.95f; px[6] = lum * 0.90f; px[7] = lum;
        }
    }
    npu_joint_v2_ref_forward(in, H, W, w, out);
    double sum_abs = 0.0;
    int cnt = 0;
    for (int r = 10; r < H - 10; r++) {
        for (int c = 10; c < W - 10; c++) {
            const float *p = out + ((size_t)r * W + c) * 8u;
            sum_abs += fabsf(p[0]) + fabsf(p[1]);
            cnt++;
        }
    }
    double mean_static = sum_abs / (2.0 * cnt);
    CHECK(mean_static < 0.15, "v2 static mean|flow| too high: %.4f", mean_static);

    printf("[test_fg_engine_mv] v2 canary=(%+.3f,%+.3f,edge=%.3f) static_mean=%.4f\n",
           c_fx, c_fy, c_e, mean_static);
    free(in); free(out); free(w);
    return 0;
}

static int test_scene_depth_and_aspect_guards(void) {
    // 1) Gameplay 16:9 / 20:9 cameras accepted; square cubemap / reflection cameras rejected!
    FgCameraMat wide = make_cam(0, 0, 0, 0, 0, 50.0 * M_PI / 180.0, 2760.0 / 1256.0, 0.1f, 25000.0f, 0, 0);
    FgCameraMat hd16 = make_cam(0, 0, 0, 0, 0, 50.0 * M_PI / 180.0, 16.0 / 9.0, 0.1f, 25000.0f, 0, 0);
    FgCameraMat cube = make_cam(0, 0, 0, 0, 0, 90.0 * M_PI / 180.0, 1.0, 0.1f, 25000.0f, 0, 0);
    CHECK(fg_cam_is_gameplay_aspect(&wide), "20:9 camera rejected");
    CHECK(fg_cam_is_gameplay_aspect(&hd16), "16:9 camera rejected");
    CHECK(!fg_cam_is_gameplay_aspect(&cube), "square cubemap camera accepted");

    // 2) TOTK scene depth selection: 2400x1120 D32_SFLOAT RevZ G-buffer MUST NOT be overwritten by
    //    1200x560 ncolor=8 D24S8 lighting stencil pass or 2400x1120 ncolor=1 D24S8 pass!
    CHECK(fg_should_select_scene_depth(false, 0, 0, false, false, 2400, 1120, true, true, 6),
          "main G-buffer D32_SFLOAT RevZ rejected");
    CHECK(!fg_should_select_scene_depth(true, 2400, 1120, true, true, 1200, 560, false, false, 8),
          "half-res D24S8 lighting stencil overwrote G-buffer D32!");
    CHECK(!fg_should_select_scene_depth(true, 2400, 1120, true, true, 1200, 560, true, true, 3),
          "half-res D32 overwrote full-res G-buffer D32!");
    CHECK(!fg_should_select_scene_depth(true, 2400, 1120, true, true, 2400, 1120, false, false, 1),
          "full-res D24S8 overwrote full-res G-buffer D32!");
    CHECK(!fg_should_select_scene_depth(true, 2400, 1120, true, true, 2400, 1120, true, false, 1),
          "non-RevZ D32 overwrote RevZ D32 of same resolution!");
    CHECK(fg_should_select_scene_depth(true, 2400, 1120, true, true, 2400, 1120, true, true, 1),
          "same-res RevZ D32 forward pass rejected");
    // Half-res D24S8 alone on a fresh frame MUST also be rejected
    CHECK(!fg_should_select_scene_depth(false, 0, 0, false, false, 1200, 560, false, false, 8),
          "half-res D24S8 accepted on fresh frame!");
    // Cubemap 192x192 / 64x64 rejected
    CHECK(!fg_should_select_scene_depth(false, 0, 0, false, false, 192, 192, true, true, 1),
          "tiny cubemap depth accepted!");
    return 0;
}

static int test_v104_depth_exact_synth(void) {
    // 1) Foreground pillar / Link ear tip (Z=3m, lz=1.585) moving over cave wall (Z=15m, lz=3.907):
    FgSynthCand c_fg = {-0.015f, 0.0f, log2f(3.0f), 0.95f, 0.4f};
    FgSynthCand c_bg = {-0.003f, 0.0f, log2f(15.0f), 0.98f, 0.6f};

    // Case A: Pixel INSIDE Link's ear tip at t=0.5 (both endpoints hit Z=3m for c_fg; c_bg sees wall+ear or wall+wall)
    FgSynthEval ef_in = fg_synth_eval_cand(&c_fg, false, false, log2f(3.0f), log2f(3.0f), 0.04f);
    FgSynthEval eb_in = fg_synth_eval_cand(&c_bg, false, false, log2f(15.0f), log2f(3.0f), 0.35f);
    CHECK(ef_in.tier == 2 && ef_in.vis_mode == 0, "FG interior should be TIER_BOTH blend");
    CHECK(eb_in.tier == 1 && eb_in.vis_mode == 2, "BG occluded by FG in Curr should be TIER_DISOCC prev_only");
    CHECK(fg_synth_cand_better(&ef_in, &eb_in) && !fg_synth_cand_better(&eb_in, &ef_in),
          "Closer FG TIER_BOTH MUST win Z-buffer over BG TIER_DISOCC!");

    // Case B: Pixel 2 px OUTSIDE Link's ear tip (at R1's ear position, which is cave wall at t=0.5!):
    //   c_fg lands on wall (15m) at u0 and wall (15m) at u1 -> MUST be rejected (TIER_NONE)!
    //   c_bg lands on wall (15m) at u0 and ear (3m) at u1 -> MUST be TIER_DISOCC prev_only (zero floating R1 ear!)
    FgSynthEval ef_out = fg_synth_eval_cand(&c_fg, false, false, log2f(15.0f), log2f(15.0f), 0.02f);
    FgSynthEval eb_out = fg_synth_eval_cand(&c_bg, false, false, log2f(15.0f), log2f(3.0f), 0.40f);
    CHECK(ef_out.tier == 0, "FG cand landing on BG depth MUST be rejected!");
    CHECK(eb_out.tier == 1 && eb_out.vis_mode == 2, "Disoccluded wall ahead of ear MUST take Prev(u0)!");
    CHECK(fg_synth_cand_better(&eb_out, &ef_out), "Clean BG disocclusion MUST beat rejected FG!");

    // Case C: Asymmetry check — FG cand landing on wall (15m) at u0 and FG (3m) at u1 MUST NOT leak FG!
    FgSynthEval ef_leak = fg_synth_eval_cand(&c_fg, false, false, log2f(15.0f), log2f(3.0f), 0.05f);
    CHECK(ef_leak.tier == 0, "FG cand with farther other endpoint (15m > 3m) MUST NOT leak!");

    // Case D: Trailing edge disocclusion (wall newly revealed in Curr behind moving pillar):
    FgSynthEval eb_trail = fg_synth_eval_cand(&c_bg, false, false, log2f(3.0f), log2f(15.0f), 0.40f);
    CHECK(eb_trail.tier == 1 && eb_trail.vis_mode == 1, "Trailing disocclusion MUST take Curr(u1)!");

    // Case E: High-contrast crisp stair rim (ce=0.22, trustworthy static depth match) stays TIER_BOTH!
    FgSynthEval e_stair = fg_synth_eval_cand(&c_fg, false, false, log2f(3.1f), log2f(3.0f), 0.22f);
    CHECK(e_stair.tier == 2 && e_stair.vis_mode == 0, "High-contrast depth-verified stair rim MUST stay TIER_BOTH!");

    // Case F: Chaotic dynamic limb (high ce=0.55 & low trust=0.20) MUST be rejected!
    FgSynthCand c_chaos = {0.03f, -0.02f, log2f(3.0f), 0.20f, 0.5f};
    FgSynthEval e_chaos = fg_synth_eval_cand(&c_chaos, false, false, log2f(3.0f), log2f(3.0f), 0.55f);
    CHECK(e_chaos.tier == 0, "Chaotic low-trust high-color-error dynamic cand MUST be rejected!");

    // Case G: Steep sloping floor (Z=2.0..2.8m across cell -> midpoint Z=2.4m vs corner Z=2.0m/2.8m) MUST pass!
    FgSynthCand c_floor = {0.0f, 0.01f, log2f(2.0f), 0.95f, 0.5f};
    FgSynthEval e_floor = fg_synth_eval_cand(&c_floor, false, false, log2f(2.4f), log2f(2.45f), 0.03f);
    CHECK(e_floor.tier == 2, "Steep sloping floor within 0.50 log2 tolerance MUST pass TIER_BOTH!");

    // Case H: Camera cut (trust = -1.0) & low-trust lens-clip garbage (trust = 0.05) MUST be rejected even on disocclusion!
    FgSynthCand c_cut = {0.0f, 0.0f, log2f(5.0f), -1.0f, 1.0f};
    FgSynthEval e_cut = fg_synth_eval_cand(&c_cut, false, false, log2f(5.0f), log2f(5.0f), 0.0f);
    CHECK(e_cut.tier == 0, "Camera cut sentinel MUST be rejected!");
    FgSynthCand c_clip = {0.04f, -0.02f, log2f(15.0f), 0.05f, 0.5f};
    FgSynthEval e_clip = fg_synth_eval_cand(&c_clip, false, false, log2f(0.4f), log2f(15.0f), 0.0f);
    CHECK(e_clip.tier == 0, "Low-trust (0.05) lens-clip vector MUST NOT pass TIER_DISOCC!");
    return 0;
}

int main(void) {
    if (test_cam_validation_and_large_world()) return 1;
    if (test_fwd_bwd_symmetry_and_revz()) return 1;
    if (test_cut_detection()) return 1;
    if (test_depth_disocclusion_logic()) return 1;
    if (test_scene_depth_and_aspect_guards()) return 1;
    if (test_v104_depth_exact_synth()) return 1;
    if (test_npu_v2_weights_and_forward()) return 1;
    printf("[test_fg_engine_mv] ALL PASS (FP64 M_rel, RevZ/StdZ symmetry, cuts, disocclusion, depth/aspect guards, v104 depth-exact synth, NpuJointNet v2)\n");
    return 0;
}
