// Host regression test for v102 multi-gather & vec4 fragment upsample patching
// (runtime/nvn/vulkan/upsample_policy.h).
// Compile & run:
//   cc -std=c11 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined -Iruntime tools/test_upsample_fix.c -lm -o /tmp/test_upsample_fix && /tmp/test_upsample_fix
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "nvn/vulkan/upsample_policy.h"

static int g_checks = 0;

#define CHECK(cond)                                                            \
    do {                                                                       \
        g_checks++;                                                            \
        if (!(cond)) {                                                         \
            fprintf(stderr, "FAIL at %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            return 1;                                                          \
        }                                                                      \
    } while (0)

#define CHECK_NEAR(a, b, tol)                                                                             \
    do {                                                                                                  \
        g_checks++;                                                                                       \
        float a_ = (a), b_ = (b), tol_ = (tol);                                                           \
        if (!(fabsf(a_ - b_) <= tol_)) {                                                                  \
            fprintf(stderr, "FAIL at %s:%d: |%g - %g| > %g\n", __FILE__, __LINE__, a_, b_, tol_);         \
            return 1;                                                                                     \
        }                                                                                                 \
    } while (0)

static int test_glsl_gather_mask(void) {
    CHECK(up_gather_mask_from_glsl(NULL, 16) == 0ull);
    CHECK(up_gather_mask_from_glsl("void main() {}", 16) == 0ull);

    // TOTK 2486b4a00_fs (pass_095 deferred lighting): gathers full-res t1, half-res t2, mask t3
    const char *fs_2486b4a00 =
        "vec4 a = textureGather(t1, uv);\n"
        "vec4 b = textureGather(t2, uv);\n"
        "vec4 c = textureGather(t3, uv, 0);\n"
        "vec4 d = textureGather(t1, uv2);\n";
    CHECK(up_gather_mask_from_glsl(fs_2486b4a00, 6) == ((1ull << 1) | (1ull << 2) | (1ull << 3)));

    // TOTK 2486c1300_fs (half-res lighting): gathers t0 (800x448) and t2 (400x224)
    const char *fs_2486c1300 =
        "vec4 a = textureGather(t0, uv);\n"
        "vec4 b = textureGather(t2, uv);\n";
    CHECK(up_gather_mask_from_glsl(fs_2486c1300, 7) == ((1ull << 0) | (1ull << 2)));

    // TOTK 24240ee00_fs (clouds upsample): gathers t1 only
    CHECK(up_gather_mask_from_glsl("vec4 t = textureGather(t1, uv);", 3) == (1ull << 1));

    // Boundary & malformed names
    CHECK(up_gather_mask_from_glsl("textureGather(t63, uv)", 64) == (1ull << 63));
    CHECK(up_gather_mask_from_glsl("textureGather(t64, uv)", 128) == 0ull);
    CHECK(up_gather_mask_from_glsl("textureGather(t5, uv)", 4) == 0ull);
    CHECK(up_gather_mask_from_glsl("textureGather(t1x, uv) textureGather(t_2, uv)", 16) == 0ull);
    return 0;
}

static uint32_t spv_op(uint16_t op, uint16_t wc) {
    return ((uint32_t)wc << 16) | (uint32_t)op;
}

static int test_spirv_gather_mask(void) {
    // Valid multi-gather SPIR-V mimicking 2486b4a00_fs:
    //   var id=10: set=1, binding=33 (slot 1) -> OpLoad id=20 -> OpImageGather
    //   var id=11: binding=34 BEFORE set=1 (slot 2) -> OpLoad id=21 -> OpCopyObject id=22 -> OpImageDrefGather
    //   var id=12: set=1, binding=35 (slot 3) -> OpLoad id=23 -> OpSampledImage id=24 -> OpImageSparseGather
    //   var id=13: set=0, binding=36 (wrong set -> ignored) -> OpLoad id=25 -> OpImageGather
    //   var id=14: set=1, binding=18 (UBO binding < 32 -> ignored) -> OpLoad id=26 -> OpImageGather
    //   var id=15: set=1, binding=95 (slot 63) -> OpLoad id=27 -> OpImageSparseDrefGather
    const uint32_t spv[] = {
        0x07230203u, 0x00010500u, 0u, 32u, 0u,  // Header (bound = 32)
        spv_op(71, 4), 10u, 34u, 1u,            // OpDecorate %10 DescriptorSet 1
        spv_op(71, 4), 10u, 33u, 33u,           // OpDecorate %10 Binding 33 -> slot 1
        spv_op(71, 4), 11u, 33u, 34u,           // OpDecorate %11 Binding 34 (before DescriptorSet!)
        spv_op(71, 4), 11u, 34u, 1u,            // OpDecorate %11 DescriptorSet 1 -> slot 2
        spv_op(71, 4), 12u, 34u, 1u,            // OpDecorate %12 DescriptorSet 1
        spv_op(71, 4), 12u, 33u, 35u,           // OpDecorate %12 Binding 35 -> slot 3
        spv_op(71, 4), 13u, 34u, 0u,            // OpDecorate %13 DescriptorSet 0 (VS -> ignored)
        spv_op(71, 4), 13u, 33u, 36u,           // OpDecorate %13 Binding 36
        spv_op(71, 4), 14u, 34u, 1u,            // OpDecorate %14 DescriptorSet 1
        spv_op(71, 4), 14u, 33u, 18u,           // OpDecorate %14 Binding 18 (not texture -> ignored)
        spv_op(71, 4), 15u, 34u, 1u,            // OpDecorate %15 DescriptorSet 1
        spv_op(71, 4), 15u, 33u, 95u,           // OpDecorate %15 Binding 95 -> slot 63
        spv_op(61, 4), 1u, 20u, 10u,            // %20 = OpLoad %10
        spv_op(96, 6), 2u, 30u, 20u, 3u, 4u,    // OpImageGather %20
        spv_op(61, 4), 1u, 21u, 11u,            // %21 = OpLoad %11
        spv_op(83, 4), 1u, 22u, 21u,            // %22 = OpCopyObject %21
        spv_op(97, 6), 2u, 30u, 22u, 3u, 4u,    // OpImageDrefGather %22
        spv_op(61, 4), 1u, 23u, 12u,            // %23 = OpLoad %12
        spv_op(86, 5), 1u, 24u, 23u, 9u,        // %24 = OpSampledImage %23 %9
        spv_op(308, 6), 2u, 30u, 24u, 3u, 4u,   // OpImageSparseGather %24
        spv_op(61, 4), 1u, 25u, 13u,            // %25 = OpLoad %13 (set 0)
        spv_op(96, 6), 2u, 30u, 25u, 3u, 4u,    // OpImageGather %25 (ignored)
        spv_op(61, 4), 1u, 26u, 14u,            // %26 = OpLoad %14 (binding 18)
        spv_op(96, 6), 2u, 30u, 26u, 3u, 4u,    // OpImageGather %26 (ignored)
        spv_op(61, 4), 1u, 27u, 15u,            // %27 = OpLoad %15 (slot 63)
        spv_op(309, 6), 2u, 30u, 27u, 3u, 4u,   // OpImageSparseDrefGather %27
    };
    uint64_t expected = (1ull << 1) | (1ull << 2) | (1ull << 3) | (1ull << 63);
    CHECK(up_gather_mask_from_spirv(spv, sizeof(spv) / sizeof(spv[0])) == expected);

    // Heap fallback path (bound = 5000 > 4096)
    const uint32_t spv_heap[] = {
        0x07230203u, 0x00010500u, 0u, 5000u, 0u,
        spv_op(71, 4), 4500u, 34u, 1u,
        spv_op(71, 4), 4500u, 33u, 34u,         // slot 2
        spv_op(61, 4), 1u, 4501u, 4500u,
        spv_op(96, 6), 2u, 4502u, 4501u, 3u, 4u,
    };
    CHECK(up_gather_mask_from_spirv(spv_heap, sizeof(spv_heap) / sizeof(spv_heap[0])) == (1ull << 2));

    // Malformed / truncated / zero word-count / bad magic / excessive bound must safely return 0
    CHECK(up_gather_mask_from_spirv(NULL, 10) == 0ull);
    CHECK(up_gather_mask_from_spirv(spv, 4) == 0ull);
    const uint32_t bad_magic[] = {0x12345678u, 0u, 0u, 16u, 0u};
    CHECK(up_gather_mask_from_spirv(bad_magic, 5) == 0ull);
    const uint32_t zero_wc[] = {0x07230203u, 0u, 0u, 16u, 0u, 0u};
    CHECK(up_gather_mask_from_spirv(zero_wc, 6) == 0ull);
    const uint32_t trunc_op[] = {0x07230203u, 0u, 0u, 16u, 0u, spv_op(71, 10), 1u, 34u};
    CHECK(up_gather_mask_from_spirv(trunc_op, 8) == 0ull);
    const uint32_t huge_bound[] = {0x07230203u, 0u, 0u, (1u << 21), 0u};
    CHECK(up_gather_mask_from_spirv(huge_bound, 5) == 0ull);
    return 0;
}

static int test_pick_gather_slot(void) {
    float sc[8][2];
    uint32_t tw[8], th[8];
    memset(sc, 0, sizeof(sc));
    memset(tw, 0, sizeof(tw));
    memset(th, 0, sizeof(th));

    // Case 1: TOTK pass_095 (2486b4a00): RT 1600x896 @ 1.50x1.25
    // t1 = 1600x896 (full-res depth, MUST be skipped!), t2 = 800x448 (half-res depth), t3 = 800x448 (half-res mask)
    for (int i = 0; i < 6; i++) { sc[i][0] = 1.5f; sc[i][1] = 1.25f; }
    tw[1] = 1600; th[1] = 896;
    tw[2] = 800;  th[2] = 448;
    tw[3] = 800;  th[3] = 448;
    uint64_t m_b4a = (1ull << 1) | (1ull << 2) | (1ull << 3);
    CHECK(up_pick_gather_slot(m_b4a, 6, 1600, 896, 1.5f, 1.25f, &sc[0][0], tw, th) == 2);

    // Case 2: 1.0x @ 20:9 widescreen (2000x896 -> 1.25 x 1.00)
    for (int i = 0; i < 6; i++) { sc[i][0] = 1.25f; sc[i][1] = 1.0f; }
    CHECK(up_pick_gather_slot(m_b4a, 6, 1600, 896, 1.25f, 1.0f, &sc[0][0], tw, th) == 2);

    // Case 3: TOTK half-res lighting (2486c1300): RT 800x448 @ 1.50x1.25, t0 = 800x448, t2 = 400x224
    for (int i = 0; i < 6; i++) { sc[i][0] = 1.5f; sc[i][1] = 1.25f; }
    tw[0] = 800; th[0] = 448;
    tw[2] = 400; th[2] = 224;
    CHECK(up_pick_gather_slot((1ull << 0) | (1ull << 2), 7, 800, 448, 1.5f, 1.25f, &sc[0][0], tw, th) == 2);

    // Case 4: TOTK half-res lighting (2486bff00): RT 800x448 @ 1.50x1.25, t0 = 1600x896 (larger!), t1 = 400x224
    tw[0] = 1600; th[0] = 896;
    tw[1] = 400;  th[1] = 224;
    CHECK(up_pick_gather_slot((1ull << 0) | (1ull << 1), 7, 800, 448, 1.5f, 1.25f, &sc[0][0], tw, th) == 1);

    // Case 5: Prefers largest sub-resolution texture (800x448 over 400x224 for 1600x896 RT)
    tw[1] = 400; th[1] = 224;
    tw[2] = 800; th[2] = 448;
    CHECK(up_pick_gather_slot((1ull << 1) | (1ull << 2), 4, 1600, 896, 1.5f, 1.25f, &sc[0][0], tw, th) == 2);

    // Case 6: Same-size post-process / cutscene (242993f00): MUST return -1 (no ghosting!)
    tw[0] = 400; th[0] = 224;
    tw[1] = 400; th[1] = 224;
    CHECK(up_pick_gather_slot((1ull << 0) | (1ull << 1), 5, 400, 224, 1.5f, 1.25f, &sc[0][0], tw, th) == -1);

    // Case 7: Downsample (2486be100 / 24240c300): t0 = 1600x896 into RT 800x448 -> MUST return -1!
    tw[0] = 1600; th[0] = 896;
    CHECK(up_pick_gather_slot(1ull << 0, 7, 800, 448, 1.5f, 1.25f, &sc[0][0], tw, th) == -1);

    // Case 8: Unscaled texture (1.0x1.0) in a scaled pass -> MUST return -1!
    sc[2][0] = 1.0f; sc[2][1] = 1.0f;
    tw[2] = 800; th[2] = 448;
    CHECK(up_pick_gather_slot(1ull << 2, 4, 1600, 896, 1.5f, 1.25f, &sc[0][0], tw, th) == -1);
    return 0;
}

static int test_cbuf_patching(void) {
    // 1) TOTK 2486b4a00 cb4 at 1.20x 20:9 (1600x896 -> 2400x1120, 1.50x1.25)
    float src[128], dst[128];
    memset(src, 0, sizeof(src));
    memset(dst, 0, sizeof(dst));
    // cb4[18] = (1600, 896, 1/1600, 1/896)
    src[18 * 4 + 0] = 1600.0f;
    src[18 * 4 + 1] = 896.0f;
    src[18 * 4 + 2] = 1.0f / 1600.0f;
    src[18 * 4 + 3] = 1.0f / 896.0f;
    // cb4[19] = (1280, 720, 1/1280, 1/720) -> UI grid, MUST stay untouched!
    src[19 * 4 + 0] = 1280.0f;
    src[19 * 4 + 1] = 720.0f;
    src[19 * 4 + 2] = 1.0f / 1280.0f;
    src[19 * 4 + 3] = 1.0f / 720.0f;
    // cb4[20] = (16000, 800, 1/16000, 1/800) -> world grid, MUST stay untouched!
    src[20 * 4 + 0] = 16000.0f;
    src[20 * 4 + 1] = 800.0f;
    src[20 * 4 + 2] = 1.0f / 16000.0f;
    src[20 * 4 + 3] = 1.0f / 800.0f;

    UpFixParams u = {.gw = 1600, .gh = 896, .sx = 1.5f, .sy = 1.25f, .tw = 800, .th = 448, .aw = 1200, .ah = 560};
    uint32_t ng = 0, np = 0;
    uint64_t frow = 99, fword = 99;
    CHECK(up_patch_vs_cbuf(src, dst, 128, &u, &ng, &frow) == true);
    CHECK(ng == 1 && frow == 18);
    CHECK_NEAR(dst[18 * 4 + 0], 2400.0f, 1e-4f);
    CHECK_NEAR(dst[18 * 4 + 1], 1120.0f, 1e-4f);
    CHECK_NEAR(dst[18 * 4 + 2], 1.0f / 2400.0f, 1e-7f);
    CHECK_NEAR(dst[18 * 4 + 3], 1.0f / 1120.0f, 1e-7f);
    CHECK(dst[19 * 4 + 0] == 1280.0f && dst[19 * 4 + 1] == 720.0f);
    CHECK(dst[20 * 4 + 0] == 16000.0f && dst[20 * 4 + 1] == 800.0f);

    memset(dst, 0, sizeof(dst));
    CHECK(up_patch_fs_cbuf(src, dst, 128, &u, true, &ng, &np, &frow, &fword) == true);
    CHECK(ng == 1 && np == 0 && frow == 18);
    CHECK_NEAR(dst[18 * 4 + 0], 2400.0f, 1e-4f);
    CHECK_NEAR(dst[18 * 4 + 1], 1120.0f, 1e-4f);
    CHECK_NEAR(dst[18 * 4 + 2], 1.0f / 2400.0f, 1e-7f);
    CHECK_NEAR(dst[18 * 4 + 3], 1.0f / 1120.0f, 1e-7f);
    CHECK(dst[19 * 4 + 0] == 1280.0f && dst[19 * 4 + 2] == 1.0f / 1280.0f);
    CHECK(dst[20 * 4 + 0] == 16000.0f && dst[20 * 4 + 2] == 1.0f / 16000.0f);

    // 2) 1.0x @ 20:9 widescreen (sx = 1.25, sy = 1.0, tw=800->1000, th=448->448)
    UpFixParams u_w1x = {.gw = 1600, .gh = 896, .sx = 1.25f, .sy = 1.0f, .tw = 800, .th = 448, .aw = 1000, .ah = 448};
    memset(dst, 0, sizeof(dst));
    CHECK(up_patch_fs_cbuf(src, dst, 128, &u_w1x, true, &ng, &np, &frow, &fword) == true);
    CHECK(ng == 1 && np == 0 && frow == 18);
    CHECK_NEAR(dst[18 * 4 + 0], 2000.0f, 1e-4f);
    CHECK_NEAR(dst[18 * 4 + 1], 896.0f, 1e-4f);
    CHECK_NEAR(dst[18 * 4 + 2], 1.0f / 2000.0f, 1e-7f);
    CHECK_NEAR(dst[18 * 4 + 3], 1.0f / 896.0f, 1e-7f);

    // 3) Two grid rows in one buffer -> BOTH rows patched ONCE with ZERO double-patching!
    float clouds[160], cdst[160];
    memset(clouds, 0, sizeof(clouds));
    clouds[37 * 4 + 0] = 1600.0f; clouds[37 * 4 + 1] = 896.0f;
    clouds[37 * 4 + 2] = 1.0f / 1600.0f; clouds[37 * 4 + 3] = 1.0f / 896.0f;
    clouds[38 * 4 + 0] = 800.0f; clouds[38 * 4 + 1] = 448.0f;
    clouds[38 * 4 + 2] = 1.0f / 800.0f; clouds[38 * 4 + 3] = 1.0f / 448.0f;
    CHECK(up_patch_fs_cbuf(clouds, cdst, 160, &u, true, &ng, &np, &frow, &fword) == true);
    CHECK(ng == 2 && np == 0 && frow == 37);
    CHECK_NEAR(cdst[37 * 4 + 0], 2400.0f, 1e-4f);
    CHECK_NEAR(cdst[37 * 4 + 2], 1.0f / 2400.0f, 1e-7f);
    CHECK_NEAR(cdst[38 * 4 + 0], 1200.0f, 1e-4f);
    CHECK_NEAR(cdst[38 * 4 + 1], 560.0f, 1e-4f);
    CHECK_NEAR(cdst[38 * 4 + 2], 1.0f / 1200.0f, 1e-7f);
    CHECK_NEAR(cdst[38 * 4 + 3], 1.0f / 560.0f, 1e-7f);

    // 3b) A shader not on the list: its grid rows stay, the gathered texture's texel size (38.zw) is still patched
    CHECK(up_frag_grid_shader(0x71c7ef99e317a9bdull) && up_frag_grid_shader(0xfe2af74db736e61bull));
    CHECK(!up_frag_grid_shader(0x0e8354c24be3f956ull) && !up_frag_grid_shader(0) && !up_frag_grid_shader(0xbb380614074faba9ull));
    CHECK(up_patch_fs_cbuf(src, dst, 128, &u, false, &ng, &np, &frow, &fword) == false);
    CHECK(up_patch_fs_cbuf(clouds, cdst, 160, &u, false, &ng, &np, &frow, &fword) == true);
    CHECK(ng == 0 && np == 1 && fword == 38 * 4 + 2);
    CHECK(cdst[37 * 4 + 0] == 1600.0f && cdst[37 * 4 + 2] == 1.0f / 1600.0f && cdst[38 * 4 + 0] == 800.0f);
    CHECK_NEAR(cdst[38 * 4 + 2], 1.0f / 1200.0f, 1e-7f);

    // 4) Standalone vec2(1/tw, 1/th) (including odd trailing 2-word tail) still patched!
    float pair_src[6] = {0.25f, 0.5f, 1.0f / 800.0f, 1.0f / 448.0f, 1.0f / 800.0f, 1.0f / 448.0f};
    float pair_dst[6] = {0};
    CHECK(up_patch_fs_cbuf(pair_src, pair_dst, 6, &u, true, &ng, &np, &frow, &fword) == true);
    CHECK(ng == 0 && np == 2 && fword == 2);
    CHECK(pair_dst[0] == 0.25f && pair_dst[1] == 0.5f);
    CHECK_NEAR(pair_dst[2], 1.0f / 1200.0f, 1e-7f);
    CHECK_NEAR(pair_dst[3], 1.0f / 560.0f, 1e-7f);
    CHECK_NEAR(pair_dst[4], 1.0f / 1200.0f, 1e-7f);
    CHECK_NEAR(pair_dst[5], 1.0f / 560.0f, 1e-7f);

    // 5) Half-res deferred lighting (2486c1300): gw=800, gh=448, tw=400->600, th=224->280
    UpFixParams u_half = {.gw = 800, .gh = 448, .sx = 1.5f, .sy = 1.25f, .tw = 400, .th = 224, .aw = 600, .ah = 280};
    float hsrc[80], hdst[80];
    memset(hsrc, 0, sizeof(hsrc));
    hsrc[18 * 4 + 0] = 800.0f; hsrc[18 * 4 + 1] = 448.0f;
    hsrc[18 * 4 + 2] = 1.0f / 800.0f; hsrc[18 * 4 + 3] = 1.0f / 448.0f;
    hsrc[19 * 4 + 0] = 1280.0f; hsrc[19 * 4 + 1] = 720.0f;
    hsrc[19 * 4 + 2] = 1.0f / 1280.0f; hsrc[19 * 4 + 3] = 1.0f / 720.0f;
    CHECK(up_patch_fs_cbuf(hsrc, hdst, 80, &u_half, true, &ng, &np, &frow, &fword) == true);
    CHECK(ng == 1 && np == 0 && frow == 18);
    CHECK_NEAR(hdst[18 * 4 + 0], 1200.0f, 1e-4f);
    CHECK_NEAR(hdst[18 * 4 + 1], 560.0f, 1e-4f);
    CHECK_NEAR(hdst[18 * 4 + 2], 1.0f / 1200.0f, 1e-7f);
    CHECK_NEAR(hdst[18 * 4 + 3], 1.0f / 560.0f, 1e-7f);
    CHECK(hdst[19 * 4 + 0] == 1280.0f);

    // 6) Unscaled 1:1 native 16:9 (tw == aw && th == ah) -> no-op
    UpFixParams u_nat = {.gw = 1600, .gh = 896, .sx = 1.0f, .sy = 1.0f, .tw = 800, .th = 448, .aw = 800, .ah = 448};
    CHECK(up_patch_fs_cbuf(src, dst, 128, &u_nat, true, &ng, &np, &frow, &fword) == false);
    return 0;
}

int main(void) {
    if (test_glsl_gather_mask()) return 1;
    if (test_spirv_gather_mask()) return 1;
    if (test_pick_gather_slot()) return 1;
    if (test_cbuf_patching()) return 1;
    printf("test_upsample_fix: PASS (%d checks)\n", g_checks);
    return 0;
}
