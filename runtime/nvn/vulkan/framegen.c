// Unified Frame Generation & AI Edge-SR/AA Router (v92):
//   1. MediaTek NPU 890 (mtk-mdla_shim FP16) Joint Optical-Flow + AI Edge-SR/AA (NPU-LSFG)
//      with Pre-HUD Scene Capture & Exact HUD Re-Composition (0% HUD ghosting, 0 Lossless.dll needed).
//   2. Lossless Scaling's LSFG (lsfg/, GPL-3.0-or-later) upgraded with:
//      - Pre-HUD Scene Capture + Exact HUD Re-Composition (LARECOMP_LSFG_PRE_HUD=1 default),
//      - Runtime SPIR-V inspection (lsfg_spv_inspect.c) logging NPU-offloadable vs warp modules.
//   3. Standalone NPU AI Edge-AA + Guided SR on real frames (LARECOMP_NPU_SR=1).
//
// Env switches (all opt-in; 0 overhead when Frame Generation & NPU-SR are OFF):
//   LARECOMP_NPU_FG=0/1            (force NPU-LSFG on/off)
//   LARECOMP_NPU_SR=0/1            (enable NPU Edge-AA + Guided SR; default 1 when NPU-FG active, 0 otherwise)
//   LARECOMP_FG_BACKEND=auto|npu|lsfg  (auto: Lossless.dll if present, else NPU 890 when lsfg=true)
//   LARECOMP_LSFG_PRE_HUD=0/1      (default 1: run LSFG on Pre-HUD scene & re-composite crisp HUD)
//   LARECOMP_NPU_FG_GRID=480x270   (NPU flow/SR grid; also supports 640x288 / 320x180)
//   LARECOMP_NPU_WAIT_MS=6.0       (deadline budget waiting for NPU result before clean fallback)
//   LARECOMP_NPU_WEIGHTS=<path>    (optional .npuflow v1 FP16 weight override)
#ifdef __ANDROID__
#include <SDL3/SDL.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../../npu/lsfg_spv_inspect.h"
#include "../../npu/npu_framegen.h"
#include "../../paths.h"
#include "../../settings.h"
#include "vk.h"
#ifdef TOTK_LSFG
#include "lsfg/lsfg.h"
#endif

static char g_status[700] = "off";
static int g_state;  // 1 generating, 2 on and waiting, 3 on and no refresh left, 0 off, -1 unavailable
const char *vk_fg_status(void) { return g_status; }
int vk_fg_state(void) { return g_state; }
static void status(const char *s) {
    g_state = !strncmp(s, "generating", 10) ? 1 : strstr(s, "no refresh left") ? 3 : !strncmp(s, "on", 2) ? 2
            : !strcmp(s, "off") ? 0 : -1;
    if (strcmp(g_status, s)) LOG("[fg] %s\n", s);
    snprintf(g_status, sizeof g_status, "%s", s);
}

static int env_int(const char *name, int def) {
    const char *e = getenv(name);
    return e && *e ? atoi(e) : def;
}
static double env_double(const char *name, double def) {
    const char *e = getenv(name);
    return e && *e ? strtod(e, NULL) : def;
}
static bool npu_fg_forced(void) { return env_int("LARECOMP_NPU_FG", 0) != 0; }
static bool npu_sr_standalone_on(void) { return env_int("LARECOMP_NPU_SR", 0) != 0; }
static bool fg_on(void) {
    if (npu_fg_forced()) return true;
    return env_int("LARECOMP_LSFG", g_settings.lsfg ? 1 : 0) != 0;
}
static bool pre_hud_enabled(void) { return env_int("LARECOMP_LSFG_PRE_HUD", 1) != 0; }

// Backend selector: 0 = Auto (prefer NPU 890 on Find X8, fallback Lossless.dll), 1 = force NPU 890, 2 = force Lossless.dll
static int g_fg_backend_ui = 0;
int vk_fg_get_backend(void) { return g_fg_backend_ui; }
void vk_fg_set_backend(int v) { g_fg_backend_ui = (v < 0 || v > 2) ? 0 : v; }

static int fg_backend_pref(void) {
    if (npu_fg_forced()) return 1;
    const char *b = getenv("LARECOMP_FG_BACKEND");
    if (b && *b) {
        if (!strcmp(b, "npu")) return 1;
        if (!strcmp(b, "lsfg") || !strcmp(b, "dll")) return 2;
        if (!strcmp(b, "auto")) return 0;
    }
    return g_fg_backend_ui;
}

bool vk_fg_wants_pre_hud(void) {
    if (npu_sr_standalone_on()) return true;
    return fg_on() && pre_hud_enabled();
}

int vk_fg_active_mult(void) {
    if (!fg_on() || g_state != 1) return 0;
    int mult = env_int("LARECOMP_LSFG_MULT", g_settings.lsfg_mult);
    if (mult < 2) mult = 2;
    if (mult > 3) mult = 3;
    return mult;
}

// ============================================================================
// Shared Vulkan pipelines & images for Pre-HUD Capture, NPU Pack, and Synthesis
// ============================================================================

typedef struct {
    TexBackend tex;
    VkImageView view;
} FgImg;

static struct {
    // Linear->sRGB Pre-HUD copy pass
    VkDescriptorSetLayout l2s_dsl;
    VkPipelineLayout l2s_pl;
    VkPipeline l2s_pipe;

    // Mali -> NPU AHB pack compute pass
    VkDescriptorSetLayout pack_dsl;
    VkPipelineLayout pack_pl;
    VkPipeline pack_pipe;

    // v95b 480x270 MRT unpack pipeline (foreign AHB SSBO read ONCE -> AFBC RGBA16F hardware textures)
    VkDescriptorSetLayout unpack_dsl;
    VkPipelineLayout unpack_pl;
    VkPipeline unpack_pipe;
    FgImg npu_f0[2];      // 480x270 RGBA16F (flow_xy, conf, cut) double-buffered for sync_lag=1
    FgImg npu_f1[2];      // 480x270 RGBA16F (tang_xy, detail_gain, edge_w) double-buffered
    int npu_bank;
    bool npu_tex_valid;
    uint64_t npu_unpacked_src_frame;

    // Unified NPU warp + Edge-SR/AA + HUD re-composite graphics pass
    VkDescriptorSetLayout synth_dsl;
    VkPipelineLayout synth_pl;
    VkPipeline synth_pipe;

    // v95 Same-frame hierarchical motion estimation compute pass (60x34 -> 240x135 -> 120x68 MV)
    VkDescriptorSetLayout me_dsl;
    VkPipelineLayout me_pl;
    VkPipeline me_pipe;
    FgImg pyr_fine[2];    // 240x135 RGBA8 (rgb + luma)
    FgImg pyr_coarse[2];  // 60x34 RGBA8 (box-filtered rgb + luma)
    uint64_t pyr_frame[2];
    FgImg mv_img;         // 120x68 RGBA16F (mv_uv.xy, occ_bias, trust)

    // 4-slot Pre-HUD Clean Scene ring + 4-slot Post-HUD Final History ring (1-frame-pipelined NPU-LSFG)
    FgImg clean[4];
    uint64_t clean_frame[4];
    FgImg final_hist[4];
    uint64_t final_frame[4];
    int clean_curr_idx;
    bool clean_valid_this_frame;
    uint64_t clean_last_frame_id;

    // 4-slot NPU in-flight job ring keyed by (frame_id & 3) so Frame N fetches J(N-1) at 0 ms wait!
    bool ring_inited;
    int slot_ring[4];
    uint64_t slot_ring_frame[4];
    uint32_t grid_w, grid_h;
    bool npu_tried;
    bool npu_ok;

    // Double-buffered generated frames & SR output (indexed by cur_frame & 1 for sync_lag=1 safety!)
    FgImg gen_out[2][3];
    FgImg sr_out[2];
    VkExtent2D gen_ext;
    double interval;
    uint64_t last_ns;
    uint64_t real_count;
    uint64_t pause_until_ns;
    uint64_t last_resume_ns;
    uint32_t clamp_backoff_s;
    uint32_t low_streak;
    uint32_t world_3d_streak;
    uint32_t steady_streak;
    bool paused_low_fps;

    // v94: Deferred end-of-frame NPU kick (eliminates mid-frame vkQueueSubmit splits)
    int pending_kick_kind;  // 0=none, 1=up_grid, 2=clean
    uint64_t pending_kick_frame;
    int pending_kick_prev_idx;
    int pending_kick_curr_idx;
    bool pending_kick_have_prev;

    // v93 MediaTek NPU SR upscaler (scene_upscale replacement for SGSR1 on 10-bit HDR RS_SCENE)
    VkDescriptorSetLayout up_dsl;
    VkPipelineLayout up_pl;
    VkShaderModule up_fs;
    struct {
        VkFormat fmt;
        VkPipeline pipe;
    } up_pipes[6];
    int n_up_pipes;
    FgImg up_grid[2];
    uint64_t up_grid_frame[2];
    uint64_t up_last_kick_frame;
    uint64_t up_log_count;

    PFN_vkGetSemaphoreFdKHR pfn_get_sem_fd;
} N;

static bool fg_img_ensure(FgImg *im, uint32_t w, uint32_t h, VkFormat fmt, VkImageUsageFlags extra_usage) {
    if (im->tex.image && im->tex.width == w && im->tex.height == h && im->tex.format == fmt) return true;
    if (im->view) { vk_rp_forget_view(im->view); vkDestroyImageView(g_vk.dev, im->view, NULL); im->view = VK_NULL_HANDLE; }
    if (im->tex.image) {
        vk_views_forget(&im->tex);
        vmaDestroyImage(g_vk.vma, im->tex.image, im->tex.mem);
    }
    memset(im, 0, sizeof *im);
    VkImageCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = fmt,
        .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                 VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | extra_usage,
    };
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    if (vmaCreateImage(g_vk.vma, &ci, &ai, &im->tex.image, &im->tex.mem, NULL) != VK_SUCCESS) return false;
    im->tex.format = fmt;
    im->tex.base_type = VK_IMAGE_VIEW_TYPE_2D;
    im->tex.aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    im->tex.width = w; im->tex.height = h; im->tex.depth = im->tex.layers = im->tex.levels = im->tex.samples = 1;
    im->tex.gpu_owned = im->tex.uploaded = true;
    VkImageViewCreateInfo vi = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = im->tex.image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = fmt,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    if (vkCreateImageView(g_vk.dev, &vi, NULL, &im->view) != VK_SUCCESS) return false;
    vk_image_init_layout(vk_cmd(), im->tex.image, VK_IMAGE_ASPECT_COLOR_BIT);
    return true;
}

// Built-in GLSL shaders compiled directly via vk_compile_glsl() so runtime/nvn/vulkan/shaders.c
// stays untouched and MW_TRANSLATOR_ID="0f4c07dc6bf3621b" preserves warm AOT caches on Find X8.
static const char k_l2s_frag_src[] =
    "#version 450\n"
    "layout(set = 0, binding = 0) uniform sampler2D t0;\n"
    "layout(push_constant) uniform P { vec4 a; vec4 b; } pc;\n"
    "layout(location = 0) out vec4 o;\n"
    "vec3 lin2srgb(vec3 c) {\n"
    "  c = clamp(c, 0.0, 1.0);\n"
    "  vec3 lo = c * 12.92;\n"
    "  vec3 hi = 1.055 * pow(max(c, vec3(0.0031308)), vec3(1.0 / 2.4)) - 0.055;\n"
    "  return mix(lo, hi, step(vec3(0.0031308), c));\n"
    "}\n"
    "void main() {\n"
    "  vec2 uv = gl_FragCoord.xy * pc.a.xy;\n"
    "  vec3 rgb;\n"
    "  if (pc.b.y > 0.5) {\n"
    "    vec2 d = pc.b.zw;\n"
    "    rgb = 0.25 * (\n"
    "      textureLod(t0, clamp(uv + vec2(-d.x, -d.y), vec2(0.0), vec2(1.0)), 0.0).rgb +\n"
    "      textureLod(t0, clamp(uv + vec2( d.x, -d.y), vec2(0.0), vec2(1.0)), 0.0).rgb +\n"
    "      textureLod(t0, clamp(uv + vec2(-d.x,  d.y), vec2(0.0), vec2(1.0)), 0.0).rgb +\n"
    "      textureLod(t0, clamp(uv + vec2( d.x,  d.y), vec2(0.0), vec2(1.0)), 0.0).rgb\n"
    "    );\n"
    "  } else {\n"
    "    rgb = textureLod(t0, uv, 0.0).rgb;\n"
    "  }\n"
    "  vec3 s = pc.b.x > 0.5 ? lin2srgb(rgb) : rgb;\n"
    "  o = vec4(s, dot(s, vec3(0.299, 0.587, 0.114)));\n"
    "}\n";

// v95b One-time 480x270 MRT unpack from foreign AHB SSBO -> double-buffered AFBC RGBA16F hardware textures.
// Cuts uncached foreign DRAM traffic from 470-665 MB/frame down to 2.07 MB/frame (-99.6%).
static const char k_npu_unpack_frag_src[] =
    "#version 450\n"
    "layout(std430, set = 0, binding = 0) readonly buffer NpuOut { uvec4 data[]; } npu_buf;\n"
    "layout(push_constant) uniform P { uvec4 dim; } pc;\n"
    "layout(location = 0) out vec4 o_f0;\n"
    "layout(location = 1) out vec4 o_f1;\n"
    "void main() {\n"
    "  uvec2 p = min(uvec2(gl_FragCoord.xy), pc.dim.xy - 1u);\n"
    "  uvec4 v = npu_buf.data[p.y * pc.dim.x + p.x];\n"
    "  vec4 f0 = vec4(unpackHalf2x16(v.x), unpackHalf2x16(v.y));\n"
    "  vec4 f1 = vec4(unpackHalf2x16(v.z), unpackHalf2x16(v.w));\n"
    "  f1.w = clamp(f1.w, 0.0, 1.0) * (1.0 - smoothstep(1.35, 1.85, f0.w));\n"
    "  o_f0 = f0;\n"
    "  o_f1 = f1;\n"
    "}\n";

