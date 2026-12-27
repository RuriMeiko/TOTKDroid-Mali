#pragma once
// Pure policy helpers for scaled sub-resolution bilateral upsample constant-buffer patching
// (up_fix in runtime/nvn/vulkan/exec.c).
// Kept dependency-free so host ASan/UBSan unit tests (tools/test_upsample_fix.c) verify the exact
// production logic without Vulkan or Android headers, and kept outside mw_translator_id.cmake so
// updating this policy never invalidates existing .smeta / SPIR-V / AOT shader caches.
#include <ctype.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    uint32_t gw, gh;
    float sx, sy;
    uint32_t tw, th, aw, ah;
} UpFixParams;

// Extracts a bitmask of ALL texture slots `t<slot>` used by `textureGather(t<slot>...` in a
// translated GLSL fragment shader (up to 64 slots). If `ntex > 0`, slots >= ntex are ignored.
static inline uint64_t up_gather_mask_from_glsl(const char *glsl, int ntex) {
    if (!glsl) return 0;
    uint64_t mask = 0;
    static const char needle[] = "textureGather(t";
    const size_t nlen = sizeof(needle) - 1;
    const char *p = glsl;
    while ((p = strstr(p, needle)) != NULL) {
        p += nlen;
        if (!isdigit((unsigned char)*p)) continue;
        unsigned long slot = 0;
        while (isdigit((unsigned char)*p)) {
            if (slot < 1000ul) slot = slot * 10ul + (unsigned long)(*p - '0');
            p++;
        }
        if (isalnum((unsigned char)*p) || *p == '_') continue;
        if (slot < 64ul && (ntex <= 0 || (int)slot < ntex)) mask |= 1ull << slot;
    }
    return mask;
}

// Extracts a bitmask of ALL fragment texture slots (set = 1, binding = 32 + slot, 0 <= slot < 64)
// referenced by OpImageGather / OpImageDrefGather / OpImageSparseGather / OpImageSparseDrefGather
// in a SPIR-V module. Works on warm .smeta / AOT SPIR-V binaries without GLSL source or re-translation.
static inline uint64_t up_gather_mask_from_spirv(const uint32_t *spv, size_t nwords) {
    if (!spv || nwords < 5 || spv[0] != 0x07230203u) return 0;
    uint32_t bound = spv[3];
    if (bound == 0 || bound > (1u << 20)) return 0;

    enum { UP_SPV_STACK = 4096 };
    uint8_t stack_dset[UP_SPV_STACK];
    int16_t stack_bind[UP_SPV_STACK];
    int8_t stack_slot[UP_SPV_STACK];
    uint8_t *dset = stack_dset;
    int16_t *bind = stack_bind;
    int8_t *slot = stack_slot;
    bool heap = bound > UP_SPV_STACK;
    if (heap) {
        dset = (uint8_t *)malloc((size_t)bound * sizeof(*dset));
        bind = (int16_t *)malloc((size_t)bound * sizeof(*bind));
        slot = (int8_t *)malloc((size_t)bound * sizeof(*slot));
        if (!dset || !bind || !slot) {
            free(dset);
            free(bind);
            free(slot);
            return 0;
        }
    }
    memset(dset, 0xFF, (size_t)bound * sizeof(*dset));
    memset(bind, 0xFF, (size_t)bound * sizeof(*bind));
    memset(slot, 0xFF, (size_t)bound * sizeof(*slot));

    uint64_t mask = 0;
    size_t pos = 5;
    while (pos < nwords) {
        uint32_t w = spv[pos];
        uint32_t op = w & 0xFFFFu;
        uint32_t wc = w >> 16;
        if (wc == 0 || pos + wc > nwords) break;

        if (op == 71u && wc >= 4u) {  // OpDecorate target decoration literal
            uint32_t id = spv[pos + 1];
            uint32_t dec = spv[pos + 2];
            uint32_t val = spv[pos + 3];
            if (id < bound) {
                if (dec == 34u) dset[id] = val <= 254u ? (uint8_t)val : 254u;          // DescriptorSet
                else if (dec == 33u) bind[id] = val <= 32767u ? (int16_t)val : -1;     // Binding
                if (dset[id] == 1u && bind[id] >= 32 && bind[id] < 96) {
                    slot[id] = (int8_t)(bind[id] - 32);
                }
            }
        } else if ((op == 61u || op == 83u || op == 100u) && wc >= 4u) {
            // OpLoad (61), OpCopyObject (83), OpImage (100): res = spv[pos+2], src = spv[pos+3]
            uint32_t res = spv[pos + 2];
            uint32_t src = spv[pos + 3];
            if (res < bound && src < bound && slot[src] >= 0) slot[res] = slot[src];
        } else if (op == 86u && wc >= 5u) {
            // OpSampledImage (86): res = spv[pos+2], image = spv[pos+3], sampler = spv[pos+4]
            uint32_t res = spv[pos + 2];
            uint32_t img = spv[pos + 3];
            uint32_t smp = spv[pos + 4];
            if (res < bound) {
                int8_t s = (img < bound && slot[img] >= 0) ? slot[img]
                         : (smp < bound && slot[smp] >= 0) ? slot[smp] : (int8_t)-1;
                if (s >= 0) slot[res] = s;
            }
        } else if ((op == 96u || op == 97u || op == 308u || op == 309u) && wc >= 4u) {
            // OpImageGather (96), OpImageDrefGather (97), OpImageSparseGather (308), OpImageSparseDrefGather (309)
            uint32_t sampled = spv[pos + 3];
            if (sampled < bound && slot[sampled] >= 0) mask |= 1ull << (uint32_t)slot[sampled];
        }
        pos += wc;
    }

    if (heap) {
        free(dset);
        free(bind);
        free(slot);
    }
    return mask;
}

