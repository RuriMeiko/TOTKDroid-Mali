#pragma once
// True Engine Camera Matrix + FP64 Relative Reprojection & Depth Disocclusion Math for TOTK 1.4.3 FrameGen.
// Dependency-free header shared between runtime/native.c, runtime/nvn/vulkan/framegen.c, and host ASan/UBSan tests.
//
// Reverse-engineered from TOTK 1.4.3 ViewInfo::set (main+0x649f40 .. main+0x64a498):
//   [ViewInfo + 0x0d8 .. 0x104] : InvView  (3x4 row-major, Camera-to-World; col 3 = camera world pos)
//   [ViewInfo + 0x108 .. 0x144] : View     (4x4 column-major, World-to-Camera; V[r][c] = view_col[c*4 + r])
//   [ViewInfo + 0x148 .. 0x184] : Proj     (4x4 row-major, OpenGL perspective; P[3][2] = -1, P[3][3] = 0)
//   [ViewInfo + 0x1c8]          : near_v   (meters, e.g. 0.1)
//   [ViewInfo + 0x1cc]          : far_v    (meters, e.g. 25000.0)
//
// Vulkan viewport convention (exec.c:4968): y UP in NDC, origin TOP-LEFT in image space:
//   ndc.x = uv.x * 2 - 1,  ndc.y = 1 - uv.y * 2
//   uv.x  = ndc.x * 0.5 + 0.5,  uv.y = 0.5 - ndc.y * 0.5
//
// Reversed-Z [1, 0] depth convention (translate.c:3749, LARECOMP_REVZ=1):
//   d_rev = is_revz ? d_hw : (1.0 - d_hw)  (1.0 = near, 0.0 = far)
//   Z_linear (positive meters) = (near * far) / (d_rev * (far - near) + near)
//
// Computing M_rel = PrevView * CurrInvView in FP64 eliminates ±5000 m Hyrule large-world cancellation jitter.
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

typedef struct {
    float inv_view[12];  // 3x4 row-major Camera-to-World
    float view_col[16];  // 4x4 column-major World-to-Camera
    float proj[16];      // 4x4 row-major GL Perspective
    float near_v;
    float far_v;
    uint32_t valid;
    uint32_t pad;
} FgCameraMat;

// GPU UBO layout (std140-aligned, 256 bytes = 16 x vec4):
//   rows 0..3 : curr_to_prev (4x4 row-major: maps Curr View-Space (xv, yv, -Z, 1) -> Prev Clip-Space)
//   rows 4..7 : prev_to_curr (4x4 row-major: maps Prev View-Space (xv, yv, -Z, 1) -> Curr Clip-Space)
//   row  8    : curr_unproj  = (1/P00, 1/P11, P02, P12)
//   row  9    : prev_unproj  = (1/P00, 1/P11, P02, P12)
//   row 10    : curr_nf      = (near, far, near*far, far - near)
//   row 11    : prev_nf      = (near, far, near*far, far - near)
//   row 12    : meta         = (valid ? 1 : 0, curr_revz ? 1 : 0, prev_revz ? 1 : 0, cut ? 1 : 0)
//   row 13    : motion_info  = (cam_trans_m, cam_fwd_dot, 0, 0)
//   rows 14..15: reserved/padding
typedef struct {
    float curr_to_prev[16];
    float prev_to_curr[16];
    float curr_unproj[4];
    float prev_unproj[4];
    float curr_nf[4];
    float prev_nf[4];
    float meta[4];
    float motion_info[4];
    float pad[8];
} FgReprojUbo;

enum {
    FG_REPROJ_FLAG_VALID     = 1u << 0,
    FG_REPROJ_FLAG_CURR_REVZ = 1u << 1,
    FG_REPROJ_FLAG_PREV_REVZ = 1u << 2,
    FG_REPROJ_FLAG_CUT       = 1u << 3,
};