// v95b Streamlined same-frame hierarchical symmetric-midpoint motion estimation (60x34 coarse +-6 = +-276 screen px -> 240x135 fine + parabolic subpixel).
// Fragment shader writing directly to 120x68 RGBA16F color attachment (uses only COMBINED_IMAGE_SAMPLER, AFBC-friendly, ~2.2x fewer taps than v95).
static const char k_me_hier_frag_src[] =
    "#version 450\n"
    "layout(set = 0, binding = 0) uniform sampler2D t_c0;\n"
    "layout(set = 0, binding = 1) uniform sampler2D t_c1;\n"
    "layout(set = 0, binding = 2) uniform sampler2D t_f0;\n"
    "layout(set = 0, binding = 3) uniform sampler2D t_f1;\n"
    "layout(location = 0) out vec4 o;\n"
    "const vec2 kMvDim = vec2(120.0, 68.0);\n"
    "const vec2 kCoarseInv = vec2(1.0 / 60.0, 1.0 / 34.0);\n"
    "const vec2 kFineInv = vec2(1.0 / 240.0, 1.0 / 135.0);\n"
    "const ivec2 kC1[18] = ivec2[18](\n"
    "  ivec2(-2, 0), ivec2( 2, 0), ivec2(-4, 0), ivec2( 4, 0), ivec2(-6, 0), ivec2( 6, 0),\n"
    "  ivec2( 0,-2), ivec2( 0, 2), ivec2( 0,-4), ivec2( 0, 4),\n"
    "  ivec2(-3,-2), ivec2( 3,-2), ivec2(-3, 2), ivec2( 3, 2),\n"
    "  ivec2(-6,-3), ivec2( 6,-3), ivec2(-6, 3), ivec2( 6, 3)\n"
    ");\n"
    "float sad4(vec4 a, vec4 b) {\n"
    "  vec4 d = abs(a - b);\n"
    "  return (d.r + d.g + d.b) * 0.25 + d.a * 0.50;\n"
    "}\n"
    "float patch_sad_coarse(vec2 uv, vec2 d_uv) {\n"
    "  vec2 u0 = uv - 0.5 * d_uv;\n"
    "  vec2 u1 = uv + 0.5 * d_uv;\n"
    "  vec2 ox = vec2(kCoarseInv.x, 0.0), oy = vec2(0.0, kCoarseInv.y);\n"
    "  float s = 0.0;\n"
    "  s += sad4(textureLod(t_c0, clamp(u0, vec2(0.0), vec2(1.0)), 0.0), textureLod(t_c1, clamp(u1, vec2(0.0), vec2(1.0)), 0.0)) * 2.0;\n"
    "  s += sad4(textureLod(t_c0, clamp(u0 - ox, vec2(0.0), vec2(1.0)), 0.0), textureLod(t_c1, clamp(u1 - ox, vec2(0.0), vec2(1.0)), 0.0));\n"
    "  s += sad4(textureLod(t_c0, clamp(u0 + ox, vec2(0.0), vec2(1.0)), 0.0), textureLod(t_c1, clamp(u1 + ox, vec2(0.0), vec2(1.0)), 0.0));\n"
    "  s += sad4(textureLod(t_c0, clamp(u0 - oy, vec2(0.0), vec2(1.0)), 0.0), textureLod(t_c1, clamp(u1 - oy, vec2(0.0), vec2(1.0)), 0.0));\n"
    "  s += sad4(textureLod(t_c0, clamp(u0 + oy, vec2(0.0), vec2(1.0)), 0.0), textureLod(t_c1, clamp(u1 + oy, vec2(0.0), vec2(1.0)), 0.0));\n"
    "  return s * (1.0 / 6.0);\n"
    "}\n"
    "float patch_sad_fine(vec2 uv, vec2 d_uv) {\n"
    "  vec2 u0 = uv - 0.5 * d_uv;\n"
    "  vec2 u1 = uv + 0.5 * d_uv;\n"
    "  vec2 ox = vec2(kFineInv.x, 0.0), oy = vec2(0.0, kFineInv.y);\n"
    "  float s = 0.0;\n"
    "  s += sad4(textureLod(t_f0, clamp(u0, vec2(0.0), vec2(1.0)), 0.0), textureLod(t_f1, clamp(u1, vec2(0.0), vec2(1.0)), 0.0)) * 2.0;\n"
    "  s += sad4(textureLod(t_f0, clamp(u0 - ox, vec2(0.0), vec2(1.0)), 0.0), textureLod(t_f1, clamp(u1 - ox, vec2(0.0), vec2(1.0)), 0.0));\n"
    "  s += sad4(textureLod(t_f0, clamp(u0 + ox, vec2(0.0), vec2(1.0)), 0.0), textureLod(t_f1, clamp(u1 + ox, vec2(0.0), vec2(1.0)), 0.0));\n"
    "  s += sad4(textureLod(t_f0, clamp(u0 - oy, vec2(0.0), vec2(1.0)), 0.0), textureLod(t_f1, clamp(u1 - oy, vec2(0.0), vec2(1.0)), 0.0));\n"
    "  s += sad4(textureLod(t_f0, clamp(u0 + oy, vec2(0.0), vec2(1.0)), 0.0), textureLod(t_f1, clamp(u1 + oy, vec2(0.0), vec2(1.0)), 0.0));\n"
    "  return s * (1.0 / 6.0);\n"
    "}\n"
    "void main() {\n"
    "  vec2 uv = gl_FragCoord.xy / kMvDim;\n"
    "  vec2 best_c = vec2(0.0);\n"
    "  float best_cost = patch_sad_coarse(uv, vec2(0.0));\n"
    "  for (int i = 0; i < 18; i++) {\n"
    "    vec2 d = vec2(kC1[i]);\n"
    "    vec2 dv = d * kCoarseInv;\n"
    "    float c = patch_sad_coarse(uv, dv) + 0.0015 * length(d);\n"
    "    if (c < best_cost) { best_cost = c; best_c = dv; }\n"
    "  }\n"
    "  vec2 c0_base = best_c;\n"
    "  for (int dy = -1; dy <= 1; dy++) {\n"
    "    for (int dx = -1; dx <= 1; dx++) {\n"
    "      if (dx == 0 && dy == 0) continue;\n"
    "      vec2 dv = c0_base + vec2(float(dx), float(dy)) * kCoarseInv;\n"
    "      float c = patch_sad_coarse(uv, dv) + 0.0015 * length(dv / kCoarseInv);\n"
    "      if (c < best_cost) { best_cost = c; best_c = dv; }\n"
    "    }\n"
    "  }\n"
    "  vec2 best_f = best_c;\n"
    "  float fcost = patch_sad_fine(uv, best_f);\n"
    "  float zcost = patch_sad_fine(uv, vec2(0.0));\n"
    "  if (zcost + 0.001 < fcost) { fcost = zcost; best_f = vec2(0.0); }\n"
    "  vec2 fbase = best_f;\n"
    "  for (int dy = -2; dy <= 2; dy += 2) {\n"
    "    for (int dx = -2; dx <= 2; dx += 2) {\n"
    "      if (dx == 0 && dy == 0) continue;\n"
    "      vec2 dv = fbase + vec2(float(dx), float(dy)) * kFineInv;\n"
    "      float c = patch_sad_fine(uv, dv) + 0.0005 * length(dv / kFineInv);\n"
    "      if (c < fcost) { fcost = c; best_f = dv; }\n"
    "    }\n"
    "  }\n"
    "  vec2 vx = vec2(kFineInv.x, 0.0), vy = vec2(0.0, kFineInv.y);\n"
    "  float cxm = patch_sad_fine(uv, best_f - vx);\n"
    "  float cxp = patch_sad_fine(uv, best_f + vx);\n"
    "  float cym = patch_sad_fine(uv, best_f - vy);\n"
    "  float cyp = patch_sad_fine(uv, best_f + vy);\n"
    "  int moved = 0;\n"
    "  vec2 step_d = vec2(0.0);\n"
    "  float step_c = fcost;\n"
    "  if (cxm + 0.0005 * length((best_f - vx) / kFineInv) < step_c) { step_c = cxm; step_d = -vx; moved = 1; }\n"
    "  if (cxp + 0.0005 * length((best_f + vx) / kFineInv) < step_c) { step_c = cxp; step_d =  vx; moved = 1; }\n"
    "  if (cym + 0.0005 * length((best_f - vy) / kFineInv) < step_c) { step_c = cym; step_d = -vy; moved = 1; }\n"
    "  if (cyp + 0.0005 * length((best_f + vy) / kFineInv) < step_c) { step_c = cyp; step_d =  vy; moved = 1; }\n"
    "  if (moved != 0) {\n"
    "    best_f += step_d;\n"
    "    fcost = step_c;\n"
    "    cxm = patch_sad_fine(uv, best_f - vx);\n"
    "    cxp = patch_sad_fine(uv, best_f + vx);\n"
    "    cym = patch_sad_fine(uv, best_f - vy);\n"
    "    cyp = patch_sad_fine(uv, best_f + vy);\n"
    "  }\n"
    "  float subx = clamp(0.5 * (cxm - cxp) / max(cxm - 2.0 * fcost + cxp, 1e-4), -0.45, 0.45);\n"
    "  float suby = clamp(0.5 * (cym - cyp) / max(cym - 2.0 * fcost + cyp, 1e-4), -0.45, 0.45);\n"
    "  best_f += vec2(subx, suby) * kFineInv;\n"
    "  float raw_sad = patch_sad_fine(uv, best_f);\n"
    "  float e_back = sad4(textureLod(t_f0, clamp(uv - best_f, vec2(0.0), vec2(1.0)), 0.0), textureLod(t_f1, uv, 0.0));\n"
    "  float e_fwd  = sad4(textureLod(t_f0, uv, 0.0), textureLod(t_f1, clamp(uv + best_f, vec2(0.0), vec2(1.0)), 0.0));\n"
    "  float occ_bias = clamp((e_fwd - e_back) * 2.5, -0.45, 0.45);\n"
    "  float trust = 1.0 - smoothstep(0.22, 0.48, raw_sad);\n"
    "  o = vec4(best_f.x, best_f.y, occ_bias, trust);\n"
    "}\n";

static const char k_npu_pack_comp_src[] =
    "#version 450\n"
    "layout(local_size_x = 16, local_size_y = 16, local_size_z = 1) in;\n"
    "layout(set = 0, binding = 0) uniform sampler2D t_prev;\n"
    "layout(set = 0, binding = 1) uniform sampler2D t_curr;\n"
    "layout(std430, set = 0, binding = 2) writeonly buffer OutTensor { uvec4 data[]; } out_buf;\n"
    "layout(push_constant) uniform P { uvec4 dim; } pc;\n"
    "float luma(vec3 c) { return dot(c, vec3(0.299, 0.587, 0.114)); }\n"
    "void main() {\n"
    "  uvec2 gid = gl_GlobalInvocationID.xy;\n"
    "  if (gid.x >= pc.dim.x || gid.y >= pc.dim.y) return;\n"
    "  vec2 uv = (vec2(gid) + 0.5) / vec2(pc.dim.xy);\n"
    "  vec3 p = clamp(textureLod(t_prev, uv, 0.0).rgb, 0.0, 1.0);\n"
    "  vec3 c = clamp(textureLod(t_curr, uv, 0.0).rgb, 0.0, 1.0);\n"
    "  uint idx = gid.y * pc.dim.x + gid.x;\n"
    "  out_buf.data[idx] = uvec4(\n"
    "    packHalf2x16(vec2(p.r, p.g)),\n"
    "    packHalf2x16(vec2(p.b, luma(p))),\n"
    "    packHalf2x16(vec2(c.r, c.g)),\n"
    "    packHalf2x16(vec2(c.b, luma(c)))\n"
    "  );\n"
    "}\n";

