// Opt-in OPPO Find X8 (MT6991 / MediaTek NPU 890) Live Silicon Probe &
// Zero-Copy Optical-Flow CNN Micro-Benchmark.
//
// Zero runtime overhead when LARECOMP_NPU_PROBE is unset or "0".
// Zero extra link-time dependencies: libneuralnetworks.so and libvulkan.so are
// loaded dynamically via dlopen(RTLD_NOW | RTLD_LOCAL) + dlsym.
//
// Host self-test build:
//   gcc -O2 -Wall -Wextra -DNPU_PROBE_HOST_SELFTEST runtime/npu/npu_probe.c -lm -o /tmp/npu_probe_test

#include "npu_probe.h"

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__ANDROID__) && !defined(NPU_PROBE_STANDALONE) && !defined(NPU_PROBE_HOST_SELFTEST)
#include "../rt.h"
#else
#ifndef LOG
#define LOG(...) fprintf(stderr, __VA_ARGS__)
#endif
#endif

#if defined(__ANDROID__) || defined(NPU_PROBE_HOST_SELFTEST)
// ============================================================================
// Pure-C IEEE 754 binary16 (FP16) conversion, stats, and CPU reference kernels
// Shared between Android live silicon verification and host Linux self-test.
// ============================================================================

static uint16_t npu_f32_to_f16(float x) {
    uint32_t u;
    memcpy(&u, &x, sizeof u);
    uint32_t sign = (u >> 16) & 0x8000u;
    int32_t exp = (int32_t)((u >> 23) & 0xFFu) - 127 + 15;
    uint32_t mant = u & 0x007FFFFFu;

    if (((u >> 23) & 0xFFu) == 0xFFu) {
        // Inf or NaN
        return (uint16_t)(sign | 0x7C00u | (mant ? (uint32_t)(mant >> 13) | 1u : 0u));
    }
    if (exp >= 31) {
        // Overflow to Inf
        return (uint16_t)(sign | 0x7C00u);
    }
    if (exp <= 0) {
        if (exp < -10) return (uint16_t)sign;
        mant |= 0x00800000u;
        uint32_t shift = (uint32_t)(14 - exp);
        uint32_t half = 1u << (shift - 1u);
        uint32_t rounded = (mant + half - 1u + ((mant >> shift) & 1u)) >> shift;
        return (uint16_t)(sign | rounded);
    }
    uint32_t rounded_mant = mant + 0x00000FFFu + ((mant >> 13) & 1u);
    if (rounded_mant & 0x00800000u) {
        rounded_mant = 0;
        exp++;
        if (exp >= 31) return (uint16_t)(sign | 0x7C00u);
    }
    return (uint16_t)(sign | ((uint32_t)exp << 10) | (rounded_mant >> 13));
}