static inline bool fg_cam_validate(const FgCameraMat *c) {
    if (!c || !c->valid) return false;
    if (!(c->near_v > 0.001f && c->far_v >= 100.0f && c->far_v > c->near_v * 2.0f)) return false;
    if (!(fabsf(c->proj[0]) > 1e-4f && fabsf(c->proj[5]) > 1e-4f)) return false;
    if (!(fabsf(c->proj[14] + 1.0f) < 1e-3f && fabsf(c->proj[15]) < 1e-3f)) return false;
    // Self-check View * InvView == I_3x4 (guarantees row/col conventions match TOTK ViewInfo)
    double max_err = 0.0;
    for (int r = 0; r < 3; r++) {
        for (int k = 0; k < 4; k++) {
            double s = (k == 3) ? (double)c->view_col[3 * 4 + r] : 0.0;
            for (int j = 0; j < 3; j++) {
                s += (double)c->view_col[j * 4 + r] * (double)c->inv_view[j * 4 + k];
            }
            double exp = (r == k) ? 1.0 : 0.0;
            double e = fabs(s - exp);
            if (e > max_err) max_err = e;
        }
    }
    return isfinite(max_err) && max_err < 2e-2;
}

// Rejects square cubemap / shadow / reflection ViewInfos (P11 / P00 ~ 1.0) so they never overwrite
// the 16:9 / 20:9 main gameplay camera (P11 / P00 ~ 1.78..2.22).
static inline bool fg_cam_is_gameplay_aspect(const FgCameraMat *c) {
    if (!c) return false;
    float p00 = fabsf(c->proj[0]);
    float p11 = fabsf(c->proj[5]);
    return p00 > 1e-4f && p11 > p00 * 1.25f;
}

// Selects the true full-res main-scene D32_SFLOAT depth buffer for Engine-MV FrameGen.
// Prevents TOTK's half-res D24S8 lighting stencil pass (800x448 ncolor=8 fmt=0x32) from overwriting
// the 1600x896 D32_SFLOAT G-buffer depth (which caused revz=0/0 and light-tile teleport blocks in caves!).
static inline bool fg_should_select_scene_depth(
    bool cur_valid_same_frame,
    uint32_t cur_w, uint32_t cur_h, bool cur_is_d32, bool cur_is_revz,
    uint32_t cand_w, uint32_t cand_h, bool cand_is_d32, bool cand_is_revz,
    int cand_ncolor) {
    if (cand_w < 640u || cand_h < 360u) return false;
    if (!cand_is_d32) {
        if (cur_valid_same_frame && cur_is_d32) return false;
        if (cand_ncolor < 3 || cand_w < 1280u || cand_h < 720u) return false;
    } else {
        if (cand_ncolor < 3 && (cand_w < 1280u || cand_h < 720u)) return false;
    }
    if (!cur_valid_same_frame) return true;
    if (cand_is_d32 && !cur_is_d32) return true;
    uint64_t cur_area = (uint64_t)cur_w * (uint64_t)cur_h;
    uint64_t cand_area = (uint64_t)cand_w * (uint64_t)cand_h;
    if (cand_area < cur_area) return false;
    if (cand_area > cur_area) return true;
    if (cand_is_revz && !cur_is_revz) return true;
    if (!cand_is_revz && cur_is_revz) return false;
    return true;
}

static inline void fg_mul_proj_rel_f64(const float proj[16], const double rel[16], float out_row_major[16]) {
    for (int r = 0; r < 4; r++) {
        for (int c = 0; c < 4; c++) {
            double s = 0.0;
            for (int k = 0; k < 4; k++) s += (double)proj[r * 4 + k] * rel[k * 4 + c];
            out_row_major[r * 4 + c] = (float)s;
        }
    }
}

static inline void fg_rel_view_f64(const float dst_view_col[16], const float src_inv_view[12], double out[16]) {
    // dst_V (4x4 row-major from col-major) * src_InvView (4x4 with bottom row [0,0,0,1])
    for (int r = 0; r < 3; r++) {
        for (int c = 0; c < 4; c++) {
            double s = (c == 3) ? (double)dst_view_col[3 * 4 + r] : 0.0;
            for (int k = 0; k < 3; k++) {
                s += (double)dst_view_col[k * 4 + r] * (double)src_inv_view[k * 4 + c];
            }
            out[r * 4 + c] = s;
        }
    }
    out[12] = 0.0; out[13] = 0.0; out[14] = 0.0; out[15] = 1.0;
}