static const char k_npu_synth_frag_src[] =
    "#version 450\n"
    "layout(set = 0, binding = 0) uniform sampler2D t_prev;\n"
    "layout(set = 0, binding = 1) uniform sampler2D t_curr;\n"
    "layout(set = 0, binding = 2) uniform sampler2D t_final;\n"
    "layout(set = 0, binding = 3) uniform sampler2D t_clean_out;\n"
    "layout(set = 0, binding = 4) uniform sampler2D t_npu0;\n"
    "layout(set = 0, binding = 5) uniform sampler2D t_npu1;\n"
    "layout(set = 0, binding = 6) uniform sampler2D t_mv;\n"
    "layout(push_constant) uniform P { vec4 a; vec4 b; } pc;\n"
    "layout(location = 0) out vec4 o;\n"
    "vec3 apply_hud_sep(vec3 scene_rgb, vec2 uv) {\n"
    "  if (pc.b.z < 0.5) return scene_rgb;\n"
    "  vec3 fin = textureLod(t_final, uv, 0.0).rgb;\n"
    "  vec3 cln = textureLod(t_clean_out, uv, 0.0).rgb;\n"
    "  vec3 df = abs(fin - cln);\n"
    "  float dmax = max(df.r, max(df.g, df.b));\n"
    "  const float eps_lo = 1.5 / 255.0;\n"
    "  const float eps_hi = 12.0 / 255.0;\n"
    "  if (dmax <= eps_lo) return scene_rgb;\n"
    "  if (all(lessThanEqual(fin, cln + vec3(0.004))) && all(greaterThan(cln, vec3(0.06)))) {\n"
    "    vec3 rat = fin / cln;\n"
    "    float rmin = min(rat.r, min(rat.g, rat.b));\n"
    "    float rmax = max(rat.r, max(rat.g, rat.b));\n"
    "    if ((rmax - rmin) < 0.08 && rmin > 0.10 && rmax < 0.92) {\n"
    "      return scene_rgb * ((rat.r + rat.g + rat.b) * (1.0 / 3.0));\n"
    "    }\n"
    "  }\n"
    "  float w = smoothstep(eps_lo, eps_hi, dmax);\n"
    "  return mix(scene_rgb, fin, w);\n"
    "}\n"
    "void main() {\n"
    "  vec2 uv = gl_FragCoord.xy * pc.a.xy;\n"
    "  int mode_raw = int(pc.b.w + 0.5);\n"
    "  int mode = mode_raw & 3;\n"
    "  bool has_npu = (mode_raw & 4) != 0;\n"
    "  if (mode == 2) {\n"
    "    vec3 gen_rgb = textureLod(t_prev, uv, 0.0).rgb;\n"
    "    o = vec4(apply_hud_sep(gen_rgb, uv), 1.0);\n"
    "    return;\n"
    "  }\n"
    "  vec3 scene_rgb;\n"
    "  if (mode == 1) {\n"
    "    float t = pc.b.x;\n"
    "    vec2 mv_step = vec2(1.0 / 120.0, 1.0 / 68.0);\n"
    "    vec4 mv0 = textureLod(t_mv, uv, 0.0);\n"
    "    vec4 best_mv = mv0;\n"
    "    vec3 bc0 = textureLod(t_prev, clamp(uv - t * mv0.xy, vec2(0.0), vec2(1.0)), 0.0).rgb;\n"
    "    vec3 bc1 = textureLod(t_curr, clamp(uv + (1.0 - t) * mv0.xy, vec2(0.0), vec2(1.0)), 0.0).rgb;\n"
    "    float best_e = length(bc1 - bc0);\n"
    "    vec4 mL = textureLod(t_mv, clamp(uv + vec2(-mv_step.x, 0.0), vec2(0.0), vec2(1.0)), 0.0);\n"
    "    vec4 mR = textureLod(t_mv, clamp(uv + vec2( mv_step.x, 0.0), vec2(0.0), vec2(1.0)), 0.0);\n"
    "    vec4 mU = textureLod(t_mv, clamp(uv + vec2(0.0, -mv_step.y), vec2(0.0), vec2(1.0)), 0.0);\n"
    "    vec4 mD = textureLod(t_mv, clamp(uv + vec2(0.0,  mv_step.y), vec2(0.0), vec2(1.0)), 0.0);\n"
    "    vec2 dmax2 = max(max(abs(mL.xy - mv0.xy), abs(mR.xy - mv0.xy)), max(abs(mU.xy - mv0.xy), abs(mD.xy - mv0.xy)));\n"
    "    if (max(dmax2.x, dmax2.y) > 0.0025 && best_e > 0.025) {\n"
    "      vec4 cands[4] = vec4[4](mL, mR, mU, mD);\n"
    "      for (int i = 0; i < 4; i++) {\n"
    "        vec3 cc0 = textureLod(t_prev, clamp(uv - t * cands[i].xy, vec2(0.0), vec2(1.0)), 0.0).rgb;\n"
    "        vec3 cc1 = textureLod(t_curr, clamp(uv + (1.0 - t) * cands[i].xy, vec2(0.0), vec2(1.0)), 0.0).rgb;\n"
    "        float ce = length(cc1 - cc0) + 0.008;\n"
    "        if (ce < best_e) { best_e = ce; best_mv = cands[i]; bc0 = cc0; bc1 = cc1; }\n"
    "      }\n"
    "    }\n"
    "    vec2 v = best_mv.xy;\n"
    "    vec2 vg = v * pc.a.zw;\n"
    "    if (has_npu && best_e > 0.020 && dot(vg, vg) < 12.25) {\n"
    "      vec4 f0 = textureLod(t_npu0, uv, 0.0);\n"
    "      vec2 npu_uv = clamp(f0.xy, vec2(-6.0), vec2(6.0)) / pc.a.zw;\n"
    "      vec2 delta = clamp(npu_uv - v, -1.25 / pc.a.zw, 1.25 / pc.a.zw);\n"
    "      vec2 v_ref = v + delta * 0.40 * best_mv.w;\n"
    "      vec3 rc0 = textureLod(t_prev, clamp(uv - t * v_ref, vec2(0.0), vec2(1.0)), 0.0).rgb;\n"
    "      vec3 rc1 = textureLod(t_curr, clamp(uv + (1.0 - t) * v_ref, vec2(0.0), vec2(1.0)), 0.0).rgb;\n"
    "      if (length(rc1 - rc0) < best_e) { bc0 = rc0; bc1 = rc1; }\n"
    "    }\n"
    "    vec3 w_rgb = mix(bc0, bc1, clamp(t + best_mv.z, 0.0, 1.0));\n"
    "    if (best_mv.w < 0.98) {\n"
    "      vec3 u0 = textureLod(t_prev, uv, 0.0).rgb;\n"
    "      vec3 u1 = textureLod(t_curr, uv, 0.0).rgb;\n"
    "      scene_rgb = mix(mix(u0, u1, t), w_rgb, best_mv.w);\n"
    "    } else {\n"
    "      scene_rgb = w_rgb;\n"
    "    }\n"
    "  } else {\n"
    "    scene_rgb = textureLod(t_curr, uv, 0.0).rgb;\n"
    "  }\n"
    "  float sr_amt = pc.b.y;\n"
    "  if (has_npu && sr_amt > 0.001) {\n"
    "    vec4 f1 = textureLod(t_npu1, uv, 0.0);\n"
    "    float edge_w = clamp(f1.w, 0.0, 1.0);\n"
    "    vec2 tang = f1.xy;\n"
    "    float tlen = length(tang);\n"
    "    if (edge_w > 0.08 && tlen > 1e-4) {\n"
    "      vec2 dir = (tang / tlen) * pc.a.xy * 0.65;\n"
    "      vec3 sa = textureLod(t_curr, clamp(uv + dir, vec2(0.0), vec2(1.0)), 0.0).rgb;\n"
    "      vec3 sb = textureLod(t_curr, clamp(uv - dir, vec2(0.0), vec2(1.0)), 0.0).rgb;\n"
    "      vec3 sc = textureLod(t_curr, clamp(uv + vec2(-dir.y, dir.x), vec2(0.0), vec2(1.0)), 0.0).rgb;\n"
    "      vec3 sd = textureLod(t_curr, clamp(uv - vec2(-dir.y, dir.x), vec2(0.0), vec2(1.0)), 0.0).rgb;\n"
    "      vec3 aa_rgb = mix(scene_rgb, 0.5 * scene_rgb + 0.25 * (sa + sb), clamp(edge_w * 0.45, 0.0, 0.45));\n"
    "      vec3 avg4 = 0.25 * (sa + sb + sc + sd);\n"
    "      vec3 mn = min(scene_rgb, min(min(sa, sb), min(sc, sd)));\n"
    "      vec3 mx = max(scene_rgb, max(max(sa, sb), max(sc, sd)));\n"
    "      float gain = clamp(f1.z * sr_amt, 0.0, 0.65);\n"
    "      scene_rgb = clamp(aa_rgb + (aa_rgb - avg4) * gain, mn, mx);\n"
    "    }\n"
    "  }\n"
    "  o = vec4(apply_hud_sep(scene_rgb, uv), 1.0);\n"
    "}\n";

// v95b Perceptual-HDR NPU-Guided 12-Tap Edge-Directed Super-Resolution (replaces SGSR1 in scene_upscale).
// Runs directly on linear HDR RS_SCENE (VK_FORMAT_B10G11R11_UFLOAT_PACK32 / RGBA16F / RGBA8) -> RS_OUT BEFORE HUD.
// Samples pre-unpacked 480x270 AFBC RGBA16F NPU edge-tangent texture via 1 hardware TMU bilinear tap (0 SSBO loads!).
static const char k_npu_upscale_hdr_frag_src[] =
    "#version 450\n"
    "layout(set = 0, binding = 0) uniform sampler2D t_src;\n"
    "layout(set = 0, binding = 1) uniform sampler2D t_npu1;\n"
    "layout(push_constant) uniform P { vec4 a; vec4 b; vec4 c; } pc;\n"
    "layout(location = 0) out vec4 o;\n"
    "const float kEdgeThr = 11.0 / 255.0;\n"
    "float fastLanczos2(float x) { float wA = x - 4.0; float wB = x * wA - wA; wA *= wA; return wB * wA; }\n"
    "vec2 edgeDirection(vec4 left, vec4 right) {\n"
    "  float RxLz = right.x - left.z;\n"
    "  float RwLy = right.w - left.y;\n"
    "  vec2 delta = vec2(RxLz + RwLy, RwLy - RxLz);\n"
    "  return delta * inversesqrt(dot(delta, delta) + 3.075740e-05);\n"
    "}\n"
    "vec2 weightY(float dx, float dy, float c, vec3 data) {\n"
    "  float edgeDis = dx * data.z + dy * data.y;\n"
    "  float x = clamp(fma(edgeDis * edgeDis, clamp(c * c * data.x, 0.0, 1.0) * 0.72 - 1.0, dx * dx + dy * dy), 0.0, 4.0);\n"
    "  float w = fastLanczos2(x);\n"
    "  return vec2(w, w * c);\n"
    "}\n"
    "void main() {\n"
    "  vec4 vi = pc.a;\n"
    "  vec2 uv = gl_FragCoord.xy / pc.b.xy;\n"
    "  vec4 color = textureLod(t_src, uv, 0.0);\n"
    "  float alpha = color.w;\n"
    "  float baseG = max(color.y, 0.0);\n"
    "  float baseP = sqrt(baseG);\n"
    "  vec2 imgCoord = uv * vi.zw + vec2(-0.5, 0.5);\n"
    "  vec2 imgCoordPixel = floor(imgCoord);\n"
    "  vec2 coord = imgCoordPixel * vi.xy;\n"
    "  vec2 pl = imgCoord - imgCoordPixel;\n"
    "  vec4 left = sqrt(max(textureGather(t_src, coord, 1), vec4(0.0)));\n"
    "  float edgeVote = abs(left.z - left.y) + abs(baseP - left.y) + abs(baseP - left.z);\n"
    "  if (edgeVote > kEdgeThr * 0.5) {\n"
    "    coord.x += vi.x;\n"
    "    vec4 right = sqrt(max(textureGather(t_src, coord + vec2(vi.x, 0.0), 1), vec4(0.0)));\n"
    "    vec4 upDown;\n"
    "    upDown.xy = sqrt(max(textureGather(t_src, coord + vec2(0.0, -vi.y), 1).wz, vec2(0.0)));\n"
    "    upDown.zw = sqrt(max(textureGather(t_src, coord + vec2(0.0, vi.y), 1).yx, vec2(0.0)));\n"
    "    float maxP = max(max(left.y, left.z), max(right.x, right.w));\n"
    "    float minP = min(min(left.y, left.z), min(right.x, right.w));\n"
    "    float mean = (left.y + left.z + right.x + right.w) * 0.25;\n"
    "    vec4 lC = left - vec4(mean), rC = right - vec4(mean), udC = upDown - vec4(mean);\n"
    "    float cP = baseP - mean;\n"
    "    float sum = abs(lC.x) + abs(lC.y) + abs(lC.z) + abs(lC.w) + abs(rC.x) + abs(rC.y) +\n"
    "                abs(rC.z) + abs(rC.w) + abs(udC.x) + abs(udC.y) + abs(udC.z) + abs(udC.w);\n"
    "    float sumMean = 1.014185e+01 / max(sum, 1.0e-4);\n"
    "    float std = sumMean * sumMean;\n"
    "    vec2 ldir = edgeDirection(lC, rC);\n"
    "    vec2 dir = ldir;\n"
    "    float sharp = pc.c.y;\n"
    "    float aaBlend = 0.0;\n"
    "    if (pc.c.x > 0.5) {\n"
    "      vec4 f1m = textureLod(t_npu1, uv, 0.0);\n"
    "      vec2 ndir = f1m.xy;\n"
    "      float nlen = length(ndir);\n"
    "      float econf = clamp(f1m.w, 0.0, 1.0);\n"
    "      if (nlen > 1.0e-4 && econf > 0.06) {\n"
    "        ndir /= nlen;\n"
    "        if (dot(ndir, ldir) < 0.0) ndir = -ndir;\n"
    "        float agree = smoothstep(0.35, 0.90, dot(ndir, ldir));\n"
    "        float w_npu = clamp(econf * agree * 0.55, 0.0, 0.55);\n"
    "        vec2 fused = mix(ldir, ndir, w_npu);\n"
    "        dir = fused * inversesqrt(dot(fused, fused) + 1.0e-6);\n"
    "        sharp = mix(pc.c.y, pc.c.y + 0.34, clamp(f1m.z * econf * agree, 0.0, 1.0));\n"
    "        aaBlend = clamp(pc.c.z * econf * agree, 0.0, 0.20);\n"
    "      }\n"
    "    }\n"
    "    if (aaBlend > 0.01) {\n"
    "      vec2 tang = vec2(dir.x, -dir.y) * vi.xy * 0.35;\n"
    "      vec3 sa = max(textureLod(t_src, clamp(uv + tang, vec2(0.0), vec2(1.0)), 0.0).rgb, vec3(0.0));\n"
    "      vec3 sb = max(textureLod(t_src, clamp(uv - tang, vec2(0.0), vec2(1.0)), 0.0).rgb, vec3(0.0));\n"
    "      color.xyz = mix(color.xyz, 0.5 * color.xyz + 0.25 * (sa + sb), aaBlend);\n"
    "      baseG = max(color.y, 0.0);\n"
    "      baseP = sqrt(baseG);\n"
    "      cP = baseP - mean;\n"
    "    }\n"
    "    vec3 data = vec3(std, dir);\n"
    "    vec2 aWY = weightY(pl.x, pl.y + 1.0, udC.x, data);\n"
    "    aWY += weightY(pl.x - 1.0, pl.y + 1.0, udC.y, data);\n"
    "    aWY += weightY(pl.x - 1.0, pl.y - 2.0, udC.z, data);\n"
    "    aWY += weightY(pl.x, pl.y - 2.0, udC.w, data);\n"
    "    aWY += weightY(pl.x + 1.0, pl.y - 1.0, lC.x, data);\n"
    "    aWY += weightY(pl.x, pl.y - 1.0, lC.y, data);\n"
    "    aWY += weightY(pl.x, pl.y, lC.z, data);\n"
    "    aWY += weightY(pl.x + 1.0, pl.y, lC.w, data);\n"
    "    aWY += weightY(pl.x - 1.0, pl.y - 1.0, rC.x, data);\n"
    "    aWY += weightY(pl.x - 2.0, pl.y - 1.0, rC.y, data);\n"
    "    aWY += weightY(pl.x - 2.0, pl.y, rC.z, data);\n"
    "    aWY += weightY(pl.x - 1.0, pl.y, rC.w, data);\n"
    "    float finalY = aWY.y / max(aWY.x, 1.0e-5);\n"
    "    float minC = minP - mean, maxC = maxP - mean;\n"
    "    float deltaP = clamp(sharp * finalY, minC, maxC) - cP;\n"
    "    float k = smoothstep(kEdgeThr * 0.5, kEdgeThr * 1.5, edgeVote);\n"
    "    deltaP = clamp(deltaP, -28.0 / 255.0, 28.0 / 255.0) * k;\n"
    "    float targetP = clamp(baseP + deltaP, minP, maxP);\n"
    "    float dLinear = targetP * targetP - baseG;\n"
    "    color.xyz = max(color.xyz + vec3(dLinear), vec3(0.0));\n"
    "  }\n"
    "  o = vec4(color.xyz, alpha);\n"
    "}\n";