static float npu_f16_to_f32(uint16_t h) {
    uint32_t sign = ((uint32_t)(h & 0x8000u)) << 16;
    uint32_t exp = (h >> 10) & 0x1Fu;
    uint32_t mant = h & 0x03FFu;
    uint32_t u;
    if (exp == 0) {
        if (mant == 0) {
            u = sign;
        } else {
            exp = 127 - 14;
            while ((mant & 0x0400u) == 0) {
                mant <<= 1;
                exp--;
            }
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

typedef struct {
    double min_v;
    double p50_v;
    double p95_v;
    double max_v;
    double mean_v;
} ProbeStats;

static int cmp_double_asc(const void *a, const void *b) {
    double da = *(const double *)a;
    double db = *(const double *)b;
    return (da > db) - (da < db);
}

static ProbeStats compute_stats(const double *vals, int n) {
    ProbeStats s = {0, 0, 0, 0, 0};
    if (!vals || n <= 0) return s;
    double *tmp = (double *)malloc((size_t)n * sizeof(double));
    if (!tmp) return s;
    double sum = 0.0;
    for (int i = 0; i < n; i++) {
        tmp[i] = vals[i];
        sum += vals[i];
    }
    qsort(tmp, (size_t)n, sizeof(double), cmp_double_asc);
    s.min_v = tmp[0];
    s.max_v = tmp[n - 1];
    s.mean_v = sum / (double)n;
    s.p50_v = (n % 2 == 1) ? tmp[n / 2] : 0.5 * (tmp[n / 2 - 1] + tmp[n / 2]);
    int idx95 = (int)ceil(0.95 * (double)n) - 1;
    if (idx95 < 0) idx95 = 0;
    if (idx95 >= n) idx95 = n - 1;
    s.p95_v = tmp[idx95];
    free(tmp);
    return s;
}

// ============================================================================
// 3-Layer Optical-Flow CNN Topology & Deterministic Weights
//   Input : [1, H, W, 8]  (2 downscaled RGB+luma frames)
//   L1    : CONV_2D 3x3 stride=1 SAME 8->16 RELU        (filter [16, 3, 3, 8])
//   L2    : DEPTHWISE_CONV_2D 3x3 stride=1 dm=1 SAME 16 RELU (filter [1, 3, 3, 16])
//   L3    : CONV_2D 1x1 stride=1 SAME 16->2 NONE        (filter [2, 1, 1, 16])
//   Output: [1, H, W, 2]  (flow dx, dy)
//
// Dyadic power-of-2 quantization scales for INT8 (TENSOR_QUANT8_ASYMM):
//   in_scale  = 1/128 (zp=128), flt_scale = 1/64 (zp=128), act_scale = 1/32
//   All layers satisfy output_scale > input_scale * filter_scale strictly.
// ============================================================================

#define FLOW3_IN_C   8u
#define FLOW3_MID_C  16u
#define FLOW3_OUT_C  2u

#define Q8_IN_SCALE   (1.0f / 128.0f)
#define Q8_IN_ZP      128
#define Q8_FLT_SCALE  (1.0f / 64.0f)
#define Q8_FLT_ZP     128
#define Q8_MID_SCALE  (1.0f / 32.0f)
#define Q8_MID_ZP     0
#define Q8_OUT_SCALE  (1.0f / 32.0f)
#define Q8_OUT_ZP     128

typedef struct {
    // Raw float32 source weights (for generating both Q8 and FP16 consistently)
    float w1[FLOW3_MID_C * 3 * 3 * FLOW3_IN_C];
    float b1[FLOW3_MID_C];
    float w2[1 * 3 * 3 * FLOW3_MID_C];
    float b2[FLOW3_MID_C];
    float w3[FLOW3_OUT_C * 1 * 1 * FLOW3_MID_C];
    float b3[FLOW3_OUT_C];

    // Quantized INT8 weights & INT32 biases
    uint8_t w1_q8[FLOW3_MID_C * 3 * 3 * FLOW3_IN_C];
    int32_t b1_q32[FLOW3_MID_C];
    uint8_t w2_q8[1 * 3 * 3 * FLOW3_MID_C];
    int32_t b2_q32[FLOW3_MID_C];
    uint8_t w3_q8[FLOW3_OUT_C * 1 * 1 * FLOW3_MID_C];
    int32_t b3_q32[FLOW3_OUT_C];

    // FP16 weights & FP16 biases
    uint16_t w1_f16[FLOW3_MID_C * 3 * 3 * FLOW3_IN_C];
    uint16_t b1_f16[FLOW3_MID_C];
    uint16_t w2_f16[1 * 3 * 3 * FLOW3_MID_C];
    uint16_t b2_f16[FLOW3_MID_C];
    uint16_t w3_f16[FLOW3_OUT_C * 1 * 1 * FLOW3_MID_C];
    uint16_t b3_f16[FLOW3_OUT_C];
} Flow3Weights;

static uint32_t xorshift32(uint32_t *state) {
    uint32_t x = *state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return x;
}

static uint8_t quantize_u8(float val, float scale, int32_t zp) {
    long q = lroundf(val / scale) + (long)zp;
    if (q < 0) q = 0;
    if (q > 255) q = 255;
    return (uint8_t)q;
}

static void init_flow3_weights(Flow3Weights *w) {
    uint32_t rng = 0x9E3779B9u;
    const float b1_scale = Q8_IN_SCALE * Q8_FLT_SCALE;
    const float b2_scale = Q8_MID_SCALE * Q8_FLT_SCALE;
    const float b3_scale = Q8_MID_SCALE * Q8_FLT_SCALE;

    for (size_t i = 0; i < sizeof(w->w1) / sizeof(w->w1[0]); i++) {
        // Bounded in [-0.22, +0.22], non-trivial and asymmetric across channels/taps
        float r = ((float)(xorshift32(&rng) & 0xFFFFu) / 32767.5f) - 1.0f;
        w->w1[i] = r * 0.22f;
        w->w1_q8[i] = quantize_u8(w->w1[i], Q8_FLT_SCALE, Q8_FLT_ZP);
        w->w1_f16[i] = npu_f32_to_f16(w->w1[i]);
    }
    for (size_t i = 0; i < FLOW3_MID_C; i++) {
        float r = ((float)(xorshift32(&rng) & 0xFFFFu) / 65535.0f) * 0.25f - 0.05f;
        w->b1[i] = r;
        w->b1_q32[i] = (int32_t)lroundf(r / b1_scale);
        w->b1_f16[i] = npu_f32_to_f16(r);
    }
    for (size_t i = 0; i < sizeof(w->w2) / sizeof(w->w2[0]); i++) {
        float r = ((float)(xorshift32(&rng) & 0xFFFFu) / 32767.5f) - 1.0f;
        w->w2[i] = r * 0.30f;
        w->w2_q8[i] = quantize_u8(w->w2[i], Q8_FLT_SCALE, Q8_FLT_ZP);
        w->w2_f16[i] = npu_f32_to_f16(w->w2[i]);
    }
    for (size_t i = 0; i < FLOW3_MID_C; i++) {
        float r = ((float)(xorshift32(&rng) & 0xFFFFu) / 65535.0f) * 0.20f - 0.04f;
        w->b2[i] = r;
        w->b2_q32[i] = (int32_t)lroundf(r / b2_scale);
        w->b2_f16[i] = npu_f32_to_f16(r);
    }
    for (size_t i = 0; i < sizeof(w->w3) / sizeof(w->w3[0]); i++) {
        float r = ((float)(xorshift32(&rng) & 0xFFFFu) / 32767.5f) - 1.0f;
        w->w3[i] = r * 0.28f;
        w->w3_q8[i] = quantize_u8(w->w3[i], Q8_FLT_SCALE, Q8_FLT_ZP);
        w->w3_f16[i] = npu_f32_to_f16(w->w3[i]);
    }
    w->b3[0] = -0.0625f;
    w->b3[1] = +0.09375f;
    for (size_t i = 0; i < FLOW3_OUT_C; i++) {
        w->b3_q32[i] = (int32_t)lroundf(w->b3[i] / b3_scale);
        w->b3_f16[i] = npu_f32_to_f16(w->b3[i]);
    }
}

// Synthetic 2-frame non-uniform RGB+luma input pattern (frame1 shifted by +2,-1 px).
static float sample_synthetic_input(uint32_t y, uint32_t x, uint32_t c, uint32_t W, uint32_t H) {
    uint32_t sx = (c >= 4u) ? ((x + 2u) % W) : x;
    uint32_t sy = (c >= 4u) ? ((y + H - 1u) % H) : y;
    uint32_t ch = c & 3u;
    // Fast deterministic spatial pattern in [-0.75, +0.75] without slow trig
    uint32_t h = (sx * 73u + sy * 137u + ch * 251u) ^ ((sx >> 3) * 19u + (sy >> 3) * 43u);
    int32_t v = (int32_t)(h & 0xFFu) - 128;
    float grad = ((float)sx / (float)W - 0.5f) * 0.5f + ((float)sy / (float)H - 0.5f) * 0.4f;
    float val = grad + ((float)v / 256.0f) * 0.6f;
    if (val > 0.75f) val = 0.75f;
    if (val < -0.75f) val = -0.75f;
    return val;
}

static void fill_flow3_input_q8(uint8_t *dst, uint32_t W, uint32_t H) {
    for (uint32_t y = 0; y < H; y++) {
        for (uint32_t x = 0; x < W; x++) {
            uint8_t *p = dst + ((size_t)y * W + x) * FLOW3_IN_C;
            for (uint32_t c = 0; c < FLOW3_IN_C; c++) {
                p[c] = quantize_u8(sample_synthetic_input(y, x, c, W, H), Q8_IN_SCALE, Q8_IN_ZP);
            }
        }
    }
}

static void fill_flow3_input_f16(uint16_t *dst, uint32_t W, uint32_t H) {
    for (uint32_t y = 0; y < H; y++) {
        for (uint32_t x = 0; x < W; x++) {
            uint16_t *p = dst + ((size_t)y * W + x) * FLOW3_IN_C;
            for (uint32_t c = 0; c < FLOW3_IN_C; c++) {
                p[c] = npu_f32_to_f16(sample_synthetic_input(y, x, c, W, H));
            }
        }
    }
}

// Exact CPU reference for 3-layer INT8 optical-flow CNN over output ROI [y0..y0+rh, x0..x0+rw].
// Handles both full-image (with SAME zero-padding at borders) and fast interior ROIs.
static bool ref_flow3_q8_roi(const uint8_t *in, uint32_t W, uint32_t H,
                             const Flow3Weights *w,
                             uint32_t x0, uint32_t y0, uint32_t rw, uint32_t rh,
                             uint8_t *out_roi) {
    // L1 needs 1-pixel halo around L2's 1-pixel halo -> compute L1 on [l1_y0..l1_y1, l1_x0..l1_x1]
    int32_t l1_x0 = (int32_t)x0 - 1; if (l1_x0 < 0) l1_x0 = 0;
    int32_t l1_y0 = (int32_t)y0 - 1; if (l1_y0 < 0) l1_y0 = 0;
    int32_t l1_x1 = (int32_t)(x0 + rw) + 1; if (l1_x1 > (int32_t)W) l1_x1 = (int32_t)W;
    int32_t l1_y1 = (int32_t)(y0 + rh) + 1; if (l1_y1 > (int32_t)H) l1_y1 = (int32_t)H;
    uint32_t l1_w = (uint32_t)(l1_x1 - l1_x0);
    uint32_t l1_h = (uint32_t)(l1_y1 - l1_y0);

    uint8_t *l1_buf = (uint8_t *)malloc((size_t)l1_h * l1_w * FLOW3_MID_C);
    uint8_t *l2_buf = (uint8_t *)malloc((size_t)rh * rw * FLOW3_MID_C);
    if (!l1_buf || !l2_buf) {
        free(l1_buf);
        free(l2_buf);
        return false;
    }

    const double m1 = ((double)Q8_IN_SCALE * (double)Q8_FLT_SCALE) / (double)Q8_MID_SCALE;
    const double m2 = ((double)Q8_MID_SCALE * (double)Q8_FLT_SCALE) / (double)Q8_MID_SCALE;
    const double m3 = ((double)Q8_MID_SCALE * (double)Q8_FLT_SCALE) / (double)Q8_OUT_SCALE;

    // Layer 1: CONV_2D 3x3 SAME RELU
    for (int32_t y = l1_y0; y < l1_y1; y++) {
        for (int32_t x = l1_x0; x < l1_x1; x++) {
            uint8_t *dst = l1_buf + ((size_t)(y - l1_y0) * l1_w + (size_t)(x - l1_x0)) * FLOW3_MID_C;
            for (uint32_t oc = 0; oc < FLOW3_MID_C; oc++) {
                int32_t acc = w->b1_q32[oc];
                const uint8_t *flt_oc = w->w1_q8 + oc * (3u * 3u * FLOW3_IN_C);
                for (int32_t ky = -1; ky <= 1; ky++) {
                    int32_t iy = y + ky;
                    if (iy < 0 || iy >= (int32_t)H) continue;
                    for (int32_t kx = -1; kx <= 1; kx++) {
                        int32_t ix = x + kx;
                        if (ix < 0 || ix >= (int32_t)W) continue;
                        const uint8_t *ip = in + ((size_t)iy * W + (size_t)ix) * FLOW3_IN_C;
                        const uint8_t *fp = flt_oc + ((size_t)(ky + 1) * 3u + (size_t)(kx + 1)) * FLOW3_IN_C;
                        for (uint32_t ic = 0; ic < FLOW3_IN_C; ic++) {
                            acc += ((int32_t)ip[ic] - Q8_IN_ZP) * ((int32_t)fp[ic] - Q8_FLT_ZP);
                        }
                    }
                }
                long q = lrint((double)acc * m1) + (long)Q8_MID_ZP;
                if (q < Q8_MID_ZP) q = Q8_MID_ZP; // FUSED_RELU
                if (q > 255) q = 255;
                dst[oc] = (uint8_t)q;
            }
        }
    }

    // Layer 2: DEPTHWISE_CONV_2D 3x3 dm=1 SAME RELU
    for (uint32_t ry = 0; ry < rh; ry++) {
        int32_t y = (int32_t)(y0 + ry);
        for (uint32_t rx = 0; rx < rw; rx++) {
            int32_t x = (int32_t)(x0 + rx);
            uint8_t *dst = l2_buf + ((size_t)ry * rw + rx) * FLOW3_MID_C;
            for (uint32_t c = 0; c < FLOW3_MID_C; c++) {
                int32_t acc = w->b2_q32[c];
                for (int32_t ky = -1; ky <= 1; ky++) {
                    int32_t iy = y + ky;
                    if (iy < 0 || iy >= (int32_t)H) continue;
                    for (int32_t kx = -1; kx <= 1; kx++) {
                        int32_t ix = x + kx;
                        if (ix < 0 || ix >= (int32_t)W) continue;
                        uint8_t iv = l1_buf[((size_t)(iy - l1_y0) * l1_w + (size_t)(ix - l1_x0)) * FLOW3_MID_C + c];
                        uint8_t fv = w->w2_q8[((size_t)(ky + 1) * 3u + (size_t)(kx + 1)) * FLOW3_MID_C + c];
                        acc += ((int32_t)iv - Q8_MID_ZP) * ((int32_t)fv - Q8_FLT_ZP);
                    }
                }
                long q = lrint((double)acc * m2) + (long)Q8_MID_ZP;
                if (q < Q8_MID_ZP) q = Q8_MID_ZP; // FUSED_RELU
                if (q > 255) q = 255;
                dst[c] = (uint8_t)q;
            }
        }
    }

    // Layer 3: CONV_2D 1x1 NONE
    for (uint32_t ry = 0; ry < rh; ry++) {
        for (uint32_t rx = 0; rx < rw; rx++) {
            const uint8_t *ip = l2_buf + ((size_t)ry * rw + rx) * FLOW3_MID_C;
            uint8_t *dst = out_roi + ((size_t)ry * rw + rx) * FLOW3_OUT_C;
            for (uint32_t oc = 0; oc < FLOW3_OUT_C; oc++) {
                int32_t acc = w->b3_q32[oc];
                const uint8_t *fp = w->w3_q8 + oc * FLOW3_MID_C;
                for (uint32_t ic = 0; ic < FLOW3_MID_C; ic++) {
                    acc += ((int32_t)ip[ic] - Q8_MID_ZP) * ((int32_t)fp[ic] - Q8_FLT_ZP);
                }
                long q = lrint((double)acc * m3) + (long)Q8_OUT_ZP;
                if (q < 0) q = 0;
                if (q > 255) q = 255;
                dst[oc] = (uint8_t)q;
            }
        }
    }

    free(l1_buf);
    free(l2_buf);
    return true;
}

// Exact CPU reference for 3-layer FP16 optical-flow CNN over output ROI [y0..y0+rh, x0..x0+rw].
static bool ref_flow3_f16_roi(const uint16_t *in, uint32_t W, uint32_t H,
                              const Flow3Weights *w,
                              uint32_t x0, uint32_t y0, uint32_t rw, uint32_t rh,
                              float *out_roi_f32) {
    int32_t l1_x0 = (int32_t)x0 - 1; if (l1_x0 < 0) l1_x0 = 0;
    int32_t l1_y0 = (int32_t)y0 - 1; if (l1_y0 < 0) l1_y0 = 0;
    int32_t l1_x1 = (int32_t)(x0 + rw) + 1; if (l1_x1 > (int32_t)W) l1_x1 = (int32_t)W;
    int32_t l1_y1 = (int32_t)(y0 + rh) + 1; if (l1_y1 > (int32_t)H) l1_y1 = (int32_t)H;
    uint32_t l1_w = (uint32_t)(l1_x1 - l1_x0);
    uint32_t l1_h = (uint32_t)(l1_y1 - l1_y0);

    float *l1_buf = (float *)malloc((size_t)l1_h * l1_w * FLOW3_MID_C * sizeof(float));
    float *l2_buf = (float *)malloc((size_t)rh * rw * FLOW3_MID_C * sizeof(float));
    if (!l1_buf || !l2_buf) {
        free(l1_buf);
        free(l2_buf);
        return false;
    }

    // Pre-decode FP16 weights to float32 so we match exact FP16 stored values
    float w1d[FLOW3_MID_C * 3 * 3 * FLOW3_IN_C];
    float b1d[FLOW3_MID_C];
    float w2d[1 * 3 * 3 * FLOW3_MID_C];
    float b2d[FLOW3_MID_C];
    float w3d[FLOW3_OUT_C * 1 * 1 * FLOW3_MID_C];
    float b3d[FLOW3_OUT_C];
    for (size_t i = 0; i < sizeof(w1d) / sizeof(w1d[0]); i++) w1d[i] = npu_f16_to_f32(w->w1_f16[i]);
    for (size_t i = 0; i < FLOW3_MID_C; i++) b1d[i] = npu_f16_to_f32(w->b1_f16[i]);
    for (size_t i = 0; i < sizeof(w2d) / sizeof(w2d[0]); i++) w2d[i] = npu_f16_to_f32(w->w2_f16[i]);
    for (size_t i = 0; i < FLOW3_MID_C; i++) b2d[i] = npu_f16_to_f32(w->b2_f16[i]);
    for (size_t i = 0; i < sizeof(w3d) / sizeof(w3d[0]); i++) w3d[i] = npu_f16_to_f32(w->w3_f16[i]);
    for (size_t i = 0; i < FLOW3_OUT_C; i++) b3d[i] = npu_f16_to_f32(w->b3_f16[i]);

    // Layer 1: CONV_2D 3x3 SAME RELU
    for (int32_t y = l1_y0; y < l1_y1; y++) {
        for (int32_t x = l1_x0; x < l1_x1; x++) {
            float *dst = l1_buf + ((size_t)(y - l1_y0) * l1_w + (size_t)(x - l1_x0)) * FLOW3_MID_C;
            for (uint32_t oc = 0; oc < FLOW3_MID_C; oc++) {
                float acc = b1d[oc];
                const float *flt_oc = w1d + oc * (3u * 3u * FLOW3_IN_C);
                for (int32_t ky = -1; ky <= 1; ky++) {
                    int32_t iy = y + ky;
                    if (iy < 0 || iy >= (int32_t)H) continue;
                    for (int32_t kx = -1; kx <= 1; kx++) {
                        int32_t ix = x + kx;
                        if (ix < 0 || ix >= (int32_t)W) continue;
                        const uint16_t *ip = in + ((size_t)iy * W + (size_t)ix) * FLOW3_IN_C;
                        const float *fp = flt_oc + ((size_t)(ky + 1) * 3u + (size_t)(kx + 1)) * FLOW3_IN_C;
                        for (uint32_t ic = 0; ic < FLOW3_IN_C; ic++) {
                            acc += npu_f16_to_f32(ip[ic]) * fp[ic];
                        }
                    }
                }
                if (acc < 0.0f) acc = 0.0f;
                dst[oc] = npu_f16_to_f32(npu_f32_to_f16(acc));
            }
        }
    }

    // Layer 2: DEPTHWISE_CONV_2D 3x3 dm=1 SAME RELU
    for (uint32_t ry = 0; ry < rh; ry++) {
        int32_t y = (int32_t)(y0 + ry);
        for (uint32_t rx = 0; rx < rw; rx++) {
            int32_t x = (int32_t)(x0 + rx);
            float *dst = l2_buf + ((size_t)ry * rw + rx) * FLOW3_MID_C;
            for (uint32_t c = 0; c < FLOW3_MID_C; c++) {
                float acc = b2d[c];
                for (int32_t ky = -1; ky <= 1; ky++) {
                    int32_t iy = y + ky;
                    if (iy < 0 || iy >= (int32_t)H) continue;
                    for (int32_t kx = -1; kx <= 1; kx++) {
                        int32_t ix = x + kx;
                        if (ix < 0 || ix >= (int32_t)W) continue;
                        float iv = l1_buf[((size_t)(iy - l1_y0) * l1_w + (size_t)(ix - l1_x0)) * FLOW3_MID_C + c];
                        float fv = w2d[((size_t)(ky + 1) * 3u + (size_t)(kx + 1)) * FLOW3_MID_C + c];
                        acc += iv * fv;
                    }
                }
                if (acc < 0.0f) acc = 0.0f;
                dst[c] = npu_f16_to_f32(npu_f32_to_f16(acc));
            }
        }
    }

    // Layer 3: CONV_2D 1x1 NONE
    for (uint32_t ry = 0; ry < rh; ry++) {
        for (uint32_t rx = 0; rx < rw; rx++) {
            const float *ip = l2_buf + ((size_t)ry * rw + rx) * FLOW3_MID_C;
            float *dst = out_roi_f32 + ((size_t)ry * rw + rx) * FLOW3_OUT_C;
            for (uint32_t oc = 0; oc < FLOW3_OUT_C; oc++) {
                float acc = b3d[oc];
                const float *fp = w3d + oc * FLOW3_MID_C;
                for (uint32_t ic = 0; ic < FLOW3_MID_C; ic++) {
                    acc += ip[ic] * fp[ic];
                }
                dst[oc] = npu_f16_to_f32(npu_f32_to_f16(acc));
            }
        }
    }

    free(l1_buf);
    free(l2_buf);
    return true;
}

// Exact CPU reference for NNAPI RESIZE_BILINEAR (align_corners=false, half_pixel_centers=false).
static void ref_resize_bilinear_q8(const uint8_t *in, uint32_t in_w, uint32_t in_h,
                                   uint8_t *out, uint32_t out_w, uint32_t out_h, uint32_t C) {
    const float scale_h = (float)in_h / (float)out_h;
    const float scale_w = (float)in_w / (float)out_w;
    for (uint32_t y = 0; y < out_h; y++) {
        float iy = (float)y * scale_h;
        uint32_t y0 = (uint32_t)iy;
        uint32_t y1 = (y0 + 1u < in_h) ? (y0 + 1u) : (in_h - 1u);
        float dy = iy - (float)y0;
        for (uint32_t x = 0; x < out_w; x++) {
            float ix = (float)x * scale_w;
            uint32_t x0 = (uint32_t)ix;
            uint32_t x1 = (x0 + 1u < in_w) ? (x0 + 1u) : (in_w - 1u);
            float dx = ix - (float)x0;
            const uint8_t *p00 = in + ((size_t)y0 * in_w + x0) * C;
            const uint8_t *p01 = in + ((size_t)y0 * in_w + x1) * C;
            const uint8_t *p10 = in + ((size_t)y1 * in_w + x0) * C;
            const uint8_t *p11 = in + ((size_t)y1 * in_w + x1) * C;
            uint8_t *dst = out + ((size_t)y * out_w + x) * C;
            for (uint32_t c = 0; c < C; c++) {
                float top = (float)p00[c] * (1.0f - dx) + (float)p01[c] * dx;
                float bot = (float)p10[c] * (1.0f - dx) + (float)p11[c] * dx;
                long q = lroundf(top * (1.0f - dy) + bot * dy);
                if (q < 0) q = 0;
                if (q > 255) q = 255;
                dst[c] = (uint8_t)q;
            }
        }
    }
}

static void ref_resize_bilinear_f16(const uint16_t *in, uint32_t in_w, uint32_t in_h,
                                    float *out_f32, uint32_t out_w, uint32_t out_h, uint32_t C) {
    const float scale_h = (float)in_h / (float)out_h;
    const float scale_w = (float)in_w / (float)out_w;
    for (uint32_t y = 0; y < out_h; y++) {
        float iy = (float)y * scale_h;
        uint32_t y0 = (uint32_t)iy;
        uint32_t y1 = (y0 + 1u < in_h) ? (y0 + 1u) : (in_h - 1u);
        float dy = iy - (float)y0;
        for (uint32_t x = 0; x < out_w; x++) {
            float ix = (float)x * scale_w;
            uint32_t x0 = (uint32_t)ix;
            uint32_t x1 = (x0 + 1u < in_w) ? (x0 + 1u) : (in_w - 1u);
            float dx = ix - (float)x0;
            const uint16_t *p00 = in + ((size_t)y0 * in_w + x0) * C;
            const uint16_t *p01 = in + ((size_t)y0 * in_w + x1) * C;
            const uint16_t *p10 = in + ((size_t)y1 * in_w + x0) * C;
            const uint16_t *p11 = in + ((size_t)y1 * in_w + x1) * C;
            float *dst = out_f32 + ((size_t)y * out_w + x) * C;
            for (uint32_t c = 0; c < C; c++) {
                float top = npu_f16_to_f32(p00[c]) * (1.0f - dx) + npu_f16_to_f32(p01[c]) * dx;
                float bot = npu_f16_to_f32(p10[c]) * (1.0f - dx) + npu_f16_to_f32(p11[c]) * dx;
                dst[c] = top * (1.0f - dy) + bot * dy;
            }
        }
    }
}
#endif  // defined(__ANDROID__) || defined(NPU_PROBE_HOST_SELFTEST)

// ============================================================================
// Android Live Silicon Probe Implementation
// ============================================================================
#ifdef __ANDROID__

#include <android/hardware_buffer.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <sys/system_properties.h>
#include <time.h>
#include <unistd.h>

// ---- Exact Android NDK NNAPI ABI declarations (no link-time libneuralnetworks.so) ----

typedef struct ANeuralNetworksDevice ANeuralNetworksDevice;
typedef struct ANeuralNetworksModel ANeuralNetworksModel;
typedef struct ANeuralNetworksCompilation ANeuralNetworksCompilation;
typedef struct ANeuralNetworksMemory ANeuralNetworksMemory;
typedef struct ANeuralNetworksExecution ANeuralNetworksExecution;
typedef struct ANeuralNetworksEvent ANeuralNetworksEvent;
typedef int32_t ANeuralNetworksOperationType;

typedef struct ANeuralNetworksOperandType {
    int32_t type;
    uint32_t dimensionCount;
    const uint32_t *dimensions;
    float scale;
    int32_t zeroPoint;
} ANeuralNetworksOperandType;

enum {
    PROBE_NN_NO_ERROR = 0,
    PROBE_NN_BAD_DATA = 4,

    PROBE_NN_INT32 = 1,
    PROBE_NN_TENSOR_INT32 = 4,
    PROBE_NN_TENSOR_QUANT8_ASYMM = 5,
    PROBE_NN_TENSOR_FLOAT16 = 8,

    PROBE_NN_CONV_2D = 3,
    PROBE_NN_DEPTHWISE_CONV_2D = 4,
    PROBE_NN_RESIZE_BILINEAR = 23,

    PROBE_NN_FUSED_NONE = 0,
    PROBE_NN_FUSED_RELU = 1,

    PROBE_NN_PADDING_SAME = 1,

    PROBE_NN_PREFER_FAST_SINGLE_ANSWER = 1,
    PROBE_NN_PREFER_SUSTAINED_SPEED = 2,

    PROBE_NN_DEVICE_UNKNOWN = 0,
    PROBE_NN_DEVICE_OTHER = 1,
    PROBE_NN_DEVICE_CPU = 2,
    PROBE_NN_DEVICE_GPU = 3,
    PROBE_NN_DEVICE_ACCELERATOR = 4,

    PROBE_NN_DURATION_ON_HARDWARE = 0,
    PROBE_NN_DURATION_IN_DRIVER = 1,
};

typedef struct {
    void *lib;
    int (*getDeviceCount)(uint32_t *numDevices);
    int (*getDevice)(uint32_t devIndex, ANeuralNetworksDevice **device);
    int (*Device_getName)(const ANeuralNetworksDevice *device, const char **name);
    int (*Device_getVersion)(const ANeuralNetworksDevice *device, const char **version);
    int (*Device_getType)(const ANeuralNetworksDevice *device, int32_t *type);
    int (*Device_getFeatureLevel)(const ANeuralNetworksDevice *device, int64_t *featureLevel);

    int (*Model_create)(ANeuralNetworksModel **model);
    void (*Model_free)(ANeuralNetworksModel *model);
    int (*Model_finish)(ANeuralNetworksModel *model);
    int (*Model_addOperand)(ANeuralNetworksModel *model, const ANeuralNetworksOperandType *type);
    int (*Model_setOperandValue)(ANeuralNetworksModel *model, int32_t index, const void *buffer, size_t length);
    int (*Model_addOperation)(ANeuralNetworksModel *model, ANeuralNetworksOperationType type,
                              uint32_t inputCount, const uint32_t *inputs,
                              uint32_t outputCount, const uint32_t *outputs);
    int (*Model_identifyInputsAndOutputs)(ANeuralNetworksModel *model,
                                          uint32_t inputCount, const uint32_t *inputs,
                                          uint32_t outputCount, const uint32_t *outputs);
    int (*Model_getSupportedOperationsForDevices)(const ANeuralNetworksModel *model,
                                                  const ANeuralNetworksDevice *const *devices,
                                                  uint32_t numDevices, bool *supportedOps);

    int (*Compilation_createForDevices)(ANeuralNetworksModel *model,
                                        const ANeuralNetworksDevice *const *devices,
                                        uint32_t numDevices,
                                        ANeuralNetworksCompilation **compilation);
    void (*Compilation_free)(ANeuralNetworksCompilation *compilation);
    int (*Compilation_setPreference)(ANeuralNetworksCompilation *compilation, int32_t preference);
    int (*Compilation_finish)(ANeuralNetworksCompilation *compilation);
    // Optional API 31+ memory alignment/padding queries
    int (*Compilation_getPreferredMemoryAlignmentForInput)(const ANeuralNetworksCompilation *comp,
                                                           uint32_t index, uint32_t *alignment);
    int (*Compilation_getPreferredMemoryPaddingForInput)(const ANeuralNetworksCompilation *comp,
                                                         uint32_t index, uint32_t *padding);
    int (*Compilation_getPreferredMemoryAlignmentForOutput)(const ANeuralNetworksCompilation *comp,
                                                            uint32_t index, uint32_t *alignment);
    int (*Compilation_getPreferredMemoryPaddingForOutput)(const ANeuralNetworksCompilation *comp,
                                                          uint32_t index, uint32_t *padding);

    int (*Memory_createFromAHardwareBuffer)(const AHardwareBuffer *ahwb, ANeuralNetworksMemory **memory);
    void (*Memory_free)(ANeuralNetworksMemory *memory);

    int (*Execution_create)(ANeuralNetworksCompilation *compilation, ANeuralNetworksExecution **execution);
    void (*Execution_free)(ANeuralNetworksExecution *execution);
    int (*Execution_setInputFromMemory)(ANeuralNetworksExecution *execution, int32_t index,
                                        const ANeuralNetworksOperandType *type,
                                        const ANeuralNetworksMemory *memory, size_t offset, size_t length);
    int (*Execution_setOutputFromMemory)(ANeuralNetworksExecution *execution, int32_t index,
                                         const ANeuralNetworksOperandType *type,
                                         const ANeuralNetworksMemory *memory, size_t offset, size_t length);
    int (*Execution_setMeasureTiming)(ANeuralNetworksExecution *execution, bool measure);
    int (*Execution_getDuration)(const ANeuralNetworksExecution *execution, int32_t durationCode, uint64_t *duration);
    int (*Execution_setReusable)(ANeuralNetworksExecution *execution, bool reusable);
    int (*Execution_compute)(ANeuralNetworksExecution *execution);
    int (*Execution_startComputeWithDependencies)(ANeuralNetworksExecution *execution,
                                                  const ANeuralNetworksEvent *const *dependencies,
                                                  uint32_t num_dependencies, uint64_t duration,
                                                  ANeuralNetworksEvent **event);

    int (*Event_createFromSyncFenceFd)(int sync_fence_fd, ANeuralNetworksEvent **event);
    int (*Event_getSyncFenceFd)(const ANeuralNetworksEvent *event, int *sync_fence_fd);
    int (*Event_wait)(ANeuralNetworksEvent *event);
    void (*Event_free)(ANeuralNetworksEvent *event);
} NnApi;

// ---- Minimal Vulkan struct declarations for Probe 1 layer enumeration ----

typedef int32_t ProbeVkResult;
typedef struct {
    char layerName[256];
    uint32_t specVersion;
    uint32_t implementationVersion;
    char description[256];
} ProbeVkLayerProperties;

typedef struct {
    char extensionName[256];
    uint32_t specVersion;
} ProbeVkExtensionProperties;

typedef ProbeVkResult (*PFN_vkEnumerateInstanceLayerProperties)(uint32_t *, ProbeVkLayerProperties *);
typedef ProbeVkResult (*PFN_vkEnumerateInstanceExtensionProperties)(const char *, uint32_t *, ProbeVkExtensionProperties *);

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static int count_open_fds(void) {
    DIR *d = opendir("/proc/self/fd");
    if (!d) return -1;
    int n = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] != '.') n++;
    }
    closedir(d);
    return n;
}

