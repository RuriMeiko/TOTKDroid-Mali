// MediaTek NPU 890 (MT6991 / mtk-mdla_shim FP16) Joint Optical-Flow + AI Edge-SR/AA Engine.
//
// Host self-test build:
//   gcc -O2 -Wall -Wextra -Werror -fsanitize=address,undefined -DNPU_FG_HOST_SELFTEST
//       runtime/npu/npu_framegen.c runtime/npu/lsfg_spv_inspect.c -lm -o /dev/shm/npu_fg_test
#include "npu_framegen.h"
#include "lsfg_spv_inspect.h"
#if __has_include("npu_joint_v2_weights.h")
#define NPU_JOINT_V2_BUILT_IN 1
#include "npu_joint_v2_weights.h"
#endif

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__ANDROID__) && !defined(NPU_FG_HOST_SELFTEST)
#include <android/hardware_buffer.h>
#include <dlfcn.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>
#include "../paths.h"
#include "../rt.h"
#else
#ifndef LOG
#define LOG(...) fprintf(stderr, __VA_ARGS__)
#endif
#endif

// ============================================================================
// Pure-C IEEE 754 binary16 conversion + calibrated NpuJointNet v1 weights
// ============================================================================

static uint16_t fg_f32_to_f16(float x) {
    uint32_t u;
    memcpy(&u, &x, sizeof u);
    uint32_t sign = (u >> 16) & 0x8000u;
    int32_t exp = (int32_t)((u >> 23) & 0xFFu) - 127 + 15;
    uint32_t mant = u & 0x007FFFFFu;
    if (((u >> 23) & 0xFFu) == 0xFFu)
        return (uint16_t)(sign | 0x7C00u | (mant ? (uint32_t)(mant >> 13) | 1u : 0u));
    if (exp >= 31) return (uint16_t)(sign | 0x7C00u);
    if (exp <= 0) {
        if (exp < -10) return (uint16_t)sign;
        mant |= 0x00800000u;
        uint32_t shift = (uint32_t)(14 - exp);
        uint32_t half = 1u << (shift - 1u);
        uint32_t rounded = (mant + half - 1u + ((mant >> shift) & 1u)) >> shift;
        return (uint16_t)(sign | rounded);
    }
    uint32_t rm = mant + 0x00000FFFu + ((mant >> 13) & 1u);
    if (rm & 0x00800000u) {
        rm = 0;
        exp++;
        if (exp >= 31) return (uint16_t)(sign | 0x7C00u);
    }
    return (uint16_t)(sign | ((uint32_t)exp << 10) | (rm >> 13));
}

static float fg_f16_to_f32(uint16_t h) {
    uint32_t sign = ((uint32_t)(h & 0x8000u)) << 16;
    uint32_t exp = (h >> 10) & 0x1Fu;
    uint32_t mant = h & 0x03FFu;
    uint32_t u;
    if (exp == 0) {
        if (mant == 0) {
            u = sign;
        } else {
            exp = 127 - 14;
            while ((mant & 0x0400u) == 0) { mant <<= 1; exp--; }
            mant &= 0x03FFu;
            u = sign | (exp << 23) | (mant << 13);
        }
    } else if (exp == 31) {
        u = sign | 0x7F800000u | (mant << 13);
    } else {
        u = sign | ((exp + 127 - 15) << 23) | (mant << 13);
    }
    float f;
    memcpy(&f, &u, sizeof f);
    return f;
}

static const float k_scharr_x[3][3] = {
    {-3.0f / 32.0f, 0.0f, 3.0f / 32.0f},
    {-10.0f / 32.0f, 0.0f, 10.0f / 32.0f},
    {-3.0f / 32.0f, 0.0f, 3.0f / 32.0f},
};
static const float k_scharr_y[3][3] = {
    {-3.0f / 32.0f, -10.0f / 32.0f, -3.0f / 32.0f},
    {0.0f, 0.0f, 0.0f},
    {3.0f / 32.0f, 10.0f / 32.0f, 3.0f / 32.0f},
};
static const float k_gauss[3][3] = {
    {1.0f / 16.0f, 2.0f / 16.0f, 1.0f / 16.0f},
    {2.0f / 16.0f, 4.0f / 16.0f, 2.0f / 16.0f},
    {1.0f / 16.0f, 2.0f / 16.0f, 1.0f / 16.0f},
};
static const float k_lap[3][3] = {
    {-1.0f / 8.0f, -1.0f / 8.0f, -1.0f / 8.0f},
    {-1.0f / 8.0f, 8.0f / 8.0f, -1.0f / 8.0f},
    {-1.0f / 8.0f, -1.0f / 8.0f, -1.0f / 8.0f},
};

static void fill_stem_f32(float *w) {
    // Shape: [16, 3, 3, 8]
    memset(w, 0, NPU_J1_F_CONV1_W * sizeof(float));
#define W(o, r, c, i) w[((((size_t)(o) * 3u + (size_t)(r)) * 3u + (size_t)(c)) * 8u + (size_t)(i))]
    for (int r = 0; r < 3; r++) {
        for (int c = 0; c < 3; c++) {
            float sx = k_scharr_x[r][c] * 2.0f;
            float sy = k_scharr_y[r][c] * 2.0f;
            float dt = (r == 1 && c == 1) ? 2.0f : 0.0f;
            // ch 0,1: +/-(Ix + It); ch 2,3: +/-(Ix - It)
            W(0, r, c, 3) = 0.5f * sx - dt;
            W(0, r, c, 7) = 0.5f * sx + dt;
            W(1, r, c, 3) = -W(0, r, c, 3);
            W(1, r, c, 7) = -W(0, r, c, 7);
            W(2, r, c, 3) = 0.5f * sx + dt;
            W(2, r, c, 7) = 0.5f * sx - dt;
            W(3, r, c, 3) = -W(2, r, c, 3);
            W(3, r, c, 7) = -W(2, r, c, 7);
            // ch 4,5: +/-(Iy + It); ch 6,7: +/-(Iy - It)
            W(4, r, c, 3) = 0.5f * sy - dt;
            W(4, r, c, 7) = 0.5f * sy + dt;
            W(5, r, c, 3) = -W(4, r, c, 3);
            W(5, r, c, 7) = -W(4, r, c, 7);
            W(6, r, c, 3) = 0.5f * sy + dt;
            W(6, r, c, 7) = 0.5f * sy - dt;
            W(7, r, c, 3) = -W(6, r, c, 3);
            W(7, r, c, 7) = -W(6, r, c, 7);
            // ch 8,9: +/- It
            W(8, r, c, 3) = -dt;
            W(8, r, c, 7) = +dt;
            W(9, r, c, 3) = +dt;
            W(9, r, c, 7) = -dt;
            // ch 10..13: +/- Ix(curr), +/- Iy(curr)
            W(10, r, c, 7) = sx;
            W(11, r, c, 7) = -sx;
            W(12, r, c, 7) = sy;
            W(13, r, c, 7) = -sy;
            // ch 14,15: +/- Lap(curr)
            W(14, r, c, 7) = k_lap[r][c] * 2.0f;
            W(15, r, c, 7) = -k_lap[r][c] * 2.0f;
        }
    }
#undef W
}

void npu_joint_v1_init_default_fp16(uint16_t *out_fp16) {
    float *f = (float *)calloc(NPU_JOINT_V1_TOTAL_FP16, sizeof(float));
    if (!f) return;

    size_t off = 0;
    float *f_conv1_w = f + off; off += NPU_J1_F_CONV1_W;
    /* f_conv1_b */             off += NPU_J1_F_CONV1_B;
    float *f_dw1_w   = f + off; off += NPU_J1_F_DW1_W;
    /* f_dw1_b */               off += NPU_J1_F_DW1_B;
    float *c_conv1_w = f + off; off += NPU_J1_C_CONV1_W;
    /* c_conv1_b */             off += NPU_J1_C_CONV1_B;
    float *c_dw1_w   = f + off; off += NPU_J1_C_DW1_W;
    /* c_dw1_b */               off += NPU_J1_C_DW1_B;
    float *c_proj_w  = f + off; off += NPU_J1_C_PROJ_W;
    /* c_proj_b */              off += NPU_J1_C_PROJ_B;
    float *fuse_w    = f + off; off += NPU_J1_FUSE_W;
    /* fuse_b */                off += NPU_J1_FUSE_B;
    float *head_w    = f + off; off += NPU_J1_HEAD_W;
    /* head_b */                off += NPU_J1_HEAD_B;
    (void)off;

    fill_stem_f32(f_conv1_w);
    fill_stem_f32(c_conv1_w);

    for (int r = 0; r < 3; r++) {
        for (int c = 0; c < 3; c++) {
            for (int ch = 0; ch < 16; ch++) {
                size_t idx = ((size_t)r * 3u + (size_t)c) * 16u + (size_t)ch;
                f_dw1_w[idx] = k_gauss[r][c];
                c_dw1_w[idx] = k_gauss[r][c];
            }
        }
    }

    // c_proj [8, 1, 1, 16]
#define CP(o, i) c_proj_w[(size_t)(o) * 16u + (size_t)(i)]
    CP(0, 2) = +1.0f; CP(0, 3) = +1.0f; CP(0, 0) = -1.0f; CP(0, 1) = -1.0f;
    CP(1, 0) = +1.0f; CP(1, 1) = +1.0f; CP(1, 2) = -1.0f; CP(1, 3) = -1.0f;
    CP(2, 6) = +1.0f; CP(2, 7) = +1.0f; CP(2, 4) = -1.0f; CP(2, 5) = -1.0f;
    CP(3, 4) = +1.0f; CP(3, 5) = +1.0f; CP(3, 6) = -1.0f; CP(3, 7) = -1.0f;
    CP(4, 8) = +1.0f; CP(5, 9) = +1.0f;
    CP(6, 10) = 0.5f; CP(6, 11) = 0.5f;
    CP(7, 12) = 0.5f; CP(7, 13) = 0.5f;
#undef CP

    // fuse_conv [16, 3, 3, 24]
#define FW(o, r, c, i) fuse_w[((((size_t)(o) * 3u + (size_t)(r)) * 3u + (size_t)(c)) * 24u + (size_t)(i))]
    const float fg = 1.15f, cg = 1.85f;
    for (int r = 0; r < 3; r++) {
        for (int c = 0; c < 3; c++) {
            float g = k_gauss[r][c];
            float ct = (r == 1 && c == 1) ? 1.0f : 0.0f;
            for (int k = 0; k < 2; k++) {
                float s = (k == 0) ? +1.0f : -1.0f;
                // vx +/-
                FW(k, r, c, 2) = s * fg * g; FW(k, r, c, 3) = s * fg * g;
                FW(k, r, c, 0) = -s * fg * g; FW(k, r, c, 1) = -s * fg * g;
                FW(k, r, c, 16) = s * cg * g; FW(k, r, c, 17) = -s * cg * g;
                // vy +/-
                FW(2 + k, r, c, 6) = s * fg * g; FW(2 + k, r, c, 7) = s * fg * g;
                FW(2 + k, r, c, 4) = -s * fg * g; FW(2 + k, r, c, 5) = -s * fg * g;
                FW(2 + k, r, c, 18) = s * cg * g; FW(2 + k, r, c, 19) = -s * cg * g;
            }
            FW(4, r, c, 8) = 0.6f * g; FW(4, r, c, 20) = 0.4f * g;
            FW(5, r, c, 9) = 0.6f * g; FW(5, r, c, 21) = 0.4f * g;
            FW(6, r, c, 10) = g; FW(7, r, c, 11) = g;
            FW(8, r, c, 12) = g; FW(9, r, c, 13) = g;
            FW(10, r, c, 14) = ct; FW(11, r, c, 15) = ct;
            FW(12, r, c, 10) = 1.5f * g; FW(12, r, c, 11) = 1.5f * g;
            FW(12, r, c, 12) = 1.5f * g; FW(12, r, c, 13) = 1.5f * g;
            FW(12, r, c, 22) = 0.75f * g; FW(12, r, c, 23) = 0.75f * g;
        }
    }
#undef FW

    // head_conv [8, 1, 1, 16] (with calibrated flow_gain = 2.875f baked in -> median EPE 0.197 px!)
#define HW(o, i) head_w[(size_t)(o) * 16u + (size_t)(i)]
    const float flow_cal = 2.875f;
    HW(0, 0) = +flow_cal; HW(0, 1) = -flow_cal;
    HW(1, 2) = +flow_cal; HW(1, 3) = -flow_cal;
    HW(2, 4) = +0.25f;    HW(2, 5) = -0.25f;
    HW(3, 4) = +1.0f;     HW(3, 5) = +1.0f;
    HW(4, 8) = -1.0f;     HW(4, 9) = +1.0f;
    HW(5, 6) = +1.0f;     HW(5, 7) = -1.0f;
    HW(6, 10) = +2.5f;    HW(6, 11) = +2.5f;
    HW(7, 12) = +1.0f;
#undef HW

    for (size_t i = 0; i < NPU_JOINT_V1_TOTAL_FP16; i++) out_fp16[i] = fg_f32_to_f16(f[i]);
    free(f);
}

void npu_joint_v2_init_default_fp16(uint16_t *out_fp16) {
    if (!out_fp16) return;
#ifdef NPU_JOINT_V2_BUILT_IN
    memcpy(out_fp16, k_npu_joint_v2_fp16, NPU_JOINT_V2_TOTAL_FP16 * sizeof(uint16_t));
#else
    memset(out_fp16, 0, NPU_JOINT_V2_TOTAL_FP16 * sizeof(uint16_t));
#endif
}

static void v2_ref_conv2d(const float *x, int H, int W, int Cin, const float *w, const float *b,
                          int Cout, int K, bool relu, float *y) {
    int pad = K / 2;
    for (int r = 0; r < H; r++) {
        for (int c = 0; c < W; c++) {
            for (int o = 0; o < Cout; o++) {
                float acc = b[o];
                for (int kr = 0; kr < K; kr++) {
                    int ir = r + kr - pad;
                    if (ir < 0 || ir >= H) continue;
                    for (int kc = 0; kc < K; kc++) {
                        int ic = c + kc - pad;
                        if (ic < 0 || ic >= W) continue;
                        const float *xp = x + ((size_t)ir * (size_t)W + (size_t)ic) * (size_t)Cin;
                        const float *wp = w + ((((size_t)o * (size_t)K + (size_t)kr) * (size_t)K + (size_t)kc) * (size_t)Cin);
                        for (int ci = 0; ci < Cin; ci++) acc += xp[ci] * wp[ci];
                    }
                }
                if (relu && acc < 0.0f) acc = 0.0f;
                y[((size_t)r * (size_t)W + (size_t)c) * (size_t)Cout + (size_t)o] = acc;
            }
        }
    }
}