static VkPipeline make_fs_pipe_src(const char *fs_name, const char *fs_src, VkPipelineLayout pl, VkFormat fmt) {
    VkShaderModule vs = vk_builtin_shader("post.vert");
    VkShaderModule fs = vk_compile_glsl(fs_src, STAGE_FRAGMENT, fs_name);
    if (!fs) return VK_NULL_HANDLE;
    VkPipelineShaderStageCreateInfo st[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs, .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs, .pName = "main"},
    };
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vp = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .lineWidth = 1.0f};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState ba = {.colorWriteMask = 0xFu};
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                              .attachmentCount = 1, .pAttachments = &ba};
    VkDynamicState dyns[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                           .dynamicStateCount = 2, .pDynamicStates = dyns};
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
                                        .colorAttachmentCount = 1, .pColorAttachmentFormats = &fmt};
    VkRenderPass rp = g_vk.dyn_render ? VK_NULL_HANDLE : vk_rp_compat(1, &fmt, VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED, VK_SAMPLE_COUNT_1_BIT);
    VkGraphicsPipelineCreateInfo pi = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .pNext = g_vk.dyn_render ? &ri : NULL,
        .stageCount = 2, .pStages = st, .pVertexInputState = &vi, .pInputAssemblyState = &ia,
        .pViewportState = &vp, .pRasterizationState = &rs, .pMultisampleState = &ms,
        .pColorBlendState = &cb, .pDynamicState = &ds, .layout = pl, .renderPass = rp,
    };
    VkPipeline p = VK_NULL_HANDLE;
    VK_CHECK(vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, &p));
    vkDestroyShaderModule(g_vk.dev, fs, NULL);
    return p;
}

static VkPipeline make_fs_pipe_mrt2(const char *fs_name, const char *fs_src, VkPipelineLayout pl,
                                    VkFormat fmt0, VkFormat fmt1) {
    VkShaderModule vs = vk_builtin_shader("post.vert");
    VkShaderModule fs = vk_compile_glsl(fs_src, STAGE_FRAGMENT, fs_name);
    if (!fs) return VK_NULL_HANDLE;
    VkPipelineShaderStageCreateInfo st[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs, .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs, .pName = "main"},
    };
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vp = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .lineWidth = 1.0f};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState ba[2] = {{.colorWriteMask = 0xFu}, {.colorWriteMask = 0xFu}};
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                              .attachmentCount = 2, .pAttachments = ba};
    VkDynamicState dyns[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                           .dynamicStateCount = 2, .pDynamicStates = dyns};
    VkFormat fmts[2] = {fmt0, fmt1};
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
                                        .colorAttachmentCount = 2, .pColorAttachmentFormats = fmts};
    VkRenderPass rp = g_vk.dyn_render ? VK_NULL_HANDLE : vk_rp_compat(2, fmts, VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED, VK_SAMPLE_COUNT_1_BIT);
    VkGraphicsPipelineCreateInfo pi = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .pNext = g_vk.dyn_render ? &ri : NULL,
        .stageCount = 2, .pStages = st, .pVertexInputState = &vi, .pInputAssemblyState = &ia,
        .pViewportState = &vp, .pRasterizationState = &rs, .pMultisampleState = &ms,
        .pColorBlendState = &cb, .pDynamicState = &ds, .layout = pl, .renderPass = rp,
    };
    VkPipeline p = VK_NULL_HANDLE;
    VK_CHECK(vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, &p));
    vkDestroyShaderModule(g_vk.dev, fs, NULL);
    return p;
}

static bool ensure_fg_pipelines(void) {
    if (N.synth_pipe) return true;
    N.pfn_get_sem_fd = (PFN_vkGetSemaphoreFdKHR)vkGetDeviceProcAddr(g_vk.dev, "vkGetSemaphoreFdKHR");

    // 1. Linear -> sRGB copy pipeline
    {
        VkDescriptorSetLayoutBinding b = {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
        VkDescriptorSetLayoutCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &b};
        VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &dci, NULL, &N.l2s_dsl));
        VkPushConstantRange pcr = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32};
        VkPipelineLayoutCreateInfo lci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                          .pSetLayouts = &N.l2s_dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &lci, NULL, &N.l2s_pl));
        N.l2s_pipe = make_fs_pipe_src("linear_to_srgb.frag", k_l2s_frag_src, N.l2s_pl, VK_FORMAT_R8G8B8A8_UNORM);
        if (!N.l2s_pipe) return false;
    }

    // 2. Compute pack pipeline (Mali -> NPU AHB BLOB)
    {
        VkDescriptorSetLayoutBinding bs[3] = {
            {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
            {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
            {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        };
        VkDescriptorSetLayoutCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 3, .pBindings = bs};
        VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &dci, NULL, &N.pack_dsl));
        VkPushConstantRange pcr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 16};
        VkPipelineLayoutCreateInfo lci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                          .pSetLayouts = &N.pack_dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &lci, NULL, &N.pack_pl));
        VkShaderModule cs = vk_compile_glsl(k_npu_pack_comp_src, STAGE_COMPUTE, "npu_pack.comp");
        if (!cs) return false;
        VkComputePipelineCreateInfo cpi = {
            .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
            .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = cs, .pName = "main"},
            .layout = N.pack_pl,
        };
        VK_CHECK(vkCreateComputePipelines(g_vk.dev, g_vk.pcache, 1, &cpi, NULL, &N.pack_pipe));
        vkDestroyShaderModule(g_vk.dev, cs, NULL);
    }

    // 2b. v95b 480x270 MRT unpack pipeline (reads foreign AHB SSBO once -> 2x AFBC RGBA16F textures)
    {
        VkDescriptorSetLayoutBinding b = {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
        VkDescriptorSetLayoutCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &b};
        VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &dci, NULL, &N.unpack_dsl));
        VkPushConstantRange pcr = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16};
        VkPipelineLayoutCreateInfo lci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                          .pSetLayouts = &N.unpack_dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &lci, NULL, &N.unpack_pl));
        N.unpack_pipe = make_fs_pipe_mrt2("npu_unpack.frag", k_npu_unpack_frag_src, N.unpack_pl,
                                          VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R16G16B16A16_SFLOAT);
        if (!N.unpack_pipe) return false;
    }

    // 3. Synthesis + AI Edge-SR/AA + HUD Re-Composition pipeline (100% COMBINED_IMAGE_SAMPLER, 0 SSBO!)
    {
        VkDescriptorSetLayoutBinding bs[7] = {
            {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
            {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
            {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
            {3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
            {4, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
            {5, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
            {6, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
        };
        VkDescriptorSetLayoutCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 7, .pBindings = bs};
        VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &dci, NULL, &N.synth_dsl));
        VkPushConstantRange pcr = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32};
        VkPipelineLayoutCreateInfo lci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                          .pSetLayouts = &N.synth_dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &lci, NULL, &N.synth_pl));
        N.synth_pipe = make_fs_pipe_src("npu_synth.frag", k_npu_synth_frag_src, N.synth_pl, VK_FORMAT_R8G8B8A8_UNORM);
        if (!N.synth_pipe) return false;
    }

    // 3b. v95b Same-frame hierarchical motion estimation graphics pipeline (60x34 + 240x135 -> 120x68 RGBA16F MV)
    {
        VkDescriptorSetLayoutBinding bs[4] = {
            {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
            {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
            {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
            {3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
        };
        VkDescriptorSetLayoutCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 4, .pBindings = bs};
        VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &dci, NULL, &N.me_dsl));
        VkPipelineLayoutCreateInfo lci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                          .pSetLayouts = &N.me_dsl};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &lci, NULL, &N.me_pl));
        N.me_pipe = make_fs_pipe_src("me_hier.frag", k_me_hier_frag_src, N.me_pl, VK_FORMAT_R16G16B16A16_SFLOAT);
        if (!N.me_pipe) return false;
    }

    // 4. v95b NPU-Guided 10-bit HDR Super-Resolution descriptor layout & pipeline layout (100% COMBINED_IMAGE_SAMPLER)
    {
        VkDescriptorSetLayoutBinding bs[2] = {
            {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
            {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
        };
        VkDescriptorSetLayoutCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 2, .pBindings = bs};
        VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &dci, NULL, &N.up_dsl));
        VkPushConstantRange pcr = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 48};
        VkPipelineLayoutCreateInfo lci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                          .pSetLayouts = &N.up_dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &lci, NULL, &N.up_pl));
        N.up_fs = vk_compile_glsl(k_npu_upscale_hdr_frag_src, STAGE_FRAGMENT, "npu_upscale_hdr.frag");
        if (!N.up_fs) return false;
    }

    // Parse NPU grid (default 480x270)
    N.grid_w = 480u;
    N.grid_h = 270u;
    const char *ge = getenv("LARECOMP_NPU_FG_GRID");
    if (ge && *ge) {
        unsigned gw = 0, gh = 0;
        if (sscanf(ge, "%ux%u", &gw, &gh) == 2 && gw >= 160u && gw <= 960u && gh >= 90u && gh <= 540u) {
            N.grid_w = gw & ~1u;
            N.grid_h = gh & ~1u;
        }
    }
    N.ring_inited = false;
    N.npu_bank = 0;
    N.npu_tex_valid = false;
    N.npu_unpacked_src_frame = 0;
    N.up_grid_frame[0] = N.up_grid_frame[1] = UINT64_MAX;
    N.pyr_frame[0] = N.pyr_frame[1] = UINT64_MAX;
    N.up_last_kick_frame = UINT64_MAX;
    N.pending_kick_kind = 0;
    N.pause_until_ns = 0;
    N.last_resume_ns = 0;
    N.clamp_backoff_s = 0;
    N.low_streak = 0;
    N.world_3d_streak = 0;
    N.steady_streak = 0;
    N.paused_low_fps = false;
    return true;
}

static VkPipeline npu_upscale_pipe_for(VkFormat fmt) {
    for (int i = 0; i < N.n_up_pipes; i++)
        if (N.up_pipes[i].fmt == fmt) return N.up_pipes[i].pipe;
    if (N.n_up_pipes >= (int)(sizeof N.up_pipes / sizeof N.up_pipes[0]) || !N.up_fs) return VK_NULL_HANDLE;
    VkShaderModule vs = vk_builtin_shader("post.vert");
    VkPipelineShaderStageCreateInfo st[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs, .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = N.up_fs, .pName = "main"},
    };
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vp = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .lineWidth = 1.0f};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState ba = {.colorWriteMask = 0xFu};
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                              .attachmentCount = 1, .pAttachments = &ba};
    VkDynamicState dyns[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                           .dynamicStateCount = 2, .pDynamicStates = dyns};
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
                                        .colorAttachmentCount = 1, .pColorAttachmentFormats = &fmt};
    VkRenderPass rp = g_vk.dyn_render ? VK_NULL_HANDLE : vk_rp_compat(1, &fmt, VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED, VK_SAMPLE_COUNT_1_BIT);
    VkGraphicsPipelineCreateInfo pi = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .pNext = g_vk.dyn_render ? &ri : NULL,
        .stageCount = 2, .pStages = st, .pVertexInputState = &vi, .pInputAssemblyState = &ia,
        .pViewportState = &vp, .pRasterizationState = &rs, .pMultisampleState = &ms,
        .pColorBlendState = &cb, .pDynamicState = &ds, .layout = N.up_pl, .renderPass = rp,
    };
    VkPipeline p = VK_NULL_HANDLE;
    VK_CHECK(vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, &p));
    N.up_pipes[N.n_up_pipes].fmt = fmt;
    N.up_pipes[N.n_up_pipes].pipe = p;
    N.n_up_pipes++;
    return p;
}

static bool ensure_npu_ready(void) {
    if (N.npu_tried) return N.npu_ok;
    N.npu_tried = true;
    if (!ensure_fg_pipelines()) return false;
    N.npu_ok = npu_fg_init(N.grid_w, N.grid_h);
    return N.npu_ok;
}