static inline bool fg_compute_reproj_ubo(const FgCameraMat *prev, const FgCameraMat *curr,
                                         bool prev_revz, bool curr_revz, FgReprojUbo *out) {
    memset(out, 0, sizeof *out);
    if (!fg_cam_validate(prev) || !fg_cam_validate(curr)) return false;

    // Detect camera teleport / cutscene jump in FP64
    double dx = (double)curr->inv_view[3]  - (double)prev->inv_view[3];
    double dy = (double)curr->inv_view[7]  - (double)prev->inv_view[7];
    double dz = (double)curr->inv_view[11] - (double)prev->inv_view[11];
    double trans_m = sqrt(dx * dx + dy * dy + dz * dz);

    // Camera forward = -col2 of InvView
    double fx0 = -(double)prev->inv_view[2], fy0 = -(double)prev->inv_view[6], fz0 = -(double)prev->inv_view[10];
    double fx1 = -(double)curr->inv_view[2], fy1 = -(double)curr->inv_view[6], fz1 = -(double)curr->inv_view[10];
    double l0 = sqrt(fx0 * fx0 + fy0 * fy0 + fz0 * fz0);
    double l1 = sqrt(fx1 * fx1 + fy1 * fy1 + fz1 * fz1);
    double fwd_dot = (l0 > 1e-6 && l1 > 1e-6) ? ((fx0 * fx1 + fy0 * fy1 + fz0 * fz1) / (l0 * l1)) : 1.0;

    // Also guard large FOV jump (e.g. scope zoom toggle or camera cut)
    double fov_ratio = fabs((double)curr->proj[5] / (double)prev->proj[5]);
    bool is_cut = (!isfinite(trans_m) || !isfinite(fwd_dot) || trans_m > 12.0 || fwd_dot < 0.55 ||
                   fov_ratio > 1.35 || fov_ratio < 0.74);

    double rel_c2p[16], rel_p2c[16];
    fg_rel_view_f64(prev->view_col, curr->inv_view, rel_c2p);
    fg_rel_view_f64(curr->view_col, prev->inv_view, rel_p2c);

    fg_mul_proj_rel_f64(prev->proj, rel_c2p, out->curr_to_prev);
    fg_mul_proj_rel_f64(curr->proj, rel_p2c, out->prev_to_curr);

    out->curr_unproj[0] = 1.0f / curr->proj[0];
    out->curr_unproj[1] = 1.0f / curr->proj[5];
    out->curr_unproj[2] = curr->proj[2];
    out->curr_unproj[3] = curr->proj[6];

    out->prev_unproj[0] = 1.0f / prev->proj[0];
    out->prev_unproj[1] = 1.0f / prev->proj[5];
    out->prev_unproj[2] = prev->proj[2];
    out->prev_unproj[3] = prev->proj[6];

    out->curr_nf[0] = curr->near_v;
    out->curr_nf[1] = curr->far_v;
    out->curr_nf[2] = curr->near_v * curr->far_v;
    out->curr_nf[3] = curr->far_v - curr->near_v;

    out->prev_nf[0] = prev->near_v;
    out->prev_nf[1] = prev->far_v;
    out->prev_nf[2] = prev->near_v * prev->far_v;
    out->prev_nf[3] = prev->far_v - prev->near_v;

    out->meta[0] = is_cut ? 0.0f : 1.0f;
    out->meta[1] = curr_revz ? 1.0f : 0.0f;
    out->meta[2] = prev_revz ? 1.0f : 0.0f;
    out->meta[3] = is_cut ? 1.0f : 0.0f;

    out->motion_info[0] = (float)trans_m;
    out->motion_info[1] = (float)fwd_dot;
    out->motion_info[2] = 0.0f;
    out->motion_info[3] = 0.0f;
    return !is_cut;
}

// Pure-C reference mirror of GPU GLSL reprojection (for host ASan/UBSan verification!)
static inline float fg_linear_depth_m(float d_hw, bool is_revz, const float nf[4]) {
    float d_rev = is_revz ? d_hw : (1.0f - d_hw);
    if (d_rev < 0.0f) d_rev = 0.0f;
    if (d_rev > 1.0f) d_rev = 1.0f;
    float denom = d_rev * nf[3] + nf[0];
    return nf[2] / (denom > 1e-6f ? denom : 1e-6f);
}