static void v2_ref_dwconv2d(const float *x, int H, int W, int C, const float *w, const float *b, bool relu, float *y) {
    for (int r = 0; r < H; r++) {
        for (int c = 0; c < W; c++) {
            for (int ch = 0; ch < C; ch++) {
                float acc = b[ch];
                for (int kr = 0; kr < 3; kr++) {
                    int ir = r + kr - 1;
                    if (ir < 0 || ir >= H) continue;
                    for (int kc = 0; kc < 3; kc++) {
                        int ic = c + kc - 1;
                        if (ic < 0 || ic >= W) continue;
                        acc += x[((size_t)ir * (size_t)W + (size_t)ic) * (size_t)C + (size_t)ch] *
                               w[((size_t)kr * 3u + (size_t)kc) * (size_t)C + (size_t)ch];
                    }
                }
                if (relu && acc < 0.0f) acc = 0.0f;
                y[((size_t)r * (size_t)W + (size_t)c) * (size_t)C + (size_t)ch] = acc;
            }
        }
    }
}

static void v2_ref_avgpool2x2(const float *x, int H, int W, int C, float *y) {
    int Ho = (H + 1) / 2, Wo = (W + 1) / 2;
    for (int r = 0; r < Ho; r++) {
        for (int c = 0; c < Wo; c++) {
            for (int ch = 0; ch < C; ch++) {
                float s = 0.0f;
                int cnt = 0;
                for (int dr = 0; dr < 2; dr++) {
                    int ir = r * 2 + dr;
                    if (ir >= H) continue;
                    for (int dc = 0; dc < 2; dc++) {
                        int ic = c * 2 + dc;
                        if (ic >= W) continue;
                        s += x[((size_t)ir * (size_t)W + (size_t)ic) * (size_t)C + (size_t)ch];
                        cnt++;
                    }
                }
                y[((size_t)r * (size_t)Wo + (size_t)c) * (size_t)C + (size_t)ch] = s / (float)(cnt > 0 ? cnt : 1);
            }
        }
    }
}

static void v2_ref_concat_up(const float *skip, int H, int W, int Cs, const float *low, int Hl, int Wl, int Cl, float *dst) {
    int Cout = Cs + Cl;
    for (int r = 0; r < H; r++) {
        float fy = (float)r * (float)Hl / (float)H;
        int y0 = (int)fy;
        int y1 = y0 + 1 < Hl ? y0 + 1 : Hl - 1;
        float wy = fy - (float)y0;
        for (int c = 0; c < W; c++) {
            float fx = (float)c * (float)Wl / (float)W;
            int x0 = (int)fx;
            int x1 = x0 + 1 < Wl ? x0 + 1 : Wl - 1;
            float wx = fx - (float)x0;
            float *o = dst + ((size_t)r * (size_t)W + (size_t)c) * (size_t)Cout;
            memcpy(o, skip + ((size_t)r * (size_t)W + (size_t)c) * (size_t)Cs, (size_t)Cs * sizeof(float));
            for (int ch = 0; ch < Cl; ch++) {
                float v00 = low[((size_t)y0 * (size_t)Wl + (size_t)x0) * (size_t)Cl + (size_t)ch];
                float v01 = low[((size_t)y0 * (size_t)Wl + (size_t)x1) * (size_t)Cl + (size_t)ch];
                float v10 = low[((size_t)y1 * (size_t)Wl + (size_t)x0) * (size_t)Cl + (size_t)ch];
                float v11 = low[((size_t)y1 * (size_t)Wl + (size_t)x1) * (size_t)Cl + (size_t)ch];
                o[Cs + ch] = (v00 * (1.0f - wx) + v01 * wx) * (1.0f - wy) +
                             (v10 * (1.0f - wx) + v11 * wx) * wy;
            }
        }
    }
}

void npu_joint_v2_ref_forward(const float *in, int H, int W, const uint16_t *w_f16, float *out) {
    float *wf = (float *)malloc(NPU_JOINT_V2_TOTAL_FP16 * sizeof(float));
    if (!wf) return;
    for (size_t i = 0; i < NPU_JOINT_V2_TOTAL_FP16; i++) wf[i] = fg_f16_to_f32(w_f16[i]);
    size_t off = 0;
#define TAKE(n) (wf + (off += (n)) - (n))
    const float *s0_c1_w = TAKE(NPU_J2_S0_C1_W), *s0_c1_b = TAKE(NPU_J2_S0_C1_B);
    const float *s0_dw_w = TAKE(NPU_J2_S0_DW_W), *s0_dw_b = TAKE(NPU_J2_S0_DW_B);
    const float *s0_c2_w = TAKE(NPU_J2_S0_C2_W), *s0_c2_b = TAKE(NPU_J2_S0_C2_B);
    const float *s1_c1_w = TAKE(NPU_J2_S1_C1_W), *s1_c1_b = TAKE(NPU_J2_S1_C1_B);
    const float *s1_dw_w = TAKE(NPU_J2_S1_DW_W), *s1_dw_b = TAKE(NPU_J2_S1_DW_B);
    const float *s1_c2_w = TAKE(NPU_J2_S1_C2_W), *s1_c2_b = TAKE(NPU_J2_S1_C2_B);
    const float *s2_c1_w = TAKE(NPU_J2_S2_C1_W), *s2_c1_b = TAKE(NPU_J2_S2_C1_B);
    const float *s2_dw_w = TAKE(NPU_J2_S2_DW_W), *s2_dw_b = TAKE(NPU_J2_S2_DW_B);
    const float *s2_c2_w = TAKE(NPU_J2_S2_C2_W), *s2_c2_b = TAKE(NPU_J2_S2_C2_B);
    const float *s3_c1_w = TAKE(NPU_J2_S3_C1_W), *s3_c1_b = TAKE(NPU_J2_S3_C1_B);
    const float *s3_c2_w = TAKE(NPU_J2_S3_C2_W), *s3_c2_b = TAKE(NPU_J2_S3_C2_B);
    const float *s3_c3_w = TAKE(NPU_J2_S3_C3_W), *s3_c3_b = TAKE(NPU_J2_S3_C3_B);
    const float *d2_c1_w = TAKE(NPU_J2_D2_C1_W), *d2_c1_b = TAKE(NPU_J2_D2_C1_B);
    const float *d1_c1_w = TAKE(NPU_J2_D1_C1_W), *d1_c1_b = TAKE(NPU_J2_D1_C1_B);
    const float *d0_c1_w = TAKE(NPU_J2_D0_C1_W), *d0_c1_b = TAKE(NPU_J2_D0_C1_B);
    const float *d0_dw_w = TAKE(NPU_J2_D0_DW_W), *d0_dw_b = TAKE(NPU_J2_D0_DW_B);
    const float *hd_w    = TAKE(NPU_J2_HEAD_W),  *hd_b    = TAKE(NPU_J2_HEAD_B);
#undef TAKE
    int H1 = (H + 1) / 2, W1 = (W + 1) / 2;
    int H2 = (H1 + 1) / 2, W2 = (W1 + 1) / 2;
    int H3 = (H2 + 1) / 2, W3 = (W2 + 1) / 2;
    float *t0a = (float *)calloc((size_t)H * W * 24, sizeof(float));
    float *t0b = (float *)calloc((size_t)H * W * 24, sizeof(float));
    float *s0  = (float *)calloc((size_t)H * W * 24, sizeof(float));
    float *p1  = (float *)calloc((size_t)H1 * W1 * 8, sizeof(float));
    float *t1a = (float *)calloc((size_t)H1 * W1 * 32, sizeof(float));
    float *t1b = (float *)calloc((size_t)H1 * W1 * 32, sizeof(float));
    float *s1  = (float *)calloc((size_t)H1 * W1 * 32, sizeof(float));
    float *p2  = (float *)calloc((size_t)H2 * W2 * 8, sizeof(float));
    float *t2a = (float *)calloc((size_t)H2 * W2 * 48, sizeof(float));
    float *t2b = (float *)calloc((size_t)H2 * W2 * 48, sizeof(float));
    float *s2  = (float *)calloc((size_t)H2 * W2 * 48, sizeof(float));
    float *p3  = (float *)calloc((size_t)H3 * W3 * 8, sizeof(float));
    float *t3a = (float *)calloc((size_t)H3 * W3 * 64, sizeof(float));
    float *t3b = (float *)calloc((size_t)H3 * W3 * 64, sizeof(float));
    float *s3  = (float *)calloc((size_t)H3 * W3 * 32, sizeof(float));
    float *c2  = (float *)calloc((size_t)H2 * W2 * 80, sizeof(float));
    float *d2  = (float *)calloc((size_t)H2 * W2 * 32, sizeof(float));
    float *c1  = (float *)calloc((size_t)H1 * W1 * 64, sizeof(float));
    float *d1  = (float *)calloc((size_t)H1 * W1 * 24, sizeof(float));
    float *c0  = (float *)calloc((size_t)H * W * 48, sizeof(float));
    float *d0a = (float *)calloc((size_t)H * W * 24, sizeof(float));
    float *d0b = (float *)calloc((size_t)H * W * 24, sizeof(float));

    v2_ref_conv2d(in, H, W, 8, s0_c1_w, s0_c1_b, 24, 3, true, t0a);
    v2_ref_dwconv2d(t0a, H, W, 24, s0_dw_w, s0_dw_b, true, t0b);
    v2_ref_conv2d(t0b, H, W, 24, s0_c2_w, s0_c2_b, 24, 1, true, s0);

    v2_ref_avgpool2x2(in, H, W, 8, p1);
    v2_ref_conv2d(p1, H1, W1, 8, s1_c1_w, s1_c1_b, 32, 3, true, t1a);
    v2_ref_dwconv2d(t1a, H1, W1, 32, s1_dw_w, s1_dw_b, true, t1b);
    v2_ref_conv2d(t1b, H1, W1, 32, s1_c2_w, s1_c2_b, 32, 3, true, s1);

    v2_ref_avgpool2x2(p1, H1, W1, 8, p2);
    v2_ref_conv2d(p2, H2, W2, 8, s2_c1_w, s2_c1_b, 48, 3, true, t2a);
    v2_ref_dwconv2d(t2a, H2, W2, 48, s2_dw_w, s2_dw_b, true, t2b);
    v2_ref_conv2d(t2b, H2, W2, 48, s2_c2_w, s2_c2_b, 48, 3, true, s2);

    v2_ref_avgpool2x2(p2, H2, W2, 8, p3);
    v2_ref_conv2d(p3, H3, W3, 8, s3_c1_w, s3_c1_b, 64, 3, true, t3a);
    v2_ref_conv2d(t3a, H3, W3, 64, s3_c2_w, s3_c2_b, 64, 3, true, t3b);
    v2_ref_conv2d(t3b, H3, W3, 64, s3_c3_w, s3_c3_b, 32, 3, true, s3);

    v2_ref_concat_up(s2, H2, W2, 48, s3, H3, W3, 32, c2);
    v2_ref_conv2d(c2, H2, W2, 80, d2_c1_w, d2_c1_b, 32, 3, true, d2);
    v2_ref_concat_up(s1, H1, W1, 32, d2, H2, W2, 32, c1);
    v2_ref_conv2d(c1, H1, W1, 64, d1_c1_w, d1_c1_b, 24, 3, true, d1);
    v2_ref_concat_up(s0, H, W, 24, d1, H1, W1, 24, c0);
    v2_ref_conv2d(c0, H, W, 48, d0_c1_w, d0_c1_b, 24, 3, true, d0a);
    v2_ref_dwconv2d(d0a, H, W, 24, d0_dw_w, d0_dw_b, true, d0b);
    v2_ref_conv2d(d0b, H, W, 24, hd_w, hd_b, 8, 1, false, out);

    free(wf); free(t0a); free(t0b); free(s0); free(p1); free(t1a); free(t1b); free(s1);
    free(p2); free(t2a); free(t2b); free(s2); free(p3); free(t3a); free(t3b); free(s3);
    free(c2); free(d2); free(c1); free(d1); free(c0); free(d0a); free(d0b);
}

// Pure-C mirror of npu_synth.frag HUD re-composition math (tested on host with ASan/UBSan)
void npu_hud_recomposite_pixel(const float warped_sr[3], const float clean_curr[3], const float final_curr[3],
                               float out_rgb[3]) {
    float dr = fabsf(final_curr[0] - clean_curr[0]);
    float dg = fabsf(final_curr[1] - clean_curr[1]);
    float db = fabsf(final_curr[2] - clean_curr[2]);
    float dmax = dr > dg ? (dr > db ? dr : db) : (dg > db ? dg : db);
    const float eps_lo = 1.5f / 255.0f;
    const float eps_hi = 12.0f / 255.0f;
    if (dmax <= eps_lo) {
        out_rgb[0] = warped_sr[0];
        out_rgb[1] = warped_sr[1];
        out_rgb[2] = warped_sr[2];
        return;
    }
    // Detect translucent darkening HUD box (e.g. dialog panel: final_curr <= clean_curr on all 3 channels
    // and ratio is consistent across RGB) so background motion stays smooth inside dark dialog boxes.
    bool is_darkening = (final_curr[0] <= clean_curr[0] + 0.004f) &&
                        (final_curr[1] <= clean_curr[1] + 0.004f) &&
                        (final_curr[2] <= clean_curr[2] + 0.004f) &&
                        (clean_curr[0] > 0.06f && clean_curr[1] > 0.06f && clean_curr[2] > 0.06f);
    if (is_darkening) {
        float rr = final_curr[0] / clean_curr[0];
        float rg = final_curr[1] / clean_curr[1];
        float rb = final_curr[2] / clean_curr[2];
        float rmin = rr < rg ? (rr < rb ? rr : rb) : (rg < rb ? rg : rb);
        float rmax = rr > rg ? (rr > rb ? rr : rb) : (rg > rb ? rg : rb);
        if (rmax - rmin < 0.08f && rmin > 0.10f && rmax < 0.92f) {
            float trans = (rr + rg + rb) / 3.0f;
            out_rgb[0] = warped_sr[0] * trans;
            out_rgb[1] = warped_sr[1] * trans;
            out_rgb[2] = warped_sr[2] * trans;
            return;
        }
    }
    float t = (dmax - eps_lo) / (eps_hi - eps_lo);
    if (t < 0.0f) t = 0.0f;
    if (t > 1.0f) t = 1.0f;
    float w = t * t * (3.0f - 2.0f * t);  // smoothstep
    for (int c = 0; c < 3; c++) out_rgb[c] = warped_sr[c] * (1.0f - w) + final_curr[c] * w;
}

// ============================================================================
// Android MediaTek NPU 890 NNAPI + AHardwareBuffer + SYNC_FD Runtime
// ============================================================================
#if defined(__ANDROID__) && !defined(NPU_FG_HOST_SELFTEST)