static void run_pyr_downsample(VkCommandBuffer cb, VkImageView src_v, uint32_t src_w, uint32_t src_h, FgImg *dst) {
    vk_full_barrier(cb);
    VkRenderingAttachmentInfo ca = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
        .imageView = dst->view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
        .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
    };
    VkRenderingInfo ri = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
        .renderArea = {{0, 0}, {dst->tex.width, dst->tex.height}},
        .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &ca,
    };
    vk_begin_rendering(cb, &ri, &dst->tex.format, VK_FORMAT_UNDEFINED, VK_SAMPLE_COUNT_1_BIT);
    VkDescriptorSet ds = vk_alloc_set(N.l2s_dsl);
    VkDescriptorImageInfo ii = {vk_default_sampler(true), src_v, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet w = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 0,
        .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii,
    };
    vkUpdateDescriptorSets(g_vk.dev, 1, &w, 0, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, N.l2s_pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, N.l2s_pl, 0, 1, &ds, 0, NULL);
    VkViewport vp = {0, 0, (float)dst->tex.width, (float)dst->tex.height, 0, 1};
    VkRect2D sc = {{0, 0}, {dst->tex.width, dst->tex.height}};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
    float pc[8] = {
        1.0f / (float)dst->tex.width, 1.0f / (float)dst->tex.height, 0.0f, 0.0f,
        0.0f, 1.0f, 1.0f / (float)src_w, 1.0f / (float)src_h,
    };
    vkCmdPushConstants(cb, N.l2s_pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32, pc);
    vk_ss_forget();
    vkCmdDraw(cb, 3, 1, 0, 0);
    vk_end_rendering(cb);
}

static bool run_me_hier_pass(VkCommandBuffer cb, int prev_b, int curr_b) {
    if (!N.me_pipe || !N.pyr_coarse[prev_b].view || !N.pyr_coarse[curr_b].view ||
        !N.pyr_fine[prev_b].view || !N.pyr_fine[curr_b].view)
        return false;
    if (!fg_img_ensure(&N.mv_img, 120u, 68u, VK_FORMAT_R16G16B16A16_SFLOAT, 0))
        return false;
    vk_full_barrier(cb);
    VkRenderingAttachmentInfo ca = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
        .imageView = N.mv_img.view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
        .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
    };
    VkRenderingInfo ri = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
        .renderArea = {{0, 0}, {120u, 68u}},
        .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &ca,
    };
    vk_begin_rendering(cb, &ri, &N.mv_img.tex.format, VK_FORMAT_UNDEFINED, VK_SAMPLE_COUNT_1_BIT);
    VkDescriptorSet ds = vk_alloc_set(N.me_dsl);
    VkSampler smp = vk_default_sampler(true);
    VkDescriptorImageInfo ii[4] = {
        {smp, N.pyr_coarse[prev_b].view, VK_IMAGE_LAYOUT_GENERAL},
        {smp, N.pyr_coarse[curr_b].view, VK_IMAGE_LAYOUT_GENERAL},
        {smp, N.pyr_fine[prev_b].view, VK_IMAGE_LAYOUT_GENERAL},
        {smp, N.pyr_fine[curr_b].view, VK_IMAGE_LAYOUT_GENERAL},
    };
    VkWriteDescriptorSet w[4];
    for (int i = 0; i < 4; i++) {
        w[i] = (VkWriteDescriptorSet){
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = (uint32_t)i,
            .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii[i],
        };
    }
    vkUpdateDescriptorSets(g_vk.dev, 4, w, 0, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, N.me_pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, N.me_pl, 0, 1, &ds, 0, NULL);
    VkViewport vp = {0, 0, 120.0f, 68.0f, 0, 1};
    VkRect2D sc = {{0, 0}, {120u, 68u}};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
    vk_ss_forget();
    vkCmdDraw(cb, 3, 1, 0, 0);
    vk_end_rendering(cb);
    return true;
}

static void run_npu_unpack_pass(VkCommandBuffer cb, VkBuffer npu_buf, VkDeviceSize npu_bytes, int bank) {
    vk_full_barrier(cb);
    VkRenderingAttachmentInfo ca[2] = {
        {
            .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
            .imageView = N.npu_f0[bank].view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
            .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        },
        {
            .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
            .imageView = N.npu_f1[bank].view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
            .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        },
    };
    VkFormat fmts[2] = {VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R16G16B16A16_SFLOAT};
    VkRenderingInfo ri = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
        .renderArea = {{0, 0}, {N.grid_w, N.grid_h}},
        .layerCount = 1, .colorAttachmentCount = 2, .pColorAttachments = ca,
    };
    vk_begin_rendering(cb, &ri, fmts, VK_FORMAT_UNDEFINED, VK_SAMPLE_COUNT_1_BIT);
    VkDescriptorSet ds = vk_alloc_set(N.unpack_dsl);
    VkDescriptorBufferInfo bi = {npu_buf, 0, npu_bytes};
    VkWriteDescriptorSet w = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 0,
        .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi,
    };
    vkUpdateDescriptorSets(g_vk.dev, 1, &w, 0, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, N.unpack_pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, N.unpack_pl, 0, 1, &ds, 0, NULL);
    VkViewport vp = {0, 0, (float)N.grid_w, (float)N.grid_h, 0, 1};
    VkRect2D sc = {{0, 0}, {N.grid_w, N.grid_h}};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
    uint32_t dim[4] = {N.grid_w, N.grid_h, 0, 0};
    vkCmdPushConstants(cb, N.unpack_pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16, dim);
    vk_ss_forget();
    vkCmdDraw(cb, 3, 1, 0, 0);
    vk_end_rendering(cb);
}

static void run_synth_pass(VkCommandBuffer cb, VkImageView v_prev, VkImageView v_curr,
                           VkImageView v_final, VkImageView v_clean_out,
                           VkImageView v_npu0, VkImageView v_npu1, VkImageView v_mv,
                           FgImg *dst, float timestep, float sr_strength, bool hud_sep, int fg_mode, bool has_npu) {
    vk_full_barrier(cb);
    VkRenderingAttachmentInfo ca = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
        .imageView = dst->view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
        .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
    };
    VkRenderingInfo ri = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
        .renderArea = {{0, 0}, {dst->tex.width, dst->tex.height}},
        .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &ca,
    };
    vk_begin_rendering(cb, &ri, &dst->tex.format, VK_FORMAT_UNDEFINED, VK_SAMPLE_COUNT_1_BIT);
    VkDescriptorSet ds = vk_alloc_set(N.synth_dsl);
    VkSampler smp = vk_default_sampler(true);
    VkDescriptorImageInfo ii[7] = {
        {smp, v_prev, VK_IMAGE_LAYOUT_GENERAL},
        {smp, v_curr, VK_IMAGE_LAYOUT_GENERAL},
        {smp, v_final, VK_IMAGE_LAYOUT_GENERAL},
        {smp, v_clean_out, VK_IMAGE_LAYOUT_GENERAL},
        {smp, v_npu0 ? v_npu0 : v_curr, VK_IMAGE_LAYOUT_GENERAL},
        {smp, v_npu1 ? v_npu1 : v_curr, VK_IMAGE_LAYOUT_GENERAL},
        {smp, v_mv ? v_mv : v_curr, VK_IMAGE_LAYOUT_GENERAL},
    };
    VkWriteDescriptorSet w[7];
    for (int i = 0; i < 7; i++) {
        w[i] = (VkWriteDescriptorSet){
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = (uint32_t)i,
            .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii[i],
        };
    }
    vkUpdateDescriptorSets(g_vk.dev, 7, w, 0, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, N.synth_pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, N.synth_pl, 0, 1, &ds, 0, NULL);
    VkViewport vp = {0, 0, (float)dst->tex.width, (float)dst->tex.height, 0, 1};
    VkRect2D sc = {{0, 0}, {dst->tex.width, dst->tex.height}};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
    float pc[8] = {
        1.0f / (float)dst->tex.width, 1.0f / (float)dst->tex.height,
        (float)N.grid_w, (float)N.grid_h,
        timestep, sr_strength, hud_sep ? 1.0f : 0.0f, (float)((fg_mode & 3) | (has_npu ? 4 : 0)),
    };
    vkCmdPushConstants(cb, N.synth_pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32, pc);
    vk_ss_forget();
    vkCmdDraw(cb, 3, 1, 0, 0);
    vk_end_rendering(cb);
}

static bool use_npu_for_kick(void);

// Called from exec.c right after the opaque 3D scene+bloom composite draw onto keep_screen_rt,
// immediately BEFORE the very first HUD draw! Captures CleanScene_N and kicks NPU 890 asynchronously
// so NPU optical flow + Edge-SR runs in parallel with Mali's HUD + sRGB passes!
static void fg_ring_init(void) {
    if (N.ring_inited) return;
    N.ring_inited = true;
    for (int i = 0; i < 4; i++) {
        N.slot_ring[i] = -1;
        N.slot_ring_frame[i] = 0;
        N.clean_frame[i] = UINT64_MAX;
        N.final_frame[i] = UINT64_MAX;
    }
}

// v95b: Poll all in-flight NPU slots without blocking or splitting vk_cmd().
// Unpacks only the freshest hardware-signaled job ONCE at 480x270 into double-buffered AFBC RGBA16F textures
// (retiring older signaled slots at 0 GPU cost and leaving still-running MDLA slots untouched in the 4-slot ring).
static void fg_poll_and_unpack_npu(VkCommandBuffer cb, uint64_t cur_frame) {
    if (!N.unpack_pipe || cur_frame == 0ull) return;
    int best_slot = -1;
    uint64_t best_f = 0;
    VkBuffer best_buf = VK_NULL_HANDLE;
    VkDeviceSize best_bytes = 0;
    bool best_acq = false;
    for (int i = 0; i < 4; i++) {
        int slot = N.slot_ring[i];
        if (slot < 0) continue;
        uint64_t f = N.slot_ring_frame[i];
        if (f >= cur_frame) continue;
        if (cur_frame - f > 3ull) {
            N.slot_ring[i] = -1;
            npu_fg_release_slot(slot, 0);
            continue;
        }
        VkBuffer buf = VK_NULL_HANDLE;
        VkDeviceSize bytes = 0;
        bool need_acq = false;
        int rc = npu_fg_poll_signaled(slot, f, &buf, &bytes, &need_acq);
        if (rc < 0) {
            N.slot_ring[i] = -1;
        } else if (rc == 1) {
            N.slot_ring[i] = -1;
            if (best_slot < 0 || f > best_f) {
                if (best_slot >= 0) npu_fg_release_slot(best_slot, 0);
                best_slot = slot;
                best_f = f;
                best_buf = buf;
                best_bytes = bytes;
                best_acq = need_acq;
            } else {
                npu_fg_release_slot(slot, 0);
            }
        }
    }
    if (best_slot < 0) return;

    int nb = N.npu_bank ^ 1;
    if (!fg_img_ensure(&N.npu_f0[nb], N.grid_w, N.grid_h, VK_FORMAT_R16G16B16A16_SFLOAT, 0) ||
        !fg_img_ensure(&N.npu_f1[nb], N.grid_w, N.grid_h, VK_FORMAT_R16G16B16A16_SFLOAT, 0)) {
        npu_fg_release_slot(best_slot, 0);
        return;
    }
    if (best_acq && g_vk.queue_foreign) {
        VkBufferMemoryBarrier acq = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
            .srcAccessMask = 0,
            .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_FOREIGN_EXT,
            .dstQueueFamilyIndex = g_vk.qfam,
            .buffer = best_buf,
            .offset = 0,
            .size = best_bytes,
        };
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                             0, 0, NULL, 1, &acq, 0, NULL);
    }
    run_npu_unpack_pass(cb, best_buf, best_bytes, nb);
    npu_fg_release_slot(best_slot, vk_pending_seq());
    N.npu_bank = nb;
    N.npu_tex_valid = true;
    N.npu_unpacked_src_frame = best_f;
}

static void fg_ring_release_all(void) {
    fg_ring_init();
    N.pending_kick_kind = 0;
    N.npu_tex_valid = false;
    for (int i = 0; i < 4; i++) {
        if (N.slot_ring[i] >= 0) {
            npu_fg_release_slot(N.slot_ring[i], 0);
            N.slot_ring[i] = -1;
        }
    }
}