// Returns true iff a gathered texture at guest dimensions (tw, th) and scale (tsx, tsy) is a
// genuine sub-resolution scaled input for render target (rt0w, rt0h) at scale (pass_sx, pass_sy).
// Rejects same-size and downsample gathers (tw >= rt0w || th >= rt0h) so full-res post-process
// and cutscene shaders are never double-scaled.
static inline bool up_gather_slot_eligible(
    float tsx, float tsy, float pass_sx, float pass_sy,
    uint32_t tw, uint32_t th, uint32_t rt0w, uint32_t rt0h) {
    return tw > 0u && th > 0u && rt0w > 0u && rt0h > 0u &&
           tw < rt0w && th < rt0h &&
           pass_sx > 0.0f && pass_sy > 0.0f &&
           fabsf(tsx - pass_sx) < 0.01f * pass_sx &&
           fabsf(tsy - pass_sy) < 0.01f * pass_sy;
}

// Picks the best sub-resolution gathered texture slot from `gmask`.
// When a shader gathers both full-res depth (e.g. t1 1600x896) and half-res depth (e.g. t2 800x448),
// skips the same-size/larger slots and selects the largest eligible sub-resolution slot (tie-broken
// by lowest slot index). Only reads tex_sc_xy[2*s..2*s+1], tex_w[s], tex_h[s] for bits set in `gmask` < fntex.
static inline int up_pick_gather_slot(
    uint64_t gmask, int fntex,
    uint32_t rt0w, uint32_t rt0h,
    float pass_sx, float pass_sy,
    const float *tex_sc_xy,
    const uint32_t *tex_w,
    const uint32_t *tex_h) {
    if (!gmask || fntex <= 0 || !tex_sc_xy || !tex_w || !tex_h) return -1;
    int best = -1;
    uint64_t best_area = 0;
    for (uint64_t m = gmask; m; m &= m - 1ull) {
        int s = __builtin_ctzll(m);
        if (s >= fntex) break;
        if (!up_gather_slot_eligible(tex_sc_xy[2 * s], tex_sc_xy[2 * s + 1], pass_sx, pass_sy,
                                     tex_w[s], tex_h[s], rt0w, rt0h))
            continue;
        uint64_t area = (uint64_t)tex_w[s] * (uint64_t)tex_h[s];
        if (area > best_area) {
            best_area = area;
            best = s;
        }
    }
    return best;
}