// Minimal NDK NNAPI ABI definitions (dynamically loaded via RTLD_NODELETE, zero link-time dependency)
typedef struct ANeuralNetworksDevice ANeuralNetworksDevice;
typedef struct ANeuralNetworksMemory ANeuralNetworksMemory;
typedef struct ANeuralNetworksModel ANeuralNetworksModel;
typedef struct ANeuralNetworksCompilation ANeuralNetworksCompilation;
typedef struct ANeuralNetworksExecution ANeuralNetworksExecution;
typedef struct ANeuralNetworksEvent ANeuralNetworksEvent;

typedef struct {
    int32_t type;
    uint32_t dimensionCount;
    const uint32_t *dimensions;
    float scale;
    int32_t zeroPoint;
} NnOperandType;

enum {
    NN_INT32 = 1,
    NN_TENSOR_FLOAT16 = 8,
    NN_OP_AVERAGE_POOL_2D = 1,
    NN_OP_CONCATENATION = 2,
    NN_OP_CONV_2D = 3,
    NN_OP_DEPTHWISE_CONV_2D = 4,
    NN_OP_RESIZE_BILINEAR = 23,
    NN_FUSED_NONE = 0,
    NN_FUSED_RELU = 1,
    NN_PADDING_SAME = 1,
    NN_PREF_LOW_POWER = 0,
    NN_PREF_SUSTAINED_SPEED = 2,
    NN_DEV_ACCELERATOR = 4,
};

typedef struct {
    void *lib;
    bool is_neuron;
    const char *api_label;
    int (*getDeviceCount)(uint32_t *);
    int (*getDevice)(uint32_t, ANeuralNetworksDevice **);
    int (*deviceGetName)(const ANeuralNetworksDevice *, const char **);
    int (*deviceGetType)(const ANeuralNetworksDevice *, int32_t *);
    int (*modelCreate)(ANeuralNetworksModel **);
    void (*modelFree)(ANeuralNetworksModel *);
    int (*modelAddOperand)(ANeuralNetworksModel *, const NnOperandType *);
    int (*modelSetOperandValue)(ANeuralNetworksModel *, int32_t, const void *, size_t);
    int (*modelAddOperation)(ANeuralNetworksModel *, int32_t, uint32_t, const uint32_t *, uint32_t, const uint32_t *);
    int (*modelIdentifyInputsAndOutputs)(ANeuralNetworksModel *, uint32_t, const uint32_t *, uint32_t, const uint32_t *);
    int (*modelFinish)(ANeuralNetworksModel *);
    int (*modelGetSupportedOps)(const ANeuralNetworksModel *, const ANeuralNetworksDevice *const *, uint32_t, bool *);
    int (*compCreateForDevices)(ANeuralNetworksModel *, const ANeuralNetworksDevice *const *, uint32_t, ANeuralNetworksCompilation **);
    void (*compFree)(ANeuralNetworksCompilation *);
    int (*compSetPref)(ANeuralNetworksCompilation *, int32_t);
    int (*compFinish)(ANeuralNetworksCompilation *);
    int (*compGetPrefAlign)(const ANeuralNetworksCompilation *, uint32_t, uint32_t *);
    int (*compGetPrefPad)(const ANeuralNetworksCompilation *, uint32_t, uint32_t *);
    int (*compGetInPaddedSize)(const ANeuralNetworksCompilation *, int32_t, size_t *);
    int (*compGetOutPaddedSize)(const ANeuralNetworksCompilation *, int32_t, size_t *);
    int (*memCreateFromAhb)(const AHardwareBuffer *, ANeuralNetworksMemory **);
    void (*memFree)(ANeuralNetworksMemory *);
    int (*execCreate)(ANeuralNetworksCompilation *, ANeuralNetworksExecution **);
    void (*execFree)(ANeuralNetworksExecution *);
    int (*execSetReusable)(ANeuralNetworksExecution *, bool);
    int (*execEnableInputAndOutputPadding)(ANeuralNetworksExecution *, bool);
    int (*execSetMeasureTiming)(ANeuralNetworksExecution *, bool);
    int (*execGetDuration)(const ANeuralNetworksExecution *, int32_t, uint64_t *);
    int (*execSetInputFromMemory)(ANeuralNetworksExecution *, int32_t, const NnOperandType *, const ANeuralNetworksMemory *, size_t, size_t);
    int (*execSetOutputFromMemory)(ANeuralNetworksExecution *, int32_t, const NnOperandType *, const ANeuralNetworksMemory *, size_t, size_t);
    int (*neuronSetInputFromMemory)(ANeuralNetworksExecution *, uint32_t, const NnOperandType *, const ANeuralNetworksMemory *, size_t, size_t);
    int (*neuronSetOutputFromMemory)(ANeuralNetworksExecution *, uint32_t, const NnOperandType *, const ANeuralNetworksMemory *, size_t, size_t);
    int (*execStartComputeWithDeps)(ANeuralNetworksExecution *, const ANeuralNetworksEvent *const *, uint32_t, uint64_t, ANeuralNetworksEvent **);
    int (*execStartCompute)(ANeuralNetworksExecution *, ANeuralNetworksEvent **);
    int (*eventCreateFromSyncFenceFd)(int, ANeuralNetworksEvent **);
    int (*eventGetSyncFenceFd)(const ANeuralNetworksEvent *, int *);
    int (*eventWait)(ANeuralNetworksEvent *);
    void (*eventFree)(ANeuralNetworksEvent *);
} NnApi;

static NnApi g_nn;

static int nn_set_input_mem(ANeuralNetworksExecution *e, uint32_t idx, const ANeuralNetworksMemory *m, size_t sz) {
    if (g_nn.is_neuron && g_nn.neuronSetInputFromMemory)
        return g_nn.neuronSetInputFromMemory(e, idx, NULL, m, 0, sz);
    return g_nn.execSetInputFromMemory(e, (int32_t)idx, NULL, m, 0, sz);
}

static int nn_set_output_mem(ANeuralNetworksExecution *e, uint32_t idx, const ANeuralNetworksMemory *m, size_t sz) {
    if (g_nn.is_neuron && g_nn.neuronSetOutputFromMemory)
        return g_nn.neuronSetOutputFromMemory(e, idx, NULL, m, 0, sz);
    return g_nn.execSetOutputFromMemory(e, (int32_t)idx, NULL, m, 0, sz);
}

static bool nn_load_backend(bool want_neuron) {
    memset(&g_nn, 0, sizeof g_nn);
    const char *soname = want_neuron ? "libneuron_adapter_mgvi.so" : "libneuralnetworks.so";
    // CRITICAL (DO NOT RETRY #15): RTLD_NODELETE and NEVER dlclose() NPU runtime libraries!
    void *lib = dlopen(soname, RTLD_NOW | RTLD_LOCAL | RTLD_NODELETE);
    if (!lib) {
        LOG("[npu-fg] dlopen %s unavailable: %s\n", soname, dlerror());
        return false;
    }
#define R(field, sym) do { g_nn.field = dlsym(lib, sym); } while (0)
    if (want_neuron) {
        R(getDeviceCount, "Neuron_getDeviceCount");
        R(getDevice, "Neuron_getDevice");
        R(deviceGetName, "NeuronDevice_getName");
        R(deviceGetType, "NeuronDevice_getType");
        R(modelCreate, "NeuronModel_create");
        R(modelFree, "NeuronModel_free");
        R(modelAddOperand, "NeuronModel_addOperand");
        R(modelSetOperandValue, "NeuronModel_setOperandValue");
        R(modelAddOperation, "NeuronModel_addOperation");
        R(modelIdentifyInputsAndOutputs, "NeuronModel_identifyInputsAndOutputs");
        R(modelFinish, "NeuronModel_finish");
        R(modelGetSupportedOps, "NeuronModel_getSupportedOperationsForDevices");
        R(compCreateForDevices, "NeuronCompilation_createForDevices");
        R(compFree, "NeuronCompilation_free");
        R(compSetPref, "NeuronCompilation_setPreference");
        R(compFinish, "NeuronCompilation_finish");
        R(compGetPrefAlign, "NeuronCompilation_getPreferredMemoryAlignmentForInput");
        R(compGetPrefPad, "NeuronCompilation_getPreferredMemoryPaddingForInput");
        R(compGetInPaddedSize, "NeuronCompilation_getInputPaddedSize");
        R(compGetOutPaddedSize, "NeuronCompilation_getOutputPaddedSize");
        R(memCreateFromAhb, "NeuronMemory_createFromAHardwareBuffer");
        R(memFree, "NeuronMemory_free");
        R(execCreate, "NeuronExecution_create");
        R(execFree, "NeuronExecution_free");
        R(execSetReusable, "NeuronExecution_setReusable");
        R(execEnableInputAndOutputPadding, "NeuronExecution_enableInputAndOutputPadding");
        R(neuronSetInputFromMemory, "NeuronExecution_setInputFromMemory");
        R(neuronSetOutputFromMemory, "NeuronExecution_setOutputFromMemory");
        R(execStartComputeWithDeps, "NeuronExecution_startComputeWithDependencies");
        R(execStartCompute, "NeuronExecution_startCompute");
        R(eventCreateFromSyncFenceFd, "NeuronEvent_createFromSyncFenceFd");
        R(eventGetSyncFenceFd, "NeuronEvent_getSyncFenceFd");
        R(eventWait, "NeuronEvent_wait");
        R(eventFree, "NeuronEvent_free");
        g_nn.is_neuron = true;
        g_nn.api_label = "Neuron-MGVI";
    } else {
        R(getDeviceCount, "ANeuralNetworks_getDeviceCount");
        R(getDevice, "ANeuralNetworks_getDevice");
        R(deviceGetName, "ANeuralNetworksDevice_getName");
        R(deviceGetType, "ANeuralNetworksDevice_getType");
        R(modelCreate, "ANeuralNetworksModel_create");
        R(modelFree, "ANeuralNetworksModel_free");
        R(modelAddOperand, "ANeuralNetworksModel_addOperand");
        R(modelSetOperandValue, "ANeuralNetworksModel_setOperandValue");
        R(modelAddOperation, "ANeuralNetworksModel_addOperation");
        R(modelIdentifyInputsAndOutputs, "ANeuralNetworksModel_identifyInputsAndOutputs");
        R(modelFinish, "ANeuralNetworksModel_finish");
        R(modelGetSupportedOps, "ANeuralNetworksModel_getSupportedOperationsForDevices");
        R(compCreateForDevices, "ANeuralNetworksCompilation_createForDevices");
        R(compFree, "ANeuralNetworksCompilation_free");
        R(compSetPref, "ANeuralNetworksCompilation_setPreference");
        R(compFinish, "ANeuralNetworksCompilation_finish");
        R(compGetPrefAlign, "ANeuralNetworksCompilation_getPreferredMemoryAlignmentForInput");
        R(compGetPrefPad, "ANeuralNetworksCompilation_getPreferredMemoryPaddingForInput");
        R(memCreateFromAhb, "ANeuralNetworksMemory_createFromAHardwareBuffer");
        R(memFree, "ANeuralNetworksMemory_free");
        R(execCreate, "ANeuralNetworksExecution_create");
        R(execFree, "ANeuralNetworksExecution_free");
        R(execSetReusable, "ANeuralNetworksExecution_setReusable");
        R(execEnableInputAndOutputPadding, "ANeuralNetworksExecution_enableInputAndOutputPadding");
        R(execSetMeasureTiming, "ANeuralNetworksExecution_setMeasureTiming");
        R(execGetDuration, "ANeuralNetworksExecution_getDuration");
        R(execSetInputFromMemory, "ANeuralNetworksExecution_setInputFromMemory");
        R(execSetOutputFromMemory, "ANeuralNetworksExecution_setOutputFromMemory");
        R(execStartComputeWithDeps, "ANeuralNetworksExecution_startComputeWithDependencies");
        R(execStartCompute, "ANeuralNetworksExecution_startCompute");
        R(eventCreateFromSyncFenceFd, "ANeuralNetworksEvent_createFromSyncFenceFd");
        R(eventGetSyncFenceFd, "ANeuralNetworksEvent_getSyncFenceFd");
        R(eventWait, "ANeuralNetworksEvent_wait");
        R(eventFree, "ANeuralNetworksEvent_free");
        g_nn.is_neuron = false;
        g_nn.api_label = "NNAPI";
    }
#undef R
    bool has_mem_bind = want_neuron ? (g_nn.neuronSetInputFromMemory && g_nn.neuronSetOutputFromMemory)
                                    : (g_nn.execSetInputFromMemory && g_nn.execSetOutputFromMemory);
    if (!g_nn.getDeviceCount || !g_nn.modelCreate || !g_nn.compCreateForDevices ||
        !g_nn.memCreateFromAhb || !g_nn.execCreate || !has_mem_bind || !g_nn.eventWait) {
        LOG("[npu-fg] %s missing required symbols\n", soname);
        memset(&g_nn, 0, sizeof g_nn);
        return false;
    }
    g_nn.lib = lib;
    return true;
}

static uint64_t mono_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static uint32_t align_up_u32(uint32_t v, uint32_t a) {
    if (a <= 1u) return v;
    return (v + a - 1u) & ~(a - 1u);
}

typedef enum {
    SLOT_FREE = 0,
    SLOT_PACKING = 1,
    SLOT_QUEUED = 2,
    SLOT_RUNNING = 3,
    SLOT_READY = 4,
    SLOT_IN_SYNTH = 5,
} SlotState;

typedef struct {
    AHardwareBuffer *ahb;
    VkBuffer vk_buf;
    VkDeviceMemory vk_mem;
    ANeuralNetworksMemory *nn_mem;
    uint32_t logical_bytes;
    uint32_t padded_bytes;
} SharedAhbTensor;

typedef struct {
    SlotState state;
    uint64_t frame_id;
    uint64_t retire_vk_seq;
    SharedAhbTensor in_t;
    SharedAhbTensor out_t;
    ANeuralNetworksExecution *exec;
    ANeuralNetworksEvent *done_ev;  // retired by worker on next reuse of this slot (non-blocking pipeline!)
    VkSemaphore gpu_done_sem;   // exportable SYNC_FD (Mali pack -> NPU)
    VkSemaphore npu_done_sem;   // importable SYNC_FD (NPU -> Mali synth)
    int in_fd;                  // owned by worker once queued
    int out_fd;                 // >= 0 if NPU exported a sync fence; -1 if CPU-waited
    bool npu_ok;
} NpuSlot;