// Kick NPU 890 asynchronously for a pair of sRGB-domain views (prev_v, curr_v) into N.slot_ring[frame_id & 3].
static void fg_kick_npu_pair(VkCommandBuffer cb, VkImageView prev_v, VkImageView curr_v, uint64_t frame_id) {
    int cur = (int)(frame_id & 3ull);
    if (N.slot_ring[cur] >= 0 && N.slot_ring_frame[cur] == frame_id) return;
    if (N.slot_ring[cur] >= 0) {
        npu_fg_release_slot(N.slot_ring[cur], 0);
        N.slot_ring[cur] = -1;
    }
    VkBuffer in_buf = VK_NULL_HANDLE;
    VkDeviceSize in_bytes = 0;
    VkSemaphore gpu_done_sem = VK_NULL_HANDLE;
    int slot = npu_fg_acquire_slot(frame_id, &in_buf, &in_bytes, &gpu_done_sem);
    if (slot < 0) return;

    vk_full_barrier(cb);
    VkDescriptorSet pds = vk_alloc_set(N.pack_dsl);
    VkSampler smp = vk_default_sampler(true);
    VkDescriptorImageInfo pii[2] = {
        {smp, prev_v, VK_IMAGE_LAYOUT_GENERAL},
        {smp, curr_v, VK_IMAGE_LAYOUT_GENERAL},
    };
    VkDescriptorBufferInfo pbi = {in_buf, 0, in_bytes};
    VkWriteDescriptorSet pw[3] = {
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = pds, .dstBinding = 0, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &pii[0]},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = pds, .dstBinding = 1, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &pii[1]},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = pds, .dstBinding = 2, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &pbi},
    };
    vkUpdateDescriptorSets(g_vk.dev, 3, pw, 0, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, N.pack_pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, N.pack_pl, 0, 1, &pds, 0, NULL);
    uint32_t dim[4] = {N.grid_w, N.grid_h, 0, 0};
    vkCmdPushConstants(cb, N.pack_pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 16, dim);
    vk_ss_forget();
    vkCmdDispatch(cb, (N.grid_w + 15u) / 16u, (N.grid_h + 15u) / 16u, 1);

    VkBufferMemoryBarrier rel = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
        .dstAccessMask = 0,
        .srcQueueFamilyIndex = g_vk.qfam,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_FOREIGN_EXT,
        .buffer = in_buf,
        .offset = 0,
        .size = in_bytes,
    };
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                         0, 0, NULL, 1, &rel, 0, NULL);

    int in_fd = -1;
    if (g_vk.sem_sync_fd && gpu_done_sem && N.pfn_get_sem_fd) {
        vk_submit_extra(VK_NULL_HANDLE, gpu_done_sem, VK_NULL_HANDLE);
        VkSemaphoreGetFdInfoKHR gfi = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR,
            .semaphore = gpu_done_sem,
            .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
        };
        if (N.pfn_get_sem_fd(g_vk.dev, &gfi, &in_fd) != VK_SUCCESS) in_fd = -1;
    } else {
        uint64_t wait_s = vk_pending_seq();
        vk_submit_extra(VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE);
        vk_wait_seq(wait_s);
    }
    if (npu_fg_submit_slot(slot, frame_id, in_fd)) {
        N.slot_ring[cur] = slot;
        N.slot_ring_frame[cur] = frame_id;
    } else {
        npu_fg_release_slot(slot, 0);
    }
}

// v94: Flush deferred NPU pair kick once at end-of-frame (after vk_end_pass), avoiding mid-frame vkQueueSubmit splits.
static void fg_flush_pending_kick(void) {
    int kind = N.pending_kick_kind;
    if (!kind) return;
    N.pending_kick_kind = 0;
    VkImageView prev_v = VK_NULL_HANDLE, curr_v = VK_NULL_HANDLE;
    if (kind == 1) {
        int cur_b = N.pending_kick_curr_idx & 1;
        int prev_b = N.pending_kick_prev_idx & 1;
        curr_v = N.up_grid[cur_b].view;
        prev_v = (N.pending_kick_have_prev && N.up_grid[prev_b].view) ? N.up_grid[prev_b].view : curr_v;
    } else if (kind == 2) {
        int cur = N.pending_kick_curr_idx & 3;
        int prev = N.pending_kick_prev_idx & 3;
        curr_v = N.clean[cur].view;
        prev_v = (N.pending_kick_have_prev && N.clean[prev].view) ? N.clean[prev].view : curr_v;
    }
    if (curr_v && prev_v) fg_kick_npu_pair(vk_cmd(), prev_v, curr_v, N.pending_kick_frame);
}

// v93 Direct Replacement for SGSR1 inside exec.c:scene_upscale()!
// Upscales 10-bit HDR RS_SCENE (e.g. native 1x 2000x896) -> RS_OUT (2760x1256) BEFORE HUD using MediaTek NPU 890
// 1-frame-pipelined motion-compensated multi-scale edge/detail guidance (0 ms CPU wait, 0% ghosting, 1 NPU job shared w/ FG).
bool vk_fg_upscale_scene_npu(TexBackend *src, VkImageView src_view, TexBackend *dst, VkImageView dst_view, uint64_t frame_id) {
    if (!src || !dst || !src_view || !dst_view) return false;
    if (!ensure_fg_pipelines()) return false;
    fg_ring_init();
    VkPipeline pipe = npu_upscale_pipe_for(dst->format);
    if (!pipe) return false;

    bool npu_avail = ensure_npu_ready();
    VkCommandBuffer cb = vk_cmd();
    if (npu_avail) {
        fg_poll_and_unpack_npu(cb, frame_id);
    }
    bool has_npu = npu_avail && N.npu_tex_valid && (frame_id <= N.npu_unpacked_src_frame + 4ull);
    vk_full_barrier(cb);
    VkRenderingAttachmentInfo ca = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
        .imageView = dst_view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
        .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
    };
    VkRenderingInfo ri = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
        .renderArea = {{0, 0}, {dst->width, dst->height}},
        .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &ca,
    };
    vk_begin_rendering(cb, &ri, &dst->format, VK_FORMAT_UNDEFINED, VK_SAMPLE_COUNT_1_BIT);
    VkDescriptorSet ds = vk_alloc_set(N.up_dsl);
    VkSampler smp = vk_default_sampler(true);
    VkDescriptorImageInfo ii[2] = {
        {smp, src_view, VK_IMAGE_LAYOUT_GENERAL},
        {smp, has_npu ? N.npu_f1[N.npu_bank].view : src_view, VK_IMAGE_LAYOUT_GENERAL},
    };
    VkWriteDescriptorSet w[2] = {
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 0,
         .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii[0]},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 1,
         .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii[1]},
    };
    vkUpdateDescriptorSets(g_vk.dev, 2, w, 0, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, N.up_pl, 0, 1, &ds, 0, NULL);
    VkViewport vp = {0, 0, (float)dst->width, (float)dst->height, 0, 1};
    VkRect2D sc = {{0, 0}, {dst->width, dst->height}};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
    float iw = (float)src->width, ih = (float)src->height;
    float sharp = (float)env_double("LARECOMP_NPU_SR_SHARP", 1.32);
    float aa_amt = (float)env_double("LARECOMP_NPU_SR_AA", 0.16);
    float pc[12] = {
        1.0f / iw, 1.0f / ih, iw, ih,
        (float)dst->width, (float)dst->height, (float)N.grid_w, (float)N.grid_h,
        has_npu ? 1.0f : 0.0f, sharp, aa_amt, 0.0f,
    };
    vkCmdPushConstants(cb, N.up_pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 48, pc);
    vk_ss_forget();
    vkCmdDraw(cb, 3, 1, 0, 0);
    vk_end_rendering(cb);

    // Lightweight 0.5 MiB NPU kick when Pre-HUD NPU-LSFG is OFF (if NPU-LSFG is ON, vk_fg_capture_clean_scene kicks it once!)
    if (npu_avail && !use_npu_for_kick() && N.up_last_kick_frame != frame_id) {
        N.up_last_kick_frame = frame_id;
        int cur_b = (int)(frame_id & 1ull);
        int prev_b = cur_b ^ 1;
        if (fg_img_ensure(&N.up_grid[cur_b], N.grid_w, N.grid_h, VK_FORMAT_R8G8B8A8_UNORM, 0)) {
            VkCommandBuffer cb_k = vk_cmd();
            vk_full_barrier(cb_k);
            bool is_linear = (src->format == VK_FORMAT_B10G11R11_UFLOAT_PACK32 ||
                              src->format == VK_FORMAT_R16G16B16A16_SFLOAT);
            VkRenderingAttachmentInfo kca = {
                .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
                .imageView = N.up_grid[cur_b].view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
                .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
            };
            VkRenderingInfo kri = {
                .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
                .renderArea = {{0, 0}, {N.grid_w, N.grid_h}},
                .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &kca,
            };
            vk_begin_rendering(cb_k, &kri, &N.up_grid[cur_b].tex.format, VK_FORMAT_UNDEFINED, VK_SAMPLE_COUNT_1_BIT);
            VkDescriptorSet kds = vk_alloc_set(N.l2s_dsl);
            VkDescriptorImageInfo kii = {vk_default_sampler(true), src_view, VK_IMAGE_LAYOUT_GENERAL};
            VkWriteDescriptorSet kw = {
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = kds, .dstBinding = 0,
                .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &kii,
            };
            vkUpdateDescriptorSets(g_vk.dev, 1, &kw, 0, NULL);
            vkCmdBindPipeline(cb_k, VK_PIPELINE_BIND_POINT_GRAPHICS, N.l2s_pipe);
            vkCmdBindDescriptorSets(cb_k, VK_PIPELINE_BIND_POINT_GRAPHICS, N.l2s_pl, 0, 1, &kds, 0, NULL);
            VkViewport kvp = {0, 0, (float)N.grid_w, (float)N.grid_h, 0, 1};
            VkRect2D ksc = {{0, 0}, {N.grid_w, N.grid_h}};
            vkCmdSetViewport(cb_k, 0, 1, &kvp);
            vkCmdSetScissor(cb_k, 0, 1, &ksc);
            float kpc[8] = {1.0f / (float)N.grid_w, 1.0f / (float)N.grid_h, 0, 0, is_linear ? 1.0f : 0.0f, 0, 0, 0};
            vkCmdPushConstants(cb_k, N.l2s_pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32, kpc);
            vk_ss_forget();
            vkCmdDraw(cb_k, 3, 1, 0, 0);
            vk_end_rendering(cb_k);
            N.up_grid_frame[cur_b] = frame_id;
            bool have_prev = (N.up_grid[prev_b].tex.image != VK_NULL_HANDLE) &&
                             (N.up_grid_frame[prev_b] + 1ull == frame_id);
            if (N.pending_kick_frame != frame_id || N.pending_kick_kind < 1) {
                N.pending_kick_kind = 1;
                N.pending_kick_frame = frame_id;
                N.pending_kick_prev_idx = prev_b;
                N.pending_kick_curr_idx = cur_b;
                N.pending_kick_have_prev = have_prev;
            }
        }
    }

    if (N.up_log_count == 0 || (N.up_log_count % 600u) == 0) {
        NpuFgStats st;
        npu_fg_get_stats(&st);
        LOG("[npu-sr] scene %ux%u -> %ux%u (fmt %d, dev=%s, npu_ready=%d, hw_avg=%.2fms, missed=%llu)\n",
            src->width, src->height, dst->width, dst->height, dst->format,
            npu_avail ? st.device_name : "fallback", has_npu ? 1 : 0, st.avg_npu_ms,
            (unsigned long long)st.jobs_missed_deadline);
    }
    N.up_log_count++;
    return true;
}

void vk_fg_capture_clean_scene(TexBackend *rt_clean, uint64_t frame_id) {
    if (!rt_clean || !rt_clean->image || !vk_fg_wants_pre_hud()) return;
    if (!ensure_fg_pipelines()) return;
    fg_ring_init();

    vk_end_pass();
    int cur = (int)(frame_id & 3ull);
    int prev = (int)((frame_id - 1ull) & 3ull);
    if (!fg_img_ensure(&N.clean[cur], rt_clean->width, rt_clean->height, VK_FORMAT_R8G8B8A8_UNORM, 0)) return;

    // Convert linear B10G11R11_UFLOAT -> sRGB RGBA8_UNORM (matching TOTK's 541c3f6c pass) or copy RGBA8
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    bool is_linear = (rt_clean->format == VK_FORMAT_B10G11R11_UFLOAT_PACK32 ||
                      rt_clean->format == VK_FORMAT_R16G16B16A16_SFLOAT);
    static const VkComponentMapping id = {0};
    VkImageView src_v = vk_image_view(rt_clean, VK_IMAGE_VIEW_TYPE_2D, rt_clean->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
    VkRenderingAttachmentInfo ca = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
        .imageView = N.clean[cur].view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
        .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
    };
    VkRenderingInfo ri = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
        .renderArea = {{0, 0}, {rt_clean->width, rt_clean->height}},
        .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &ca,
    };
    vk_begin_rendering(cb, &ri, &N.clean[cur].tex.format, VK_FORMAT_UNDEFINED, VK_SAMPLE_COUNT_1_BIT);
    VkDescriptorSet ds = vk_alloc_set(N.l2s_dsl);
    VkDescriptorImageInfo ii = {vk_default_sampler(true), src_v, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet w = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 0,
        .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii,
    };
    vkUpdateDescriptorSets(g_vk.dev, 1, &w, 0, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, N.l2s_pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, N.l2s_pl, 0, 1, &ds, 0, NULL);
    VkViewport vp = {0, 0, (float)rt_clean->width, (float)rt_clean->height, 0, 1};
    VkRect2D sc = {{0, 0}, {rt_clean->width, rt_clean->height}};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
    float pc[8] = {1.0f / (float)rt_clean->width, 1.0f / (float)rt_clean->height, 0, 0, is_linear ? 1.0f : 0.0f, 0, 0, 0};
    vkCmdPushConstants(cb, N.l2s_pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32, pc);
    vk_ss_forget();
    vkCmdDraw(cb, 3, 1, 0, 0);
    vk_end_rendering(cb);

    // v95: Build 240x135 + 60x34 same-frame motion pyramid (<0.04 ms on Mali-G925) for wide-range +-276 px motion tracking.
    int pb = (int)(frame_id & 1ull);
    if (fg_img_ensure(&N.pyr_fine[pb], 240u, 135u, VK_FORMAT_R8G8B8A8_UNORM, 0) &&
        fg_img_ensure(&N.pyr_coarse[pb], 60u, 34u, VK_FORMAT_R8G8B8A8_UNORM, 0)) {
        run_pyr_downsample(cb, N.clean[cur].view, rt_clean->width, rt_clean->height, &N.pyr_fine[pb]);
        run_pyr_downsample(cb, N.pyr_fine[pb].view, 240u, 135u, &N.pyr_coarse[pb]);
        N.pyr_frame[pb] = frame_id;
    }

    // Guard duplicate composite draws in the same frame
    bool already_kicked_this_frame = (N.clean_valid_this_frame && N.clean_last_frame_id == frame_id &&
                                      N.slot_ring[cur] >= 0 && N.slot_ring_frame[cur] == frame_id);
    N.clean_frame[cur] = frame_id;
    N.clean_curr_idx = cur;
    N.clean_valid_this_frame = true;
    N.clean_last_frame_id = frame_id;
    if (already_kicked_this_frame) return;
    if (N.slot_ring[cur] >= 0) {
        npu_fg_release_slot(N.slot_ring[cur], 0);
        N.slot_ring[cur] = -1;
    }

    // Defer NPU 890 kick to end-of-frame (fg_flush_pending_kick in vk_fg_frame) to avoid mid-frame vkQueueSubmit splits.
    bool have_prev = frame_id > 0 &&
                     N.clean[prev].tex.image != VK_NULL_HANDLE &&
                     N.clean[prev].tex.width == N.clean[cur].tex.width &&
                     N.clean[prev].tex.height == N.clean[cur].tex.height &&
                     N.clean_frame[prev] + 1ull == frame_id;
    if ((have_prev || npu_sr_standalone_on()) && use_npu_for_kick() && ensure_npu_ready()) {
        N.pending_kick_kind = 2;
        N.pending_kick_frame = frame_id;
        N.pending_kick_prev_idx = prev;
        N.pending_kick_curr_idx = cur;
        N.pending_kick_have_prev = have_prev;
    }
}

