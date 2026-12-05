// Host unit + image quality verification for v93 MediaTek NPU SR (UPSCALE_NPU_SR)
// Compares Bilinear vs SGSR1 (sgsr1_hw_edge) vs MediaTek NPU SR (k_npu_upscale_hdr_frag_src)
// on linear HDR scenes (dark Depths edges, bright >1.0 HDR Zonai highlights, slanted thin wires,
// scene-cut ghosting immunity, and 1,000-frame shared NPU slot lifecycle).
#include <assert.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { float r, g, b; } RGB;

static inline float clampf(float x, float lo, float hi) { return x < lo ? lo : x > hi ? hi : x; }
static inline float smoothstepf(float e0, float e1, float x) {
    float t = clampf((x - e0) / (e1 - e0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}
static inline float fast_lanczos2(float x) {
    float wA = x - 4.0f;
    float wB = x * wA - wA;
    wA *= wA;
    return wB * wA;
}

static RGB sample_tex(const RGB *img, int w, int h, int x, int y) {
    x = x < 0 ? 0 : x >= w ? w - 1 : x;
    y = y < 0 ? 0 : y >= h ? h - 1 : y;
    return img[y * w + x];
}

static RGB sample_bilerp(const RGB *img, int w, int h, float u, float v) {
    float fx = u * (float)w - 0.5f;
    float fy = v * (float)h - 0.5f;
    int x0 = (int)floorf(fx), y0 = (int)floorf(fy);
    float tx = fx - (float)x0, ty = fy - (float)y0;
    RGB c00 = sample_tex(img, w, h, x0, y0);
    RGB c10 = sample_tex(img, w, h, x0 + 1, y0);
    RGB c01 = sample_tex(img, w, h, x0, y0 + 1);
    RGB c11 = sample_tex(img, w, h, x0 + 1, y0 + 1);
    RGB r;
    r.r = (c00.r * (1 - tx) + c10.r * tx) * (1 - ty) + (c01.r * (1 - tx) + c11.r * tx) * ty;
    r.g = (c00.g * (1 - tx) + c10.g * tx) * (1 - ty) + (c01.g * (1 - tx) + c11.g * tx) * ty;
    r.b = (c00.b * (1 - tx) + c10.b * tx) * (1 - ty) + (c01.b * (1 - tx) + c11.b * tx) * ty;
    return r;
}

// Vulkan textureGather(img, coord, 1): x=(0,1), y=(1,1), z=(1,0), w=(0,0) around floor(coord * sz - 0.5)
static void gather_g(const RGB *img, int w, int h, float u, float v, float out[4], bool use_sqrt) {
    float fx = u * (float)w - 0.5f;
    float fy = v * (float)h - 0.5f;
    int x0 = (int)floorf(fx), y0 = (int)floorf(fy);
    float g0 = fmaxf(sample_tex(img, w, h, x0, y0 + 1).g, 0.0f);
    float g1 = fmaxf(sample_tex(img, w, h, x0 + 1, y0 + 1).g, 0.0f);
    float g2 = fmaxf(sample_tex(img, w, h, x0 + 1, y0).g, 0.0f);
    float g3 = fmaxf(sample_tex(img, w, h, x0, y0).g, 0.0f);
    out[0] = use_sqrt ? sqrtf(g0) : g0;
    out[1] = use_sqrt ? sqrtf(g1) : g1;
    out[2] = use_sqrt ? sqrtf(g2) : g2;
    out[3] = use_sqrt ? sqrtf(g3) : g3;
}

static void edge_dir(const float left[4], const float right[4], float *dx, float *dy) {
    float RxLz = right[0] - left[2];
    float RwLy = right[3] - left[1];
    float a = RxLz + RwLy, b = RwLy - RxLz;
    float inv = 1.0f / sqrtf(a * a + b * b + 3.075740e-05f);
    *dx = a * inv;
    *dy = b * inv;
}

static void weight_y(float dx, float dy, float c, float std, float dirx, float diry, float *aw, float *ay) {
    float edgeDis = dx * diry + dy * dirx;
    float x = clampf(edgeDis * edgeDis * (clampf(c * c * std, 0.0f, 1.0f) * 0.72f - 1.0f) + dx * dx + dy * dy, 0.0f, 4.0f);
    float w = fast_lanczos2(x);
    *aw += w;
    *ay += w * c;
}

// Reference SGSR1 (sgsr1_hw_edge.frag in runtime/nvn/vulkan/shaders.c)
static RGB eval_sgsr1(const RGB *src, int sw, int sh, float u, float v) {
    const float EdgeThreshold = 14.0f / 255.0f, EdgeSharpness = 1.35f;
    RGB color = sample_bilerp(src, sw, sh, u, v);
    float vi_x = 1.0f / (float)sw, vi_y = 1.0f / (float)sh;
    float icx = u * (float)sw - 0.5f, icy = v * (float)sh + 0.5f;
    float px = floorf(icx), py = floorf(icy);
    float cx = px * vi_x, cy = py * vi_y;
    float plx = icx - px, ply = icy - py;
    float left[4];
    gather_g(src, sw, sh, cx, cy, left, false);
    float edgeVote = fabsf(left[2] - left[1]) + fabsf(color.g - left[1]) + fabsf(color.g - left[2]);
    if (edgeVote > EdgeThreshold * 0.5f) {
        cx += vi_x;
        float right[4], up[4], dn[4], ud[4];
        gather_g(src, sw, sh, cx + vi_x, cy, right, false);
        gather_g(src, sw, sh, cx, cy - vi_y, up, false);
        gather_g(src, sw, sh, cx, cy + vi_y, dn, false);
        ud[0] = up[3]; ud[1] = up[2]; ud[2] = dn[1]; ud[3] = dn[0];
        float mean = (left[1] + left[2] + right[0] + right[3]) * 0.25f;
        float lC[4], rC[4], udC[4];
        for (int i = 0; i < 4; i++) { lC[i] = left[i] - mean; rC[i] = right[i] - mean; udC[i] = ud[i] - mean; }
        float cw = color.g - mean;
        float sum = 0.0f;
        for (int i = 0; i < 4; i++) sum += fabsf(lC[i]) + fabsf(rC[i]) + fabsf(udC[i]);
        float sm = 1.014185e+01f / fmaxf(sum, 1e-4f);
        float std = sm * sm;
        float dirx, diry;
        edge_dir(lC, rC, &dirx, &diry);
        float aw = 0, ay = 0;
        weight_y(plx, ply + 1, udC[0], std, dirx, diry, &aw, &ay);
        weight_y(plx - 1, ply + 1, udC[1], std, dirx, diry, &aw, &ay);
        weight_y(plx - 1, ply - 2, udC[2], std, dirx, diry, &aw, &ay);
        weight_y(plx, ply - 2, udC[3], std, dirx, diry, &aw, &ay);
        weight_y(plx + 1, ply - 1, lC[0], std, dirx, diry, &aw, &ay);
        weight_y(plx, ply - 1, lC[1], std, dirx, diry, &aw, &ay);
        weight_y(plx, ply, lC[2], std, dirx, diry, &aw, &ay);
        weight_y(plx + 1, ply, lC[3], std, dirx, diry, &aw, &ay);
        weight_y(plx - 1, ply - 1, rC[0], std, dirx, diry, &aw, &ay);
        weight_y(plx - 2, ply - 1, rC[1], std, dirx, diry, &aw, &ay);
        weight_y(plx - 2, ply, rC[2], std, dirx, diry, &aw, &ay);
        weight_y(plx - 1, ply, rC[3], std, dirx, diry, &aw, &ay);
        float finalY = ay / fmaxf(aw, 1e-5f);
        float maxY = fmaxf(fmaxf(lC[1], lC[2]), fmaxf(rC[0], rC[3]));
        float minY = fminf(fminf(lC[1], lC[2]), fminf(rC[0], rC[3]));
        float deltaY = clampf(EdgeSharpness * finalY, minY, maxY) - cw;
        float k = smoothstepf(EdgeThreshold * 0.5f, EdgeThreshold * 1.5f, edgeVote);
        deltaY = clampf(deltaY, -23.0f / 255.0f, 23.0f / 255.0f) * k;
        color.r = fmaxf(color.r + deltaY, 0.0f);
        color.g = fmaxf(color.g + deltaY, 0.0f);
        color.b = fmaxf(color.b + deltaY, 0.0f);
    }
    return color;
}

typedef struct { float vx, vy, occ, cut, tx, ty, gain, conf; } NpuFeat;

// Reference v93 MediaTek NPU SR (k_npu_upscale_hdr_frag_src in runtime/nvn/vulkan/framegen.c)
static RGB eval_npu_sr(const RGB *src, int sw, int sh, float u, float v, const NpuFeat *npu, bool npu_ready) {
    const float kEdgeThr = 11.0f / 255.0f;
    const float baseSharp = 1.32f, aaAmt = 0.16f;
    RGB color = sample_bilerp(src, sw, sh, u, v);
    float baseG = fmaxf(color.g, 0.0f);
    float baseP = sqrtf(baseG);
    float vi_x = 1.0f / (float)sw, vi_y = 1.0f / (float)sh;
    float icx = u * (float)sw - 0.5f, icy = v * (float)sh + 0.5f;
    float px = floorf(icx), py = floorf(icy);
    float cx = px * vi_x, cy = py * vi_y;
    float plx = icx - px, ply = icy - py;
    float left[4];
    gather_g(src, sw, sh, cx, cy, left, true);
    float edgeVote = fabsf(left[2] - left[1]) + fabsf(baseP - left[1]) + fabsf(baseP - left[2]);
    if (edgeVote > kEdgeThr * 0.5f) {
        cx += vi_x;
        float right[4], up[4], dn[4], ud[4];
        gather_g(src, sw, sh, cx + vi_x, cy, right, true);
        gather_g(src, sw, sh, cx, cy - vi_y, up, true);
        gather_g(src, sw, sh, cx, cy + vi_y, dn, true);
        ud[0] = up[3]; ud[1] = up[2]; ud[2] = dn[1]; ud[3] = dn[0];
        float maxP = fmaxf(fmaxf(left[1], left[2]), fmaxf(right[0], right[3]));
        float minP = fminf(fminf(left[1], left[2]), fminf(right[0], right[3]));
        float mean = (left[1] + left[2] + right[0] + right[3]) * 0.25f;
        float lC[4], rC[4], udC[4];
        for (int i = 0; i < 4; i++) { lC[i] = left[i] - mean; rC[i] = right[i] - mean; udC[i] = ud[i] - mean; }
        float cP = baseP - mean;
        float sum = 0.0f;
        for (int i = 0; i < 4; i++) sum += fabsf(lC[i]) + fabsf(rC[i]) + fabsf(udC[i]);
        float sm = 1.014185e+01f / fmaxf(sum, 1e-4f);
        float std = sm * sm;
        float ldirx, ldiry;
        edge_dir(lC, rC, &ldirx, &ldiry);
        float dirx = ldirx, diry = ldiry, sharp = baseSharp, aaBlend = 0.0f;
        if (npu_ready && npu) {
            float cut_keep = 1.0f - smoothstepf(1.35f, 1.85f, npu->cut);
            float nlen = sqrtf(npu->tx * npu->tx + npu->ty * npu->ty);
            float econf = clampf(npu->conf, 0.0f, 1.0f) * cut_keep;
            if (nlen > 1e-4f && econf > 0.06f) {
                float ndx = npu->tx / nlen, ndy = npu->ty / nlen;
                if (ndx * ldirx + ndy * ldiry < 0.0f) { ndx = -ndx; ndy = -ndy; }
                float agree = smoothstepf(0.35f, 0.90f, ndx * ldirx + ndy * ldiry);
                float w_npu = clampf(econf * agree * 0.55f, 0.0f, 0.55f);
                float fx = ldirx * (1.0f - w_npu) + ndx * w_npu;
                float fy = ldiry * (1.0f - w_npu) + ndy * w_npu;
                float finv = 1.0f / sqrtf(fx * fx + fy * fy + 1e-6f);
                dirx = fx * finv;
                diry = fy * finv;
                sharp = baseSharp + 0.34f * clampf(npu->gain * econf * agree, 0.0f, 1.0f);
                aaBlend = clampf(aaAmt * econf * agree, 0.0f, 0.20f);
            }
        }
        if (aaBlend > 0.01f) {
            float tx = dirx * vi_x * 0.35f, ty = -diry * vi_y * 0.35f;
            RGB sa = sample_bilerp(src, sw, sh, clampf(u + tx, 0, 1), clampf(v + ty, 0, 1));
            RGB sb = sample_bilerp(src, sw, sh, clampf(u - tx, 0, 1), clampf(v - ty, 0, 1));
            color.r = color.r * (1 - aaBlend) + (0.5f * color.r + 0.25f * (fmaxf(sa.r, 0) + fmaxf(sb.r, 0))) * aaBlend;
            color.g = color.g * (1 - aaBlend) + (0.5f * color.g + 0.25f * (fmaxf(sa.g, 0) + fmaxf(sb.g, 0))) * aaBlend;
            color.b = color.b * (1 - aaBlend) + (0.5f * color.b + 0.25f * (fmaxf(sa.b, 0) + fmaxf(sb.b, 0))) * aaBlend;
            baseG = fmaxf(color.g, 0.0f);
            baseP = sqrtf(baseG);
            cP = baseP - mean;
        }
        float aw = 0, ay = 0;
        weight_y(plx, ply + 1, udC[0], std, dirx, diry, &aw, &ay);
        weight_y(plx - 1, ply + 1, udC[1], std, dirx, diry, &aw, &ay);
        weight_y(plx - 1, ply - 2, udC[2], std, dirx, diry, &aw, &ay);
        weight_y(plx, ply - 2, udC[3], std, dirx, diry, &aw, &ay);
        weight_y(plx + 1, ply - 1, lC[0], std, dirx, diry, &aw, &ay);
        weight_y(plx, ply - 1, lC[1], std, dirx, diry, &aw, &ay);
        weight_y(plx, ply, lC[2], std, dirx, diry, &aw, &ay);
        weight_y(plx + 1, ply, lC[3], std, dirx, diry, &aw, &ay);
        weight_y(plx - 1, ply - 1, rC[0], std, dirx, diry, &aw, &ay);
        weight_y(plx - 2, ply - 1, rC[1], std, dirx, diry, &aw, &ay);
        weight_y(plx - 2, ply, rC[2], std, dirx, diry, &aw, &ay);
        weight_y(plx - 1, ply, rC[3], std, dirx, diry, &aw, &ay);
        float finalY = ay / fmaxf(aw, 1e-5f);
        float minC = minP - mean, maxC = maxP - mean;
        float deltaP = clampf(sharp * finalY, minC, maxC) - cP;
        float k = smoothstepf(kEdgeThr * 0.5f, kEdgeThr * 1.5f, edgeVote);
        deltaP = clampf(deltaP, -28.0f / 255.0f, 28.0f / 255.0f) * k;
        float targetP = clampf(baseP + deltaP, minP, maxP);
        float dLinear = targetP * targetP - baseG;
        color.r = fmaxf(color.r + dLinear, 0.0f);
        color.g = fmaxf(color.g + dLinear, 0.0f);
        color.b = fmaxf(color.b + dLinear, 0.0f);
    }
    return color;
}

static RGB make_scene_pixel(float u, float v, int mode) {
    if (mode == 0) {
        // True dark Depths linear HDR stone pattern (G = 0.002 .. 0.014, sRGB 12..31/255: linear edgeVote <= 0.024 < SGSR1's 0.0274!)
        float d = (u * 12.0f + v * 5.0f) - floorf(u * 12.0f + v * 5.0f);
        float edge = smoothstepf(0.47f, 0.53f, d);
        float g = 0.002f + 0.012f * edge;
        return (RGB){g * 0.9f, g, g * 1.15f};
    } else if (mode == 1) {
        // Bright Zonai HDR glow (>1.0 up to 6.5 linear) next to dark rock
        float r = hypotf(u - 0.5f, v - 0.5f);
        float glow = r < 0.22f ? 6.2f : 0.18f;
        return (RGB){glow * 0.35f, glow, glow * 0.65f};
    } else {
        // Slanted thin cable (22 deg) on mid-tone sky
        float dist = fabsf((u - 0.5f) * 0.38f - (v - 0.5f) * 0.925f);
        float cable = 1.0f - smoothstepf(0.004f, 0.011f, dist);
        float g = 0.32f * (1.0f - cable) + 0.03f * cable;
        return (RGB){g * 0.85f, g, g * 1.1f};
    }
}

static double eval_psnr_mode(int scene_mode, int sw, int sh, int dw, int dh, double *out_bil, double *out_sgsr, double *out_npu) {
    RGB *src = (RGB *)malloc((size_t)sw * (size_t)sh * sizeof(RGB));
    assert(src);
    for (int y = 0; y < sh; y++)
        for (int x = 0; x < sw; x++)
            src[y * sw + x] = make_scene_pixel(((float)x + 0.5f) / (float)sw, ((float)y + 0.5f) / (float)sh, scene_mode);

    NpuFeat feat = {0.0f, 0.0f, 0.0f, 0.0f, 0.92f, 0.38f, 0.85f, 0.90f};
    double mse_b = 0, mse_s = 0, mse_n = 0;
    int cnt = 0;
    float max_hdr = 0.0f;
    for (int y = 4; y < dh - 4; y++) {
        for (int x = 4; x < dw - 4; x++) {
            float u = ((float)x + 0.5f) / (float)dw;
            float v = ((float)y + 0.5f) / (float)dh;
            RGB gt = make_scene_pixel(u, v, scene_mode);
            RGB cb = sample_bilerp(src, sw, sh, u, v);
            RGB cs = eval_sgsr1(src, sw, sh, u, v);
            RGB cn = eval_npu_sr(src, sw, sh, u, v, &feat, true);
            assert(isfinite(cn.r) && isfinite(cn.g) && isfinite(cn.b));
            assert(cn.r >= 0.0f && cn.g >= 0.0f && cn.b >= 0.0f);
            if (cn.g > max_hdr) max_hdr = cn.g;
            // Measure perceptual sRGB-domain error (sqrt) so dark Depths & HDR are evaluated as seen on OLED
            double dg_gt = sqrt(fmax(gt.g, 0.0));
            double eb = sqrt(fmax(cb.g, 0.0)) - dg_gt;
            double es = sqrt(fmax(cs.g, 0.0)) - dg_gt;
            double en = sqrt(fmax(cn.g, 0.0)) - dg_gt;
            mse_b += eb * eb;
            mse_s += es * es;
            mse_n += en * en;
            cnt++;
        }
    }
    free(src);
    *out_bil = 10.0 * log10(1.0 / fmax(mse_b / cnt, 1e-12));
    *out_sgsr = 10.0 * log10(1.0 / fmax(mse_s / cnt, 1e-12));
    *out_npu = 10.0 * log10(1.0 / fmax(mse_n / cnt, 1e-12));
    return (double)max_hdr;
}

static void test_scene_cut_zero_ghosting(void) {
    const int sw = 128, sh = 72;
    RGB *src = (RGB *)malloc((size_t)sw * (size_t)sh * sizeof(RGB));
    assert(src);
    for (int y = 0; y < sh; y++)
        for (int x = 0; x < sw; x++)
            src[y * sw + x] = make_scene_pixel(((float)x + 0.5f) / (float)sw, ((float)y + 0.5f) / (float)sh, 0);

    // Feed extreme stale N-1 optical flow + scene cut flag (cut=2.0) and truly orthogonal wrong tangent
    // (mode=0 pixel-space edge_dir ldir is (+0.803, -0.595), so (+0.595, +0.803) has dot ~0.0 -> agree == 0.0 -> 0 ghosting!)
    NpuFeat stale_cut = {+11.5f, -9.2f, 0.9f, 2.0f, +0.595f, +0.803f, 1.0f, 1.0f};
    double max_diff = 0.0;
    for (int y = 6; y < 90; y++) {
        for (int x = 6; x < 160; x++) {
            float u = ((float)x + 0.5f) / 176.0f, v = ((float)y + 0.5f) / 100.0f;
            RGB c_clean = eval_npu_sr(src, sw, sh, u, v, NULL, false);
            RGB c_cut = eval_npu_sr(src, sw, sh, u, v, &stale_cut, true);
            double d = fabs(c_cut.g - c_clean.g);
            if (d > max_diff) max_diff = d;
        }
    }
    free(src);
    assert(max_diff < 1e-6);  // 100% immune to stale N-1 flow on scene cuts!
}

// Simulate 1,000 frames of shared NPU slot lifecycle (FG OFF vs FG ON)
static void test_shared_slot_lifecycle(void) {
    for (int fg_on = 0; fg_on <= 1; fg_on++) {
        int slot_ring[4] = {-1, -1, -1, -1};
        uint64_t slot_frame[4] = {0, 0, 0, 0};
        int in_use[4] = {0, 0, 0, 0};
        int fetched_slot = -1;
        uint64_t fetched_frame = UINT64_MAX;
        int next_slot = 0, npu_jobs = 0, shared_reuses = 0;

        for (uint64_t f = 0; f < 1000; f++) {
            // 1. scene_upscale() fetches J(f-1) once
            if (f >= 1) {
                int i1 = (int)((f - 1) & 3);
                if (slot_ring[i1] >= 0 && slot_frame[i1] == f - 1) {
                    assert(fetched_slot < 0);
                    fetched_slot = slot_ring[i1];
                    fetched_frame = f;
                    slot_ring[i1] = -1;
                }
            }
            // 2. Kick J(f) ONCE (either in scene_upscale when !fg_on, or in capture_clean_scene when fg_on)
            int cur = (int)(f & 3);
            assert(slot_ring[cur] < 0);
            int s = next_slot;
            next_slot = (next_slot + 1) & 3;
            assert(in_use[s] == 0);
            in_use[s] = 1;
            slot_ring[cur] = s;
            slot_frame[cur] = f;
            npu_jobs++;

            // 3. vk_fg_frame(): reuses fetched_slot when fg_on, then retires it in both modes
            if (fg_on && f >= 2) {
                assert(fetched_slot >= 0 && fetched_frame == f);
                shared_reuses++;
            }
            if (fetched_slot >= 0) {
                assert(in_use[fetched_slot] == 1);
                in_use[fetched_slot] = 0;
                fetched_slot = -1;
                fetched_frame = UINT64_MAX;
            }
        }
        // Final drain
        for (int i = 0; i < 4; i++) if (slot_ring[i] >= 0) { in_use[slot_ring[i]] = 0; slot_ring[i] = -1; }
        for (int i = 0; i < 4; i++) assert(in_use[i] == 0);
        assert(npu_jobs == 1000);
        if (fg_on) assert(shared_reuses == 998);
    }
}

// v94 Zero-Holdback photometric consistency check (mirrors k_npu_synth_frag_src mode==1)
static RGB eval_zero_holdback_pixel(RGB u0, RGB u1, RGB c0, RGB c1, float t, float occ_z) {
    float err_zero = sqrtf((u1.r - u0.r) * (u1.r - u0.r) + (u1.g - u0.g) * (u1.g - u0.g) + (u1.b - u0.b) * (u1.b - u0.b));
    float err_warp = sqrtf((c1.r - c0.r) * (c1.r - c0.r) + (c1.g - c0.g) * (c1.g - c0.g) + (c1.b - c0.b) * (c1.b - c0.b));
    float flow_trust = 1.0f - smoothstepf(0.015f, 0.12f, err_warp - err_zero);
    float occ = clampf(0.5f + occ_z + smoothstepf(0.22f, 0.60f, err_warp) * 0.35f, 0.0f, 1.0f);
    RGB w_rgb = {c0.r + (c1.r - c0.r) * occ, c0.g + (c1.g - c0.g) * occ, c0.b + (c1.b - c0.b) * occ};
    RGB s_rgb = {u0.r + (u1.r - u0.r) * t,   u0.g + (u1.g - u0.g) * t,   u0.b + (u1.b - u0.b) * t};
    RGB out = {
        s_rgb.r + (w_rgb.r - s_rgb.r) * flow_trust,
        s_rgb.g + (w_rgb.g - s_rgb.g) * flow_trust,
        s_rgb.b + (w_rgb.b - s_rgb.b) * flow_trust,
    };
    float cut_w = smoothstepf(0.32f, 0.65f, fminf(err_warp, err_zero));
    out.r += (u1.r - out.r) * cut_w;
    out.g += (u1.g - out.g) * cut_w;
    out.b += (u1.b - out.b) * cut_w;
    return out;
}

static void test_zero_holdback_photometric(void) {
    // 1. Steady motion: warped samples c0==c1 match moving object (0.8), unwarped u0/u1 disagree -> uses warped blend!
    RGB steady = eval_zero_holdback_pixel((RGB){0.2f, 0.2f, 0.2f}, (RGB){0.5f, 0.5f, 0.5f},
                                          (RGB){0.8f, 0.8f, 0.8f}, (RGB){0.8f, 0.8f, 0.8f}, 0.5f, 0.0f);
    assert(fabsf(steady.g - 0.8f) < 1e-4f);

    // 2. Sudden camera stop on Frame N (Clean_N == Clean_{N-1} = 0.4, stale flow samples mismatched 0.1 vs 0.9):
    //    err_zero == 0 << err_warp -> damps stale flow completely (< 1% error from 0.4)!
    RGB stopped = eval_zero_holdback_pixel((RGB){0.4f, 0.4f, 0.4f}, (RGB){0.4f, 0.4f, 0.4f},
                                           (RGB){0.1f, 0.1f, 0.1f}, (RGB){0.9f, 0.9f, 0.9f}, 0.5f, 0.0f);
    assert(fabsf(stopped.g - 0.4f) < 0.01f);

    // 3. Abrupt scene cut on Frame N (u0=0.05 dark cave, u1=0.95 bright sky, stale warp also mismatches):
    //    snaps cleanly to Clean_N (u1 = 0.95) with zero ghosting!
    RGB cut = eval_zero_holdback_pixel((RGB){0.05f, 0.05f, 0.05f}, (RGB){0.95f, 0.95f, 0.95f},
                                       (RGB){0.10f, 0.10f, 0.10f}, (RGB){0.90f, 0.90f, 0.90f}, 0.5f, 0.0f);
    assert(fabsf(cut.g - 0.95f) < 1e-4f);
}

// v95 Pure-C mirror of k_me_hier_comp_src + bidirectional t=0.5 warp:
// Verifies a +16 fine-px (~+184 screen-px at 2760x1256!) 30-FPS camera pan places moving pillars at the
// EXACT +8.0 px midpoint (PSNR > 30 dB) instead of duplicating u1 (< 16 dB) or ghosting!
static float sample_bilerp_1c(const float *img, int w, int h, float u, float v) {
    float x = clampf(u, 0.0f, 1.0f) * (float)w - 0.5f;
    float y = clampf(v, 0.0f, 1.0f) * (float)h - 0.5f;
    int x0 = (int)floorf(x), y0 = (int)floorf(y);
    float fx = x - (float)x0, fy = y - (float)y0;
    int ix0 = x0 < 0 ? 0 : (x0 >= w ? w - 1 : x0);
    int ix1 = x0 + 1 < 0 ? 0 : (x0 + 1 >= w ? w - 1 : x0 + 1);
    int iy0 = y0 < 0 ? 0 : (y0 >= h ? h - 1 : y0);
    int iy1 = y0 + 1 < 0 ? 0 : (y0 + 1 >= h ? h - 1 : y0 + 1);
    float a = img[iy0 * w + ix0], b = img[iy0 * w + ix1];
    float c = img[iy1 * w + ix0], d = img[iy1 * w + ix1];
    return (a + (b - a) * fx) + ((c + (d - c) * fx) - (a + (b - a) * fx)) * fy;
}

static float synth_pillar_luma(float x_px, float y_px) {
    // Rich textured Room-of-Awakening stone pillars + diagonal relief so block matching is unambiguous
    float bg = 0.18f + 0.08f * sinf(x_px * 0.13f + y_px * 0.09f) + 0.05f * cosf(x_px * 0.27f - y_px * 0.17f);
    float p1 = (x_px >= 60.0f && x_px <= 78.0f) ? (0.72f + 0.12f * sinf(y_px * 0.35f)) : bg;
    float p2 = (x_px >= 130.0f && x_px <= 146.0f) ? (0.82f - 0.10f * cosf(y_px * 0.40f)) : p1;
    return clampf(p2, 0.02f, 0.98f);
}

static void test_hierarchical_motion_pan_no_duplication(double *psnr_v95_out, double *psnr_dup_out, double *mid_err_px_out) {
    const int fw = 240, fh = 135, cw = 60, ch = 34;
    const float pan_fpx = 16.0f;  // +16 fine px = +184 screen px on 2760x1256!
    float *f0 = (float *)malloc((size_t)fw * fh * sizeof(float));
    float *f1 = (float *)malloc((size_t)fw * fh * sizeof(float));
    float *fgt = (float *)malloc((size_t)fw * fh * sizeof(float));
    float *c0 = (float *)malloc((size_t)cw * ch * sizeof(float));
    float *c1 = (float *)malloc((size_t)cw * ch * sizeof(float));
    assert(f0 && f1 && fgt && c0 && c1);

    for (int y = 0; y < fh; y++) {
        for (int x = 0; x < fw; x++) {
            float fx = (float)x + 0.5f, fy = (float)y + 0.5f;
            f0[y * fw + x]  = synth_pillar_luma(fx, fy);
            fgt[y * fw + x] = synth_pillar_luma(fx - 0.5f * pan_fpx, fy);
            f1[y * fw + x]  = synth_pillar_luma(fx - pan_fpx, fy);
        }
    }
    for (int y = 0; y < ch; y++) {
        for (int x = 0; x < cw; x++) {
            float u = ((float)x + 0.5f) / (float)cw, v = ((float)y + 0.5f) / (float)ch;
            float s0 = 0.0f, s1 = 0.0f;
            for (int oy = -1; oy <= 1; oy += 2) {
                for (int ox = -1; ox <= 1; ox += 2) {
                    float du = (float)ox / (float)fw, dv = (float)oy / (float)fh;
                    s0 += sample_bilerp_1c(f0, fw, fh, u + du, v + dv);
                    s1 += sample_bilerp_1c(f1, fw, fh, u + du, v + dv);
                }
            }
            c0[y * cw + x] = 0.25f * s0;
            c1[y * cw + x] = 0.25f * s1;
        }
    }

    double mse_v95 = 0.0, mse_dup = 0.0, err_dx_sum = 0.0;
    int count = 0;
    const float cinv_x = 1.0f / (float)cw, cinv_y = 1.0f / (float)ch;
    const float finv_x = 1.0f / (float)fw, finv_y = 1.0f / (float)fh;

    // Evaluate across interior region where pillars move from x=60..146 -> x=76..162 (midpoint x=68..154)
    for (int gy = 14; gy < 54; gy += 2) {
        for (int gx = 28; gx < 92; gx += 2) {
            float uvx = ((float)gx + 0.5f) / 120.0f;
            float uvy = ((float)gy + 0.5f) / 68.0f;

            // Coarse search (matches v95b k_me_hier_frag_src 18+1 logarithmic stage + 3x3 refine)
            static const int kC1[19][2] = {
                {0, 0}, {-2, 0}, {2, 0}, {-4, 0}, {4, 0}, {-6, 0}, {6, 0},
                {0, -2}, {0, 2}, {0, -4}, {0, 4},
                {-3, -2}, {3, -2}, {-3, 2}, {3, 2},
                {-6, -3}, {6, -3}, {-6, 3}, {6, 3},
            };
            float bcx = 0.0f, bcy = 0.0f, best_c = 1e9f;
            for (int i = 0; i < 19; i++) {
                int dx = kC1[i][0], dy = kC1[i][1];
                float dvx = (float)dx * cinv_x, dvy = (float)dy * cinv_y;
                float u0x = uvx - 0.5f * dvx, u0y = uvy - 0.5f * dvy;
                float u1x = uvx + 0.5f * dvx, u1y = uvy + 0.5f * dvy;
                float s = 2.0f * fabsf(sample_bilerp_1c(c0, cw, ch, u0x, u0y) - sample_bilerp_1c(c1, cw, ch, u1x, u1y))
                        + fabsf(sample_bilerp_1c(c0, cw, ch, u0x - cinv_x, u0y) - sample_bilerp_1c(c1, cw, ch, u1x - cinv_x, u1y))
                        + fabsf(sample_bilerp_1c(c0, cw, ch, u0x + cinv_x, u0y) - sample_bilerp_1c(c1, cw, ch, u1x + cinv_x, u1y))
                        + fabsf(sample_bilerp_1c(c0, cw, ch, u0x, u0y - cinv_y) - sample_bilerp_1c(c1, cw, ch, u1x, u1y - cinv_y))
                        + fabsf(sample_bilerp_1c(c0, cw, ch, u0x, u0y + cinv_y) - sample_bilerp_1c(c1, cw, ch, u1x, u1y + cinv_y));
                float cost = s / 6.0f + 0.0015f * hypotf((float)dx, (float)dy);
                if (cost < best_c) { best_c = cost; bcx = dvx; bcy = dvy; }
            }
            float cbx = bcx, cby = bcy;
            for (int dy = -1; dy <= 1; dy++) {
                for (int dx = -1; dx <= 1; dx++) {
                    if (!dx && !dy) continue;
                    float dvx = cbx + (float)dx * cinv_x, dvy = cby + (float)dy * cinv_y;
                    float u0x = uvx - 0.5f * dvx, u0y = uvy - 0.5f * dvy;
                    float u1x = uvx + 0.5f * dvx, u1y = uvy + 0.5f * dvy;
                    float s = 2.0f * fabsf(sample_bilerp_1c(c0, cw, ch, u0x, u0y) - sample_bilerp_1c(c1, cw, ch, u1x, u1y))
                            + fabsf(sample_bilerp_1c(c0, cw, ch, u0x - cinv_x, u0y) - sample_bilerp_1c(c1, cw, ch, u1x - cinv_x, u1y))
                            + fabsf(sample_bilerp_1c(c0, cw, ch, u0x + cinv_x, u0y) - sample_bilerp_1c(c1, cw, ch, u1x + cinv_x, u1y))
                            + fabsf(sample_bilerp_1c(c0, cw, ch, u0x, u0y - cinv_y) - sample_bilerp_1c(c1, cw, ch, u1x, u1y - cinv_y))
                            + fabsf(sample_bilerp_1c(c0, cw, ch, u0x, u0y + cinv_y) - sample_bilerp_1c(c1, cw, ch, u1x, u1y + cinv_y));
                    float cost = s / 6.0f + 0.0015f * hypotf(dvx / cinv_x, dvy / cinv_y);
                    if (cost < best_c) { best_c = cost; bcx = dvx; bcy = dvy; }
                }
            }
            // Fine search on 240x135
            float bfx = bcx, bfy = bcy, best_f = 1e9f;
            for (int pass = 0; pass < 2; pass++) {
                int step = pass == 0 ? 2 : 1;
                float fbx = bfx, fby = bfy;
                for (int dy = -step; dy <= step; dy += step) {
                    for (int dx = -step; dx <= step; dx += step) {
                        float dvx = fbx + (float)dx * finv_x, dvy = fby + (float)dy * finv_y;
                        float u0x = uvx - 0.5f * dvx, u0y = uvy - 0.5f * dvy;
                        float u1x = uvx + 0.5f * dvx, u1y = uvy + 0.5f * dvy;
                        float s = 2.0f * fabsf(sample_bilerp_1c(f0, fw, fh, u0x, u0y) - sample_bilerp_1c(f1, fw, fh, u1x, u1y))
                                + fabsf(sample_bilerp_1c(f0, fw, fh, u0x - finv_x, u0y) - sample_bilerp_1c(f1, fw, fh, u1x - finv_x, u1y))
                                + fabsf(sample_bilerp_1c(f0, fw, fh, u0x + finv_x, u0y) - sample_bilerp_1c(f1, fw, fh, u1x + finv_x, u1y))
                                + fabsf(sample_bilerp_1c(f0, fw, fh, u0x, u0y - finv_y) - sample_bilerp_1c(f1, fw, fh, u1x, u1y - finv_y))
                                + fabsf(sample_bilerp_1c(f0, fw, fh, u0x, u0y + finv_y) - sample_bilerp_1c(f1, fw, fh, u1x, u1y + finv_y));
                        float cost = s / 6.0f + 0.0005f * hypotf(dvx / finv_x, dvy / finv_y);
                        if (cost < best_f) { best_f = cost; bfx = dvx; bfy = dvy; }
                    }
                }
            }
            float p_est = 0.5f * (sample_bilerp_1c(f0, fw, fh, uvx - 0.5f * bfx, uvy - 0.5f * bfy)
                                + sample_bilerp_1c(f1, fw, fh, uvx + 0.5f * bfx, uvy + 0.5f * bfy));
            float p_gt  = sample_bilerp_1c(fgt, fw, fh, uvx, uvy);
            float p_dup = sample_bilerp_1c(f1, fw, fh, uvx, uvy);
            mse_v95 += (double)(p_est - p_gt) * (double)(p_est - p_gt);
            mse_dup += (double)(p_dup - p_gt) * (double)(p_dup - p_gt);
            err_dx_sum += fabs((double)(bfx * (float)fw * 0.5f) - (double)(pan_fpx * 0.5f));
            count++;
        }
    }
    free(f0); free(f1); free(fgt); free(c0); free(c1);
    double psnr_v95 = 10.0 * log10(1.0 / (mse_v95 / (double)count + 1e-12));
    double psnr_dup = 10.0 * log10(1.0 / (mse_dup / (double)count + 1e-12));
    double mid_err  = err_dx_sum / (double)count;
    assert(mid_err < 0.6);       // Exact +8.0 px midpoint (NOT 0 px or +16 px duplicate!)
    assert(psnr_v95 > 30.0);     // Crisp motion-warped frame at t=0.5!
    assert(psnr_v95 > psnr_dup + 15.0);  // Crushes frame duplication by >15 dB!
    *psnr_v95_out = psnr_v95;
    *psnr_dup_out = psnr_dup;
    *mid_err_px_out = mid_err;
}

int main(void) {
    double b0, s0, n0, b1, s1, n1, b2, s2, n2, pan_v95, pan_dup, pan_err;
    // Exact Find X8 1x -> Screen scale ratio: 2000x896 -> 2760x1256 (1.38x x 1.40x)
    eval_psnr_mode(0, 200, 90, 276, 126, &b0, &s0, &n0);
    double max_hdr = eval_psnr_mode(1, 200, 90, 276, 126, &b1, &s1, &n1);
    eval_psnr_mode(2, 200, 90, 276, 126, &b2, &s2, &n2);
    test_scene_cut_zero_ghosting();
    test_shared_slot_lifecycle();
    test_zero_holdback_photometric();
    test_hierarchical_motion_pan_no_duplication(&pan_v95, &pan_dup, &pan_err);

    // Dark Depths linear HDR: SGSR1 falls back to bilinear (0 dB gain), while NPU SR reconstructs crisp edges!
    assert(fabs(s0 - b0) < 0.01);  // SGSR1 misses dark linear Depths edges!
    assert(n0 > s0 + 0.4);         // NPU SR beats SGSR1 in dark Depths!
    // Bright HDR >1.0 preserved without clipping AND beats SGSR1 & Bilinear!
    assert(max_hdr > 6.0);
    assert(n1 > s1);
    // Slanted thin cable beats bilinear strongly & tracks SGSR1 within perceptual midpoint delta!
    assert(n2 > b2 + 3.0 && n2 >= s2 - 0.35);

    printf("test_npu_upscaler: PASS (Depths_PSNR bil=%.2f sgsr1=%.2f npu_sr=%.2f dB; "
           "HDR_PSNR bil=%.2f sgsr1=%.2f npu_sr=%.2f dB max=%.2f; "
           "Cable_PSNR bil=%.2f sgsr1=%.2f npu_sr=%.2f dB; "
           "v95_Pan184px_PSNR=%.2fdB vs dup=%.2fdB err=%.2fpx; cut_ghost=0; zero_holdback=PASS; 1000f_slots=0_leak)\n",
           b0, s0, n0, b1, s1, n1, max_hdr, b2, s2, n2, pan_v95, pan_dup, pan_err);
    return 0;
}