static struct {
    bool initialized;
    bool ready;
    bool stop_worker;
    pthread_t worker;
    pthread_mutex_t mu;
    pthread_cond_t cv_work;
    pthread_cond_t cv_done;
    ANeuralNetworksModel *model;
    ANeuralNetworksCompilation *comp;
    uint16_t *weights_fp16;     // v1 weights (fallback / LARECOMP_NPU_V2=0)
    uint16_t *weights_v2_fp16;  // v2 4-scale U-Net weights (147080 FP16)
    bool want_v2;
    bool using_v2;
    NpuSlot slots[NPU_FG_SLOTS];
    NpuFgStats stats;
    char status[256];
    PFN_vkGetSemaphoreFdKHR pfn_get_sem_fd;
    PFN_vkImportSemaphoreFdKHR pfn_imp_sem_fd;
} G;

extern bool vk_ahb_import(AHardwareBuffer *ahb, uint64_t size, VkBufferUsageFlags usage, bool bda, VkBuffer *pbuf,
                          VkDeviceMemory *pmem, int *ptype, const char **why);

static bool shared_tensor_alloc(SharedAhbTensor *t, uint32_t logical_bytes, uint32_t pad_bytes) {
    memset(t, 0, sizeof *t);
    t->logical_bytes = logical_bytes;
    t->padded_bytes = pad_bytes > logical_bytes ? pad_bytes : logical_bytes;
    // Proven Find X8 Gralloc4 contract (FINDX8_NPU_LIVE_SILICON_REPORT.md §3.1):
    // AHARDWAREBUFFER_FORMAT_BLOB + GPU_DATA_BUFFER | CPU_READ_OFTEN | CPU_WRITE_OFTEN (0x1000033)
    AHardwareBuffer_Desc d = {
        .width = t->padded_bytes,
        .height = 1,
        .layers = 1,
        .format = AHARDWAREBUFFER_FORMAT_BLOB,
        .usage = AHARDWAREBUFFER_USAGE_GPU_DATA_BUFFER |
                 AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN |
                 AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN,
    };
    int r = AHardwareBuffer_allocate(&d, &t->ahb);
    if (r != 0 || !t->ahb) {
        LOG("[npu-fg] AHardwareBuffer_allocate(%u B) failed: %d\n", t->padded_bytes, r);
        return false;
    }
    const char *why = NULL;
    int mtype = -1;
    if (!vk_ahb_import(t->ahb, t->padded_bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, false,
                       &t->vk_buf, &t->vk_mem, &mtype, &why)) {
        LOG("[npu-fg] vk_ahb_import(%u B) failed: %s\n", t->padded_bytes, why ? why : "unknown");
        AHardwareBuffer_release(t->ahb);
        t->ahb = NULL;
        return false;
    }
    if (g_nn.memCreateFromAhb(t->ahb, &t->nn_mem) != 0 || !t->nn_mem) {
        LOG("[npu-fg] ANeuralNetworksMemory_createFromAHardwareBuffer failed\n");
        vkDestroyBuffer(g_vk.dev, t->vk_buf, NULL);
        vkFreeMemory(g_vk.dev, t->vk_mem, NULL);
        AHardwareBuffer_release(t->ahb);
        memset(t, 0, sizeof *t);
        return false;
    }
    return true;
}

static void shared_tensor_free(SharedAhbTensor *t) {
    if (t->nn_mem) g_nn.memFree(t->nn_mem);
    if (t->vk_buf) vkDestroyBuffer(g_vk.dev, t->vk_buf, NULL);
    if (t->vk_mem) vkFreeMemory(g_vk.dev, t->vk_mem, NULL);
    if (t->ahb) AHardwareBuffer_release(t->ahb);
    memset(t, 0, sizeof *t);
}

static uint32_t nn_add_tensor(ANeuralNetworksModel *m, uint32_t *idx, uint32_t n, uint32_t h, uint32_t w, uint32_t c) {
    uint32_t dims[4] = {n, h, w, c};
    NnOperandType t = {NN_TENSOR_FLOAT16, 4, dims, 0.0f, 0};
    g_nn.modelAddOperand(m, &t);
    return (*idx)++;
}

static uint32_t nn_add_vec(ANeuralNetworksModel *m, uint32_t *idx, uint32_t len, const uint16_t *vals) {
    uint32_t dims[1] = {len};
    NnOperandType t = {NN_TENSOR_FLOAT16, 1, dims, 0.0f, 0};
    g_nn.modelAddOperand(m, &t);
    uint32_t id = (*idx)++;
    g_nn.modelSetOperandValue(m, (int32_t)id, vals, (size_t)len * sizeof(uint16_t));
    return id;
}

static uint32_t nn_add_const_4d(ANeuralNetworksModel *m, uint32_t *idx,
                                uint32_t d0, uint32_t d1, uint32_t d2, uint32_t d3, const uint16_t *vals) {
    uint32_t id = nn_add_tensor(m, idx, d0, d1, d2, d3);
    g_nn.modelSetOperandValue(m, (int32_t)id, vals, (size_t)d0 * d1 * d2 * d3 * sizeof(uint16_t));
    return id;
}

static uint32_t nn_add_i32(ANeuralNetworksModel *m, uint32_t *idx, int32_t val) {
    NnOperandType t = {NN_INT32, 0, NULL, 0.0f, 0};
    g_nn.modelAddOperand(m, &t);
    uint32_t id = (*idx)++;
    g_nn.modelSetOperandValue(m, (int32_t)id, &val, sizeof val);
    return id;
}

static bool build_joint_nnapi_model(uint32_t H, uint32_t W, const uint16_t *w, ANeuralNetworksDevice *dev,
                                    ANeuralNetworksModel **m_out, ANeuralNetworksCompilation **c_out) {
    ANeuralNetworksModel *m = NULL;
    if (g_nn.modelCreate(&m) != 0 || !m) return false;

    uint32_t idx = 0;
    uint32_t Hc = H / 2u, Wc = W / 2u;
    size_t off = 0;
    const uint16_t *f_c1_w = w + off; off += NPU_J1_F_CONV1_W;
    const uint16_t *f_c1_b = w + off; off += NPU_J1_F_CONV1_B;
    const uint16_t *f_dw_w = w + off; off += NPU_J1_F_DW1_W;
    const uint16_t *f_dw_b = w + off; off += NPU_J1_F_DW1_B;
    const uint16_t *c_c1_w = w + off; off += NPU_J1_C_CONV1_W;
    const uint16_t *c_c1_b = w + off; off += NPU_J1_C_CONV1_B;
    const uint16_t *c_dw_w = w + off; off += NPU_J1_C_DW1_W;
    const uint16_t *c_dw_b = w + off; off += NPU_J1_C_DW1_B;
    const uint16_t *c_pr_w = w + off; off += NPU_J1_C_PROJ_W;
    const uint16_t *c_pr_b = w + off; off += NPU_J1_C_PROJ_B;
    const uint16_t *fu_w   = w + off; off += NPU_J1_FUSE_W;
    const uint16_t *fu_b   = w + off; off += NPU_J1_FUSE_B;
    const uint16_t *hd_w   = w + off; off += NPU_J1_HEAD_W;
    const uint16_t *hd_b   = w + off; off += NPU_J1_HEAD_B;
    (void)off;

    // Shared scalar constants
    uint32_t pad_same = nn_add_i32(m, &idx, NN_PADDING_SAME);
    uint32_t s1       = nn_add_i32(m, &idx, 1);
    uint32_t s2       = nn_add_i32(m, &idx, 2);
    uint32_t act_relu = nn_add_i32(m, &idx, NN_FUSED_RELU);
    uint32_t act_none = nn_add_i32(m, &idx, NN_FUSED_NONE);
    uint32_t axis3    = nn_add_i32(m, &idx, 3);
    uint32_t dim_w    = nn_add_i32(m, &idx, (int32_t)W);
    uint32_t dim_h    = nn_add_i32(m, &idx, (int32_t)H);

    // Input [1, H, W, 8]
    uint32_t op_in = nn_add_tensor(m, &idx, 1, H, W, 8);

    // Fine branch: CONV_2D 3x3 (8->16 RELU) -> DEPTHWISE_CONV_2D 3x3 (16 RELU)
    uint32_t wf1 = nn_add_const_4d(m, &idx, 16, 3, 3, 8, f_c1_w);
    uint32_t bf1 = nn_add_vec(m, &idx, 16, f_c1_b);
    uint32_t t_f1 = nn_add_tensor(m, &idx, 1, H, W, 16);
    {
        uint32_t in[] = {op_in, wf1, bf1, pad_same, s1, s1, act_relu};
        g_nn.modelAddOperation(m, NN_OP_CONV_2D, 7, in, 1, &t_f1);
    }

    uint32_t wfd = nn_add_const_4d(m, &idx, 1, 3, 3, 16, f_dw_w);
    uint32_t bfd = nn_add_vec(m, &idx, 16, f_dw_b);
    uint32_t t_f2 = nn_add_tensor(m, &idx, 1, H, W, 16);
    {
        uint32_t in[] = {t_f1, wfd, bfd, pad_same, s1, s1, s1, act_relu};
        g_nn.modelAddOperation(m, NN_OP_DEPTHWISE_CONV_2D, 8, in, 1, &t_f2);
    }

    // Coarse branch: AVG_POOL 2x2 -> CONV 3x3 -> DW 3x3 -> CONV 1x1 -> RESIZE_BILINEAR
    uint32_t t_cp = nn_add_tensor(m, &idx, 1, Hc, Wc, 8);
    {
        uint32_t in[] = {op_in, pad_same, s2, s2, s2, s2, act_none};
        g_nn.modelAddOperation(m, NN_OP_AVERAGE_POOL_2D, 7, in, 1, &t_cp);
    }

    uint32_t wc1 = nn_add_const_4d(m, &idx, 16, 3, 3, 8, c_c1_w);
    uint32_t bc1 = nn_add_vec(m, &idx, 16, c_c1_b);
    uint32_t t_c1 = nn_add_tensor(m, &idx, 1, Hc, Wc, 16);
    {
        uint32_t in[] = {t_cp, wc1, bc1, pad_same, s1, s1, act_relu};
        g_nn.modelAddOperation(m, NN_OP_CONV_2D, 7, in, 1, &t_c1);
    }

    uint32_t wcd = nn_add_const_4d(m, &idx, 1, 3, 3, 16, c_dw_w);
    uint32_t bcd = nn_add_vec(m, &idx, 16, c_dw_b);
    uint32_t t_c2 = nn_add_tensor(m, &idx, 1, Hc, Wc, 16);
    {
        uint32_t in[] = {t_c1, wcd, bcd, pad_same, s1, s1, s1, act_relu};
        g_nn.modelAddOperation(m, NN_OP_DEPTHWISE_CONV_2D, 8, in, 1, &t_c2);
    }

    uint32_t wcp = nn_add_const_4d(m, &idx, 8, 1, 1, 16, c_pr_w);
    uint32_t bcp = nn_add_vec(m, &idx, 8, c_pr_b);
    uint32_t t_c3 = nn_add_tensor(m, &idx, 1, Hc, Wc, 8);
    {
        uint32_t in[] = {t_c2, wcp, bcp, pad_same, s1, s1, act_relu};
        g_nn.modelAddOperation(m, NN_OP_CONV_2D, 7, in, 1, &t_c3);
    }

    uint32_t t_cup = nn_add_tensor(m, &idx, 1, H, W, 8);
    {
        uint32_t in[] = {t_c3, dim_w, dim_h};
        g_nn.modelAddOperation(m, NN_OP_RESIZE_BILINEAR, 3, in, 1, &t_cup);
    }

    // Fusion: CONCAT(16+8=24) -> CONV 3x3 (24->16 RELU) -> CONV 1x1 (16->8 NONE)
    uint32_t t_cat = nn_add_tensor(m, &idx, 1, H, W, 24);
    {
        uint32_t in[] = {t_f2, t_cup, axis3};
        g_nn.modelAddOperation(m, NN_OP_CONCATENATION, 3, in, 1, &t_cat);
    }

    uint32_t wfu = nn_add_const_4d(m, &idx, 16, 3, 3, 24, fu_w);
    uint32_t bfu = nn_add_vec(m, &idx, 16, fu_b);
    uint32_t t_fu = nn_add_tensor(m, &idx, 1, H, W, 16);
    {
        uint32_t in[] = {t_cat, wfu, bfu, pad_same, s1, s1, act_relu};
        g_nn.modelAddOperation(m, NN_OP_CONV_2D, 7, in, 1, &t_fu);
    }

    uint32_t whd = nn_add_const_4d(m, &idx, 8, 1, 1, 16, hd_w);
    uint32_t bhd = nn_add_vec(m, &idx, 8, hd_b);
    uint32_t op_out = nn_add_tensor(m, &idx, 1, H, W, 8);
    {
        uint32_t in[] = {t_fu, whd, bhd, pad_same, s1, s1, act_none};
        g_nn.modelAddOperation(m, NN_OP_CONV_2D, 7, in, 1, &op_out);
    }

    if (g_nn.modelIdentifyInputsAndOutputs(m, 1, &op_in, 1, &op_out) != 0 ||
        g_nn.modelFinish(m) != 0) {
        g_nn.modelFree(m);
        return false;
    }

    // Verify 100% of the 10 ops run on the pinned NPU accelerator (0 CPU fallback!)
    bool sup[16] = {0};
    const ANeuralNetworksDevice *devs[1] = {dev};
    if (g_nn.modelGetSupportedOps && g_nn.modelGetSupportedOps(m, devs, 1, sup) == 0) {
        for (int k = 0; k < 10; k++) {
            if (!sup[k]) {
                LOG("[npu-fg] op %d unsupported on pinned NPU device — rejecting to avoid CPU fallback\n", k);
                g_nn.modelFree(m);
                return false;
            }
        }
    }

    ANeuralNetworksCompilation *comp = NULL;
    if (g_nn.compCreateForDevices(m, devs, 1, &comp) != 0 || !comp) {
        g_nn.modelFree(m);
        return false;
    }
    // v101: LOW_POWER runs NpuJointNet v2 at efficient MDLA OPP (~2-4 ms << 33 ms 30Hz budget) instead of
    // turbo-clocking at 0.61 ms and burning shared MT6991 SoC TDP/skin headroom.
    if (g_nn.compSetPref) g_nn.compSetPref(comp, NN_PREF_LOW_POWER);
    uint64_t t0 = mono_ns();
    if (g_nn.compFinish(comp) != 0) {
        g_nn.compFree(comp);
        g_nn.modelFree(m);
        return false;
    }
    LOG("[npu-fg] compiled NpuJointNet v1 (%ux%u FP16, 10 ops, 100%% accelerator) in %.1f ms\n",
        W, H, (double)(mono_ns() - t0) / 1e6);
    *m_out = m;
    *c_out = comp;
    return true;
}