// Returns true iff a 16-byte-aligned vec4 (w, h, 1/w, 1/h) matches (gw, gh) * 2^k for k in [-2..2].
static inline bool up_grid_row_matches(const float *row, uint32_t gw, uint32_t gh) {
    if (!row || !gw || !gh) return false;
    float w = row[0], h = row[1];
    if (!(w >= 16.0f && h >= 16.0f) ||
        fabsf(w * row[2] - 1.0f) > 1e-5f ||
        fabsf(h * row[3] - 1.0f) > 1e-5f)
        return false;
    for (int k = -2; k <= 2; k++) {
        float f = k < 0 ? 1.0f / (float)(1 << -k) : (float)(1 << k);
        if (w == (float)gw * f && h == (float)gh * f) return true;
    }
    return false;
}

// Patches vertex constant-buffer vec4 texel grids matching (u->gw, u->gh) * 2^k.
// Copies `src` into `dst` lazily on first match. Returns true if at least one row was patched.
static inline bool up_patch_vs_cbuf(
    const float *src, float *dst, uint64_t nw,
    const UpFixParams *u,
    uint32_t *n_grid_out, uint64_t *first_row_out) {
    if (n_grid_out) *n_grid_out = 0;
    if (first_row_out) *first_row_out = 0;
    if (!src || !dst || !u || !(u->sx > 0.0f && u->sy > 0.0f) || !u->gw || !u->gh) return false;
    bool found = false;
    uint32_t ngrid = 0;
    uint64_t frow = 0;
    for (uint64_t i = 0; i + 3 < nw; i += 4) {
        if (!up_grid_row_matches(&src[i], u->gw, u->gh)) continue;
        if (!found) {
            memcpy(dst, src, (size_t)(nw * sizeof(float)));
            frow = i / 4;
            found = true;
        }
        dst[i]     = src[i] * u->sx;
        dst[i + 1] = src[i + 1] * u->sy;
        dst[i + 2] = src[i + 2] / u->sx;
        dst[i + 3] = src[i + 3] / u->sy;
        ngrid++;
    }
    if (n_grid_out) *n_grid_out = ngrid;
    if (first_row_out) *first_row_out = frow;
    return found;
}

// TOTK 1.4.3's deferred lighting shaders that bring half-size buffers back by nearest depth, by fragment shader hash (the
// code's, exec.c g_cur_fs_hash). Each reads cb4[18] = (w, h, 1/w, 1/h) of its target only as a texel step: .zw times a -1 / 0
// / 1 offset, or times v2 (the vertex stage's position in the texel grid, which up_patch_vs_cbuf scales) - never times
// gl_FragCoord (checked in the GLSL of all 19). The clouds (0e8354c24be3f956) aren't here: they read only cb3[38].zw, the
// gathered texture's texel size, which the vec2 rule below already covers.
static inline bool up_frag_grid_shader(uint64_t fs_hash) {
    static const uint64_t list[] = {
        0xf22828104512b59aull, 0x70586f818c71a3faull, 0x0685d1c554a90936ull, 0xccd909d10be0ffa5ull, 0xc4eea0f30814163dull,
        0x54a5255cdbe96206ull, 0x321fa39d58ff156eull, 0x275e821b13b0d814ull, 0x71c7ef99e317a9bdull, 0x7bf74eff0a7d4935ull,
        0x2178807956b82cf1ull, 0x7f6c09fa5e64a19bull, 0xe3726562d6267f37ull, 0x41e26c95606e5dcbull, 0x730a9d705e47b56full,
        0xfe5271974c9c07d2ull, 0x532c7c6d5353bb90ull, 0x4aaf92234cacc933ull, 0xfe2af74db736e61bull,
    };
    for (unsigned i = 0; i < sizeof list / sizeof *list; i++)
        if (list[i] == fs_hash) return true;
    return false;
}