static inline bool fg_reproject_pixel(const float mat[16], const float unproj[4], const float nf[4],
                                      bool is_revz, float u, float v, float d_hw,
                                      float *out_du, float *out_dv, float *out_z_dst) {
    float Z = fg_linear_depth_m(d_hw, is_revz, nf);
    float ndc_x = u * 2.0f - 1.0f;
    float ndc_y = 1.0f - v * 2.0f;
    float xv = (ndc_x + unproj[2]) * Z * unproj[0];
    float yv = (ndc_y + unproj[3]) * Z * unproj[1];
    float zv = -Z;
    float cx = mat[0]  * xv + mat[1]  * yv + mat[2]  * zv + mat[3];
    float cy = mat[4]  * xv + mat[5]  * yv + mat[6]  * zv + mat[7];
    float cw = mat[12] * xv + mat[13] * yv + mat[14] * zv + mat[15];
    if (!(cw > 1e-4f)) return false;
    float inv_w = 1.0f / cw;
    float u2 = (cx * inv_w) * 0.5f + 0.5f;
    float v2 = 0.5f - (cy * inv_w) * 0.5f;
    *out_du = u2 - u;
    *out_dv = v2 - v;
    *out_z_dst = cw;
    return true;
}

// v104 Pure-C reference mirror of full-res depth-guided per-pixel Z-buffer & disocclusion candidate selection
// (matches k_npu_synth_frag_src use_eng_depth path so host ASan/UBSan tests lock down silhouette & disocclusion math).
typedef struct {
    float vx, vy;   // motion vector (Prev -> Curr, UV)
    float lz;       // candidate layer log2(Z_m)
    float trust;    // [0, 1] (< -0.5 indicates camera cut)
    float w_spat;   // bilinear spatial corner weight [0, 1]
} FgSynthCand;

typedef struct {
    int tier;       // 0=none, 1=disocc, 2=both
    int vis_mode;   // 0=blend(prev,curr), 1=curr_only (occ=1), 2=prev_only (occ=0)
    float z_eff;    // effective layer log2(Z_m)
    float score;    // lower is better within same depth layer
} FgSynthEval;

static inline FgSynthEval fg_synth_eval_cand(const FgSynthCand *c, bool oob0, bool oob1,
                                             float lz0, float lz1, float color_err) {
    FgSynthEval e = {0, 0, 99.0f, 1e6f};
    if (c->trust < 0.25f) return e;  // reject camera cuts (-1) AND low-trust chaotic/lens-clip vectors!
    if (!oob0 && !oob1 &&
        fabsf(lz0 - c->lz) < 0.50f && fabsf(lz1 - c->lz) < 0.50f && fabsf(lz0 - lz1) < 0.30f) {
        if (color_err > 0.35f && c->trust < 0.55f) return e;  // reject chaotic dynamic mismatch
        e.tier = 2;
        e.vis_mode = 0;
        e.z_eff = 0.5f * (lz0 + lz1);
        e.score = color_err + 0.12f * (1.0f - c->trust) + 0.01f * (1.0f - c->w_spat);
        return e;
    }
    if (!oob1 && fabsf(lz1 - c->lz) < 0.50f && (oob0 || lz0 < lz1 - 0.32f)) {
        e.tier = 1;
        e.vis_mode = 1;  // Prev occluded by closer foreground -> pure Curr(u1)
        e.z_eff = lz1;
        e.score = 0.08f + 0.12f * (1.0f - c->trust) + 0.01f * (1.0f - c->w_spat);
        return e;
    }
    if (!oob0 && fabsf(lz0 - c->lz) < 0.50f && (oob1 || lz1 < lz0 - 0.32f)) {
        e.tier = 1;
        e.vis_mode = 2;  // Curr occluded by closer foreground -> pure Prev(u0)
        e.z_eff = lz0;
        e.score = 0.08f + 0.12f * (1.0f - c->trust) + 0.01f * (1.0f - c->w_spat);
        return e;
    }
    return e;
}

static inline bool fg_synth_cand_better(const FgSynthEval *cand, const FgSynthEval *best) {
    if (cand->tier <= 0) return false;
    if (best->tier <= 0) return true;
    // Closer verified foreground (TIER_BOTH) strictly occludes anything farther behind it (Z-buffer!)
    if (cand->tier == 2 && cand->z_eff < best->z_eff - 0.32f) return true;
    if (best->tier == 2 && best->z_eff < cand->z_eff - 0.32f) return false;
    // Two disoccluded layers at different depths: closer layer occludes farther background/sky
    if (cand->tier == 1 && best->tier == 1 && fabsf(cand->z_eff - best->z_eff) > 0.32f) {
        return cand->z_eff < best->z_eff;
    }
    // Same depth layer: prefer TIER_BOTH over TIER_DISOCC, else lower score
    if (cand->tier != best->tier) return cand->tier > best->tier;
    return cand->score < best->score;
}