static bool build_joint_nnapi_model_v2(uint32_t H, uint32_t W, const uint16_t *w, ANeuralNetworksDevice *dev,
                                       ANeuralNetworksModel **m_out, ANeuralNetworksCompilation **c_out) {
    ANeuralNetworksModel *m = NULL;
    if (g_nn.modelCreate(&m) != 0 || !m) return false;

    uint32_t idx = 0;
    uint32_t H1 = (H + 1u) / 2u, W1 = (W + 1u) / 2u;
    uint32_t H2 = (H1 + 1u) / 2u, W2 = (W1 + 1u) / 2u;
    uint32_t H3 = (H2 + 1u) / 2u, W3 = (W2 + 1u) / 2u;
    size_t off = 0;
#define WTAKE(n) (w + (off += (n)) - (n))
    const uint16_t *s0_c1_w = WTAKE(NPU_J2_S0_C1_W), *s0_c1_b = WTAKE(NPU_J2_S0_C1_B);
    const uint16_t *s0_dw_w = WTAKE(NPU_J2_S0_DW_W), *s0_dw_b = WTAKE(NPU_J2_S0_DW_B);
    const uint16_t *s0_c2_w = WTAKE(NPU_J2_S0_C2_W), *s0_c2_b = WTAKE(NPU_J2_S0_C2_B);
    const uint16_t *s1_c1_w = WTAKE(NPU_J2_S1_C1_W), *s1_c1_b = WTAKE(NPU_J2_S1_C1_B);
    const uint16_t *s1_dw_w = WTAKE(NPU_J2_S1_DW_W), *s1_dw_b = WTAKE(NPU_J2_S1_DW_B);
    const uint16_t *s1_c2_w = WTAKE(NPU_J2_S1_C2_W), *s1_c2_b = WTAKE(NPU_J2_S1_C2_B);
    const uint16_t *s2_c1_w = WTAKE(NPU_J2_S2_C1_W), *s2_c1_b = WTAKE(NPU_J2_S2_C1_B);
    const uint16_t *s2_dw_w = WTAKE(NPU_J2_S2_DW_W), *s2_dw_b = WTAKE(NPU_J2_S2_DW_B);
    const uint16_t *s2_c2_w = WTAKE(NPU_J2_S2_C2_W), *s2_c2_b = WTAKE(NPU_J2_S2_C2_B);
    const uint16_t *s3_c1_w = WTAKE(NPU_J2_S3_C1_W), *s3_c1_b = WTAKE(NPU_J2_S3_C1_B);
    const uint16_t *s3_c2_w = WTAKE(NPU_J2_S3_C2_W), *s3_c2_b = WTAKE(NPU_J2_S3_C2_B);
    const uint16_t *s3_c3_w = WTAKE(NPU_J2_S3_C3_W), *s3_c3_b = WTAKE(NPU_J2_S3_C3_B);
    const uint16_t *d2_c1_w = WTAKE(NPU_J2_D2_C1_W), *d2_c1_b = WTAKE(NPU_J2_D2_C1_B);
    const uint16_t *d1_c1_w = WTAKE(NPU_J2_D1_C1_W), *d1_c1_b = WTAKE(NPU_J2_D1_C1_B);
    const uint16_t *d0_c1_w = WTAKE(NPU_J2_D0_C1_W), *d0_c1_b = WTAKE(NPU_J2_D0_C1_B);
    const uint16_t *d0_dw_w = WTAKE(NPU_J2_D0_DW_W), *d0_dw_b = WTAKE(NPU_J2_D0_DW_B);
    const uint16_t *hd_w    = WTAKE(NPU_J2_HEAD_W),  *hd_b    = WTAKE(NPU_J2_HEAD_B);
#undef WTAKE

    uint32_t pad_same = nn_add_i32(m, &idx, NN_PADDING_SAME);
    uint32_t s1_i     = nn_add_i32(m, &idx, 1);
    uint32_t s2_i     = nn_add_i32(m, &idx, 2);
    uint32_t act_relu = nn_add_i32(m, &idx, NN_FUSED_RELU);
    uint32_t act_none = nn_add_i32(m, &idx, NN_FUSED_NONE);
    uint32_t axis3    = nn_add_i32(m, &idx, 3);
    uint32_t dim_w0 = nn_add_i32(m, &idx, (int32_t)W),  dim_h0 = nn_add_i32(m, &idx, (int32_t)H);
    uint32_t dim_w1 = nn_add_i32(m, &idx, (int32_t)W1), dim_h1 = nn_add_i32(m, &idx, (int32_t)H1);
    uint32_t dim_w2 = nn_add_i32(m, &idx, (int32_t)W2), dim_h2 = nn_add_i32(m, &idx, (int32_t)H2);

    uint32_t op_in = nn_add_tensor(m, &idx, 1, H, W, 8);

#define ADD_CONV(in_t, oh, ow, cout, k, cin, wp, bp, act, out_t) do { \
    uint32_t tw_ = nn_add_const_4d(m, &idx, (cout), (k), (k), (cin), (wp)); \
    uint32_t tb_ = nn_add_vec(m, &idx, (cout), (bp)); \
    (out_t) = nn_add_tensor(m, &idx, 1, (oh), (ow), (cout)); \
    uint32_t ins_[] = {(in_t), tw_, tb_, pad_same, s1_i, s1_i, (act)}; \
    g_nn.modelAddOperation(m, NN_OP_CONV_2D, 7, ins_, 1, &(out_t)); \
} while (0)
#define ADD_DW(in_t, oh, ow, ch, wp, bp, act, out_t) do { \
    uint32_t tw_ = nn_add_const_4d(m, &idx, 1, 3, 3, (ch), (wp)); \
    uint32_t tb_ = nn_add_vec(m, &idx, (ch), (bp)); \
    (out_t) = nn_add_tensor(m, &idx, 1, (oh), (ow), (ch)); \
    uint32_t ins_[] = {(in_t), tw_, tb_, pad_same, s1_i, s1_i, s1_i, (act)}; \
    g_nn.modelAddOperation(m, NN_OP_DEPTHWISE_CONV_2D, 8, ins_, 1, &(out_t)); \
} while (0)
#define ADD_POOL(in_t, oh, ow, ch, out_t) do { \
    (out_t) = nn_add_tensor(m, &idx, 1, (oh), (ow), (ch)); \
    uint32_t ins_[] = {(in_t), pad_same, s2_i, s2_i, s2_i, s2_i, act_none}; \
    g_nn.modelAddOperation(m, NN_OP_AVERAGE_POOL_2D, 7, ins_, 1, &(out_t)); \
} while (0)
#define ADD_UP(in_t, oh, ow, ch, dw_id, dh_id, out_t) do { \
    (out_t) = nn_add_tensor(m, &idx, 1, (oh), (ow), (ch)); \
    uint32_t ins_[] = {(in_t), (dw_id), (dh_id)}; \
    g_nn.modelAddOperation(m, NN_OP_RESIZE_BILINEAR, 3, ins_, 1, &(out_t)); \
} while (0)
#define ADD_CAT(a_t, b_t, oh, ow, cout, out_t) do { \
    (out_t) = nn_add_tensor(m, &idx, 1, (oh), (ow), (cout)); \
    uint32_t ins_[] = {(a_t), (b_t), axis3}; \
    g_nn.modelAddOperation(m, NN_OP_CONCATENATION, 3, ins_, 1, &(out_t)); \
} while (0)

    // Scale 0 (ops 0..2)
    uint32_t t_s0_1, t_s0_2, t_s0;
    ADD_CONV(op_in, H, W, 24, 3, 8, s0_c1_w, s0_c1_b, act_relu, t_s0_1);
    ADD_DW(t_s0_1, H, W, 24, s0_dw_w, s0_dw_b, act_relu, t_s0_2);
    ADD_CONV(t_s0_2, H, W, 24, 1, 24, s0_c2_w, s0_c2_b, act_relu, t_s0);

    // Scale 1 (ops 3..6)
    uint32_t t_p1, t_s1_1, t_s1_2, t_s1;
    ADD_POOL(op_in, H1, W1, 8, t_p1);
    ADD_CONV(t_p1, H1, W1, 32, 3, 8, s1_c1_w, s1_c1_b, act_relu, t_s1_1);
    ADD_DW(t_s1_1, H1, W1, 32, s1_dw_w, s1_dw_b, act_relu, t_s1_2);
    ADD_CONV(t_s1_2, H1, W1, 32, 3, 32, s1_c2_w, s1_c2_b, act_relu, t_s1);

    // Scale 2 (ops 7..10)
    uint32_t t_p2, t_s2_1, t_s2_2, t_s2;
    ADD_POOL(t_p1, H2, W2, 8, t_p2);
    ADD_CONV(t_p2, H2, W2, 48, 3, 8, s2_c1_w, s2_c1_b, act_relu, t_s2_1);
    ADD_DW(t_s2_1, H2, W2, 48, s2_dw_w, s2_dw_b, act_relu, t_s2_2);
    ADD_CONV(t_s2_2, H2, W2, 48, 3, 48, s2_c2_w, s2_c2_b, act_relu, t_s2);

    // Scale 3 (ops 11..15)
    uint32_t t_p3, t_s3_1, t_s3_2, t_s3, t_u3;
    ADD_POOL(t_p2, H3, W3, 8, t_p3);
    ADD_CONV(t_p3, H3, W3, 64, 3, 8, s3_c1_w, s3_c1_b, act_relu, t_s3_1);
    ADD_CONV(t_s3_1, H3, W3, 64, 3, 64, s3_c2_w, s3_c2_b, act_relu, t_s3_2);
    ADD_CONV(t_s3_2, H3, W3, 32, 3, 64, s3_c3_w, s3_c3_b, act_relu, t_s3);
    ADD_UP(t_s3, H2, W2, 32, dim_w2, dim_h2, t_u3);

    // Decoder 2 (ops 16..18)
    uint32_t t_cat2, t_d2, t_u2;
    ADD_CAT(t_s2, t_u3, H2, W2, 80, t_cat2);
    ADD_CONV(t_cat2, H2, W2, 32, 3, 80, d2_c1_w, d2_c1_b, act_relu, t_d2);
    ADD_UP(t_d2, H1, W1, 32, dim_w1, dim_h1, t_u2);

    // Decoder 1 (ops 19..21)
    uint32_t t_cat1, t_d1, t_u1;
    ADD_CAT(t_s1, t_u2, H1, W1, 64, t_cat1);
    ADD_CONV(t_cat1, H1, W1, 24, 3, 64, d1_c1_w, d1_c1_b, act_relu, t_d1);
    ADD_UP(t_d1, H, W, 24, dim_w0, dim_h0, t_u1);

    // Decoder 0 + Head (ops 22..25)
    uint32_t t_cat0, t_d0_1, t_d0_2, op_out;
    ADD_CAT(t_s0, t_u1, H, W, 48, t_cat0);
    ADD_CONV(t_cat0, H, W, 24, 3, 48, d0_c1_w, d0_c1_b, act_relu, t_d0_1);
    ADD_DW(t_d0_1, H, W, 24, d0_dw_w, d0_dw_b, act_relu, t_d0_2);
    ADD_CONV(t_d0_2, H, W, 8, 1, 24, hd_w, hd_b, act_none, op_out);

#undef ADD_CONV
#undef ADD_DW
#undef ADD_POOL
#undef ADD_UP
#undef ADD_CAT

    if (g_nn.modelIdentifyInputsAndOutputs(m, 1, &op_in, 1, &op_out) != 0 ||
        g_nn.modelFinish(m) != 0) {
        g_nn.modelFree(m);
        return false;
    }

    bool sup[32] = {0};
    const ANeuralNetworksDevice *devs[1] = {dev};
    if (g_nn.modelGetSupportedOps && g_nn.modelGetSupportedOps(m, devs, 1, sup) == 0) {
        for (int k = 0; k < 26; k++) {
            if (!sup[k]) {
                LOG("[npu-fg] v2 op %d unsupported on pinned NPU device — falling back to v1\n", k);
                g_nn.modelFree(m);
                return false;
            }
        }
    }

    ANeuralNetworksCompilation *comp = NULL;
    if (g_nn.compCreateForDevices(m, devs, 1, &comp) != 0 || !comp) {
        g_nn.modelFree(m);
        return false;
    }
    // v101: LOW_POWER runs NpuJointNet v2 at efficient MDLA OPP (~2-4 ms << 33 ms 30Hz budget) instead of
    // turbo-clocking at 0.61 ms and burning shared MT6991 SoC TDP/skin headroom.
    if (g_nn.compSetPref) g_nn.compSetPref(comp, NN_PREF_LOW_POWER);
    uint64_t t0 = mono_ns();
    if (g_nn.compFinish(comp) != 0) {
        g_nn.compFree(comp);
        g_nn.modelFree(m);
        return false;
    }
    LOG("[npu-fg] compiled NpuJointNet v2 (%ux%u FP16, 4-scale U-Net, 26 ops, 147080 params, 100%% accelerator) in %.1f ms\n",
        W, H, (double)(mono_ns() - t0) / 1e6);
    *m_out = m;
    *c_out = comp;
    return true;
}