static const char *nn_device_type_str(int32_t t) {
    switch (t) {
        case PROBE_NN_DEVICE_UNKNOWN:     return "UNKNOWN";
        case PROBE_NN_DEVICE_OTHER:       return "OTHER";
        case PROBE_NN_DEVICE_CPU:         return "CPU";
        case PROBE_NN_DEVICE_GPU:         return "GPU";
        case PROBE_NN_DEVICE_ACCELERATOR: return "ACCELERATOR";
        default:                          return "INVALID";
    }
}

static const char *nn_dtype_str(int32_t dtype) {
    if (dtype == PROBE_NN_TENSOR_QUANT8_ASYMM) return "INT8(QUANT8_ASYMM)";
    if (dtype == PROBE_NN_TENSOR_FLOAT16)      return "FP16(FLOAT16)";
    return "UNKNOWN";
}

static int probe_dlopen_flags(void) {
#ifdef RTLD_NODELETE
    return RTLD_NOW | RTLD_LOCAL | RTLD_NODELETE;
#else
    return RTLD_NOW | RTLD_LOCAL;
#endif
}

static bool load_nnapi(NnApi *nn) {
    memset(nn, 0, sizeof *nn);
    dlerror();
    // Never dlclose libneuralnetworks.so: NNAPI/Binder spawns internal worker
    // threads (sleeping in pthread_cond_clockwait) that SIGSEGV if unmapped.
    nn->lib = dlopen("libneuralnetworks.so", probe_dlopen_flags());
    if (!nn->lib) {
        const char *err = dlerror();
        LOG("[npu-probe] dlopen(libneuralnetworks.so) FAILED: %s\n", err ? err : "(null)");
        return false;
    }
    LOG("[npu-probe] dlopen(libneuralnetworks.so) OK\n");

#define LOAD_REQ(field, sym)                                                        \
    do {                                                                            \
        dlerror();                                                                  \
        void *p = dlsym(nn->lib, sym);                                              \
        const char *e = dlerror();                                                  \
        if (!p || e) {                                                              \
            LOG("[npu-probe] dlsym(%s) MISSING: %s\n", sym, e ? e : "null");        \
            return false;                                                           \
        }                                                                           \
        memcpy(&nn->field, &p, sizeof p);                                           \
    } while (0)

#define LOAD_OPT(field, sym)                                                        \
    do {                                                                            \
        dlerror();                                                                  \
        void *p = dlsym(nn->lib, sym);                                              \
        if (p && !dlerror()) memcpy(&nn->field, &p, sizeof p);                      \
    } while (0)

    LOAD_REQ(getDeviceCount, "ANeuralNetworks_getDeviceCount");
    LOAD_REQ(getDevice, "ANeuralNetworks_getDevice");
    LOAD_REQ(Device_getName, "ANeuralNetworksDevice_getName");
    LOAD_REQ(Device_getVersion, "ANeuralNetworksDevice_getVersion");
    LOAD_REQ(Device_getType, "ANeuralNetworksDevice_getType");
    LOAD_REQ(Device_getFeatureLevel, "ANeuralNetworksDevice_getFeatureLevel");

    LOAD_REQ(Model_create, "ANeuralNetworksModel_create");
    LOAD_REQ(Model_free, "ANeuralNetworksModel_free");
    LOAD_REQ(Model_finish, "ANeuralNetworksModel_finish");
    LOAD_REQ(Model_addOperand, "ANeuralNetworksModel_addOperand");
    LOAD_REQ(Model_setOperandValue, "ANeuralNetworksModel_setOperandValue");
    LOAD_REQ(Model_addOperation, "ANeuralNetworksModel_addOperation");
    LOAD_REQ(Model_identifyInputsAndOutputs, "ANeuralNetworksModel_identifyInputsAndOutputs");
    LOAD_REQ(Model_getSupportedOperationsForDevices, "ANeuralNetworksModel_getSupportedOperationsForDevices");

    LOAD_REQ(Compilation_createForDevices, "ANeuralNetworksCompilation_createForDevices");
    LOAD_REQ(Compilation_free, "ANeuralNetworksCompilation_free");
    LOAD_REQ(Compilation_setPreference, "ANeuralNetworksCompilation_setPreference");
    LOAD_REQ(Compilation_finish, "ANeuralNetworksCompilation_finish");

    LOAD_REQ(Memory_createFromAHardwareBuffer, "ANeuralNetworksMemory_createFromAHardwareBuffer");
    LOAD_REQ(Memory_free, "ANeuralNetworksMemory_free");

    LOAD_REQ(Execution_create, "ANeuralNetworksExecution_create");
    LOAD_REQ(Execution_free, "ANeuralNetworksExecution_free");
    LOAD_REQ(Execution_setInputFromMemory, "ANeuralNetworksExecution_setInputFromMemory");
    LOAD_REQ(Execution_setOutputFromMemory, "ANeuralNetworksExecution_setOutputFromMemory");
    LOAD_REQ(Execution_compute, "ANeuralNetworksExecution_compute");
    LOAD_REQ(Event_wait, "ANeuralNetworksEvent_wait");
    LOAD_REQ(Event_free, "ANeuralNetworksEvent_free");

    LOAD_OPT(Compilation_getPreferredMemoryAlignmentForInput, "ANeuralNetworksCompilation_getPreferredMemoryAlignmentForInput");
    LOAD_OPT(Compilation_getPreferredMemoryPaddingForInput, "ANeuralNetworksCompilation_getPreferredMemoryPaddingForInput");
    LOAD_OPT(Compilation_getPreferredMemoryAlignmentForOutput, "ANeuralNetworksCompilation_getPreferredMemoryAlignmentForOutput");
    LOAD_OPT(Compilation_getPreferredMemoryPaddingForOutput, "ANeuralNetworksCompilation_getPreferredMemoryPaddingForOutput");
    LOAD_OPT(Execution_setMeasureTiming, "ANeuralNetworksExecution_setMeasureTiming");
    LOAD_OPT(Execution_getDuration, "ANeuralNetworksExecution_getDuration");
    LOAD_OPT(Execution_setReusable, "ANeuralNetworksExecution_setReusable");
    LOAD_OPT(Execution_startComputeWithDependencies, "ANeuralNetworksExecution_startComputeWithDependencies");
    LOAD_OPT(Event_createFromSyncFenceFd, "ANeuralNetworksEvent_createFromSyncFenceFd");
    LOAD_OPT(Event_getSyncFenceFd, "ANeuralNetworksEvent_getSyncFenceFd");

#undef LOAD_REQ
#undef LOAD_OPT

    LOG("[npu-probe] nnapi_syms: fenced_submit=%s fence_import=%s fence_export=%s reusable=%s timing=%s pad_query=%s\n",
        nn->Execution_startComputeWithDependencies ? "OK" : "MISSING",
        nn->Event_createFromSyncFenceFd ? "OK" : "MISSING",
        nn->Event_getSyncFenceFd ? "OK" : "MISSING",
        nn->Execution_setReusable ? "OK" : "MISSING",
        (nn->Execution_setMeasureTiming && nn->Execution_getDuration) ? "OK" : "MISSING",
        (nn->Compilation_getPreferredMemoryPaddingForInput && nn->Compilation_getPreferredMemoryPaddingForOutput) ? "OK" : "MISSING");
    return true;
}