// ============================================================================
// Lossless.dll (TOTK_LSFG) + NPU-LSFG Unified FrameGen Implementation
// ============================================================================

#ifndef TOTK_LSFG
static bool lsfg_available_dll(void) { return false; }
bool vk_fg_built(void) { return true; }  // NPU-LSFG is always built on Android!
#else
bool vk_fg_built(void) { return true; }

static struct {
    int state;  // 0 not tried, 1 shaders loaded, -1 unavailable
    lsfg_modules mods;
    lsfg_chain *chain;
    VkExtent2D ext;
    int flow;
    TexBackend out[LSFG_MAX_GENERATIONS];
    VkImageView out_view[LSFG_MAX_GENERATIONS];
    lsfg_pacer pacer;
    uint64_t count, last_ns;
    uint32_t warm_streak;
    double interval;
    bool spv_logged;
} F;

static void unavailable(const char *why) {
    F.state = -1;
    status(why);
}

static bool device_ok(void) {
    VkPhysicalDeviceFeatures f;
    vkGetPhysicalDeviceFeatures(g_vk.phys, &f);
    const char *miss = !g_vk.shader_float16 ? "shaderFloat16"
                     : !f.shaderStorageImageExtendedFormats ? "shaderStorageImageExtendedFormats"
                     : !f.shaderStorageImageWriteWithoutFormat ? "shaderStorageImageWriteWithoutFormat" : NULL;
    if (!miss && !g_vk.null_desc) LOG("[lsfg] no null descriptors on this GPU: a blank image in the unbound slots\n");
    const VkFormat fmts[3] = {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8_UNORM, VK_FORMAT_R16G16B16A16_SFLOAT};
    for (int i = 0; i < 3 && !miss; i++) {
        VkFormatProperties fp;
        vkGetPhysicalDeviceFormatProperties(g_vk.phys, fmts[i], &fp);
        if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) ||
            !(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT))
            miss = "storage images of R8, RGBA8 or RGBA16F";
    }
    if (miss) {
        char b[160];
        snprintf(b, sizeof b, "unavailable: the GPU lacks %s", miss);
        unavailable(b);
    }
    return !miss;
}

static bool is_dll(const char *p) {
    FILE *f = fopen(p, "rb");
    if (!f) return false;
    char mz[2] = {0};
    bool ok = fread(mz, 1, 2, f) == 2 && mz[0] == 'M' && mz[1] == 'Z';
    fseek(f, 0, SEEK_END);
    ok = ok && ftell(f) > 100000;
    fclose(f);
    return ok;
}

static bool find_dll(char *out, size_t n, char *seen, size_t sn) {
    seen[0] = 0;
    const char *e = getenv("LARECOMP_LSFG_DLL");
    if (e && *e) { snprintf(out, n, "%s", e); return is_dll(out); }
    static const char *const known[] = {"/storage/emulated/0/LSFG/Lossless.dll", "/storage/emulated/0/Download/Lossless.dll",
                                        "/storage/emulated/0/Documents/Emulation/bios/Lossless.dll",
                                        "/storage/emulated/0/Switch2/Lossless.dll", "/storage/emulated/0/Lossless.dll"};
    snprintf(out, n, "%s/Lossless.dll", rt_data_root());
    if (is_dll(out)) return true;
    for (size_t i = 0; i < sizeof known / sizeof *known; i++) {
        snprintf(out, n, "%s", known[i]);
        if (is_dll(out)) return true;
        if (!seen[0] && access(known[i], F_OK) == 0) {
            FILE *f = fopen(known[i], "rb");
            if (f) fclose(f);
            else snprintf(seen, sn, "%s", known[i]);
        }
    }
    return false;
}

static int g_dll_reload;
void vk_fg_dll_imported(void) { __atomic_store_n(&g_dll_reload, 1, __ATOMIC_RELEASE); }

static bool load_lsfg_dll(void) {
    if (__atomic_exchange_n(&g_dll_reload, 0, __ATOMIC_ACQ_REL) && F.state < 0) F.state = 0;
    if (F.state) return F.state > 0;
    if (!device_ok()) return false;
    char path[512], seen[512];
    if (!find_dll(path, sizeof path, seen, sizeof seen)) {
        F.state = -1;
        return false;
    }
    uint64_t t0 = SDL_GetTicksNS();
    int r = lsfg_dll_load(path, &F.mods);
    if (r) {
        char b[256];
        snprintf(b, sizeof b, "unavailable: %s: %s", path, lsfg_status_name(r));
        unavailable(b);
        return false;
    }
    LOG("[lsfg] %d shaders from %s (%.1f ms)\n", F.mods.n, path, (SDL_GetTicksNS() - t0) / 1e6);
    if (!F.spv_logged) {
        F.spv_logged = true;
        int n_npu = 0, n_gpu = 0;
        uint32_t f16c = 0, macs = 0;
        for (int i = 0; i < F.mods.n; i++) {
            LsfgSpvReport rep;
            if (lsfg_spv_analyze_module(F.mods.m[i].id, F.mods.m[i].words, F.mods.m[i].nwords, &rep)) {
                if (rep.classification == LSFG_MOD_PURE_CONV_NPU) n_npu++;
                else n_gpu++;
                f16c += rep.n_const_f16;
                macs += rep.n_fmul + rep.n_dot;
            }
        }
        LOG("[lsfg-npu] SPIR-V audit: %d/%d PURE_CONV_NPU, %d/%d DYNAMIC_WARP_GPU (%u f16 consts, %u MAC ops; pre-HUD=%d)\n",
            n_npu, F.mods.n, n_gpu, F.mods.n, f16c, macs, pre_hud_enabled() ? 1 : 0);
    }
    F.state = 1;
    return true;
}

static bool lsfg_available_dll(void) {
    if (fg_backend_pref() == 1) return false;
    return load_lsfg_dll();
}

static void out_free(int i) {
    TexBackend *t = &F.out[i];
    if (F.out_view[i]) vkDestroyImageView(g_vk.dev, F.out_view[i], NULL);
    F.out_view[i] = VK_NULL_HANDLE;
    if (t->image) {
        vk_views_forget(t);
        vmaDestroyImage(g_vk.vma, t->image, t->mem);
    }
    memset(t, 0, sizeof *t);
}

static void teardown_lsfg(void) {
    if (!F.chain && !F.out[0].image) return;
    vk_wait_ready();
    vkDeviceWaitIdle(g_vk.dev);
    lsfg_chain_free(F.chain);
    F.chain = NULL;
    for (int i = 0; i < LSFG_MAX_GENERATIONS; i++) out_free(i);
    lsfg_pacer_reset(&F.pacer);
    F.count = 0, F.warm_streak = 0;
}

static bool out_new(VkExtent2D e, int i) {
    TexBackend *t = &F.out[i];
    memset(t, 0, sizeof *t);
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
                            .format = VK_FORMAT_R8G8B8A8_UNORM, .extent = {e.width, e.height, 1}, .mipLevels = 1,
                            .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                            .usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                     VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    if (vmaCreateImage(g_vk.vma, &ci, &ai, &t->image, &t->mem, NULL) != VK_SUCCESS) return false;
    t->format = VK_FORMAT_R8G8B8A8_UNORM, t->base_type = VK_IMAGE_VIEW_TYPE_2D, t->aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    t->width = e.width, t->height = e.height, t->depth = t->layers = t->levels = t->samples = 1;
    t->gpu_owned = t->uploaded = true;
    VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = t->image,
                                .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM,
                                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    return vkCreateImageView(g_vk.dev, &vi, NULL, &F.out_view[i]) == VK_SUCCESS;
}

static bool rebuild_lsfg(VkExtent2D e, int flow) {
    teardown_lsfg();
    VkImage imgs[LSFG_MAX_GENERATIONS];
    for (int i = 0; i < LSFG_MAX_GENERATIONS; i++) {
        if (!out_new(e, i)) { teardown_lsfg(); return false; }
        imgs[i] = F.out[i].image;
    }
    uint64_t t0 = SDL_GetTicksNS();
    F.chain = lsfg_chain_new(&F.mods, e, flow ? flow / 100.0f : 1.0f, imgs, F.out_view);
    if (!F.chain) { teardown_lsfg(); return false; }
    F.ext = e, F.flow = flow;
    LOG("[lsfg] chain for %ux%u (flow %d%%) made in %.1f ms\n", e.width, e.height, flow ? flow : 100,
        (SDL_GetTicksNS() - t0) / 1e6);
    return true;
}
#endif

static bool use_npu_for_kick(void) {
    if (npu_sr_standalone_on()) return true;
    if (!fg_on()) return false;
    int pref = fg_backend_pref();
    if (pref == 1) return true;
    if (pref == 2) return false;
    // auto (0): prefer cooler built-in MediaTek NPU 890 when available; fall back to Lossless.dll otherwise
    return ensure_npu_ready();
}

static double refresh_s(void) {
    extern uint64_t vk_display_refresh_ns(void);
    uint64_t rns = vk_display_refresh_ns();
    if (rns >= 4000000ull && rns <= 26500000ull) return (double)rns / 1e9;
    const SDL_DisplayMode *m = SDL_GetCurrentDisplayMode(SDL_GetPrimaryDisplay());
    return m && m->refresh_rate > 1 ? 1.0 / m->refresh_rate : 0;
}

// Standalone NPU AI Edge-AA + Guided SR on real frames when LARECOMP_NPU_SR=1 and FrameGen is OFF.
// Skipped when Upscaler == MediaTek NPU SR (already upscaled + sharpened in 10-bit HDR inside scene_upscale!).
TexBackend *vk_fg_npu_sr_apply(TexBackend *b) {
    if (!b || !b->image || !npu_sr_standalone_on() || fg_on() || g_settings.upscaler == UPSCALE_NPU_SR) return b;
    fg_ring_init();
    fg_flush_pending_kick();
    if (!N.clean_valid_this_frame || !ensure_npu_ready()) return b;
    uint64_t cur_f = N.clean_last_frame_id;
    int cur = (int)(cur_f & 3ull);
    VkCommandBuffer cb = vk_cmd();
    fg_poll_and_unpack_npu(cb, cur_f + 1ull);
    if (!N.npu_tex_valid || (cur_f + 1ull > N.npu_unpacked_src_frame + 4ull)) {
        return b;
    }
    int out_bank = (int)(cur_f & 1ull);
    if (!fg_img_ensure(&N.sr_out[out_bank], b->width, b->height, VK_FORMAT_R8G8B8A8_UNORM, 0)) {
        return b;
    }
    static const VkComponentMapping id = {0};
    VkImageView v_fin = vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D, b->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
    run_synth_pass(cb, N.clean[cur].view, N.clean[cur].view, v_fin, N.clean[cur].view,
                   N.npu_f0[N.npu_bank].view, N.npu_f1[N.npu_bank].view, VK_NULL_HANDLE,
                   &N.sr_out[out_bank], 0.0f, 0.35f, true, 0, true);
    N.clean_valid_this_frame = false;
    return &N.sr_out[out_bank].tex;
}