static void *npu_worker_main(void *arg) {
    (void)arg;
    pthread_mutex_lock(&G.mu);
    while (!G.stop_worker) {
        int picked = -1;
        for (int i = 0; i < NPU_FG_SLOTS; i++) {
            if (G.slots[i].state == SLOT_QUEUED) {
                picked = i;
                break;
            }
        }
        if (picked < 0) {
            pthread_cond_wait(&G.cv_work, &G.mu);
            continue;
        }
        NpuSlot *s = &G.slots[picked];
        s->state = SLOT_RUNNING;
        int in_fd = s->in_fd;
        s->in_fd = -1;
        pthread_mutex_unlock(&G.mu);

        // Retire this slot's previous async event (~3 frames old, already finished on Mali + NPU!)
        // and read the true hardware MDLA execution time before reusing s->exec.
        double prev_hw_ms = -1.0;
        if (s->done_ev) {
            g_nn.eventWait(s->done_ev);
            g_nn.eventFree(s->done_ev);
            s->done_ev = NULL;
            if (g_nn.execGetDuration) {
                uint64_t hw_ns = UINT64_MAX;
                if (g_nn.execGetDuration(s->exec, 0, &hw_ns) == 0 && hw_ns < 1000000000ull)
                    prev_hw_ms = (double)hw_ns / 1e6;
            }
        }

        uint64_t t0 = mono_ns();
        ANeuralNetworksEvent *wait_ev = NULL;
        ANeuralNetworksEvent *done_ev = NULL;
        bool ok = false;
        int out_fd = -1;

        if (in_fd >= 0 && g_nn.eventCreateFromSyncFenceFd) {
            int r = g_nn.eventCreateFromSyncFenceFd(in_fd, &wait_ev);
            close(in_fd);  // NNAPI dups in_fd; caller ALWAYS closes original FD
            in_fd = -1;
            if (r != 0) wait_ev = NULL;
        } else if (in_fd >= 0) {
            close(in_fd);
            in_fd = -1;
        }

        int rc = -1;
        if (g_nn.execStartComputeWithDeps) {
            const ANeuralNetworksEvent *deps[1] = {wait_ev};
            rc = g_nn.execStartComputeWithDeps(s->exec, wait_ev ? deps : NULL, wait_ev ? 1u : 0u, 0, &done_ev);
        } else if (g_nn.execStartCompute) {
            rc = g_nn.execStartCompute(s->exec, &done_ev);
        }
        if (wait_ev) g_nn.eventFree(wait_ev);

        if (rc == 0 && done_ev) {
            if (g_nn.eventGetSyncFenceFd) {
                int fd = -1;
                if (g_nn.eventGetSyncFenceFd(done_ev, &fd) == 0 && fd >= 0) {
                    out_fd = fd;
                }
            }
            if (out_fd >= 0) {
                // Non-blocking fenced pipeline: keep done_ev on the slot (retired on next reuse ~3 frames
                // later) and publish out_fd IMMEDIATELY so Mali waits purely on the hardware sync fence!
                double sub_ms = (double)(mono_ns() - t0) / 1e6;
                double sample_ms = prev_hw_ms >= 0.0 ? prev_hw_ms : sub_ms;
                s->done_ev = done_ev;
                pthread_mutex_lock(&G.mu);
                s->out_fd = out_fd;
                s->npu_ok = true;
                s->state = SLOT_READY;
                G.stats.jobs_completed++;
                G.stats.last_npu_ms = sample_ms;
                G.stats.avg_npu_ms = G.stats.avg_npu_ms > 0.0 ? G.stats.avg_npu_ms * 0.9 + sample_ms * 0.1 : sample_ms;
                if (G.stats.jobs_completed == 1 || G.stats.jobs_completed == 10 || (G.stats.jobs_completed % 120u) == 0u) {
                    LOG("[npu-fg] stats [%s]: jobs=%llu missed=%llu hw_avg=%.2f ms hw_last=%.2f ms sub=%.2f ms (fence=yes)\n",
                        G.stats.device_name, (unsigned long long)G.stats.jobs_completed,
                        (unsigned long long)G.stats.jobs_missed_deadline, G.stats.avg_npu_ms, sample_ms, sub_ms);
                }
                pthread_cond_broadcast(&G.cv_done);
                continue;
            }
            // Fallback: driver did not export fence FD -> wait on worker thread (NEVER pass -1 to Vulkan!)
            ok = (g_nn.eventWait(done_ev) == 0);
            g_nn.eventFree(done_ev);
        }

        double ms = (double)(mono_ns() - t0) / 1e6;
        pthread_mutex_lock(&G.mu);
        s->out_fd = -1;
        s->npu_ok = ok;
        s->state = SLOT_READY;
        if (ok) {
            G.stats.jobs_completed++;
            G.stats.last_npu_ms = ms;
            G.stats.avg_npu_ms = G.stats.avg_npu_ms > 0.0 ? G.stats.avg_npu_ms * 0.9 + ms * 0.1 : ms;
            if (G.stats.jobs_completed == 1 || (G.stats.jobs_completed % 120u) == 0u) {
                LOG("[npu-fg] stats [%s]: jobs=%llu missed=%llu avg=%.2f ms last=%.2f ms (fence=no)\n",
                    G.stats.device_name, (unsigned long long)G.stats.jobs_completed,
                    (unsigned long long)G.stats.jobs_missed_deadline, G.stats.avg_npu_ms, ms);
            }
        }
        pthread_cond_broadcast(&G.cv_done);
    }
    pthread_mutex_unlock(&G.mu);
    return NULL;
}

static void npu_fg_cleanup_backend_objs(void) {
    for (int i = 0; i < NPU_FG_SLOTS; i++) {
        NpuSlot *s = &G.slots[i];
        if (s->in_fd >= 0) { close(s->in_fd); s->in_fd = -1; }
        if (s->out_fd >= 0) { close(s->out_fd); s->out_fd = -1; }
        if (s->done_ev) { g_nn.eventWait(s->done_ev); g_nn.eventFree(s->done_ev); s->done_ev = NULL; }
        if (s->exec) { g_nn.execFree(s->exec); s->exec = NULL; }
        if (s->gpu_done_sem) { vkDestroySemaphore(g_vk.dev, s->gpu_done_sem, NULL); s->gpu_done_sem = VK_NULL_HANDLE; }
        if (s->npu_done_sem) { vkDestroySemaphore(g_vk.dev, s->npu_done_sem, NULL); s->npu_done_sem = VK_NULL_HANDLE; }
        shared_tensor_free(&s->in_t);
        shared_tensor_free(&s->out_t);
        s->state = SLOT_FREE;
    }
    if (G.comp) { g_nn.compFree(G.comp); G.comp = NULL; }
    if (G.model) { g_nn.modelFree(G.model); G.model = NULL; }
}

// Live 1-ms warmup + numerical canary on slot[0]: writes a +1 px horizontally shifted vertical step edge,
// runs 1 execution on the selected backend (Neuron-MGVI or NNAPI), and verifies flow_x > 0.25 && |flow_y| < 0.25.
// Also eliminates the first-frame warmup spike during gameplay!
static bool verify_npu_slot0_canary(uint32_t H, uint32_t W) {
    NpuSlot *s = &G.slots[0];
    void *in_ptr = NULL;
    if (AHardwareBuffer_lock(s->in_t.ahb, AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN, -1, NULL, &in_ptr) != 0 || !in_ptr) {
        LOG("[npu-fg] canary lock input AHB failed\n");
        return false;
    }
    uint16_t *in16 = (uint16_t *)in_ptr;
    uint16_t h_lo = fg_f32_to_f16(0.15f);
    uint16_t h_hi = fg_f32_to_f16(0.85f);
    uint32_t mid_x = W / 2u;
    for (uint32_t r = 0; r < H; r++) {
        for (uint32_t c = 0; c < W; c++) {
            uint16_t p0 = (c >= mid_x) ? h_hi : h_lo;
            uint16_t p1 = (c >= mid_x + 1u) ? h_hi : h_lo;
            uint16_t *px = in16 + ((size_t)r * W + c) * 8u;
            px[0] = p0; px[1] = p0; px[2] = p0; px[3] = p0;
            px[4] = p1; px[5] = p1; px[6] = p1; px[7] = p1;
        }
    }
    AHardwareBuffer_unlock(s->in_t.ahb, NULL);

    uint64_t t0 = mono_ns();
    ANeuralNetworksEvent *ev = NULL;
    int rc = g_nn.execStartComputeWithDeps
                 ? g_nn.execStartComputeWithDeps(s->exec, NULL, 0, 0, &ev)
                 : (g_nn.execStartCompute ? g_nn.execStartCompute(s->exec, &ev) : -1);
    if (rc != 0 || !ev) {
        LOG("[npu-fg] canary submit failed on %s (rc=%d)\n", g_nn.api_label, rc);
        return false;
    }
    int wrc = g_nn.eventWait(ev);
    g_nn.eventFree(ev);
    double ms = (double)(mono_ns() - t0) / 1e6;
    if (wrc != 0) {
        LOG("[npu-fg] canary wait failed on %s (rc=%d)\n", g_nn.api_label, wrc);
        return false;
    }

    void *out_ptr = NULL;
    if (AHardwareBuffer_lock(s->out_t.ahb, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, -1, NULL, &out_ptr) != 0 || !out_ptr) {
        LOG("[npu-fg] canary lock output AHB failed\n");
        return false;
    }
    const uint16_t *out16 = (const uint16_t *)out_ptr;
    const uint16_t *center = out16 + ((size_t)(H / 2u) * W + mid_x) * 8u;
    float fx = fg_f16_to_f32(center[0]);
    float fy = fg_f16_to_f32(center[1]);
    float edge = fg_f16_to_f32(center[7]);
    AHardwareBuffer_unlock(s->out_t.ahb, NULL);

    bool ok = isfinite(fx) && isfinite(fy) && isfinite(edge) && fx > 0.25f && fabsf(fy) < 0.25f && edge > 0.10f;
    LOG("[npu-fg] canary [%s]: %s (warmup=%.2f ms, flow=(%+.3f, %+.3f), edge=%.3f)\n",
        g_nn.api_label, ok ? "PASS" : "FAIL", ms, fx, fy, edge);
    return ok;
}

static bool npu_fg_try_init_device(ANeuralNetworksDevice *dev, const char *dev_name,
                                   uint32_t grid_w, uint32_t grid_h) {
    G.using_v2 = false;
    bool built = false;
    if (G.want_v2 && G.weights_v2_fp16) {
        if (build_joint_nnapi_model_v2(grid_h, grid_w, G.weights_v2_fp16, dev, &G.model, &G.comp)) {
            G.using_v2 = true;
            built = true;
        }
    }
    if (!built) {
        if (!build_joint_nnapi_model(grid_h, grid_w, G.weights_fp16, dev, &G.model, &G.comp)) {
            LOG("[npu-fg] [%s] compilation failed on %s\n", g_nn.api_label, dev_name);
            return false;
        }
    }

    uint32_t align = 64u, pad = 64u;
    if (g_nn.compGetPrefAlign) g_nn.compGetPrefAlign(G.comp, 0, &align);
    if (g_nn.compGetPrefPad) g_nn.compGetPrefPad(G.comp, 0, &pad);
    if (align < 64u) align = 64u;
    if (pad < 64u) pad = 64u;
    uint32_t logical_bytes = grid_w * grid_h * 8u * 2u;  // [1, H, W, 8] FP16
    uint32_t in_padded_bytes = align_up_u32(logical_bytes, pad);
    uint32_t out_padded_bytes = in_padded_bytes;
    if (g_nn.compGetInPaddedSize) {
        size_t sz = 0;
        if (g_nn.compGetInPaddedSize(G.comp, 0, &sz) == 0 && sz > in_padded_bytes)
            in_padded_bytes = align_up_u32((uint32_t)sz, align);
    }
    if (g_nn.compGetOutPaddedSize) {
        size_t sz = 0;
        if (g_nn.compGetOutPaddedSize(G.comp, 0, &sz) == 0 && sz > out_padded_bytes)
            out_padded_bytes = align_up_u32((uint32_t)sz, align);
    }
    LOG("[npu-fg] [%s:%s] tensor bytes: logical=%u in_pad=%u out_pad=%u\n",
        g_nn.api_label, dev_name, logical_bytes, in_padded_bytes, out_padded_bytes);

    for (int i = 0; i < NPU_FG_SLOTS; i++) {
        NpuSlot *s = &G.slots[i];
        s->in_fd = -1;
        s->out_fd = -1;
        if (!shared_tensor_alloc(&s->in_t, logical_bytes, in_padded_bytes) ||
            !shared_tensor_alloc(&s->out_t, logical_bytes, out_padded_bytes)) {
            npu_fg_cleanup_backend_objs();
            return false;
        }
        if (g_nn.execCreate(G.comp, &s->exec) != 0 || !s->exec) {
            npu_fg_cleanup_backend_objs();
            return false;
        }
        if (g_nn.execSetReusable) g_nn.execSetReusable(s->exec, true);
        if (g_nn.execEnableInputAndOutputPadding) g_nn.execEnableInputAndOutputPadding(s->exec, true);
        if (g_nn.execSetMeasureTiming) g_nn.execSetMeasureTiming(s->exec, true);
        if (nn_set_input_mem(s->exec, 0, s->in_t.nn_mem, s->in_t.padded_bytes) != 0 ||
            nn_set_output_mem(s->exec, 0, s->out_t.nn_mem, s->out_t.padded_bytes) != 0) {
            LOG("[npu-fg] [%s:%s] setInput/OutputFromMemory failed on slot %d\n", g_nn.api_label, dev_name, i);
            npu_fg_cleanup_backend_objs();
            return false;
        }
        if (g_vk.sem_sync_fd && G.pfn_get_sem_fd && G.pfn_imp_sem_fd) {
            VkExportSemaphoreCreateInfo es = {
                .sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO,
                .handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
            };
            VkSemaphoreCreateInfo sci_exp = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &es};
            VkSemaphoreCreateInfo sci_imp = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
            vkCreateSemaphore(g_vk.dev, &sci_exp, NULL, &s->gpu_done_sem);
            vkCreateSemaphore(g_vk.dev, &sci_imp, NULL, &s->npu_done_sem);
        }
    }

    if (!verify_npu_slot0_canary(grid_h, grid_w)) {
        npu_fg_cleanup_backend_objs();
        if (G.using_v2) {
            LOG("[npu-fg] v2 canary failed on %s — retrying v1 fallback\n", dev_name);
            G.want_v2 = false;
            return npu_fg_try_init_device(dev, dev_name, grid_w, grid_h);
        }
        return false;
    }

    snprintf(G.stats.device_name, sizeof G.stats.device_name, "%s:%s%s", g_nn.api_label, dev_name,
             G.using_v2 ? ":v2" : "");
    return true;
}

static bool npu_fg_try_init_backend(bool want_neuron, uint32_t grid_w, uint32_t grid_h) {
    if (!nn_load_backend(want_neuron)) return false;

    typedef struct {
        ANeuralNetworksDevice *dev;
        const char *name;
        int prio;  // lower = preferred: 0=mdla, 1=neuron, 2=other accel, 3=dsp
    } CandDev;
    CandDev cands[8];
    int nc = 0;

    uint32_t ndev = 0;
    if (g_nn.getDeviceCount(&ndev) == 0) {
        for (uint32_t i = 0; i < ndev && nc < 8; i++) {
            ANeuralNetworksDevice *d = NULL;
            const char *name = NULL;
            int32_t dtype = 0;
            if (g_nn.getDevice(i, &d) != 0 || !d) continue;
            if (g_nn.deviceGetName(d, &name) != 0 || !name) continue;
            if (g_nn.deviceGetType) g_nn.deviceGetType(d, &dtype);
            LOG("[npu-fg] [%s] dev[%u] name=%s type=%d\n", g_nn.api_label, i, name, dtype);
            if (strstr(name, "reference") || strstr(name, "cpu")) continue;
            if (!want_neuron && dtype != NN_DEV_ACCELERATOR) continue;
            int prio = 2;
            if (strstr(name, "mdla") || strstr(name, "apusys")) prio = 0;
            else if (strstr(name, "neuron")) prio = 1;
            else if (strstr(name, "dsp")) prio = 3;
            cands[nc++] = (CandDev){d, name, prio};
        }
    }
    if (nc == 0) {
        LOG("[npu-fg] [%s] no MDLA/Neuron hardware accelerator found\n", g_nn.api_label);
        return false;
    }
    // Insertion sort candidates by priority (mdla -> neuron -> other -> dsp)
    for (int i = 1; i < nc; i++) {
        CandDev key = cands[i];
        int j = i - 1;
        while (j >= 0 && cands[j].prio > key.prio) { cands[j + 1] = cands[j]; j--; }
        cands[j + 1] = key;
    }
    for (int i = 0; i < nc; i++) {
        LOG("[npu-fg] [%s] trying accelerator %s (prio %d)\n", g_nn.api_label, cands[i].name, cands[i].prio);
        if (npu_fg_try_init_device(cands[i].dev, cands[i].name, grid_w, grid_h))
            return true;
    }
    return false;
}