static void log_sys_prop(const char *key) {
    char val[PROP_VALUE_MAX] = {0};
    int len = __system_property_get(key, val);
    LOG("[npu-probe] prop %s=%s\n", key, len > 0 ? val : "<unset>");
}

static bool str_icontains(const char *hay, const char *needle) {
    if (!hay || !needle || !*needle) return false;
    size_t nlen = strlen(needle);
    for (; *hay; hay++) {
        size_t i = 0;
        while (i < nlen && hay[i]) {
            char a = hay[i], b = needle[i];
            if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
            if (b >= 'A' && b <= 'Z') b = (char)(b + 32);
            if (a != b) break;
            i++;
        }
        if (i == nlen) return true;
    }
    return false;
}

// ---- Probe 1: APK Namespace & Driver Audit ----

static void probe1_vendor_dlopen_audit(void) {
    static const struct {
        const char *soname;
        const char *sym1;
        const char *sym2;
    } libs[] = {
        {"libneuron_adapter_mgvi.so", "Neuron_getVersion", "NeuronExecution_startComputeWithDependencies"},
        {"libneuron_runtime.8.so",    "NeuronRuntime_create", "NeuronRuntime_inferenceFenced"},
        {"libtflite_mtk_vnd.so",      "ANeuroPilotTFLite_createAdvWithBuffer", "ANeuroPilotTFLiteOptions_setUseAhwb"},
        {"libaiboost.so",             "AIBoostCreate", "AIBoostRun"},
        {"libOpenCL.so",              "clGetPlatformIDs", "clGetDeviceIDs"},
        {"libVkLayer_mfrc.so",        "vkNegotiateLoaderLayerInterfaceVersion", "vkGetInstanceProcAddr"},
    };
    LOG("[npu-probe] --- Probe 1b: APK Namespace dlopen Audit (%zu vendor libs) ---\n",
        sizeof(libs) / sizeof(libs[0]));
    for (size_t i = 0; i < sizeof(libs) / sizeof(libs[0]); i++) {
        dlerror();
        void *h = dlopen(libs[i].soname, probe_dlopen_flags());
        if (h) {
            dlerror();
            void *s1 = dlsym(h, libs[i].sym1);
            dlerror();
            void *s2 = dlsym(h, libs[i].sym2);
            LOG("[npu-probe] dlopen(%s) = OK | %s=%s %s=%s\n",
                libs[i].soname,
                libs[i].sym1, s1 ? "PRESENT" : "ABSENT",
                libs[i].sym2, s2 ? "PRESENT" : "ABSENT");
            // Intentionally keep handle resident (RTLD_NODELETE): vendor NPU/GPU
            // runtimes may spawn background binder/dispatcher threads on init.
        } else {
            const char *err = dlerror();
            LOG("[npu-probe] dlopen(%s) = FAIL | dlerror=\"%s\"\n",
                libs[i].soname, err ? err : "(null)");
        }
    }
}

static void probe1_vulkan_layers_audit(void) {
    LOG("[npu-probe] --- Probe 1c: Vulkan Instance Layers & Extensions Audit ---\n");
    dlerror();
    // Keep libvulkan.so resident (never dlclose active loader handle)
    void *vk = dlopen("libvulkan.so", probe_dlopen_flags());
    if (!vk) {
        const char *err = dlerror();
        LOG("[npu-probe] dlopen(libvulkan.so) = FAIL | dlerror=\"%s\"\n", err ? err : "(null)");
        return;
    }
    PFN_vkEnumerateInstanceLayerProperties enumLayers = NULL;
    PFN_vkEnumerateInstanceExtensionProperties enumExts = NULL;
    {
        void *p1 = dlsym(vk, "vkEnumerateInstanceLayerProperties");
        void *p2 = dlsym(vk, "vkEnumerateInstanceExtensionProperties");
        if (p1) memcpy(&enumLayers, &p1, sizeof p1);
        if (p2) memcpy(&enumExts, &p2, sizeof p2);
    }
    if (enumLayers) {
        uint32_t count = 0;
        ProbeVkResult r = enumLayers(&count, NULL);
        LOG("[npu-probe] vkEnumerateInstanceLayerProperties: res=%d count=%u\n", r, count);
        bool mfrc_found = false;
        if (r == 0 && count > 0) {
            ProbeVkLayerProperties *props = (ProbeVkLayerProperties *)calloc(count, sizeof *props);
            if (props) {
                r = enumLayers(&count, props);
                if (r == 0) {
                    for (uint32_t i = 0; i < count; i++) {
                        props[i].layerName[255] = '\0';
                        props[i].description[255] = '\0';
                        LOG("[npu-probe] vk_layer[%u]=%s spec=0x%x impl=%u desc=\"%s\"\n",
                            i, props[i].layerName, props[i].specVersion,
                            props[i].implementationVersion, props[i].description);
                        if (str_icontains(props[i].layerName, "mfrc")) mfrc_found = true;
                    }
                }
                free(props);
            }
        }
        LOG("[npu-probe] vk_layer_mfrc_exposed=%s\n", mfrc_found ? "YES" : "NO");
    } else {
        LOG("[npu-probe] vkEnumerateInstanceLayerProperties symbol missing\n");
    }
    if (enumExts) {
        uint32_t ecount = 0;
        ProbeVkResult r = enumExts(NULL, &ecount, NULL);
        int mtk_hits = 0;
        if (r == 0 && ecount > 0) {
            ProbeVkExtensionProperties *eprops = (ProbeVkExtensionProperties *)calloc(ecount, sizeof *eprops);
            if (eprops) {
                if (enumExts(NULL, &ecount, eprops) == 0) {
                    for (uint32_t i = 0; i < ecount; i++) {
                        eprops[i].extensionName[255] = '\0';
                        if (str_icontains(eprops[i].extensionName, "mfrc") ||
                            str_icontains(eprops[i].extensionName, "mtk")) {
                            LOG("[npu-probe] vk_inst_ext_mtk=%s spec=%u\n",
                                eprops[i].extensionName, eprops[i].specVersion);
                            mtk_hits++;
                        }
                    }
                }
                free(eprops);
            }
        }
        LOG("[npu-probe] vk_inst_ext_count=%u mtk_mfrc_ext_hits=%d\n", ecount, mtk_hits);
    }
    // Intentionally keep vk handle resident (RTLD_NODELETE).
}

// ---- Probe 2 Helpers: AHB allocation & NNAPI model builders ----

static size_t round_up_size(size_t v, uint32_t align) {
    if (align <= 1u) return v;
    size_t a = (size_t)align;
    return ((v + a - 1u) / a) * a;
}

static bool alloc_probe_ahb(const char *tag, size_t bytes,
                            AHardwareBuffer **out_ahb, uint64_t *out_usage, const char **out_tier) {
    static const struct {
        const char *name;
        uint64_t usage;
    } tiers[] = {
        {"GPU_SAMPLED|GPU_COLOR|CPU_RW",
         AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT |
             AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN | AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN},
        {"GPU_DATA_BUFFER|CPU_RW",
         AHARDWAREBUFFER_USAGE_GPU_DATA_BUFFER |
             AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN | AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN},
        {"CPU_RW_ONLY",
         AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN | AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN},
    };
    *out_ahb = NULL;
    for (size_t i = 0; i < sizeof(tiers) / sizeof(tiers[0]); i++) {
        AHardwareBuffer_Desc desc;
        memset(&desc, 0, sizeof desc);
        desc.width = (uint32_t)bytes;
        desc.height = 1;
        desc.layers = 1;
        desc.format = AHARDWAREBUFFER_FORMAT_BLOB;
        desc.usage = tiers[i].usage;
        AHardwareBuffer *ahb = NULL;
        int r = AHardwareBuffer_allocate(&desc, &ahb);
        if (r == 0 && ahb) {
            *out_ahb = ahb;
            *out_usage = tiers[i].usage;
            *out_tier = tiers[i].name;
            if (i > 0) {
                LOG("[npu-probe] %s AHB BLOB (%zu B) allocated via fallback tier=%s (usage=0x%llx)\n",
                    tag, bytes, tiers[i].name, (unsigned long long)tiers[i].usage);
            }
            return true;
        }
        LOG("[npu-probe] %s AHB BLOB (%zu B) tier=%s rejected (err=%d)\n",
            tag, bytes, tiers[i].name, r);
    }
    return false;
}

static int add_scalar_i32(const NnApi *nn, ANeuralNetworksModel *m, uint32_t *op_idx, int32_t val) {
    ANeuralNetworksOperandType t = {PROBE_NN_INT32, 0, NULL, 0.0f, 0};
    int r = nn->Model_addOperand(m, &t);
    if (r != PROBE_NN_NO_ERROR) return r;
    int32_t idx = (int32_t)(*op_idx)++;
    return nn->Model_setOperandValue(m, idx, &val, sizeof val);
}

static int add_tensor_op(const NnApi *nn, ANeuralNetworksModel *m, uint32_t *op_idx,
                         int32_t dtype, uint32_t rank, const uint32_t *dims,
                         float scale, int32_t zp, const void *const_data, size_t const_bytes) {
    ANeuralNetworksOperandType t = {dtype, rank, dims, scale, zp};
    int r = nn->Model_addOperand(m, &t);
    if (r != PROBE_NN_NO_ERROR) return r;
    int32_t idx = (int32_t)(*op_idx)++;
    if (const_data && const_bytes > 0) {
        return nn->Model_setOperandValue(m, idx, const_data, const_bytes);
    }
    return PROBE_NN_NO_ERROR;
}

// Helper to execute 1 fenced run (or synchronous compute if use_fenced==false).
// Always cleans up sync fence FD and event handle.
static int run_one_exec(const NnApi *nn, ANeuralNetworksExecution *exec, bool use_fenced,
                        double *out_submit_ms, double *out_total_ms,
                        int *out_fence_fd_valid, uint64_t *out_hw_ns, uint64_t *out_drv_ns) {
    *out_fence_fd_valid = 0;
    *out_hw_ns = UINT64_MAX;
    *out_drv_ns = UINT64_MAX;

    double t0 = now_ms();
    int r;
    if (use_fenced && nn->Execution_startComputeWithDependencies) {
        ANeuralNetworksEvent *ev = NULL;
        r = nn->Execution_startComputeWithDependencies(exec, NULL, 0, 0, &ev);
        double t_sub = now_ms();
        *out_submit_ms = t_sub - t0;
        if (r != PROBE_NN_NO_ERROR || !ev) {
            *out_total_ms = t_sub - t0;
            if (ev) nn->Event_free(ev);
            return (r != PROBE_NN_NO_ERROR) ? r : -1;
        }
        int fence_fd = -1;
        if (nn->Event_getSyncFenceFd) {
            int fr = nn->Event_getSyncFenceFd(ev, &fence_fd);
            if (fr == PROBE_NN_NO_ERROR && fence_fd >= 0) {
                *out_fence_fd_valid = 1;
            }
        }
        int wr = nn->Event_wait(ev);
        double t_end = now_ms();
        *out_total_ms = t_end - t0;
        if (fence_fd >= 0) close(fence_fd);
        nn->Event_free(ev);
        if (wr != PROBE_NN_NO_ERROR) return wr;
    } else {
        r = nn->Execution_compute(exec);
        double t_end = now_ms();
        *out_submit_ms = t_end - t0;
        *out_total_ms = t_end - t0;
        if (r != PROBE_NN_NO_ERROR) return r;
    }
    if (nn->Execution_getDuration) {
        nn->Execution_getDuration(exec, PROBE_NN_DURATION_ON_HARDWARE, out_hw_ns);
        nn->Execution_getDuration(exec, PROBE_NN_DURATION_IN_DRIVER, out_drv_ns);
    }
    return PROBE_NN_NO_ERROR;
}