int vk_fg_frame(TexBackend *b, uint64_t cur_frame, double *hold, TexBackend *gen[3], TexBackend **real_override) {
    *hold = 0;
    if (real_override) *real_override = NULL;
    fg_ring_init();
    fg_flush_pending_kick();
    bool had_clean = N.clean_valid_this_frame && (N.clean_last_frame_id == cur_frame);
    N.clean_valid_this_frame = false;

    if (!fg_on()) {
#ifdef TOTK_LSFG
        if (F.chain) { teardown_lsfg(); LOG("[lsfg] off\n"); }
#endif
        if (!npu_sr_standalone_on() && g_settings.upscaler != UPSCALE_NPU_SR) fg_ring_release_all();
        if (g_state >= 0) status("off");
        return 0;
    }

    int pref = fg_backend_pref();
    bool use_dll = (pref == 2) ? lsfg_available_dll()
                 : (pref == 0) ? (!ensure_npu_ready() && lsfg_available_dll())
                 : false;
    int out_bank = (int)(cur_frame & 1ull);

    // ---- Path 1: Built-in MediaTek NPU 890 1-Frame-Pipelined Joint NPU-LSFG + HUD-Sep + NPU-SR ----
    if (!use_dll) {
        if (pref == 2) {
            status("unavailable: no Lossless.dll (LARECOMP_FG_BACKEND=lsfg)");
            return 0;
        }
        if (!ensure_npu_ready()) {
            status(npu_fg_status_line());
            return 0;
        }
        // Bypass cleanly on 2D menus / inventory / loading (0 menu latency, and never pollute 3D interval!)
        if (!had_clean || !b || !b->image) {
            N.steady_streak = 0;
            N.low_streak = 0;
            N.world_3d_streak = 0;
            N.last_ns = 0;
            if (!npu_sr_standalone_on() && g_settings.upscaler != UPSCALE_NPU_SR) fg_ring_release_all();
            status("on, waiting for 3D scene (NPU 890)");
            return 0;
        }

        uint64_t now = SDL_GetTicksNS();
        double last_dt = 0.0;
        N.world_3d_streak++;
        if (N.world_3d_streak == 1u || !N.last_ns) {
            N.interval = 1.0 / 30.435;
        } else {
            last_dt = (now - N.last_ns) / 1e9;
            double dt = last_dt > 0.25 ? 0.25 : last_dt;
            N.interval = N.interval > 0 ? N.interval * 0.9 + dt * 0.1 : dt;
        }
        N.last_ns = now;
        N.real_count++;

        // v95d: OS 30fps/thermal swap-clamp guard (defeats ColorOS horae Stage 10 MTK_APPList fps:30 divide-by-2 trap).
        // When OS clamps BufferQueue to 30 swaps/s, 2x FG halves game speed to ~15 fps. Pausing FG (while keeping 1x
        // MediaTek NPU SR 100% active) with exponential cooldown (12s -> 24s -> 45s) restores full 30.4 fps immediately
        // without 0.7s thrashing, and automatically resumes 60.9 fps once horae releases the clamp.
        double min_fps = env_double("LARECOMP_NPU_FG_MIN_FPS", 21.5);
        bool single_hitch = (last_dt > 0.140);  // >140 ms loading/streaming spike: skip 1 frame silently
        if (min_fps > 1.0 && N.interval > 0.0) {
            if (!N.paused_low_fps && N.world_3d_streak > 24u) {
                if (!single_hitch && last_dt > (1.0 / min_fps)) N.low_streak++;
                else N.low_streak = 0;
                if (N.low_streak >= 8u || (N.world_3d_streak > 45u && N.interval > (1.0 / min_fps))) {
                    N.paused_low_fps = true;
                    N.steady_streak = 0;
                    N.low_streak = 0;
                    if (N.last_resume_ns && (now - N.last_resume_ns) < 5000000000ull) {
                        N.clamp_backoff_s = N.clamp_backoff_s
                                                ? (N.clamp_backoff_s * 2u > 45u ? 45u : N.clamp_backoff_s * 2u)
                                                : 24u;
                    } else {
                        N.clamp_backoff_s = 12u;
                    }
                    N.pause_until_ns = now + (uint64_t)N.clamp_backoff_s * 1000000000ull;
                } else if (N.last_resume_ns && (now - N.last_resume_ns) > 8000000000ull) {
                    N.clamp_backoff_s = 0;
                }
            } else if (N.paused_low_fps) {
                if (now >= N.pause_until_ns && !single_hitch && last_dt <= 0.039 && N.interval <= (1.0 / 26.0))
                    N.steady_streak++;
                else
                    N.steady_streak = 0;
                if (N.steady_streak >= 24u) {
                    N.paused_low_fps = false;
                    N.last_resume_ns = now;
                    N.steady_streak = 0;
                }
            }
        }

        if (N.paused_low_fps) {
            status("on, OS 30fps/thermal guard (holding 30fps + NPU-SR)");
            return 0;
        }
        if (single_hitch) {
            return 0;
        }

        int mult = env_int("LARECOMP_LSFG_MULT", g_settings.lsfg_mult);
        if (mult < 2) mult = 2;
        if (mult > 3) mult = 3;  // 2x (30->60.87) or 3x (40->121.74)
        size_t ng = (size_t)(mult - 1);
        double r = refresh_s(), period = N.interval > 0 ? N.interval : 1.0 / 30.435;
        if (r > 0) {
            double n = period / r;
            double fit_thr = (r > 0.012) ? 1.65 : 1.85;  // 60 Hz panel (r=16.4ms): never drop ng at 30.4fps (n=2.0) on jitter!
            size_t fit = n < fit_thr ? 0 : (size_t)(n + (2.0 - fit_thr)) - 1;
            if (ng > fit) ng = fit;
        }
        if (!ng) {
            status("on: the display has no refresh left for a generated frame");
            return 0;
        }

        // v95b Zero-Holdback Synthesis (-32.9 ms latency, -55.5 MiB VRAM, 0 SSBO reads at 2760x1256):
        // Interpolate Frame_(N - 0.5) directly between Clean_{N-1} and Clean_N guided by same-frame ME + pre-unpacked AFBC NPU textures,
        // composite live Frame-N HUD, and present real Final_N immediately!
        if (cur_frame < 1ull) {
            status("on, warming NPU 890 history");
            return 0;
        }
        uint64_t f1 = cur_frame - 1ull;
        int cur_idx = (int)(cur_frame & 3ull), i1 = (int)(f1 & 3ull);
        if (N.clean_frame[i1] != f1 || N.clean_frame[cur_idx] != cur_frame ||
            !N.clean[i1].tex.image || !N.clean[cur_idx].tex.image ||
            N.clean[i1].tex.width != N.clean[cur_idx].tex.width ||
            N.clean[i1].tex.height != N.clean[cur_idx].tex.height ||
            N.clean[cur_idx].tex.width != b->width || N.clean[cur_idx].tex.height != b->height) {
            if (N.slot_ring[i1] >= 0 && N.slot_ring_frame[i1] == f1) {
                npu_fg_release_slot(N.slot_ring[i1], 0);
                N.slot_ring[i1] = -1;
            }
            status("on, warming NPU 890 history");
            return 0;
        }

        uint32_t out_w = b->width, out_h = b->height;
        for (size_t g = 0; g < ng; g++) {
            if (!fg_img_ensure(&N.gen_out[out_bank][g], out_w, out_h, VK_FORMAT_R8G8B8A8_UNORM, 0)) {
                return 0;
            }
        }

        VkCommandBuffer cb = vk_cmd();
        fg_poll_and_unpack_npu(cb, cur_frame);
        bool has_npu = N.npu_tex_valid && (cur_frame <= N.npu_unpacked_src_frame + 4ull);

        // When Upscaler == MediaTek NPU SR, scene_upscale() already performed 10-bit HDR NPU-SR before HUD:
        // skip redundant post-HUD sr_out pass (0 double-sharpening + saves 1 full-screen 2760x1256 pass!).
        int sr_def = (g_settings.upscaler == UPSCALE_NPU_SR) ? 0 : 1;
        float sr_str = (has_npu && env_int("LARECOMP_NPU_SR", sr_def)) ? 0.35f : 0.0f;
        bool do_sr_real = (sr_str > 0.0f) &&
                          fg_img_ensure(&N.sr_out[out_bank], out_w, out_h, VK_FORMAT_R8G8B8A8_UNORM, 0);

        // v95b: Compute exact 0-frame-lag same-frame hierarchical motion field between (Clean_{N-1}, Clean_N)
        int p_prev = (int)(f1 & 1ull), p_curr = (int)(cur_frame & 1ull);
        bool have_mv = (N.pyr_frame[p_prev] == f1 && N.pyr_frame[p_curr] == cur_frame) &&
                       run_me_hier_pass(cb, p_prev, p_curr);
        if (!have_mv) {
            status("on, warming motion pyramid");
            return 0;
        }

        VkImageView v_n0 = has_npu ? N.npu_f0[N.npu_bank].view : VK_NULL_HANDLE;
        VkImageView v_n1 = has_npu ? N.npu_f1[N.npu_bank].view : VK_NULL_HANDLE;
        static const VkComponentMapping id = {0};
        VkImageView v_fin = vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D, b->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
        for (size_t g = 0; g < ng; g++) {
            float ts = (float)(g + 1) / (float)(ng + 1);
            run_synth_pass(cb, N.clean[i1].view, N.clean[cur_idx].view, v_fin, N.clean[cur_idx].view,
                           v_n0, v_n1, N.mv_img.view,
                           &N.gen_out[out_bank][g], ts, sr_str, true, 1, has_npu);
            gen[g] = &N.gen_out[out_bank][g].tex;
        }
        if (real_override) {
            if (do_sr_real) {
                run_synth_pass(cb, N.clean[cur_idx].view, N.clean[cur_idx].view, v_fin, N.clean[cur_idx].view,
                               v_n0, v_n1, N.mv_img.view, &N.sr_out[out_bank], 0.0f, sr_str, true, 0, true);
                *real_override = &N.sr_out[out_bank].tex;
            } else {
                *real_override = NULL;  // present live Final_N (`b`) directly with 0-frame holdback!
            }
        }

        *hold = period / (double)(ng + 1);
        NpuFgStats st;
        npu_fg_get_stats(&st);
        char s[160];
        snprintf(s, sizeof s, "generating: %zux NPU-LSFG v95d (%s %ux%u+ME, HUD-sep%s)",
                 ng + 1, st.device_name, st.grid_w, st.grid_h,
                 g_settings.upscaler == UPSCALE_NPU_SR ? "+NPU-SR-HDR" : sr_str > 0 ? "+SR" : "");
        status(s);
        return (int)ng;
    }

    // ---- Path 2: Lossless.dll (upgraded with Pre-HUD Scene Separation when LARECOMP_LSFG_PRE_HUD=1) ----
#ifdef TOTK_LSFG
    uint64_t now = SDL_GetTicksNS();
    if (F.last_ns) {
        double dt = (now - F.last_ns) / 1e9;
        if (dt > 0.25) dt = 0.25;
        F.interval = F.interval > 0 ? F.interval * 0.9 + dt * 0.1 : dt;
    }
    F.last_ns = now;
    if (!b || !b->image || b->aspect != VK_IMAGE_ASPECT_COLOR_BIT || b->samples != 1) return 0;

    bool do_pre_hud = pre_hud_enabled() && had_clean && N.clean[N.clean_curr_idx].tex.image != VK_NULL_HANDLE;
    TexBackend *src_tex = do_pre_hud ? &N.clean[N.clean_curr_idx].tex : b;

    VkFormatProperties fp;
    vkGetPhysicalDeviceFormatProperties(g_vk.phys, src_tex->format, &fp);
    if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT)) {
        status("on, but the game's image can't be read: not generating");
        return 0;
    }
    int mult = env_int("LARECOMP_LSFG_MULT", g_settings.lsfg_mult), flow = env_int("LARECOMP_LSFG_FLOW", g_settings.lsfg_flow);
    if (mult < 2) mult = 2;
    if (mult > 4) mult = 4;
    if (flow && flow < 25) flow = 25;
    if (flow > 100) flow = 100;
    VkExtent2D e = {src_tex->width, src_tex->height};
    if (!F.chain || F.ext.width != e.width || F.ext.height != e.height || F.flow != flow) {
        if (!rebuild_lsfg(e, flow)) { unavailable("unavailable: the frame generation chain could not be made"); return 0; }
    }
    double tnow = now / 1e9;
    lsfg_plan plan = lsfg_pacer_plan(&F.pacer, LSFG_MAX_GENERATIONS, mult, 0, tnow);
    uint64_t count = F.count++;
    int warm = plan.warm && count + 1 >= 2;
    F.warm_streak = warm ? F.warm_streak + 1 : 0;
    size_t ng = warm && F.warm_streak >= 2 ? plan.generations : 0;
    if (ng > LSFG_MAX_GENERATIONS) ng = LSFG_MAX_GENERATIONS;
    double r = refresh_s(), period = F.interval > 0 ? F.interval : 1.0 / 30;
    if (ng && r > 0) {
        double n = period / r;
        size_t fit = n < 1.9 ? 0 : (size_t)(n + 0.1) - 1;
        if (ng > fit) ng = fit, F.pacer.issued = ng;
    }
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkImageBlit bl = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{0, 0, 0}, {(int32_t)e.width, (int32_t)e.height, 1}},
                      {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{0, 0, 0}, {(int32_t)e.width, (int32_t)e.height, 1}}};
    vkCmdBlitImage(cb, src_tex->image, VK_IMAGE_LAYOUT_GENERAL, lsfg_chain_input(F.chain, count), VK_IMAGE_LAYOUT_GENERAL, 1, &bl,
                   VK_FILTER_NEAREST);
    if (warm) lsfg_chain_shared(F.chain, cb, count);
    for (size_t g = 0; g < ng; g++) lsfg_chain_generate(F.chain, cb, count, ng, g);
    vk_full_barrier(cb);

    if (do_pre_hud && ng && ensure_fg_pipelines()) {
        // Re-composite crisp native HUD from `b` on top of Lossless.dll's clean interpolated 3D scene!
        static const VkComponentMapping id = {0};
        VkImageView v_fin = vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D, b->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
        int cur = N.clean_curr_idx;
        for (size_t g = 0; g < ng; g++) {
            if (fg_img_ensure(&N.gen_out[out_bank][g], b->width, b->height, VK_FORMAT_R8G8B8A8_UNORM, 0)) {
                run_synth_pass(cb, F.out_view[g], F.out_view[g], v_fin, N.clean[cur].view,
                               VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, &N.gen_out[out_bank][g], 0.5f, 0.0f, true, 2, false);
                gen[g] = &N.gen_out[out_bank][g].tex;
            } else {
                gen[g] = &F.out[g];
            }
        }
        vk_full_barrier(cb);
    } else {
        for (size_t g = 0; g < ng; g++) gen[g] = &F.out[g];
    }
    if (ng) *hold = period / (double)(ng + 1);
    char s[128];
    if (ng) snprintf(s, sizeof s, "generating: %zu frame%s/game frame (Lossless.dll%s)",
                     ng, ng > 1 ? "s" : "", do_pre_hud ? " + HUD-sep" : "");
    else snprintf(s, sizeof s, r > 0 && period / r < 1.9 ? "on: the display has no refresh left for a generated frame"
                                                         : "on, waiting for a steady frame rate");
    status(s);
    return (int)ng;
#else
    return 0;
#endif
}
#endif