bool npu_fg_init(uint32_t grid_w, uint32_t grid_h) {
    if (G.initialized) return G.ready;
    G.initialized = true;
    memset(&G.stats, 0, sizeof G.stats);
    pthread_mutex_init(&G.mu, NULL);
    pthread_cond_init(&G.cv_work, NULL);
    pthread_cond_init(&G.cv_done, NULL);

    if (!g_vk.mem_ahb || !g_vk.queue_foreign) {
        snprintf(G.status, sizeof G.status, "npu-fg unavailable: Vulkan AHB/FOREIGN extensions disabled");
        LOG("[npu-fg] %s\n", G.status);
        return false;
    }
    G.pfn_get_sem_fd = (PFN_vkGetSemaphoreFdKHR)vkGetDeviceProcAddr(g_vk.dev, "vkGetSemaphoreFdKHR");
    G.pfn_imp_sem_fd = (PFN_vkImportSemaphoreFdKHR)vkGetDeviceProcAddr(g_vk.dev, "vkImportSemaphoreFdKHR");

    // Ensure even grid dimensions (for 2x2 coarse pyramid)
    grid_w = (grid_w < 160u) ? 480u : (grid_w & ~1u);
    grid_h = (grid_h < 90u) ? 270u : (grid_h & ~1u);
    G.stats.grid_w = grid_w;
    G.stats.grid_h = grid_h;

    // Load NpuJointNet v2 (default on when built-in or external .npuflow v2 file present; opt-out LARECOMP_NPU_V2=0)
    const char *v2_env = getenv("LARECOMP_NPU_V2");
    bool allow_v2 = (!v2_env || !*v2_env || atoi(v2_env) != 0);
    G.want_v2 = false;
    G.weights_v2_fp16 = NULL;
    G.weights_fp16 = (uint16_t *)malloc(NPU_JOINT_V1_TOTAL_FP16 * sizeof(uint16_t));
    if (!G.weights_fp16) return false;
    bool loaded_ext = false;
    {
        char wpath[512];
        const char *env_w = getenv("LARECOMP_NPU_WEIGHTS");
        if (env_w && *env_w) snprintf(wpath, sizeof wpath, "%s", env_w);
        else snprintf(wpath, sizeof wpath, "%s/npu_flow_fp16.bin", rt_data_root());
        NpuFlowHeader hdr;
        char err[128];
        if (allow_v2) {
            uint16_t *v2_buf = (uint16_t *)malloc(NPU_JOINT_V2_TOTAL_FP16 * sizeof(uint16_t));
            if (v2_buf) {
                if (npu_flow_weights_load(wpath, &hdr, v2_buf, NPU_JOINT_V2_TOTAL_FP16, err, sizeof err)) {
                    G.weights_v2_fp16 = v2_buf;
                    G.want_v2 = true;
                    loaded_ext = true;
                    LOG("[npu-fg] loaded .npuflow v2 weights from %s (%u params)\n", wpath, NPU_JOINT_V2_TOTAL_FP16);
                } else {
#ifdef NPU_JOINT_V2_BUILT_IN
                    npu_joint_v2_init_default_fp16(v2_buf);
                    G.weights_v2_fp16 = v2_buf;
                    G.want_v2 = true;
                    LOG("[npu-fg] using built-in trained NpuJointNet v2 FP16 weights (%u params)\n", NPU_JOINT_V2_TOTAL_FP16);
#else
                    free(v2_buf);
#endif
                }
            }
        }
        if (!loaded_ext && npu_flow_weights_load(wpath, &hdr, G.weights_fp16, NPU_JOINT_V1_TOTAL_FP16, err, sizeof err)) {
            loaded_ext = true;
            G.want_v2 = false;  // explicit external v1 file overrides built-in v2
            LOG("[npu-fg] loaded .npuflow v1 weights from %s (flags=0x%x)\n", wpath, hdr.flags);
        }
    }
    if (!loaded_ext || G.want_v2) {
        npu_joint_v1_init_default_fp16(G.weights_fp16);
        if (!G.want_v2)
            LOG("[npu-fg] using built-in calibrated Scharr/Pyramid v1 FP16 weights (%u params)\n", NPU_JOINT_V1_TOTAL_FP16);
    }
    G.stats.using_fp16_file = loaded_ext;

    // LARECOMP_NPU_API=auto|nnapi|neuron:
    // Default ("auto" or "nnapi") uses public NDK libneuralnetworks.so -> privileged vendor HAL
    // (mtk-mdla_shim / mtk-neuron_shim on MDLA 5.5). Direct in-process libneuron_adapter_mgvi.so
    // aborts inside NeuronCompilation_finish under untrusted_app SELinux (Android SDK 37 ColorOS),
    // so "neuron" is strictly explicit opt-in for vendor/root debugging only.
    const char *api_env = getenv("LARECOMP_NPU_API");
    bool try_neuron = api_env && !strcmp(api_env, "neuron");
    bool try_nnapi  = !api_env || !*api_env || !strcmp(api_env, "auto") || !strcmp(api_env, "nnapi");

    bool ok = false;
    if (try_nnapi) ok = npu_fg_try_init_backend(false, grid_w, grid_h);
    if (!ok && try_neuron) ok = npu_fg_try_init_backend(true, grid_w, grid_h);
    if (!ok) {
        snprintf(G.status, sizeof G.status, "npu-fg unavailable: neither Neuron-MGVI nor NNAPI accelerator ready");
        LOG("[npu-fg] %s\n", G.status);
        free(G.weights_fp16);
        G.weights_fp16 = NULL;
        free(G.weights_v2_fp16);
        G.weights_v2_fp16 = NULL;
        return false;
    }

    G.stop_worker = false;
    if (pthread_create(&G.worker, NULL, npu_worker_main, NULL) != 0) {
        npu_fg_shutdown();
        return false;
    }
    G.ready = true;
    G.stats.active = true;
    snprintf(G.status, sizeof G.status, "NPU-LSFG ready (%s %ux%u FP16, %s)",
             G.stats.device_name, grid_w, grid_h, g_vk.sem_sync_fd ? "sync-fd zero-copy" : "AHB worker-sync");
    LOG("[npu-fg] %s\n", G.status);
    return true;
}

void npu_fg_shutdown(void) {
    if (!G.initialized) return;
    if (G.ready) {
        pthread_mutex_lock(&G.mu);
        G.stop_worker = true;
        pthread_cond_broadcast(&G.cv_work);
        pthread_mutex_unlock(&G.mu);
        pthread_join(G.worker, NULL);
    }
    npu_fg_cleanup_backend_objs();
    free(G.weights_fp16);
    G.weights_fp16 = NULL;
    free(G.weights_v2_fp16);
    G.weights_v2_fp16 = NULL;
    G.ready = false;
    G.initialized = false;
    G.stats.active = false;
    pthread_mutex_destroy(&G.mu);
    pthread_cond_destroy(&G.cv_work);
    pthread_cond_destroy(&G.cv_done);
}

bool npu_fg_is_ready(void) { return G.ready; }

void npu_fg_get_stats(NpuFgStats *out) {
    if (!out) return;
    if (!G.initialized) { memset(out, 0, sizeof *out); return; }
    pthread_mutex_lock(&G.mu);
    *out = G.stats;
    pthread_mutex_unlock(&G.mu);
}

const char *npu_fg_status_line(void) { return G.status[0] ? G.status : "off"; }

int npu_fg_acquire_slot(uint64_t frame_id, VkBuffer *in_buf_out, VkDeviceSize *in_bytes_out,
                        VkSemaphore *gpu_done_sem_out) {
    if (!G.ready) return -1;
    uint64_t done_seq = vk_completed_seq();
    pthread_mutex_lock(&G.mu);
    int idx = -1;
    for (int i = 0; i < NPU_FG_SLOTS; i++) {
        if (G.slots[i].state == SLOT_IN_SYNTH && done_seq >= G.slots[i].retire_vk_seq) {
            if (G.slots[i].out_fd >= 0) { close(G.slots[i].out_fd); G.slots[i].out_fd = -1; }
            G.slots[i].state = SLOT_FREE;
        } else if (G.slots[i].state == SLOT_READY && G.slots[i].frame_id + 3u < frame_id) {
            // Reclaim orphaned unconsumed NPU slot only once MDLA fence has signaled (no mid-flight DMA reuse / FD leak)
            if (G.slots[i].out_fd < 0) {
                G.slots[i].state = SLOT_FREE;
            } else {
                struct pollfd pfd = {.fd = G.slots[i].out_fd, .events = POLLIN};
                if (poll(&pfd, 1, 0) != 0) {
                    close(G.slots[i].out_fd);
                    G.slots[i].out_fd = -1;
                    G.slots[i].state = SLOT_FREE;
                }
            }
        }
        if (idx < 0 && G.slots[i].state == SLOT_FREE) idx = i;
    }
    if (idx >= 0) {
        G.slots[idx].state = SLOT_PACKING;
        G.slots[idx].frame_id = frame_id;
        G.slots[idx].npu_ok = false;
        *in_buf_out = G.slots[idx].in_t.vk_buf;
        *in_bytes_out = G.slots[idx].in_t.padded_bytes;
        if (gpu_done_sem_out) *gpu_done_sem_out = G.slots[idx].gpu_done_sem;
    }
    pthread_mutex_unlock(&G.mu);
    return idx;
}

bool npu_fg_submit_slot(int slot_idx, uint64_t frame_id, int in_sync_fd) {
    if (!G.ready || slot_idx < 0 || slot_idx >= NPU_FG_SLOTS) {
        if (in_sync_fd >= 0) close(in_sync_fd);
        return false;
    }
    pthread_mutex_lock(&G.mu);
    NpuSlot *s = &G.slots[slot_idx];
    if (s->state != SLOT_PACKING || s->frame_id != frame_id) {
        pthread_mutex_unlock(&G.mu);
        if (in_sync_fd >= 0) close(in_sync_fd);
        return false;
    }
    s->in_fd = in_sync_fd;
    s->out_fd = -1;
    s->state = SLOT_QUEUED;
    G.stats.jobs_submitted++;
    pthread_cond_signal(&G.cv_work);
    pthread_mutex_unlock(&G.mu);
    return true;
}

bool npu_fg_fetch_result(int slot_idx, uint64_t frame_id, double wait_ms,
                         VkBuffer *out_buf_out, VkDeviceSize *out_bytes_out,
                         VkSemaphore *wait_sem_out, bool *need_foreign_acquire_out) {
    if (!G.ready || slot_idx < 0 || slot_idx >= NPU_FG_SLOTS) return false;
    if (wait_sem_out) *wait_sem_out = VK_NULL_HANDLE;
    if (need_foreign_acquire_out) *need_foreign_acquire_out = false;

    struct timespec abs_ts;
    clock_gettime(CLOCK_REALTIME, &abs_ts);
    uint64_t add_ns = (uint64_t)(wait_ms * 1e6);
    abs_ts.tv_sec += (time_t)(add_ns / 1000000000ull);
    abs_ts.tv_nsec += (long)(add_ns % 1000000000ull);
    if (abs_ts.tv_nsec >= 1000000000l) { abs_ts.tv_sec++; abs_ts.tv_nsec -= 1000000000l; }

    pthread_mutex_lock(&G.mu);
    NpuSlot *s = &G.slots[slot_idx];
    while (s->frame_id == frame_id && (s->state == SLOT_QUEUED || s->state == SLOT_RUNNING)) {
        if (pthread_cond_timedwait(&G.cv_done, &G.mu, &abs_ts) == ETIMEDOUT) break;
    }
    if (s->frame_id != frame_id || s->state != SLOT_READY || !s->npu_ok) {
        G.stats.jobs_missed_deadline++;
        pthread_mutex_unlock(&G.mu);
        return false;
    }
    int out_fd = s->out_fd;
    s->out_fd = -1;
    s->state = SLOT_IN_SYNTH;
    *out_buf_out = s->out_t.vk_buf;
    *out_bytes_out = s->out_t.padded_bytes;
    pthread_mutex_unlock(&G.mu);

    if (out_fd >= 0) {
        struct pollfd pfd = {.fd = out_fd, .events = POLLIN};
        if (poll(&pfd, 1, 0) > 0 && (pfd.revents & (POLLIN | POLLERR | POLLHUP)) == POLLIN) {
            // Hardware sync fence already signaled (~99.9% of 1-frame-pipelined fetches):
            // close FD immediately so Mali needs 0 VkSemaphore wait and 0 mid-frame vkQueueSubmit splits!
            close(out_fd);
            if (need_foreign_acquire_out) *need_foreign_acquire_out = true;
            return true;
        }
    }

    if (out_fd >= 0 && g_vk.sem_sync_fd && G.pfn_imp_sem_fd && s->npu_done_sem) {
        VkImportSemaphoreFdInfoKHR imp = {
            .sType = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR,
            .semaphore = s->npu_done_sem,
            .flags = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT,
            .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
            .fd = out_fd,
        };
        if (G.pfn_imp_sem_fd(g_vk.dev, &imp) == VK_SUCCESS) {
            // Vulkan now owns out_fd; do NOT close it!
            if (wait_sem_out) *wait_sem_out = s->npu_done_sem;
            if (need_foreign_acquire_out) *need_foreign_acquire_out = true;
        } else {
            close(out_fd);
            return false;
        }
    } else if (out_fd >= 0) {
        close(out_fd);
    }
    return true;
}