// ---- Probe 2a: 3-Layer Optical-Flow CNN Benchmark (INT8 & FP16) ----

static bool run_flow3_bench(const NnApi *nn, ANeuralNetworksDevice *dev, const char *dev_name,
                            int32_t dtype, uint32_t W, uint32_t H, int iters,
                            const Flow3Weights *weights, double *out_p50_ms) {
    if (out_p50_ms) *out_p50_ms = -1.0;
    const bool is_q8 = (dtype == PROBE_NN_TENSOR_QUANT8_ASYMM);
    const size_t elem_sz = is_q8 ? sizeof(uint8_t) : sizeof(uint16_t);
    const size_t in_elems = (size_t)H * W * FLOW3_IN_C;
    const size_t out_elems = (size_t)H * W * FLOW3_OUT_C;
    const size_t in_bytes = in_elems * elem_sz;
    const size_t out_bytes = out_elems * elem_sz;

    char tag[128];
    snprintf(tag, sizeof tag, "flow3_%ux%u_%s[%s]", W, H, is_q8 ? "INT8" : "FP16", dev_name);

    ANeuralNetworksModel *model = NULL;
    ANeuralNetworksCompilation *comp = NULL;
    ANeuralNetworksMemory *in_mem = NULL;
    ANeuralNetworksMemory *out_mem = NULL;
    ANeuralNetworksExecution *exec = NULL;
    AHardwareBuffer *in_ahb = NULL;
    AHardwareBuffer *out_ahb = NULL;
    uint8_t *warmup_snap = NULL;
    double *total_samples = NULL;
    double *submit_samples = NULL;
    double *hw_samples = NULL;
    double *drv_samples = NULL;
    bool ok = false;

    if (nn->Model_create(&model) != PROBE_NN_NO_ERROR || !model) {
        LOG("[npu-probe] %s: Model_create failed\n", tag);
        goto cleanup;
    }

    // Build 3-layer optical-flow CNN
    uint32_t op_idx = 0;
    uint32_t d_in[4]   = {1, H, W, FLOW3_IN_C};
    uint32_t d_w1[4]   = {FLOW3_MID_C, 3, 3, FLOW3_IN_C};
    uint32_t d_b1[1]   = {FLOW3_MID_C};
    uint32_t d_mid[4]  = {1, H, W, FLOW3_MID_C};
    uint32_t d_w2[4]   = {1, 3, 3, FLOW3_MID_C};
    uint32_t d_b2[1]   = {FLOW3_MID_C};
    uint32_t d_w3[4]   = {FLOW3_OUT_C, 1, 1, FLOW3_MID_C};
    uint32_t d_b3[1]   = {FLOW3_OUT_C};
    uint32_t d_out[4]  = {1, H, W, FLOW3_OUT_C};

    const float s_in  = is_q8 ? Q8_IN_SCALE  : 0.0f;
    const int32_t z_in = is_q8 ? Q8_IN_ZP    : 0;
    const float s_flt = is_q8 ? Q8_FLT_SCALE : 0.0f;
    const int32_t z_flt = is_q8 ? Q8_FLT_ZP  : 0;
    const float s_mid = is_q8 ? Q8_MID_SCALE : 0.0f;
    const int32_t z_mid = is_q8 ? Q8_MID_ZP  : 0;
    const float s_out = is_q8 ? Q8_OUT_SCALE : 0.0f;
    const int32_t z_out = is_q8 ? Q8_OUT_ZP  : 0;
    const int32_t b_dtype = is_q8 ? PROBE_NN_TENSOR_INT32 : PROBE_NN_TENSOR_FLOAT16;

    uint32_t id_in = op_idx;
    int r = add_tensor_op(nn, model, &op_idx, dtype, 4, d_in, s_in, z_in, NULL, 0);
    uint32_t id_w1 = op_idx;
    if (r == 0) r = add_tensor_op(nn, model, &op_idx, dtype, 4, d_w1, s_flt, z_flt,
                                  is_q8 ? (const void *)weights->w1_q8 : (const void *)weights->w1_f16,
                                  is_q8 ? sizeof(weights->w1_q8) : sizeof(weights->w1_f16));
    uint32_t id_b1 = op_idx;
    if (r == 0) r = add_tensor_op(nn, model, &op_idx, b_dtype, 1, d_b1,
                                  is_q8 ? (Q8_IN_SCALE * Q8_FLT_SCALE) : 0.0f, 0,
                                  is_q8 ? (const void *)weights->b1_q32 : (const void *)weights->b1_f16,
                                  is_q8 ? sizeof(weights->b1_q32) : sizeof(weights->b1_f16));
    uint32_t id_pad_same = op_idx;
    if (r == 0) r = add_scalar_i32(nn, model, &op_idx, PROBE_NN_PADDING_SAME);
    uint32_t id_stride1 = op_idx;
    if (r == 0) r = add_scalar_i32(nn, model, &op_idx, 1);
    uint32_t id_act_relu = op_idx;
    if (r == 0) r = add_scalar_i32(nn, model, &op_idx, PROBE_NN_FUSED_RELU);
    uint32_t id_act_none = op_idx;
    if (r == 0) r = add_scalar_i32(nn, model, &op_idx, PROBE_NN_FUSED_NONE);
    uint32_t id_dm1 = op_idx;
    if (r == 0) r = add_scalar_i32(nn, model, &op_idx, 1);

    uint32_t id_l1_out = op_idx;
    if (r == 0) r = add_tensor_op(nn, model, &op_idx, dtype, 4, d_mid, s_mid, z_mid, NULL, 0);

    uint32_t id_w2 = op_idx;
    if (r == 0) r = add_tensor_op(nn, model, &op_idx, dtype, 4, d_w2, s_flt, z_flt,
                                  is_q8 ? (const void *)weights->w2_q8 : (const void *)weights->w2_f16,
                                  is_q8 ? sizeof(weights->w2_q8) : sizeof(weights->w2_f16));
    uint32_t id_b2 = op_idx;
    if (r == 0) r = add_tensor_op(nn, model, &op_idx, b_dtype, 1, d_b2,
                                  is_q8 ? (Q8_MID_SCALE * Q8_FLT_SCALE) : 0.0f, 0,
                                  is_q8 ? (const void *)weights->b2_q32 : (const void *)weights->b2_f16,
                                  is_q8 ? sizeof(weights->b2_q32) : sizeof(weights->b2_f16));
    uint32_t id_l2_out = op_idx;
    if (r == 0) r = add_tensor_op(nn, model, &op_idx, dtype, 4, d_mid, s_mid, z_mid, NULL, 0);

    uint32_t id_w3 = op_idx;
    if (r == 0) r = add_tensor_op(nn, model, &op_idx, dtype, 4, d_w3, s_flt, z_flt,
                                  is_q8 ? (const void *)weights->w3_q8 : (const void *)weights->w3_f16,
                                  is_q8 ? sizeof(weights->w3_q8) : sizeof(weights->w3_f16));
    uint32_t id_b3 = op_idx;
    if (r == 0) r = add_tensor_op(nn, model, &op_idx, b_dtype, 1, d_b3,
                                  is_q8 ? (Q8_MID_SCALE * Q8_FLT_SCALE) : 0.0f, 0,
                                  is_q8 ? (const void *)weights->b3_q32 : (const void *)weights->b3_f16,
                                  is_q8 ? sizeof(weights->b3_q32) : sizeof(weights->b3_f16));
    uint32_t id_out = op_idx;
    if (r == 0) r = add_tensor_op(nn, model, &op_idx, dtype, 4, d_out, s_out, z_out, NULL, 0);

    // Op 0: CONV_2D 3x3 stride 1 SAME RELU
    uint32_t l1_ins[7] = {id_in, id_w1, id_b1, id_pad_same, id_stride1, id_stride1, id_act_relu};
    if (r == 0) r = nn->Model_addOperation(model, PROBE_NN_CONV_2D, 7, l1_ins, 1, &id_l1_out);

    // Op 1: DEPTHWISE_CONV_2D 3x3 stride 1 dm=1 SAME RELU
    uint32_t l2_ins[8] = {id_l1_out, id_w2, id_b2, id_pad_same, id_stride1, id_stride1, id_dm1, id_act_relu};
    if (r == 0) r = nn->Model_addOperation(model, PROBE_NN_DEPTHWISE_CONV_2D, 8, l2_ins, 1, &id_l2_out);

    // Op 2: CONV_2D 1x1 stride 1 SAME NONE
    uint32_t l3_ins[7] = {id_l2_out, id_w3, id_b3, id_pad_same, id_stride1, id_stride1, id_act_none};
    if (r == 0) r = nn->Model_addOperation(model, PROBE_NN_CONV_2D, 7, l3_ins, 1, &id_out);

    if (r == 0) r = nn->Model_identifyInputsAndOutputs(model, 1, &id_in, 1, &id_out);
    if (r == 0) r = nn->Model_finish(model);
    if (r != PROBE_NN_NO_ERROR) {
        LOG("[npu-probe] %s: model build/finish failed (err=%d)\n", tag, r);
        goto cleanup;
    }

    // Check pinned device support
    bool sup[3] = {false, false, false};
    const ANeuralNetworksDevice *devs[1] = {dev};
    r = nn->Model_getSupportedOperationsForDevices(model, devs, 1, sup);
    LOG("[npu-probe] %s: supported_ops err=%d ops=[%d,%d,%d] (dtype=%s)\n",
        tag, r, (int)sup[0], (int)sup[1], (int)sup[2], nn_dtype_str(dtype));
    if (r != PROBE_NN_NO_ERROR || !sup[0] || !sup[1] || !sup[2]) {
        LOG("[npu-probe] %s: SKIPPED (device does not support all 3 ops in %s)\n",
            tag, nn_dtype_str(dtype));
        goto cleanup;
    }

    // Compile pinned to this single NPU device
    r = nn->Compilation_createForDevices(model, devs, 1, &comp);
    if (r != PROBE_NN_NO_ERROR || !comp) {
        LOG("[npu-probe] %s: Compilation_createForDevices failed (err=%d)\n", tag, r);
        goto cleanup;
    }
    nn->Compilation_setPreference(comp, PROBE_NN_PREFER_SUSTAINED_SPEED);
    double tc0 = now_ms();
    r = nn->Compilation_finish(comp);
    double compile_ms = now_ms() - tc0;
    if (r != PROBE_NN_NO_ERROR) {
        LOG("[npu-probe] %s: Compilation_finish failed (err=%d, %.2f ms)\n", tag, r, compile_ms);
        goto cleanup;
    }

    // Query preferred memory alignment & padding (API 31+, optional)
    uint32_t in_align = 1, in_pad = 1, out_align = 1, out_pad = 1;
    if (nn->Compilation_getPreferredMemoryAlignmentForInput)
        nn->Compilation_getPreferredMemoryAlignmentForInput(comp, 0, &in_align);
    if (nn->Compilation_getPreferredMemoryPaddingForInput)
        nn->Compilation_getPreferredMemoryPaddingForInput(comp, 0, &in_pad);
    if (nn->Compilation_getPreferredMemoryAlignmentForOutput)
        nn->Compilation_getPreferredMemoryAlignmentForOutput(comp, 0, &out_align);
    if (nn->Compilation_getPreferredMemoryPaddingForOutput)
        nn->Compilation_getPreferredMemoryPaddingForOutput(comp, 0, &out_pad);

    size_t in_alloc = round_up_size(in_bytes, in_pad > in_align ? in_pad : in_align);
    size_t out_alloc = round_up_size(out_bytes, out_pad > out_align ? out_pad : out_align);

    uint64_t in_usage = 0, out_usage = 0;
    const char *in_tier = "", *out_tier = "";
    if (!alloc_probe_ahb(tag, in_alloc, &in_ahb, &in_usage, &in_tier) ||
        !alloc_probe_ahb(tag, out_alloc, &out_ahb, &out_usage, &out_tier)) {
        LOG("[npu-probe] %s: AHardwareBuffer_allocate failed\n", tag);
        goto cleanup;
    }
    LOG("[npu-probe] %s: compile=%.2f ms | AHB in=%zu/%zu B (align=%u pad=%u %s) out=%zu/%zu B (align=%u pad=%u %s)\n",
        tag, compile_ms, in_bytes, in_alloc, in_align, in_pad, in_tier,
        out_bytes, out_alloc, out_align, out_pad, out_tier);

    r = nn->Memory_createFromAHardwareBuffer(in_ahb, &in_mem);
    if (r != PROBE_NN_NO_ERROR || !in_mem) {
        LOG("[npu-probe] %s: Memory_createFromAHardwareBuffer(in) failed (err=%d)\n", tag, r);
        goto cleanup;
    }
    r = nn->Memory_createFromAHardwareBuffer(out_ahb, &out_mem);
    if (r != PROBE_NN_NO_ERROR || !out_mem) {
        LOG("[npu-probe] %s: Memory_createFromAHardwareBuffer(out) failed (err=%d)\n", tag, r);
        goto cleanup;
    }

    // Populate input AHB and poison output AHB
    void *in_ptr = NULL;
    if (AHardwareBuffer_lock(in_ahb, AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN, -1, NULL, &in_ptr) != 0 || !in_ptr) {
        LOG("[npu-probe] %s: AHardwareBuffer_lock(in) failed\n", tag);
        goto cleanup;
    }
    if (is_q8) fill_flow3_input_q8((uint8_t *)in_ptr, W, H);
    else       fill_flow3_input_f16((uint16_t *)in_ptr, W, H);
    AHardwareBuffer_unlock(in_ahb, NULL);

    void *out_ptr = NULL;
    if (AHardwareBuffer_lock(out_ahb, AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN, -1, NULL, &out_ptr) != 0 || !out_ptr) {
        LOG("[npu-probe] %s: AHardwareBuffer_lock(out) failed\n", tag);
        goto cleanup;
    }
    memset(out_ptr, 0xA5, out_bytes);
    AHardwareBuffer_unlock(out_ahb, NULL);

    // Create execution, try reusable mode (API 31+)
    if (nn->Execution_create(comp, &exec) != PROBE_NN_NO_ERROR || !exec) {
        LOG("[npu-probe] %s: Execution_create failed\n", tag);
        goto cleanup;
    }
    bool reusable = false;
    if (nn->Execution_setReusable && nn->Execution_setReusable(exec, true) == PROBE_NN_NO_ERROR) {
        reusable = true;
    }
    bool timing_on = false;
    if (nn->Execution_setMeasureTiming && nn->Execution_setMeasureTiming(exec, true) == PROBE_NN_NO_ERROR) {
        timing_on = true;
    }
    r = nn->Execution_setInputFromMemory(exec, 0, NULL, in_mem, 0, in_bytes);
    if (r == PROBE_NN_NO_ERROR)
        r = nn->Execution_setOutputFromMemory(exec, 0, NULL, out_mem, 0, out_bytes);
    if (r != PROBE_NN_NO_ERROR) {
        LOG("[npu-probe] %s: setInput/OutputFromMemory failed (err=%d)\n", tag, r);
        goto cleanup;
    }

    // Warmup run (1st execution: try fenced first, fall back to sync compute if driver rejects fenced)
    bool use_fenced = (nn->Execution_startComputeWithDependencies != NULL);
    double w_sub = 0.0, w_tot = 0.0;
    int w_fence_ok = 0;
    uint64_t w_hw_ns = UINT64_MAX, w_drv_ns = UINT64_MAX;
    r = run_one_exec(nn, exec, use_fenced, &w_sub, &w_tot, &w_fence_ok, &w_hw_ns, &w_drv_ns);
    if (r != PROBE_NN_NO_ERROR && use_fenced) {
        LOG("[npu-probe] %s: fenced startComputeWithDependencies failed (err=%d); falling back to sync Execution_compute\n",
            tag, r);
        use_fenced = false;
        nn->Execution_free(exec);
        exec = NULL;
        if (nn->Execution_create(comp, &exec) != PROBE_NN_NO_ERROR || !exec) goto cleanup;
        reusable = (nn->Execution_setReusable && nn->Execution_setReusable(exec, true) == PROBE_NN_NO_ERROR);
        timing_on = (nn->Execution_setMeasureTiming && nn->Execution_setMeasureTiming(exec, true) == PROBE_NN_NO_ERROR);
        if (nn->Execution_setInputFromMemory(exec, 0, NULL, in_mem, 0, in_bytes) != PROBE_NN_NO_ERROR ||
            nn->Execution_setOutputFromMemory(exec, 0, NULL, out_mem, 0, out_bytes) != PROBE_NN_NO_ERROR) {
            goto cleanup;
        }
        r = run_one_exec(nn, exec, false, &w_sub, &w_tot, &w_fence_ok, &w_hw_ns, &w_drv_ns);
    }
    if (r != PROBE_NN_NO_ERROR) {
        LOG("[npu-probe] %s: warmup execution failed (err=%d)\n", tag, r);
        goto cleanup;
    }
    LOG("[npu-probe] %s: warmup mode=%s total=%.3f ms submit=%.3f ms fence_fd=%s reusable=%d timing=%d hw_ms=%.3f drv_ms=%.3f\n",
        tag, use_fenced ? "FENCED" : "SYNC", w_tot, w_sub, w_fence_ok ? "VALID" : "NONE", (int)reusable, (int)timing_on,
        w_hw_ns != UINT64_MAX ? (double)w_hw_ns / 1e6 : -1.0,
        w_drv_ns != UINT64_MAX ? (double)w_drv_ns / 1e6 : -1.0);

    // Numerical verification against exact CPU reference
    warmup_snap = (uint8_t *)malloc(out_bytes);
    void *in_ro = NULL, *out_ro = NULL;
    if (warmup_snap &&
        AHardwareBuffer_lock(in_ahb, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, -1, NULL, &in_ro) == 0 &&
        AHardwareBuffer_lock(out_ahb, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, -1, NULL, &out_ro) == 0) {
        memcpy(warmup_snap, out_ro, out_bytes);
        size_t poison_left = 0;
        for (size_t i = 0; i < out_bytes; i++) {
            if (warmup_snap[i] == 0xA5u) poison_left++;
        }

        // Full verification at 480x270; exact 64x64 interior ROI at 960x540 (receptive field = 5x5)
        uint32_t rx0 = 0, ry0 = 0, rw = W, rh = H;
        const char *scope = "FULL";
        if ((uint64_t)W * H > 150000ull) {
            rx0 = W / 2u - 32u;
            ry0 = H / 2u - 32u;
            rw = 64u;
            rh = 64u;
            scope = "ROI64x64";
        }

        if (is_q8) {
            uint8_t *ref = (uint8_t *)malloc((size_t)rw * rh * FLOW3_OUT_C);
            if (ref && ref_flow3_q8_roi((const uint8_t *)in_ro, W, H, weights, rx0, ry0, rw, rh, ref)) {
                int max_diff = 0;
                double sum_diff = 0.0;
                size_t mismatch_gt2 = 0, nonzero_from_zp = 0;
                size_t n_chk = (size_t)rw * rh * FLOW3_OUT_C;
                const uint8_t *got_all = (const uint8_t *)out_ro;
                for (uint32_t ry = 0; ry < rh; ry++) {
                    for (uint32_t rx = 0; rx < rw; rx++) {
                        for (uint32_t c = 0; c < FLOW3_OUT_C; c++) {
                            uint8_t gv = got_all[((size_t)(ry0 + ry) * W + (rx0 + rx)) * FLOW3_OUT_C + c];
                            uint8_t rv = ref[((size_t)ry * rw + rx) * FLOW3_OUT_C + c];
                            int d = abs((int)gv - (int)rv);
                            if (d > max_diff) max_diff = d;
                            sum_diff += (double)d;
                            if (d > 2) mismatch_gt2++;
                            if (gv != (uint8_t)Q8_OUT_ZP) nonzero_from_zp++;
                        }
                    }
                }
                size_t mid_idx = ((size_t)(ry0 + rh / 2u) * W + (rx0 + rw / 2u)) * FLOW3_OUT_C;
                size_t mid_ref = ((size_t)(rh / 2u) * rw + (rw / 2u)) * FLOW3_OUT_C;
                bool pass = (max_diff <= 2) && (nonzero_from_zp > 0);
                LOG("[npu-probe] %s: verify(%s)=%s max_abs_q=%d mean_abs_q=%.4f gt2=%zu/%zu non_zp=%zu poison=%zu sample_got=[%u,%u] ref=[%u,%u]\n",
                    tag, scope, pass ? "PASS" : "FAIL", max_diff, sum_diff / (double)n_chk,
                    mismatch_gt2, n_chk, nonzero_from_zp, poison_left,
                    got_all[mid_idx], got_all[mid_idx + 1], ref[mid_ref], ref[mid_ref + 1]);
            }
            free(ref);
        } else {
            float *ref = (float *)malloc((size_t)rw * rh * FLOW3_OUT_C * sizeof(float));
            if (ref && ref_flow3_f16_roi((const uint16_t *)in_ro, W, H, weights, rx0, ry0, rw, rh, ref)) {
                double max_diff = 0.0, sum_diff = 0.0;
                size_t mismatch = 0, nonzero = 0;
                size_t n_chk = (size_t)rw * rh * FLOW3_OUT_C;
                const uint16_t *got_all = (const uint16_t *)out_ro;
                for (uint32_t ry = 0; ry < rh; ry++) {
                    for (uint32_t rx = 0; rx < rw; rx++) {
                        for (uint32_t c = 0; c < FLOW3_OUT_C; c++) {
                            float gv = npu_f16_to_f32(got_all[((size_t)(ry0 + ry) * W + (rx0 + rx)) * FLOW3_OUT_C + c]);
                            float rv = ref[((size_t)ry * rw + rx) * FLOW3_OUT_C + c];
                            double d = fabs((double)gv - (double)rv);
                            if (d > max_diff) max_diff = d;
                            sum_diff += d;
                            if (d > 0.05) mismatch++;
                            if (fabsf(gv) > 1e-4f) nonzero++;
                        }
                    }
                }
                size_t mid_idx = ((size_t)(ry0 + rh / 2u) * W + (rx0 + rw / 2u)) * FLOW3_OUT_C;
                size_t mid_ref = ((size_t)(rh / 2u) * rw + (rw / 2u)) * FLOW3_OUT_C;
                bool pass = (max_diff <= 0.05) && (nonzero > 0);
                LOG("[npu-probe] %s: verify(%s)=%s max_abs=%.5f mean_abs=%.5f gt0.05=%zu/%zu nonzero=%zu poison=%zu sample_got=[%.4f,%.4f] ref=[%.4f,%.4f]\n",
                    tag, scope, pass ? "PASS" : "FAIL", max_diff, sum_diff / (double)n_chk,
                    mismatch, n_chk, nonzero, poison_left,
                    npu_f16_to_f32(got_all[mid_idx]), npu_f16_to_f32(got_all[mid_idx + 1]),
                    ref[mid_ref], ref[mid_ref + 1]);
            }
            free(ref);
        }
    }
    if (in_ro) AHardwareBuffer_unlock(in_ahb, NULL);
    if (out_ro) AHardwareBuffer_unlock(out_ahb, NULL);

    // 100 timed fenced executions
    total_samples = (double *)calloc((size_t)iters, sizeof(double));
    submit_samples = (double *)calloc((size_t)iters, sizeof(double));
    hw_samples = (double *)calloc((size_t)iters, sizeof(double));
    drv_samples = (double *)calloc((size_t)iters, sizeof(double));
    if (!total_samples || !submit_samples || !hw_samples || !drv_samples) goto cleanup;

    int ok_runs = 0, fence_ok_cnt = 0, hw_cnt = 0, drv_cnt = 0;
    for (int i = 0; i < iters; i++) {
        ANeuralNetworksExecution *cur_exec = exec;
        if (!reusable) {
            if (cur_exec) {
                nn->Execution_free(cur_exec);
                exec = NULL;
                cur_exec = NULL;
            }
            if (nn->Execution_create(comp, &cur_exec) != PROBE_NN_NO_ERROR || !cur_exec) break;
            exec = cur_exec;
            if (timing_on && nn->Execution_setMeasureTiming) nn->Execution_setMeasureTiming(cur_exec, true);
            if (nn->Execution_setInputFromMemory(cur_exec, 0, NULL, in_mem, 0, in_bytes) != PROBE_NN_NO_ERROR ||
                nn->Execution_setOutputFromMemory(cur_exec, 0, NULL, out_mem, 0, out_bytes) != PROBE_NN_NO_ERROR) {
                break;
            }
        }
        double sm = 0.0, tm = 0.0;
        int f_ok = 0;
        uint64_t hw_ns = UINT64_MAX, drv_ns = UINT64_MAX;
        r = run_one_exec(nn, cur_exec, use_fenced, &sm, &tm, &f_ok, &hw_ns, &drv_ns);
        if (r != PROBE_NN_NO_ERROR) {
            if (reusable && i == 0) {
                // Driver claimed setReusable OK but failed on 2nd compute: fall back cleanly
                reusable = false;
                i--;
                continue;
            }
            LOG("[npu-probe] %s: iter %d failed (err=%d)\n", tag, i, r);
            break;
        }
        submit_samples[ok_runs] = sm;
        total_samples[ok_runs] = tm;
        if (f_ok) fence_ok_cnt++;
        if (hw_ns != UINT64_MAX) hw_samples[hw_cnt++] = (double)hw_ns / 1e6;
        if (drv_ns != UINT64_MAX) drv_samples[drv_cnt++] = (double)drv_ns / 1e6;
        ok_runs++;
    }

    // Check output determinism across all 100 runs
    bool stable_100 = false;
    if (warmup_snap && ok_runs > 0) {
        void *fin_ro = NULL;
        if (AHardwareBuffer_lock(out_ahb, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, -1, NULL, &fin_ro) == 0 && fin_ro) {
            stable_100 = (memcmp(fin_ro, warmup_snap, out_bytes) == 0);
            AHardwareBuffer_unlock(out_ahb, NULL);
        }
    }

    if (ok_runs > 0) {
        ProbeStats ts = compute_stats(total_samples, ok_runs);
        ProbeStats ss = compute_stats(submit_samples, ok_runs);
        ProbeStats hs = compute_stats(hw_samples, hw_cnt);
        ProbeStats ds = compute_stats(drv_samples, drv_cnt);
        // MACs = H*W*(9*8*16 + 9*16 + 1*16*2) = H*W*1328; GOP = 2*MACs / 1e9
        double gop = 2.0 * (double)H * (double)W * 1328.0 / 1e9;
        double gops_eff = (ts.p50_v > 0.0) ? (gop / (ts.p50_v / 1000.0)) : 0.0;
        LOG("[npu-probe] %s: runs=%d/%d fenced_fd=%d/%d reusable=%d stable=%s | "
            "total min=%.3f p50=%.3f p95=%.3f max=%.3f mean=%.3f ms | "
            "submit_p50=%.3f ms | hw_p50=%.3f ms drv_p50=%.3f ms | %.3f GOP -> %.1f GOPS\n",
            tag, ok_runs, iters, fence_ok_cnt, ok_runs, (int)reusable, stable_100 ? "YES" : "NO",
            ts.min_v, ts.p50_v, ts.p95_v, ts.max_v, ts.mean_v,
            ss.p50_v,
            hw_cnt > 0 ? hs.p50_v : -1.0,
            drv_cnt > 0 ? ds.p50_v : -1.0,
            gop, gops_eff);
        if (out_p50_ms) *out_p50_ms = ts.p50_v;
        ok = true;
    }

cleanup:
    free(drv_samples);
    free(hw_samples);
    free(submit_samples);
    free(total_samples);
    free(warmup_snap);
    if (exec) nn->Execution_free(exec);
    if (in_mem) nn->Memory_free(in_mem);
    if (out_mem) nn->Memory_free(out_mem);
    if (comp) nn->Compilation_free(comp);
    if (model) nn->Model_free(model);
    if (in_ahb) AHardwareBuffer_release(in_ahb);
    if (out_ahb) AHardwareBuffer_release(out_ahb);
    return ok;
}