// Patches fragment constant-buffer upsample steps:
//  1) 16-byte-aligned vec4(w, h, 1/w, 1/h) screen/half-res grids matching (u->gw, u->gh) * 2^k
//     (e.g. TOTK deferred lighting cb4[18] = (1600, 896, 1/1600, 1/896)).
//  2) Standalone 8-byte-aligned vec2(1/u->tw, 1/u->th) texel steps ONLY on rows that did NOT match (1),
//     preventing any double-patching when a vec4 row's .zw happens to equal (1/tw, 1/th).
// (1) only with `grid` (up_frag_grid_shader): many shaders share the screen-size row, and one doing
// uv = gl_FragCoord * row.zw is right without it (translate.c divides gl_FragCoord by the scale). Without it, (2) alone.
static inline bool up_patch_fs_cbuf(
    const float *src, float *dst, uint64_t nw,
    const UpFixParams *u, bool grid,
    uint32_t *n_grid_out, uint32_t *n_pair_out,
    uint64_t *first_grid_row_out, uint64_t *first_pair_word_out) {
    if (n_grid_out) *n_grid_out = 0;
    if (n_pair_out) *n_pair_out = 0;
    if (first_grid_row_out) *first_grid_row_out = 0;
    if (first_pair_word_out) *first_pair_word_out = 0;
    if (!src || !dst || !u || !u->tw || !u->th || !u->aw || !u->ah ||
        (u->tw == u->aw && u->th == u->ah) || !(u->sx > 0.0f && u->sy > 0.0f))
        return false;

    const float tx = 1.0f / (float)u->tw, ty = 1.0f / (float)u->th;
    const float ax = 1.0f / (float)u->aw, ay = 1.0f / (float)u->ah;
    bool found = false;
    uint32_t ngrid = 0, npair = 0;
    uint64_t frow = 0, fword = 0;

    for (uint64_t i = 0; i + 3 < nw; i += 4) {
        if (grid && u->gw && u->gh && up_grid_row_matches(&src[i], u->gw, u->gh)) {
            if (!found) {
                memcpy(dst, src, (size_t)(nw * sizeof(float)));
                found = true;
            }
            if (ngrid == 0) frow = i / 4;
            dst[i]     = src[i] * u->sx;
            dst[i + 1] = src[i + 1] * u->sy;
            dst[i + 2] = src[i + 2] / u->sx;
            dst[i + 3] = src[i + 3] / u->sy;
            ngrid++;
            continue;  // Never also patch .xy/.zw as a standalone vec2
        }
        for (uint64_t j = i; j <= i + 2; j += 2) {
            if (fabsf(src[j] - tx) > tx * 1e-5f || fabsf(src[j + 1] - ty) > ty * 1e-5f) continue;
            if (!found) {
                memcpy(dst, src, (size_t)(nw * sizeof(float)));
                found = true;
            }
            if (npair == 0) fword = j;
            dst[j] = ax;
            dst[j + 1] = ay;
            npair++;
        }
    }
    uint64_t tail = nw & ~3ull;
    if (tail + 1 < nw && fabsf(src[tail] - tx) <= tx * 1e-5f && fabsf(src[tail + 1] - ty) <= ty * 1e-5f) {
        if (!found) {
            memcpy(dst, src, (size_t)(nw * sizeof(float)));
            found = true;
        }
        if (npair == 0) fword = tail;
        dst[tail] = ax;
        dst[tail + 1] = ay;
        npair++;
    }

    if (n_grid_out) *n_grid_out = ngrid;
    if (n_pair_out) *n_pair_out = npair;
    if (first_grid_row_out) *first_grid_row_out = frow;
    if (first_pair_word_out) *first_pair_word_out = fword;
    return found;
}