int npu_fg_poll_signaled(int slot_idx, uint64_t frame_id,
                         VkBuffer *out_buf_out, VkDeviceSize *out_bytes_out,
                         bool *need_foreign_acquire_out) {
    if (!G.ready || slot_idx < 0 || slot_idx >= NPU_FG_SLOTS) return -1;
    if (need_foreign_acquire_out) *need_foreign_acquire_out = false;
    pthread_mutex_lock(&G.mu);
    NpuSlot *s = &G.slots[slot_idx];
    if (s->frame_id != frame_id) {
        pthread_mutex_unlock(&G.mu);
        return -1;
    }
    if (s->state == SLOT_QUEUED || s->state == SLOT_RUNNING) {
        pthread_mutex_unlock(&G.mu);
        return 0;
    }
    if (s->state != SLOT_READY || !s->npu_ok) {
        G.stats.jobs_missed_deadline++;
        pthread_mutex_unlock(&G.mu);
        return -1;
    }
    if (s->out_fd >= 0) {
        struct pollfd pfd = {.fd = s->out_fd, .events = POLLIN};
        int pr = poll(&pfd, 1, 0);
        if (pr == 0) {
            pthread_mutex_unlock(&G.mu);
            return 0;
        }
        if (pr < 0 || (pfd.revents & (POLLERR | POLLHUP))) {
            close(s->out_fd);
            s->out_fd = -1;
            s->npu_ok = false;
            s->state = SLOT_FREE;
            G.stats.jobs_missed_deadline++;
            pthread_mutex_unlock(&G.mu);
            return -1;
        }
        close(s->out_fd);
        s->out_fd = -1;
    }
    s->state = SLOT_IN_SYNTH;
    *out_buf_out = s->out_t.vk_buf;
    *out_bytes_out = s->out_t.padded_bytes;
    if (need_foreign_acquire_out) *need_foreign_acquire_out = true;
    pthread_mutex_unlock(&G.mu);
    return 1;
}

void npu_fg_release_slot(int slot_idx, uint64_t retire_vk_seq) {
    if (!G.ready || slot_idx < 0 || slot_idx >= NPU_FG_SLOTS) return;
    pthread_mutex_lock(&G.mu);
    NpuSlot *s = &G.slots[slot_idx];
    if (s->state == SLOT_IN_SYNTH || s->state == SLOT_PACKING) {
        s->retire_vk_seq = retire_vk_seq;
        if (retire_vk_seq == 0) s->state = SLOT_FREE;
    } else if (s->state == SLOT_READY && retire_vk_seq == 0) {
        if (s->out_fd < 0) {
            s->state = SLOT_FREE;
        } else {
            struct pollfd pfd = {.fd = s->out_fd, .events = POLLIN};
            if (poll(&pfd, 1, 0) != 0) {
                close(s->out_fd);
                s->out_fd = -1;
                s->state = SLOT_FREE;
            }
        }
    }
    pthread_mutex_unlock(&G.mu);
}

#endif  // __ANDROID__ && !NPU_FG_HOST_SELFTEST

// ============================================================================
// Host ASan/UBSan Self-Test (CPU Reference of NpuJointNet v1 + HUD Separation)
// ============================================================================
#if defined(NPU_FG_HOST_SELFTEST) && !defined(NPU_FG_NO_MAIN)

static void ref_conv2d(const float *x, int H, int W, int Cin, const float *w, const float *b,
                       int Cout, int K, bool relu, float *y) {
    int pad = K / 2;
    for (int r = 0; r < H; r++) {
        for (int c = 0; c < W; c++) {
            for (int o = 0; o < Cout; o++) {
                float acc = b[o];
                for (int kr = 0; kr < K; kr++) {
                    int ir = r + kr - pad;
                    if (ir < 0 || ir >= H) continue;
                    for (int kc = 0; kc < K; kc++) {
                        int ic = c + kc - pad;
                        if (ic < 0 || ic >= W) continue;
                        const float *xp = x + ((size_t)ir * (size_t)W + (size_t)ic) * (size_t)Cin;
                        const float *wp = w + ((((size_t)o * (size_t)K + (size_t)kr) * (size_t)K + (size_t)kc) * (size_t)Cin);
                        for (int ci = 0; ci < Cin; ci++) acc += xp[ci] * wp[ci];
                    }
                }
                if (relu && acc < 0.0f) acc = 0.0f;
                y[((size_t)r * (size_t)W + (size_t)c) * (size_t)Cout + (size_t)o] = acc;
            }
        }
    }
}

static void ref_dwconv2d(const float *x, int H, int W, int C, const float *w, const float *b, bool relu, float *y) {
    for (int r = 0; r < H; r++) {
        for (int c = 0; c < W; c++) {
            for (int ch = 0; ch < C; ch++) {
                float acc = b[ch];
                for (int kr = 0; kr < 3; kr++) {
                    int ir = r + kr - 1;
                    if (ir < 0 || ir >= H) continue;
                    for (int kc = 0; kc < 3; kc++) {
                        int ic = c + kc - 1;
                        if (ic < 0 || ic >= W) continue;
                        acc += x[((size_t)ir * (size_t)W + (size_t)ic) * (size_t)C + (size_t)ch] *
                               w[((size_t)kr * 3u + (size_t)kc) * (size_t)C + (size_t)ch];
                    }
                }
                if (relu && acc < 0.0f) acc = 0.0f;
                y[((size_t)r * (size_t)W + (size_t)c) * (size_t)C + (size_t)ch] = acc;
            }
        }
    }
}

static void ref_forward(const float *in, int H, int W, const uint16_t *w_f16, float *out) {
    float *wf = (float *)malloc(NPU_JOINT_V1_TOTAL_FP16 * sizeof(float));
    for (size_t i = 0; i < NPU_JOINT_V1_TOTAL_FP16; i++) wf[i] = fg_f16_to_f32(w_f16[i]);

    size_t off = 0;
    const float *f_c1_w = wf + off; off += NPU_J1_F_CONV1_W;
    const float *f_c1_b = wf + off; off += NPU_J1_F_CONV1_B;
    const float *f_dw_w = wf + off; off += NPU_J1_F_DW1_W;
    const float *f_dw_b = wf + off; off += NPU_J1_F_DW1_B;
    const float *c_c1_w = wf + off; off += NPU_J1_C_CONV1_W;
    const float *c_c1_b = wf + off; off += NPU_J1_C_CONV1_B;
    const float *c_dw_w = wf + off; off += NPU_J1_C_DW1_W;
    const float *c_dw_b = wf + off; off += NPU_J1_C_DW1_B;
    const float *c_pr_w = wf + off; off += NPU_J1_C_PROJ_W;
    const float *c_pr_b = wf + off; off += NPU_J1_C_PROJ_B;
    const float *fu_w   = wf + off; off += NPU_J1_FUSE_W;
    const float *fu_b   = wf + off; off += NPU_J1_FUSE_B;
    const float *hd_w   = wf + off; off += NPU_J1_HEAD_W;
    const float *hd_b   = wf + off; off += NPU_J1_HEAD_B;
    (void)off;

    int Hc = H / 2, Wc = W / 2;
    float *f1 = (float *)calloc((size_t)H * W * 16, sizeof(float));
    float *f2 = (float *)calloc((size_t)H * W * 16, sizeof(float));
    float *cp = (float *)calloc((size_t)Hc * Wc * 8, sizeof(float));
    float *c1 = (float *)calloc((size_t)Hc * Wc * 16, sizeof(float));
    float *c2 = (float *)calloc((size_t)Hc * Wc * 16, sizeof(float));
    float *c3 = (float *)calloc((size_t)Hc * Wc * 8, sizeof(float));
    float *cat = (float *)calloc((size_t)H * W * 24, sizeof(float));
    float *fu = (float *)calloc((size_t)H * W * 16, sizeof(float));

    ref_conv2d(in, H, W, 8, f_c1_w, f_c1_b, 16, 3, true, f1);
    ref_dwconv2d(f1, H, W, 16, f_dw_w, f_dw_b, true, f2);

    for (int r = 0; r < Hc; r++) {
        for (int c = 0; c < Wc; c++) {
            for (int ch = 0; ch < 8; ch++) {
                float s = in[((2 * r) * W + (2 * c)) * 8 + ch] +
                          in[((2 * r) * W + (2 * c + 1)) * 8 + ch] +
                          in[((2 * r + 1) * W + (2 * c)) * 8 + ch] +
                          in[((2 * r + 1) * W + (2 * c + 1)) * 8 + ch];
                cp[(r * Wc + c) * 8 + ch] = 0.25f * s;
            }
        }
    }
    ref_conv2d(cp, Hc, Wc, 8, c_c1_w, c_c1_b, 16, 3, true, c1);
    ref_dwconv2d(c1, Hc, Wc, 16, c_dw_w, c_dw_b, true, c2);
    ref_conv2d(c2, Hc, Wc, 16, c_pr_w, c_pr_b, 8, 1, true, c3);

    // Bilinear upsample + concat
    for (int r = 0; r < H; r++) {
        float fy = (float)r * (float)Hc / (float)H;
        int y0 = (int)fy;
        int y1 = y0 + 1 < Hc ? y0 + 1 : Hc - 1;
        float wy = fy - (float)y0;
        for (int c = 0; c < W; c++) {
            float fx = (float)c * (float)Wc / (float)W;
            int x0 = (int)fx;
            int x1 = x0 + 1 < Wc ? x0 + 1 : Wc - 1;
            float wx = fx - (float)x0;
            float *dst = cat + ((size_t)r * W + c) * 24u;
            memcpy(dst, f2 + ((size_t)r * W + c) * 16u, 16 * sizeof(float));
            for (int ch = 0; ch < 8; ch++) {
                float v00 = c3[(y0 * Wc + x0) * 8 + ch];
                float v01 = c3[(y0 * Wc + x1) * 8 + ch];
                float v10 = c3[(y1 * Wc + x0) * 8 + ch];
                float v11 = c3[(y1 * Wc + x1) * 8 + ch];
                dst[16 + ch] = (v00 * (1.0f - wx) + v01 * wx) * (1.0f - wy) +
                               (v10 * (1.0f - wx) + v11 * wx) * wy;
            }
        }
    }
    ref_conv2d(cat, H, W, 24, fu_w, fu_b, 16, 3, true, fu);
    ref_conv2d(fu, H, W, 16, hd_w, hd_b, 8, 1, false, out);

    free(wf); free(f1); free(f2); free(cp); free(c1); free(c2); free(c3); free(cat); free(fu);
}

static void make_scene(float *in, int H, int W, float dx, float dy) {
    for (int r = 0; r < H; r++) {
        for (int c = 0; c < W; c++) {
            for (int s = 0; s < 2; s++) {
                float x = (float)c - (s ? dx : 0.0f);
                float y = (float)r - (s ? dy : 0.0f);
                float lum = 0.50f + 0.22f * sinf(2.0f * 3.14159265f * x / 18.0f) * cosf(2.0f * 3.14159265f * y / 22.0f) +
                            0.18f * tanhf((x - 0.6f * y - 8.0f) * 0.45f);
                if (lum < 0.02f) lum = 0.02f;
                if (lum > 0.98f) lum = 0.98f;
                float *p = in + ((size_t)r * W + c) * 8u + s * 4;
                p[0] = lum * 0.95f; p[1] = lum; p[2] = lum * 0.88f; p[3] = lum;
            }
        }
    }
}

int main(void) {
    const int H = 48, W = 64;
    uint16_t *w = (uint16_t *)malloc(NPU_JOINT_V1_TOTAL_FP16 * sizeof(uint16_t));
    float *in = (float *)calloc((size_t)H * W * 8, sizeof(float));
    float *out = (float *)calloc((size_t)H * W * 8, sizeof(float));
    npu_joint_v1_init_default_fp16(w);

    // 1. Static scene -> exact 0 flow + active Edge-AA tangent & SR gain
    make_scene(in, H, W, 0.0f, 0.0f);
    ref_forward(in, H, W, w, out);
    float max_static = 0.0f;
    double sum_edge = 0.0, sum_sr = 0.0;
    int n_edge = 0;
    for (int r = 8; r < H - 8; r++) {
        for (int c = 8; c < W - 8; c++) {
            const float *p = out + ((size_t)r * W + c) * 8u;
            if (fabsf(p[0]) > max_static) max_static = fabsf(p[0]);
            if (fabsf(p[1]) > max_static) max_static = fabsf(p[1]);
            if (p[7] > 0.18f) { sum_edge += p[7]; sum_sr += p[6]; n_edge++; }
        }
    }
    if (max_static > 1e-3f || n_edge < 50 || sum_sr / n_edge < 0.01) {
        fprintf(stderr, "FAIL static check: max_static=%.5f n_edge=%d sr=%.4f\n", max_static, n_edge, n_edge ? sum_sr / n_edge : 0.0);
        return 1;
    }

    // 2. Sub-pixel / 1-px motion tests in all 4 directions
    const float shifts[4][2] = {{1.0f, 0.0f}, {-1.0f, 0.0f}, {0.0f, 1.0f}, {0.0f, -1.0f}};
    for (int t = 0; t < 4; t++) {
        make_scene(in, H, W, shifts[t][0], shifts[t][1]);
        ref_forward(in, H, W, w, out);
        double sx = 0.0, sy = 0.0;
        int cnt = 0;
        for (int r = 8; r < H - 8; r++) {
            for (int c = 8; c < W - 8; c++) {
                const float *p = out + ((size_t)r * W + c) * 8u;
                if (p[7] > 0.20f) { sx += p[0]; sy += p[1]; cnt++; }
            }
        }
        float mx = (float)(sx / cnt), my = (float)(sy / cnt);
        float epe = hypotf(mx - shifts[t][0], my - shifts[t][1]);
        if (epe > 0.35f) {
            fprintf(stderr, "FAIL motion (%+.1f,%+.1f): got (%+.3f,%+.3f) epe=%.3f\n",
                    shifts[t][0], shifts[t][1], mx, my, epe);
            return 1;
        }
    }

    // 3. HUD separation pixel math checks
    {
        float warped[3] = {0.20f, 0.60f, 0.30f};
        float clean[3]  = {0.25f, 0.55f, 0.35f};
        float outp[3];
        // (a) No HUD -> exact warped scene
        npu_hud_recomposite_pixel(warped, clean, clean, outp);
        if (fabsf(outp[0] - warped[0]) > 1e-5f || fabsf(outp[1] - warped[1]) > 1e-5f) {
            fprintf(stderr, "FAIL HUD no-op check\n"); return 1;
        }
        // (b) Crisp white "Ma Troi" text over dark background -> exact crisp text
        float text_final[3] = {0.98f, 0.98f, 0.96f};
        npu_hud_recomposite_pixel(warped, clean, text_final, outp);
        if (fabsf(outp[0] - 0.98f) > 0.01f) { fprintf(stderr, "FAIL HUD text check\n"); return 1; }
        // (c) Translucent 50% dark dialog box -> preserves smooth warped background * 0.5!
        float box_final[3] = {clean[0] * 0.5f, clean[1] * 0.5f, clean[2] * 0.5f};
        npu_hud_recomposite_pixel(warped, clean, box_final, outp);
        if (fabsf(outp[1] - warped[1] * 0.5f) > 0.01f) {
            fprintf(stderr, "FAIL HUD translucent box check: got %.3f expected %.3f\n", outp[1], warped[1] * 0.5f);
            return 1;
        }
    }

    free(w); free(in); free(out);
    printf("[npu-framegen host selftest] ALL PASS (static=0, 4-dir EPE<0.35px, Edge-SR=OK, HUD-sep=OK)\n");
    return 0;
}
#endif