// ---- Probe 2b: RESIZE_BILINEAR 480x270 -> 960x540 (2ch flow upsample) ----

static void run_resize_bench(const NnApi *nn, ANeuralNetworksDevice *dev, const char *dev_name,
                             int32_t dtype, uint32_t in_w, uint32_t in_h,
                             uint32_t out_w, uint32_t out_h, int iters) {
    const bool is_q8 = (dtype == PROBE_NN_TENSOR_QUANT8_ASYMM);
    const uint32_t C = FLOW3_OUT_C;
    const size_t elem_sz = is_q8 ? sizeof(uint8_t) : sizeof(uint16_t);
    const size_t in_bytes = (size_t)in_h * in_w * C * elem_sz;
    const size_t out_bytes = (size_t)out_h * out_w * C * elem_sz;

    char tag[128];
    snprintf(tag, sizeof tag, "resize_%ux%u_to_%ux%u_%s[%s]",
             in_w, in_h, out_w, out_h, is_q8 ? "INT8" : "FP16", dev_name);

    ANeuralNetworksModel *model = NULL;
    ANeuralNetworksCompilation *comp = NULL;
    ANeuralNetworksMemory *in_mem = NULL;
    ANeuralNetworksMemory *out_mem = NULL;
    ANeuralNetworksExecution *exec = NULL;
    AHardwareBuffer *in_ahb = NULL;
    AHardwareBuffer *out_ahb = NULL;
    double *total_samples = NULL;
    double *submit_samples = NULL;

    if (nn->Model_create(&model) != PROBE_NN_NO_ERROR || !model) goto cleanup;

    uint32_t op_idx = 0;
    uint32_t d_in[4]  = {1, in_h, in_w, C};
    uint32_t d_out[4] = {1, out_h, out_w, C};
    const float sc = is_q8 ? Q8_OUT_SCALE : 0.0f;
    const int32_t zp = is_q8 ? Q8_OUT_ZP : 0;

    uint32_t id_in = op_idx;
    int r = add_tensor_op(nn, model, &op_idx, dtype, 4, d_in, sc, zp, NULL, 0);
    uint32_t id_ow = op_idx;
    if (r == 0) r = add_scalar_i32(nn, model, &op_idx, (int32_t)out_w);
    uint32_t id_oh = op_idx;
    if (r == 0) r = add_scalar_i32(nn, model, &op_idx, (int32_t)out_h);
    uint32_t id_out = op_idx;
    if (r == 0) r = add_tensor_op(nn, model, &op_idx, dtype, 4, d_out, sc, zp, NULL, 0);

    uint32_t ins[3] = {id_in, id_ow, id_oh};
    if (r == 0) r = nn->Model_addOperation(model, PROBE_NN_RESIZE_BILINEAR, 3, ins, 1, &id_out);
    if (r == 0) r = nn->Model_identifyInputsAndOutputs(model, 1, &id_in, 1, &id_out);
    if (r == 0) r = nn->Model_finish(model);
    if (r != PROBE_NN_NO_ERROR) {
        LOG("[npu-probe] %s: model build failed (err=%d)\n", tag, r);
        goto cleanup;
    }

    bool sup[1] = {false};
    const ANeuralNetworksDevice *devs[1] = {dev};
    r = nn->Model_getSupportedOperationsForDevices(model, devs, 1, sup);
    if (r != PROBE_NN_NO_ERROR || !sup[0]) {
        LOG("[npu-probe] %s: SKIPPED (supported=%d err=%d)\n", tag, (int)sup[0], r);
        goto cleanup;
    }

    if (nn->Compilation_createForDevices(model, devs, 1, &comp) != PROBE_NN_NO_ERROR || !comp) goto cleanup;
    nn->Compilation_setPreference(comp, PROBE_NN_PREFER_SUSTAINED_SPEED);
    double tc0 = now_ms();
    r = nn->Compilation_finish(comp);
    double compile_ms = now_ms() - tc0;
    if (r != PROBE_NN_NO_ERROR) {
        LOG("[npu-probe] %s: Compilation_finish failed (err=%d)\n", tag, r);
        goto cleanup;
    }

    uint32_t in_pad = 1, out_pad = 1;
    if (nn->Compilation_getPreferredMemoryPaddingForInput)
        nn->Compilation_getPreferredMemoryPaddingForInput(comp, 0, &in_pad);
    if (nn->Compilation_getPreferredMemoryPaddingForOutput)
        nn->Compilation_getPreferredMemoryPaddingForOutput(comp, 0, &out_pad);

    uint64_t u1 = 0, u2 = 0;
    const char *t1 = "", *t2 = "";
    if (!alloc_probe_ahb(tag, round_up_size(in_bytes, in_pad), &in_ahb, &u1, &t1) ||
        !alloc_probe_ahb(tag, round_up_size(out_bytes, out_pad), &out_ahb, &u2, &t2)) {
        goto cleanup;
    }
    if (nn->Memory_createFromAHardwareBuffer(in_ahb, &in_mem) != PROBE_NN_NO_ERROR ||
        nn->Memory_createFromAHardwareBuffer(out_ahb, &out_mem) != PROBE_NN_NO_ERROR) {
        goto cleanup;
    }

    void *in_ptr = NULL;
    if (AHardwareBuffer_lock(in_ahb, AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN, -1, NULL, &in_ptr) != 0 || !in_ptr) goto cleanup;
    for (uint32_t y = 0; y < in_h; y++) {
        for (uint32_t x = 0; x < in_w; x++) {
            float fx = ((float)x / (float)in_w - 0.5f) * 3.0f;
            float fy = ((float)y / (float)in_h - 0.5f) * 2.0f;
            size_t idx = ((size_t)y * in_w + x) * C;
            if (is_q8) {
                ((uint8_t *)in_ptr)[idx + 0] = quantize_u8(fx, Q8_OUT_SCALE, Q8_OUT_ZP);
                ((uint8_t *)in_ptr)[idx + 1] = quantize_u8(fy, Q8_OUT_SCALE, Q8_OUT_ZP);
            } else {
                ((uint16_t *)in_ptr)[idx + 0] = npu_f32_to_f16(fx);
                ((uint16_t *)in_ptr)[idx + 1] = npu_f32_to_f16(fy);
            }
        }
    }
    AHardwareBuffer_unlock(in_ahb, NULL);

    void *out_ptr = NULL;
    if (AHardwareBuffer_lock(out_ahb, AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN, -1, NULL, &out_ptr) != 0 || !out_ptr) goto cleanup;
    memset(out_ptr, 0xA5, out_bytes);
    AHardwareBuffer_unlock(out_ahb, NULL);

    if (nn->Execution_create(comp, &exec) != PROBE_NN_NO_ERROR || !exec) goto cleanup;
    bool reusable = (nn->Execution_setReusable && nn->Execution_setReusable(exec, true) == PROBE_NN_NO_ERROR);
    if (nn->Execution_setInputFromMemory(exec, 0, NULL, in_mem, 0, in_bytes) != PROBE_NN_NO_ERROR ||
        nn->Execution_setOutputFromMemory(exec, 0, NULL, out_mem, 0, out_bytes) != PROBE_NN_NO_ERROR) {
        goto cleanup;
    }

    bool use_fenced = (nn->Execution_startComputeWithDependencies != NULL);
    double w_sub = 0, w_tot = 0;
    int w_f = 0;
    uint64_t w_hw = UINT64_MAX, w_drv = UINT64_MAX;
    r = run_one_exec(nn, exec, use_fenced, &w_sub, &w_tot, &w_f, &w_hw, &w_drv);
    if (r != PROBE_NN_NO_ERROR && use_fenced) {
        LOG("[npu-probe] %s: fenced submit failed (err=%d); retrying sync\n", tag, r);
        use_fenced = false;
        nn->Execution_free(exec);
        exec = NULL;
        if (nn->Execution_create(comp, &exec) != PROBE_NN_NO_ERROR || !exec) goto cleanup;
        reusable = (nn->Execution_setReusable && nn->Execution_setReusable(exec, true) == PROBE_NN_NO_ERROR);
        if (nn->Execution_setInputFromMemory(exec, 0, NULL, in_mem, 0, in_bytes) != PROBE_NN_NO_ERROR ||
            nn->Execution_setOutputFromMemory(exec, 0, NULL, out_mem, 0, out_bytes) != PROBE_NN_NO_ERROR) goto cleanup;
        r = run_one_exec(nn, exec, false, &w_sub, &w_tot, &w_f, &w_hw, &w_drv);
    }
    if (r != PROBE_NN_NO_ERROR) {
        LOG("[npu-probe] %s: warmup failed (err=%d)\n", tag, r);
        goto cleanup;
    }

    // Verify bilinear output numerically
    void *in_ro = NULL, *out_ro = NULL;
    bool v_pass = false;
    double v_max = -1.0;
    if (AHardwareBuffer_lock(in_ahb, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, -1, NULL, &in_ro) == 0 &&
        AHardwareBuffer_lock(out_ahb, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, -1, NULL, &out_ro) == 0) {
        size_t n_el = (size_t)out_h * out_w * C;
        if (is_q8) {
            uint8_t *ref = (uint8_t *)malloc(n_el);
            if (ref) {
                ref_resize_bilinear_q8((const uint8_t *)in_ro, in_w, in_h, ref, out_w, out_h, C);
                int md = 0;
                const uint8_t *got = (const uint8_t *)out_ro;
                for (size_t i = 0; i < n_el; i++) {
                    int d = abs((int)got[i] - (int)ref[i]);
                    if (d > md) md = d;
                }
                v_max = (double)md;
                v_pass = (md <= 2);
                free(ref);
            }
        } else {
            float *ref = (float *)malloc(n_el * sizeof(float));
            if (ref) {
                ref_resize_bilinear_f16((const uint16_t *)in_ro, in_w, in_h, ref, out_w, out_h, C);
                double md = 0.0;
                const uint16_t *got = (const uint16_t *)out_ro;
                for (size_t i = 0; i < n_el; i++) {
                    double d = fabs((double)npu_f16_to_f32(got[i]) - (double)ref[i]);
                    if (d > md) md = d;
                }
                v_max = md;
                v_pass = (md <= 0.05);
                free(ref);
            }
        }
    }
    if (in_ro) AHardwareBuffer_unlock(in_ahb, NULL);
    if (out_ro) AHardwareBuffer_unlock(out_ahb, NULL);

    total_samples = (double *)calloc((size_t)iters, sizeof(double));
    submit_samples = (double *)calloc((size_t)iters, sizeof(double));
    if (!total_samples || !submit_samples) goto cleanup;
    int ok_runs = 0, fence_ok_cnt = 0;
    for (int i = 0; i < iters; i++) {
        if (!reusable) {
            if (exec) { nn->Execution_free(exec); exec = NULL; }
            if (nn->Execution_create(comp, &exec) != PROBE_NN_NO_ERROR || !exec) break;
            if (nn->Execution_setInputFromMemory(exec, 0, NULL, in_mem, 0, in_bytes) != PROBE_NN_NO_ERROR ||
                nn->Execution_setOutputFromMemory(exec, 0, NULL, out_mem, 0, out_bytes) != PROBE_NN_NO_ERROR) break;
        }
        double sm = 0, tm = 0;
        int f_ok = 0;
        uint64_t hw = UINT64_MAX, drv = UINT64_MAX;
        if (run_one_exec(nn, exec, use_fenced, &sm, &tm, &f_ok, &hw, &drv) != PROBE_NN_NO_ERROR) {
            if (reusable && i == 0) { reusable = false; i--; continue; }
            break;
        }
        submit_samples[ok_runs] = sm;
        total_samples[ok_runs] = tm;
        if (f_ok) fence_ok_cnt++;
        ok_runs++;
    }
    if (ok_runs > 0) {
        ProbeStats ts = compute_stats(total_samples, ok_runs);
        ProbeStats ss = compute_stats(submit_samples, ok_runs);
        LOG("[npu-probe] %s: compile=%.2f ms warmup=%.3f ms verify=%s(max_err=%.4f) | "
            "runs=%d/%d fenced_fd=%d/%d | total min=%.3f p50=%.3f p95=%.3f max=%.3f ms submit_p50=%.3f ms\n",
            tag, compile_ms, w_tot, v_pass ? "PASS" : "FAIL", v_max,
            ok_runs, iters, fence_ok_cnt, ok_runs,
            ts.min_v, ts.p50_v, ts.p95_v, ts.max_v, ss.p50_v);
    }

cleanup:
    free(submit_samples);
    free(total_samples);
    if (exec) nn->Execution_free(exec);
    if (in_mem) nn->Memory_free(in_mem);
    if (out_mem) nn->Memory_free(out_mem);
    if (comp) nn->Compilation_free(comp);
    if (model) nn->Model_free(model);
    if (in_ahb) AHardwareBuffer_release(in_ahb);
    if (out_ahb) AHardwareBuffer_release(out_ahb);
}

// ---- Probe Worker Thread ----

static void *npu_probe_worker(void *arg) {
    (void)arg;
    double wall0 = now_ms();
    int fd_before = count_open_fds();

    LOG("[npu-probe] === START OPPO Find X8 MT6991 / NPU 890 Live Silicon Probe (pid=%d uid=%u fd_before=%d) ===\n",
        (int)getpid(), (unsigned)getuid(), fd_before);
    log_sys_prop("ro.build.version.sdk");
    log_sys_prop("ro.product.model");
    log_sys_prop("ro.hardware");
    log_sys_prop("ro.soc.model");
    log_sys_prop("ro.build.fingerprint");
    log_sys_prop("ro.vendor.mtk.gpu.game_memc");
    fflush(stderr);

    // Probe 1b & 1c (independent of NNAPI)
    probe1_vendor_dlopen_audit();
    probe1_vulkan_layers_audit();
    fflush(stderr);

    // Probe 1a: NNAPI device enumeration
    NnApi nn;
    if (!load_nnapi(&nn)) {
        LOG("[npu-probe] === ABORTED: libneuralnetworks.so unavailable ===\n");
        fflush(stderr);
        return NULL;
    }

    uint32_t num_devs = 0;
    int r = nn.getDeviceCount(&num_devs);
    LOG("[npu-probe] --- Probe 1a: NNAPI Device Enumeration (err=%d count=%u) ---\n", r, num_devs);

    ANeuralNetworksDevice *neuron_dev = NULL, *mdla_dev = NULL, *any_accel = NULL;
    const char *neuron_name = NULL, *mdla_name = NULL, *any_accel_name = NULL;

    if (r == PROBE_NN_NO_ERROR) {
        for (uint32_t i = 0; i < num_devs; i++) {
            ANeuralNetworksDevice *dev = NULL;
            if (nn.getDevice(i, &dev) != PROBE_NN_NO_ERROR || !dev) continue;
            const char *name = "(null)", *ver = "(null)";
            int32_t type = -1;
            int64_t fl = -1;
            nn.Device_getName(dev, &name);
            nn.Device_getVersion(dev, &ver);
            nn.Device_getType(dev, &type);
            nn.Device_getFeatureLevel(dev, &fl);
            LOG("[npu-probe] dev[%u]=%s type=%d(%s) feature_level=%lld version=%s\n",
                i, name ? name : "(null)", type, nn_device_type_str(type),
                (long long)fl, ver ? ver : "(null)");
            if (name) {
                if (!neuron_dev && str_icontains(name, "mtk-neuron")) {
                    neuron_dev = dev;
                    neuron_name = name;
                } else if (!mdla_dev && str_icontains(name, "mtk-mdla")) {
                    mdla_dev = dev;
                    mdla_name = name;
                }
            }
            if (!any_accel && type == PROBE_NN_DEVICE_ACCELERATOR) {
                any_accel = dev;
                any_accel_name = name ? name : "accelerator";
            }
        }
    }
    fflush(stderr);

    // Pick primary NPU device: mtk-neuron_shim -> mtk-mdla_shim -> any ACCELERATOR
    ANeuralNetworksDevice *primary = neuron_dev ? neuron_dev : (mdla_dev ? mdla_dev : any_accel);
    const char *primary_name = neuron_dev ? neuron_name : (mdla_dev ? mdla_name : any_accel_name);
    ANeuralNetworksDevice *secondary = (primary == neuron_dev && mdla_dev) ? mdla_dev : NULL;
    const char *secondary_name = secondary ? mdla_name : NULL;

    if (!primary) {
        LOG("[npu-probe] Probe 2 SKIPPED: no non-CPU MediaTek/ACCELERATOR NNAPI device found\n");
    } else {
        LOG("[npu-probe] --- Probe 2: Zero-Copy AHB + Sync Fence Optical-Flow CNN on primary=%s%s%s ---\n",
            primary_name, secondary_name ? " secondary=" : "", secondary_name ? secondary_name : "");

        Flow3Weights *weights = (Flow3Weights *)malloc(sizeof *weights);
        if (weights) {
            init_flow3_weights(weights);

            double p50_q8 = -1.0, p50_f16 = -1.0;
            run_flow3_bench(&nn, primary, primary_name, PROBE_NN_TENSOR_QUANT8_ASYMM, 480, 270, 100, weights, &p50_q8);
            fflush(stderr);
            run_flow3_bench(&nn, primary, primary_name, PROBE_NN_TENSOR_FLOAT16, 480, 270, 100, weights, &p50_f16);
            fflush(stderr);

            // If mtk-mdla_shim is also exposed alongside mtk-neuron_shim, compare directly!
            if (secondary) {
                double s_q8 = -1.0, s_f16 = -1.0;
                int siters = (p50_q8 < 0.0 || p50_f16 < 0.0) ? 100 : 50;
                run_flow3_bench(&nn, secondary, secondary_name, PROBE_NN_TENSOR_QUANT8_ASYMM, 480, 270, siters, weights, &s_q8);
                run_flow3_bench(&nn, secondary, secondary_name, PROBE_NN_TENSOR_FLOAT16, 480, 270, siters, weights, &s_f16);
                fflush(stderr);
            }

            // RESIZE_BILINEAR 480x270 -> 960x540 (2ch flow upsample)
            run_resize_bench(&nn, primary, primary_name, PROBE_NN_TENSOR_QUANT8_ASYMM, 480, 270, 960, 540, 100);
            run_resize_bench(&nn, primary, primary_name, PROBE_NN_TENSOR_FLOAT16, 480, 270, 960, 540, 100);
            fflush(stderr);

            // 2x resolution 960x540 Flow3 CNN if 480x270 was fast (< 15 ms p50)
            if (p50_q8 > 0.0 && p50_q8 < 15.0) {
                double p50_960_q8 = -1.0;
                run_flow3_bench(&nn, primary, primary_name, PROBE_NN_TENSOR_QUANT8_ASYMM, 960, 540, 100, weights, &p50_960_q8);
                fflush(stderr);
            }
            if (p50_f16 > 0.0 && p50_f16 < 15.0) {
                double p50_960_f16 = -1.0;
                run_flow3_bench(&nn, primary, primary_name, PROBE_NN_TENSOR_FLOAT16, 960, 540, 100, weights, &p50_960_f16);
                fflush(stderr);
            }

            free(weights);
        }
    }

    // Intentionally keep nn.lib resident for process lifetime (RTLD_NODELETE):
    // NNAPI/Binder retains singleton runtime threads that SIGSEGV if unmapped.

    int fd_after = count_open_fds();
    LOG("[npu-probe] === DONE (wall=%.1f ms fd_before=%d fd_after=%d fd_delta=%d) ===\n",
        now_ms() - wall0, fd_before, fd_after,
        (fd_before >= 0 && fd_after >= 0) ? (fd_after - fd_before) : -999);
    fflush(stderr);
    return NULL;
}

static atomic_int g_npu_probe_state = 0; // 0=uninit, -1=disabled, 1=launched

static bool npu_probe_env_enabled(void) {
    const char *e = getenv("LARECOMP_NPU_PROBE");
    return e && e[0] != '\0' && e[0] != '0';
}

void npu_probe_maybe_run(void) {
    int st = atomic_load_explicit(&g_npu_probe_state, memory_order_relaxed);
    if (__builtin_expect(st != 0, 1)) return;

    if (!npu_probe_env_enabled()) {
        atomic_store_explicit(&g_npu_probe_state, -1, memory_order_relaxed);
        return;
    }

    int expected = 0;
    if (!atomic_compare_exchange_strong(&g_npu_probe_state, &expected, 1)) return;

    pthread_t th;
    if (pthread_create(&th, NULL, npu_probe_worker, NULL) == 0) {
        pthread_setname_np(th, "npu-probe");
        pthread_detach(th);
    } else {
        LOG("[npu-probe] pthread_create failed (errno=%d)\n", errno);
    }
}

void npu_probe_on_frame(uint64_t frame) {
    int st = atomic_load_explicit(&g_npu_probe_state, memory_order_relaxed);
    if (__builtin_expect(st != 0, 1)) return;

    static int64_t s_trigger_frame = -1;
    if (s_trigger_frame < 0) {
        if (!npu_probe_env_enabled()) {
            atomic_store_explicit(&g_npu_probe_state, -1, memory_order_relaxed);
            return;
        }
        const char *fe = getenv("LARECOMP_NPU_PROBE_FRAME");
        long f = (fe && *fe) ? atol(fe) : 1600;
        if (f < 0) f = 0;
        s_trigger_frame = (int64_t)f;
    }
    if ((int64_t)frame >= s_trigger_frame) {
        npu_probe_maybe_run();
    }
}

#else  // !__ANDROID__ (Host Linux no-op stubs + optional host self-test)

void npu_probe_maybe_run(void) {}
void npu_probe_on_frame(uint64_t frame) { (void)frame; }

#ifdef NPU_PROBE_HOST_SELFTEST
#include <assert.h>

int main(void) {
    // 1. Verify FP16 round-trip across normal, negative, subnormal, zero
    const float test_vals[] = {0.0f, -0.0f, 1.0f, -1.0f, 0.5f, 0.125f, -3.75f, 65504.0f, 1e-4f};
    for (size_t i = 0; i < sizeof(test_vals) / sizeof(test_vals[0]); i++) {
        uint16_t h = npu_f32_to_f16(test_vals[i]);
        float back = npu_f16_to_f32(h);
        float tol = fabsf(test_vals[i]) * 1e-3f + 1e-5f;
        assert(fabsf(back - test_vals[i]) <= tol);
    }

    // 2. Verify percentile stats helper
    double vals[10] = {9.0, 1.0, 5.0, 3.0, 7.0, 2.0, 8.0, 4.0, 6.0, 10.0};
    ProbeStats ps = compute_stats(vals, 10);
    assert(fabs(ps.min_v - 1.0) < 1e-9);
    assert(fabs(ps.max_v - 10.0) < 1e-9);
    assert(fabs(ps.p50_v - 5.5) < 1e-9);
    assert(fabs(ps.p95_v - 10.0) < 1e-9);
    assert(fabs(ps.mean_v - 5.5) < 1e-9);

    // 3. Verify 3-layer Flow3 INT8 & FP16 reference kernels (full vs interior ROI bit-exactness!)
    Flow3Weights *w = (Flow3Weights *)malloc(sizeof *w);
    assert(w != NULL);
    init_flow3_weights(w);

    const uint32_t W = 32, H = 24;
    uint8_t *in_q8 = (uint8_t *)malloc((size_t)W * H * FLOW3_IN_C);
    uint8_t *out_q8_full = (uint8_t *)malloc((size_t)W * H * FLOW3_OUT_C);
    uint8_t *out_q8_roi = (uint8_t *)malloc((size_t)16 * 12 * FLOW3_OUT_C);
    fill_flow3_input_q8(in_q8, W, H);
    assert(ref_flow3_q8_roi(in_q8, W, H, w, 0, 0, W, H, out_q8_full));
    assert(ref_flow3_q8_roi(in_q8, W, H, w, 8, 6, 16, 12, out_q8_roi));

    size_t q8_non_zp = 0;
    for (uint32_t ry = 0; ry < 12; ry++) {
        for (uint32_t rx = 0; rx < 16; rx++) {
            for (uint32_t c = 0; c < FLOW3_OUT_C; c++) {
                uint8_t vf = out_q8_full[((size_t)(6 + ry) * W + (8 + rx)) * FLOW3_OUT_C + c];
                uint8_t vr = out_q8_roi[((size_t)ry * 16 + rx) * FLOW3_OUT_C + c];
                assert(vf == vr); // ROI must be 100% bit-exact to full convolution!
                if (vf != Q8_OUT_ZP) q8_non_zp++;
            }
        }
    }
    assert(q8_non_zp > 0);

    uint16_t *in_f16 = (uint16_t *)malloc((size_t)W * H * FLOW3_IN_C * sizeof(uint16_t));
    float *out_f16_full = (float *)malloc((size_t)W * H * FLOW3_OUT_C * sizeof(float));
    float *out_f16_roi = (float *)malloc((size_t)16 * 12 * FLOW3_OUT_C * sizeof(float));
    fill_flow3_input_f16(in_f16, W, H);
    assert(ref_flow3_f16_roi(in_f16, W, H, w, 0, 0, W, H, out_f16_full));
    assert(ref_flow3_f16_roi(in_f16, W, H, w, 8, 6, 16, 12, out_f16_roi));

    // Also verify INT8 dequantized output tracks FP16 output closely!
    double max_q8_vs_f16 = 0.0;
    for (uint32_t ry = 0; ry < 12; ry++) {
        for (uint32_t rx = 0; rx < 16; rx++) {
            for (uint32_t c = 0; c < FLOW3_OUT_C; c++) {
                float vf = out_f16_full[((size_t)(6 + ry) * W + (8 + rx)) * FLOW3_OUT_C + c];
                float vr = out_f16_roi[((size_t)ry * 16 + rx) * FLOW3_OUT_C + c];
                assert(fabsf(vf - vr) < 1e-6f);
                uint8_t qv = out_q8_roi[((size_t)ry * 16 + rx) * FLOW3_OUT_C + c];
                float qf = ((int)qv - Q8_OUT_ZP) * Q8_OUT_SCALE;
                double d = fabs((double)qf - (double)vf);
                if (d > max_q8_vs_f16) max_q8_vs_f16 = d;
            }
        }
    }
    assert(max_q8_vs_f16 < 0.25);

    // 4. Verify RESIZE_BILINEAR Q8 & FP16
    uint8_t r_in_q8[4 * 2] = {10, 20, 30, 40, 50, 60, 70, 80};
    uint8_t r_out_q8[16 * 2];
    ref_resize_bilinear_q8(r_in_q8, 2, 2, r_out_q8, 4, 4, 2);
    assert(r_out_q8[0] == 10 && r_out_q8[1] == 20);
    assert(r_out_q8[(0 * 4 + 1) * 2 + 0] == 20); // midpoint of 10 and 30
    assert(r_out_q8[(1 * 4 + 0) * 2 + 0] == 30); // midpoint of 10 and 50

    uint16_t r_in_f16[4 * 2];
    float r_out_f16[16 * 2];
    for (int i = 0; i < 8; i++) r_in_f16[i] = npu_f32_to_f16((float)r_in_q8[i]);
    ref_resize_bilinear_f16(r_in_f16, 2, 2, r_out_f16, 4, 4, 2);
    assert(fabsf(r_out_f16[0] - 10.0f) < 1e-3f);
    assert(fabsf(r_out_f16[(1 * 4 + 1) * 2 + 0] - 40.0f) < 1e-2f);

    printf("[npu-probe host selftest] ALL PASS (q8_non_zp=%zu, max_q8_vs_f16=%.4f)\n",
           q8_non_zp, max_q8_vs_f16);

    free(out_f16_roi);
    free(out_f16_full);
    free(in_f16);
    free(out_q8_roi);
    free(out_q8_full);
    free(in_q8);
    free(w);
    return 0;
}
#endif  // NPU_PROBE_HOST_SELFTEST
#endif  // __ANDROID__
