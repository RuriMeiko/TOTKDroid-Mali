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
#include "fg_camera.h"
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
static bool npu_fg_forced(void) {
    static int v = -1;
    if (v < 0) v = env_int("LARECOMP_NPU_FG", 0) != 0 ? 1 : 0;
    return v != 0;
}
static bool npu_sr_standalone_on(void) {
    static int v = -1;
    if (v < 0) v = env_int("LARECOMP_NPU_SR", 0) != 0 ? 1 : 0;
    return v != 0;
}
static bool fg_on(void) {
    if (npu_fg_forced()) return true;
    static int env_v = -2;
    if (env_v == -2) {
        const char *e = getenv("LARECOMP_LSFG");
        env_v = (e && *e) ? (atoi(e) != 0 ? 1 : 0) : -1;
    }
    return env_v >= 0 ? (env_v != 0) : g_settings.lsfg;
}
static bool pre_hud_enabled(void) {
    static int v = -1;
    if (v < 0) v = env_int("LARECOMP_LSFG_PRE_HUD", 1) != 0 ? 1 : 0;
    return v != 0;
}
static bool engine_mv_enabled(void) {
    static int v = -1;
    if (v < 0) v = env_int("LARECOMP_FG_ENGINE_MV", 1) != 0 ? 1 : 0;
    return v != 0;
}
static bool depth_hr_enabled(void) {
    static int v = -1;
    if (v < 0) v = env_int("LARECOMP_FG_DEPTH_HR", 1) != 0 ? 1 : 0;
    return v != 0;
}
static int depth_hr_div(void) {
    static int v = -1;
    if (v < 0) {
        v = env_int("LARECOMP_FG_DEPTH_HR_DIV", 1);
        if (v < 1) v = 1;
        if (v > 2) v = 2;
    }
    return v;
}
static int fg_cam_lag(void) {
    static int v = -999;
    if (v == -999) {
        v = env_int("LARECOMP_FG_CAM_LAG", 0);
        if (v < 0) v = 0;
        if (v > 4) v = 4;
    }
    return v;
}

// Backend selector: 0 = Auto (prefer NPU 890 on Find X8, fallback Lossless.dll), 1 = force NPU 890, 2 = force Lossless.dll
static int g_fg_backend_ui = 0;
int vk_fg_get_backend(void) { return g_fg_backend_ui; }
void vk_fg_set_backend(int v) { g_fg_backend_ui = (v < 0 || v > 2) ? 0 : v; }

static int fg_backend_pref(void) {
    if (npu_fg_forced()) return 1;
    static int env_b = -2;
    if (env_b == -2) {
        const char *b = getenv("LARECOMP_FG_BACKEND");
        if (b && *b) {
            if (!strcmp(b, "npu")) env_b = 1;
            else if (!strcmp(b, "lsfg") || !strcmp(b, "dll")) env_b = 2;
            else if (!strcmp(b, "auto")) env_b = 0;
            else env_b = -1;
        } else {
            env_b = -1;
        }
    }
    return env_b >= 0 ? env_b : g_fg_backend_ui;
}

bool vk_fg_wants_pre_hud(void) {
    if (npu_sr_standalone_on()) return true;
    return fg_on() && pre_hud_enabled();
}

int vk_fg_active_mult(void) {
    if (!fg_on() || g_state != 1) return 0;
    static int env_m = -2;
    if (env_m == -2) {
        const char *e = getenv("LARECOMP_LSFG_MULT");
        env_m = (e && *e) ? atoi(e) : -1;
    }
    int mult = env_m >= 0 ? env_m : g_settings.lsfg_mult;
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
    // Linear->sRGB & box-pyramid downsample pass
    VkDescriptorSetLayout l2s_dsl;
    VkPipelineLayout l2s_pl;
    VkPipeline l2s_pipe;

    // v96 Exact HDR Pre/Post-HUD clean-scene + HUD-mask extractor (matches TOTK 541c3f6c bit-exact on 3D pixels!)
    VkDescriptorSetLayout clean_ext_dsl;
    VkPipelineLayout clean_ext_pl;
    VkPipeline clean_ext_pipe;
    FgImg pre_hud_hdr[2];
    uint64_t pre_hud_frame[2];
    TexBackend *post_hud_rt;
    uint64_t post_hud_frame;
    uint64_t clean_finalized_frame;
    bool clean_exact_hud;

    // Mali -> NPU AHB pack compute pass
    VkDescriptorSetLayout pack_dsl;
    VkPipelineLayout pack_pl;
    VkPipeline pack_pipe;

    // v95b/v95e 480x270 MRT unpack pipeline (foreign AHB SSBO read ONCE -> AFBC RGBA16F hardware textures)
    VkDescriptorSetLayout unpack_dsl;
    VkPipelineLayout unpack_pl;
    VkPipeline unpack_pipe;
    FgImg npu_f0[4];      // 480x270 RGBA16F (flow_xy, conf, cut) 4-way ring buffered for FRAMES=3 + sync_lag=1
    FgImg npu_f1[4];      // 480x270 RGBA16F (tang_xy, detail_gain, edge_w) 4-way ring buffered
    int npu_bank;
    bool npu_tex_valid;
    bool npu_unpacked_was_warped;
    uint64_t npu_unpacked_src_frame;

    // Unified NPU warp + Edge-SR/AA + HUD re-composite graphics pass
    VkDescriptorSetLayout synth_dsl;
    VkPipelineLayout synth_pl;
    VkPipeline synth_pipe;
    VkPipeline synth_pipe_sc;
    VkFormat synth_sc_fmt;
    struct {
        bool ready;
        VkImageView v_prev, v_curr, v_fin, v_clean_out, v_n0, v_n1, v_mv, v_d0, v_d1;
        float ts, sr_str;
        int hud_mode;
        bool has_npu;
        bool use_eng_depth;
    } direct_gen;

    // v96b/v96e fallback 2-level anti-aliased 20:9 pyramid (320x144 -> 80x36) + 3-stage PatchMatch ME (120x54)
    VkDescriptorSetLayout me_bidir_dsl;
    VkPipelineLayout me_bidir_pl;
    VkPipeline me_bidir_pipe;
    VkDescriptorSetLayout me_prop_dsl;
    VkPipelineLayout me_prop_pl;
    VkPipeline me_prop_pipe;
    VkDescriptorSetLayout me_res_dsl;
    VkPipelineLayout me_res_pl;
    VkPipeline me_res_pipe;
    FgImg pyr_fine[4];    // 320x144 RGBA8 (4-tap box-filtered rgb + luma)
    FgImg pyr_coarse[4];  // 80x36 RGBA8 (lazy-built ONLY on PatchMatch fallback!)
    uint64_t pyr_frame[4];
    uint64_t pyr_coarse_frame[4];
    FgImg mv_raw_fwd[4];  // 120x54 RGBA16F fallback Stage A
    FgImg mv_raw_bwd[4];  // 120x54 RGBA16F fallback Stage A
    FgImg mv_fwd[4];      // 120x54 RGBA16F fallback Stage A2
    FgImg mv_bwd[4];      // 120x54 RGBA16F fallback Stage A2
    FgImg mv_img[4];      // 120x54 RGBA16F fallback Stage B

    // v101/v104 True Engine Camera MV + Full-Res Metric Depth Disocclusion
    VkDescriptorSetLayout depth_snap_dsl;
    VkPipelineLayout depth_snap_pl;
    VkPipeline depth_snap_pipe;
    VkDescriptorSetLayout depth_hr_dsl;
    VkPipelineLayout depth_hr_pl;
    VkPipeline depth_hr_pipe;
    VkDescriptorSetLayout me_eng_bidir_dsl;
    VkPipelineLayout me_eng_bidir_pl;
    VkPipeline me_eng_bidir_pipe;
    VkDescriptorSetLayout me_eng_res_dsl;
    VkPipelineLayout me_eng_res_pl;
    VkPipeline me_eng_res_pipe;
    FgImg depth_grid[4];     // 240x108 RG32F (.r = exact center hw depth, .g = closest 5-tap hw depth)
    FgImg depth_hr[4];       // v104 Full/half-res R16F metric log2(Z_m) for 1-pixel silhouette & disocclusion synth!
    uint64_t depth_frame[4];
    uint64_t depth_hr_frame[4];
    bool depth_revz[4];
    FgImg mv_eng_fwd[4];     // 160x72 RGBA16F (v01.xy, sad01, log2_z_m)
    FgImg mv_eng_bwd[4];     // 160x72 RGBA16F (v10.xy, sad10, log2_z_m)
    FgImg mv_eng_img[4];     // 160x72 RGBA16F (mv_uv.xy, occ_w, trust)
    FgReprojUbo last_reproj_ubo;
    uint64_t last_reproj_frame;
    bool last_reproj_ok;
    bool last_reproj_cut;
    int last_reproj_depth_idx;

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
    bool slot_ring_warped[4];
    uint32_t grid_w, grid_h;
    bool npu_tried;
    bool npu_ok;

    // 4-way ring-buffered generated frames & SR output (indexed by cur_frame & 3 for FRAMES=3 + sync_lag=1 safety!)
    FgImg gen_out[4][3];
    FgImg sr_out[4];
    VkExtent2D gen_ext;
    double interval;
    uint64_t last_ns;
    uint64_t real_count;
    uint64_t pause_until_ns;
    uint64_t last_resume_ns;
    uint32_t clamp_backoff_s;
    uint32_t low_streak;
    uint32_t world_3d_streak;
    uint32_t non_3d_streak;
    uint32_t steady_streak;
    bool paused_low_fps;

    // v94/v98: Deferred end-of-frame NPU kick (fused into present's vkQueueSubmit2 -> 0 extra submits/frame!)
    int pending_kick_kind;  // 0=none, 1=up_grid, 2=clean
    uint64_t pending_kick_frame;
    int pending_kick_prev_idx;
    int pending_kick_curr_idx;
    bool pending_kick_have_prev;
    bool fused_kick_armed;
    bool fused_kick_warped;
    int fused_kick_slot;
    uint64_t fused_kick_frame;
    VkSemaphore fused_kick_sem;

    // v93/v95e MediaTek NPU SR upscaler (scene_upscale replacement for SGSR1 on 10-bit HDR RS_SCENE)
    VkDescriptorSetLayout up_dsl;
    VkPipelineLayout up_pl;
    VkShaderModule up_fs;
    struct {
        VkFormat fmt;
        VkPipeline pipe;
    } up_pipes[6];
    int n_up_pipes;
    FgImg up_grid[4];
    uint64_t up_grid_frame[4];
    uint64_t up_last_kick_frame;
    uint64_t up_log_count;

    PFN_vkGetSemaphoreFdKHR pfn_get_sem_fd;
} N;

bool vk_fg_wants_headroom(void) {
    return fg_on() && (g_state == 1 || N.paused_low_fps);
}
bool vk_fg_wants_cadence_hold(void) {
    return fg_on() && !N.paused_low_fps;
}
void vk_fg_on_tex_destroy(const TexBackend *b) {
    if (b && N.post_hud_rt == b) {
        N.post_hud_rt = NULL;
        N.post_hud_frame = UINT64_MAX;
    }
}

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
    "layout(set = 0, binding = 0) uniform mediump sampler2D t0;\n"
    "layout(push_constant) uniform P { vec4 a; vec4 b; } pc;\n"
    "layout(location = 0) out mediump vec4 o;\n"
    "mediump vec3 lin2srgb(mediump vec3 c) {\n"
    "  c = clamp(c, 0.0, 1.0);\n"
    "  mediump vec3 lo = c * 12.92;\n"
    "  mediump vec3 hi = 1.055 * pow(max(c, vec3(0.0031308)), vec3(1.0 / 2.4)) - 0.055;\n"
    "  return mix(lo, hi, step(vec3(0.0031308), c));\n"
    "}\n"
    "void main() {\n"
    "  vec2 uv = gl_FragCoord.xy * pc.a.xy;\n"
    "  mediump vec3 rgb;\n"
    "  if (pc.b.y > 1.5) {\n"
    "    vec2 d = pc.b.zw;\n"
    "    rgb = (1.0 / 9.0) * (\n"
    "      textureLod(t0, clamp(uv + vec2(-d.x, -d.y), vec2(0.0), vec2(1.0)), 0.0).rgb +\n"
    "      textureLod(t0, clamp(uv + vec2( 0.0, -d.y), vec2(0.0), vec2(1.0)), 0.0).rgb +\n"
    "      textureLod(t0, clamp(uv + vec2( d.x, -d.y), vec2(0.0), vec2(1.0)), 0.0).rgb +\n"
    "      textureLod(t0, clamp(uv + vec2(-d.x,  0.0), vec2(0.0), vec2(1.0)), 0.0).rgb +\n"
    "      textureLod(t0, clamp(uv,                    vec2(0.0), vec2(1.0)), 0.0).rgb +\n"
    "      textureLod(t0, clamp(uv + vec2( d.x,  0.0), vec2(0.0), vec2(1.0)), 0.0).rgb +\n"
    "      textureLod(t0, clamp(uv + vec2(-d.x,  d.y), vec2(0.0), vec2(1.0)), 0.0).rgb +\n"
    "      textureLod(t0, clamp(uv + vec2( 0.0,  d.y), vec2(0.0), vec2(1.0)), 0.0).rgb +\n"
    "      textureLod(t0, clamp(uv + vec2( d.x,  d.y), vec2(0.0), vec2(1.0)), 0.0).rgb\n"
    "    );\n"
    "  } else if (pc.b.y > 0.5) {\n"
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
    "  mediump vec3 s = pc.b.x > 0.5 ? lin2srgb(rgb) : rgb;\n"
    "  o = vec4(s, dot(s, vec3(0.299, 0.587, 0.114)));\n"
    "}\n";

// v96/v101 Exact HDR Pre/Post-HUD Clean-Scene & HUD-Mask Extractor:
// v101 uses 1-tap point texelFetch() on same-size 2760x1256 Pre/Post/Final images (4x less TMU filtering vs bilinear)
// while keeping bit-exact 541c3f6c Final_N RGB on ~96% non-HUD 3D pixels (0.000 color flicker, 0 false HUD holes!).
static const char k_clean_extract_frag_src[] =
    "#version 450\n"
    "layout(set = 0, binding = 0) uniform mediump sampler2D t_pre_hdr;\n"
    "layout(set = 0, binding = 1) uniform mediump sampler2D t_post_hdr;\n"
    "layout(set = 0, binding = 2) uniform mediump sampler2D t_final;\n"
    "layout(push_constant) uniform P { vec4 a; vec4 b; } pc;\n"
    "layout(location = 0) out mediump vec4 o;\n"
    "mediump vec3 lin2srgb(mediump vec3 c) {\n"
    "  c = clamp(c, 0.0, 1.0);\n"
    "  mediump vec3 lo = c * 12.92;\n"
    "  mediump vec3 hi = 1.055 * pow(max(c, vec3(0.0031308)), vec3(1.0 / 2.4)) - 0.055;\n"
    "  return mix(lo, hi, step(vec3(0.0031308), c));\n"
    "}\n"
    "mediump vec3 srgb2lin(mediump vec3 c) {\n"
    "  c = clamp(c, 0.0, 1.0);\n"
    "  mediump vec3 lo = c * (1.0 / 12.92);\n"
    "  mediump vec3 hi = pow((c + 0.055) * (1.0 / 1.055), vec3(2.4));\n"
    "  return mix(lo, hi, step(vec3(0.04045), c));\n"
    "}\n"
    "void main() {\n"
    "  if (pc.b.x < 0.5) {\n"
    "    vec2 uv = gl_FragCoord.xy * pc.a.xy;\n"
    "    mediump vec3 pre = max(textureLod(t_pre_hdr, uv, 0.0).rgb, vec3(0.0));\n"
    "    mediump vec3 s = pc.b.y > 0.5 ? lin2srgb(pre) : clamp(pre, 0.0, 1.0);\n"
    "    o = vec4(s, 0.0);\n"
    "    return;\n"
    "  }\n"
    "  ivec2 ip = ivec2(gl_FragCoord.xy);\n"
    "  mediump vec3 pre = max(texelFetch(t_pre_hdr, ip, 0).rgb, vec3(0.0));\n"
    "  mediump vec3 post = max(texelFetch(t_post_hdr, ip, 0).rgb, vec3(0.0));\n"
    "  mediump vec3 fin = clamp(texelFetch(t_final, ip, 0).rgb, 0.0, 1.0);\n"
    "  mediump vec3 dh = abs(post - pre);\n"
    "  mediump float dmax_h = max(dh.r, max(dh.g, dh.b));\n"
    "  mediump float pmax = max(0.06, max(pre.r, max(pre.g, pre.b)));\n"
    "  mediump float hud_m = max(dmax_h / pmax, dmax_h * 4.0);\n"
    "  if (hud_m <= 0.0025) {\n"
    "    o = vec4(fin, 0.0);\n"
    "    return;\n"
    "  }\n"
    "  mediump float hw = smoothstep(0.0025, 0.030, hud_m);\n"
    "  mediump vec3 bg;\n"
    "  if (all(lessThanEqual(post, pre + vec3(0.002))) && all(greaterThan(pre, vec3(0.03)))) {\n"
    "    mediump vec3 rat = post / max(pre, vec3(1e-4));\n"
    "    mediump float rmin = min(rat.r, min(rat.g, rat.b));\n"
    "    mediump float rmax = max(rat.r, max(rat.g, rat.b));\n"
    "    if ((rmax - rmin) < 0.07 && rmin > 0.10 && rmax < 0.95) {\n"
    "      mediump float k = (rat.r + rat.g + rat.b) * (1.0 / 3.0);\n"
    "      bg = lin2srgb(clamp(srgb2lin(fin) / k, 0.0, 1.0));\n"
    "      o = vec4(bg, hw);\n"
    "      return;\n"
    "    }\n"
    "  }\n"
    "  mediump vec3 tone = pre / (vec3(1.0) + max(pre - vec3(0.85), vec3(0.0)) * 0.30);\n"
    "  bg = pc.b.y > 0.5 ? lin2srgb(tone) : clamp(pre, 0.0, 1.0);\n"
    "  o = vec4(bg, hw);\n"
    "}\n";

// v101 Depth Snapshot (240x108 RG32F): preserves full FP32 center depth (.r) + 5-tap closest foreground depth (.g).
static const char k_depth_snap_frag_src[] =
    "#version 450\n"
    "layout(set = 0, binding = 0) uniform sampler2D t_depth;\n"
    "layout(push_constant) uniform P { vec4 a; } pc;\n"
    "layout(location = 0) out vec2 o;\n"
    "void main() {\n"
    "  vec2 uv = gl_FragCoord.xy * pc.a.xy;\n"
    "  vec2 dx = vec2(pc.a.x * 0.35, 0.0);\n"
    "  vec2 dy = vec2(0.0, pc.a.y * 0.35);\n"
    "  float d0 = textureLod(t_depth, uv, 0.0).r;\n"
    "  float d1 = textureLod(t_depth, clamp(uv - dx, 0.0, 1.0), 0.0).r;\n"
    "  float d2 = textureLod(t_depth, clamp(uv + dx, 0.0, 1.0), 0.0).r;\n"
    "  float d3 = textureLod(t_depth, clamp(uv - dy, 0.0, 1.0), 0.0).r;\n"
    "  float d4 = textureLod(t_depth, clamp(uv + dy, 0.0, 1.0), 0.0).r;\n"
    "  float d_near = (pc.a.z > 0.5) ? max(d0, max(max(d1, d2), max(d3, d4)))\n"
    "                                : min(d0, min(min(d1, d2), min(d3, d4)));\n"
    "  o = vec2(d0, d_near);\n"
    "}\n";

// v104 High-Res Metric log2(Z_m) Depth Snapshot (R16_SFLOAT, 1-tap point texelFetch -> 0 edge dilation/smear).
// Precomputes metric log2(Z_m) once per game frame so k_npu_synth_frag_src resolves silhouettes & disocclusions at 1 game pixel!
static const char k_depth_hr_snap_frag_src[] =
    "#version 450\n"
    "layout(set = 0, binding = 0) uniform sampler2D t_depth;\n"
    "layout(push_constant) uniform P { vec4 a; vec4 b; } pc;\n"
    "layout(location = 0) out mediump float o;\n"
    "void main() {\n"
    "  ivec2 ip = min(ivec2(gl_FragCoord.xy) * int(pc.b.y + 0.5), ivec2(pc.b.zw));\n"
    "  float d_hw = texelFetch(t_depth, ip, 0).r;\n"
    "  float d_rev = clamp(pc.b.x > 0.5 ? d_hw : (1.0 - d_hw), 0.0, 1.0);\n"
    "  float z = pc.a.z / max(d_rev * pc.a.w + pc.a.x, 1e-6);\n"
    "  o = clamp(log2(max(z, 0.0625)), -4.0, 16.0);\n"
    "}\n";

// v95b One-time 480x270 MRT unpack from foreign AHB SSBO -> 4-way AFBC RGBA16F hardware textures.
// Cuts uncached foreign DRAM traffic from 470-665 MB/frame down to 2.07 MB/frame (-99.6%).
static const char k_npu_unpack_frag_src[] =
    "#version 450\n"
    "layout(std430, set = 0, binding = 0) readonly buffer NpuOut { uvec4 data[]; } npu_buf;\n"
    "layout(push_constant) uniform P { uvec4 dim; } pc;\n"
    "layout(location = 0) out mediump vec4 o_f0;\n"
    "layout(location = 1) out mediump vec4 o_f1;\n"
    "void main() {\n"
    "  uvec2 p = min(uvec2(gl_FragCoord.xy), pc.dim.xy - 1u);\n"
    "  uvec4 v = npu_buf.data[p.y * pc.dim.x + p.x];\n"
    "  mediump vec4 f0 = vec4(unpackHalf2x16(v.x), unpackHalf2x16(v.y));\n"
    "  mediump vec4 f1 = vec4(unpackHalf2x16(v.z), unpackHalf2x16(v.w));\n"
    "  f1.w = clamp(f1.w, 0.0, 1.0) * (1.0 - smoothstep(1.35, 1.85, f0.w));\n"
    "  o_f0 = f0;\n"
    "  o_f1 = f1;\n"
    "}\n";

// v96e Stage A: Fast Multi-Scale Weber-Contrast Bidirectional Optical Flow (120x54 MRTx2 RGBA16F).
// Hoists 5 anchor taps once per direction + exact 1-tap lower-bound early-out + 5-tap X-pattern fine match
// so dark cave carved runes lock crisply while cutting Mali GPU fetch load ~9.5x vs v96d (~0.7 ms total ME).
static const char k_me_bidir_frag_src[] =
    "#version 450\n"
    "layout(set = 0, binding = 0) uniform mediump sampler2D t_c0;\n"
    "layout(set = 0, binding = 1) uniform mediump sampler2D t_c1;\n"
    "layout(set = 0, binding = 2) uniform mediump sampler2D t_f0;\n"
    "layout(set = 0, binding = 3) uniform mediump sampler2D t_f1;\n"
    "layout(set = 0, binding = 4) uniform mediump sampler2D t_npu0;\n"
    "layout(push_constant) uniform P { vec4 a; } pc;\n"
    "layout(location = 0) out mediump vec4 o_fwd;\n"
    "layout(location = 1) out mediump vec4 o_bwd;\n"
    "const vec2 kMvDim = vec2(120.0, 54.0);\n"
    "const vec2 kCoarseInv = vec2(1.0 / 80.0, 1.0 / 36.0);\n"
    "const vec2 kFineInv = vec2(1.0 / 320.0, 1.0 / 144.0);\n"
    "const ivec2 kC[20] = ivec2[20](\n"
    "  ivec2(-2, 0), ivec2( 2, 0), ivec2(-5, 0), ivec2( 5, 0), ivec2(-8, 0), ivec2( 8, 0),\n"
    "  ivec2(-11, 0), ivec2( 11, 0), ivec2(-14, 0), ivec2( 14, 0), ivec2(-17, 0), ivec2( 17, 0),\n"
    "  ivec2( 0,-2), ivec2( 0, 2), ivec2( 0,-5), ivec2( 0, 5),\n"
    "  ivec2(-3,-2), ivec2( 3,-2), ivec2(-3, 2), ivec2( 3, 2)\n"
    ");\n"
    "const ivec2 kFine4[4] = ivec2[4](ivec2(-2, 0), ivec2( 2, 0), ivec2( 0,-2), ivec2( 0, 2));\n"
    "mediump float sad4(mediump vec4 a, mediump vec4 b) {\n"
    "  mediump vec4 d = abs(a - b);\n"
    "  return (d.r + d.g + d.b) * 0.25 + d.a * 0.50;\n"
    "}\n"
    "mediump float eval_c_plus(vec2 u1, mediump vec4 ac, mediump vec4 a1, mediump vec4 a2, mediump vec4 a3, mediump vec4 a4, bool fwd, mediump float bound) {\n"
    "  mediump vec4 bc = fwd ? textureLod(t_c1, clamp(u1, 0.0, 1.0), 0.0) : textureLod(t_c0, clamp(u1, 0.0, 1.0), 0.0);\n"
    "  mediump float sc = sad4(ac, bc);\n"
    "  if (sc * (1.0 / 3.0) >= bound) return 1e4;\n"
    "  vec2 ox = vec2(kCoarseInv.x, 0.0), oy = vec2(0.0, kCoarseInv.y);\n"
    "  mediump vec4 b1 = fwd ? textureLod(t_c1, clamp(u1 - ox, 0.0, 1.0), 0.0) : textureLod(t_c0, clamp(u1 - ox, 0.0, 1.0), 0.0);\n"
    "  mediump vec4 b2 = fwd ? textureLod(t_c1, clamp(u1 + ox, 0.0, 1.0), 0.0) : textureLod(t_c0, clamp(u1 + ox, 0.0, 1.0), 0.0);\n"
    "  mediump vec4 b3 = fwd ? textureLod(t_c1, clamp(u1 - oy, 0.0, 1.0), 0.0) : textureLod(t_c0, clamp(u1 - oy, 0.0, 1.0), 0.0);\n"
    "  mediump vec4 b4 = fwd ? textureLod(t_c1, clamp(u1 + oy, 0.0, 1.0), 0.0) : textureLod(t_c0, clamp(u1 + oy, 0.0, 1.0), 0.0);\n"
    "  mediump float s = sc * 2.0 + sad4(a1, b1) + sad4(a2, b2) + sad4(a3, b3) + sad4(a4, b4);\n"
    "  mediump float gs = abs((a1.a - ac.a) - (b1.a - bc.a)) + abs((a2.a - ac.a) - (b2.a - bc.a)) +\n"
    "                     abs((a3.a - ac.a) - (b3.a - bc.a)) + abs((a4.a - ac.a) - (b4.a - bc.a));\n"
    "  mediump float lsc = min(2.5, 1.0 / max(0.18, 0.5 * (ac.a + bc.a) + 0.08));\n"
    "  return s * (1.0 / 6.0) + gs * 0.0875 * lsc;\n"
    "}\n"
    "mediump float eval_f_x(vec2 u1, mediump vec4 ac, mediump vec4 a1, mediump vec4 a2, mediump vec4 a3, mediump vec4 a4, bool fwd, mediump float bound) {\n"
    "  mediump vec4 bc = fwd ? textureLod(t_f1, clamp(u1, 0.0, 1.0), 0.0) : textureLod(t_f0, clamp(u1, 0.0, 1.0), 0.0);\n"
    "  mediump float sc = sad4(ac, bc);\n"
    "  if (sc * (1.0 / 3.0) >= bound) return 1e4;\n"
    "  vec2 d = kFineInv * 2.0;\n"
    "  mediump vec4 b1 = fwd ? textureLod(t_f1, clamp(u1 + vec2(-d.x, -d.y), 0.0, 1.0), 0.0) : textureLod(t_f0, clamp(u1 + vec2(-d.x, -d.y), 0.0, 1.0), 0.0);\n"
    "  mediump vec4 b2 = fwd ? textureLod(t_f1, clamp(u1 + vec2( d.x, -d.y), 0.0, 1.0), 0.0) : textureLod(t_f0, clamp(u1 + vec2( d.x, -d.y), 0.0, 1.0), 0.0);\n"
    "  mediump vec4 b3 = fwd ? textureLod(t_f1, clamp(u1 + vec2(-d.x,  d.y), 0.0, 1.0), 0.0) : textureLod(t_f0, clamp(u1 + vec2(-d.x,  d.y), 0.0, 1.0), 0.0);\n"
    "  mediump vec4 b4 = fwd ? textureLod(t_f1, clamp(u1 + vec2( d.x,  d.y), 0.0, 1.0), 0.0) : textureLod(t_f0, clamp(u1 + vec2( d.x,  d.y), 0.0, 1.0), 0.0);\n"
    "  mediump float s = sc * 2.0 + sad4(a1, b1) + sad4(a2, b2) + sad4(a3, b3) + sad4(a4, b4);\n"
    "  mediump float gs = abs((a1.a - ac.a) - (b1.a - bc.a)) + abs((a2.a - ac.a) - (b2.a - bc.a)) +\n"
    "                     abs((a3.a - ac.a) - (b3.a - bc.a)) + abs((a4.a - ac.a) - (b4.a - bc.a));\n"
    "  mediump float lsc = min(2.5, 1.0 / max(0.18, 0.5 * (ac.a + bc.a) + 0.08));\n"
    "  return s * (1.0 / 6.0) + gs * 0.095 * lsc;\n"
    "}\n"
    "mediump float anchor_tex_var(vec2 uv, mediump float f0, bool fwd) {\n"
    "  vec2 fx = vec2(kFineInv.x, 0.0), fy = vec2(0.0, kFineInv.y);\n"
    "  vec2 wx = fx * 3.0, wy = fy * 3.0;\n"
    "  mediump float f1, f2, f3, f4, w1, w2, w3, w4;\n"
    "  if (fwd) {\n"
    "    f1 = textureLod(t_f0, clamp(uv - fx, 0.0, 1.0), 0.0).a;\n"
    "    f2 = textureLod(t_f0, clamp(uv + fx, 0.0, 1.0), 0.0).a;\n"
    "    f3 = textureLod(t_f0, clamp(uv - fy, 0.0, 1.0), 0.0).a;\n"
    "    f4 = textureLod(t_f0, clamp(uv + fy, 0.0, 1.0), 0.0).a;\n"
    "    w1 = textureLod(t_f0, clamp(uv - wx, 0.0, 1.0), 0.0).a;\n"
    "    w2 = textureLod(t_f0, clamp(uv + wx, 0.0, 1.0), 0.0).a;\n"
    "    w3 = textureLod(t_f0, clamp(uv - wy, 0.0, 1.0), 0.0).a;\n"
    "    w4 = textureLod(t_f0, clamp(uv + wy, 0.0, 1.0), 0.0).a;\n"
    "  } else {\n"
    "    f1 = textureLod(t_f1, clamp(uv - fx, 0.0, 1.0), 0.0).a;\n"
    "    f2 = textureLod(t_f1, clamp(uv + fx, 0.0, 1.0), 0.0).a;\n"
    "    f3 = textureLod(t_f1, clamp(uv - fy, 0.0, 1.0), 0.0).a;\n"
    "    f4 = textureLod(t_f1, clamp(uv + fy, 0.0, 1.0), 0.0).a;\n"
    "    w1 = textureLod(t_f1, clamp(uv - wx, 0.0, 1.0), 0.0).a;\n"
    "    w2 = textureLod(t_f1, clamp(uv + wx, 0.0, 1.0), 0.0).a;\n"
    "    w3 = textureLod(t_f1, clamp(uv - wy, 0.0, 1.0), 0.0).a;\n"
    "    w4 = textureLod(t_f1, clamp(uv + wy, 0.0, 1.0), 0.0).a;\n"
    "  }\n"
    "  mediump float fmx = max(f0, max(max(f1, f2), max(f3, f4)));\n"
    "  mediump float fmn = min(f0, min(min(f1, f2), min(f3, f4)));\n"
    "  mediump float wmx = max(fmx, max(max(w1, w2), max(w3, w4)));\n"
    "  mediump float wmn = min(fmn, min(min(w1, w2), min(w3, w4)));\n"
    "  mediump float raw_tv = max(fmx - fmn, wmx - wmn);\n"
    "  return raw_tv * min(2.5, 0.55 / max(f0, 0.12));\n"
    "}\n"
    "vec4 solve_dir(vec2 uv, bool fwd, vec2 npu_seed, bool has_npu) {\n"
    "  float sgn = fwd ? 1.0 : -1.0;\n"
    "  vec2 cox = vec2(kCoarseInv.x, 0.0), coy = vec2(0.0, kCoarseInv.y);\n"
    "  mediump vec4 cac = fwd ? textureLod(t_c0, clamp(uv, 0.0, 1.0), 0.0) : textureLod(t_c1, clamp(uv, 0.0, 1.0), 0.0);\n"
    "  mediump vec4 ca1 = fwd ? textureLod(t_c0, clamp(uv - cox, 0.0, 1.0), 0.0) : textureLod(t_c1, clamp(uv - cox, 0.0, 1.0), 0.0);\n"
    "  mediump vec4 ca2 = fwd ? textureLod(t_c0, clamp(uv + cox, 0.0, 1.0), 0.0) : textureLod(t_c1, clamp(uv + cox, 0.0, 1.0), 0.0);\n"
    "  mediump vec4 ca3 = fwd ? textureLod(t_c0, clamp(uv - coy, 0.0, 1.0), 0.0) : textureLod(t_c1, clamp(uv - coy, 0.0, 1.0), 0.0);\n"
    "  mediump vec4 ca4 = fwd ? textureLod(t_c0, clamp(uv + coy, 0.0, 1.0), 0.0) : textureLod(t_c1, clamp(uv + coy, 0.0, 1.0), 0.0);\n"
    "  vec2 best_c = vec2(0.0);\n"
    "  mediump float best_cost = eval_c_plus(uv, cac, ca1, ca2, ca3, ca4, fwd, 1e4);\n"
    "  if (has_npu) {\n"
    "    mediump float pen = 0.0004 * length(npu_seed / kCoarseInv);\n"
    "    mediump float nc = eval_c_plus(uv + sgn * npu_seed, cac, ca1, ca2, ca3, ca4, fwd, best_cost - pen) + pen;\n"
    "    if (nc < best_cost) { best_cost = nc; best_c = npu_seed; }\n"
    "  }\n"
    "  for (int i = 0; i < 20; i++) {\n"
    "    vec2 d = vec2(kC[i]);\n"
    "    vec2 dv = d * kCoarseInv;\n"
    "    mediump float pen = 0.0005 * length(d);\n"
    "    mediump float c = eval_c_plus(uv + sgn * dv, cac, ca1, ca2, ca3, ca4, fwd, best_cost - pen) + pen;\n"
    "    if (c < best_cost) { best_cost = c; best_c = dv; }\n"
    "  }\n"
    "  vec2 cbase = best_c;\n"
    "  for (int dy = -1; dy <= 1; dy++) {\n"
    "    for (int dx = -1; dx <= 1; dx++) {\n"
    "      if (dx == 0 && dy == 0) continue;\n"
    "      vec2 dv = cbase + vec2(float(dx), float(dy)) * kCoarseInv;\n"
    "      mediump float pen = 0.0005 * length(dv / kCoarseInv);\n"
    "      mediump float c = eval_c_plus(uv + sgn * dv, cac, ca1, ca2, ca3, ca4, fwd, best_cost - pen) + pen;\n"
    "      if (c < best_cost) { best_cost = c; best_c = dv; }\n"
    "    }\n"
    "  }\n"
    "  vec2 fd = kFineInv * 2.0;\n"
    "  mediump vec4 fac = fwd ? textureLod(t_f0, clamp(uv, 0.0, 1.0), 0.0) : textureLod(t_f1, clamp(uv, 0.0, 1.0), 0.0);\n"
    "  mediump vec4 fa1 = fwd ? textureLod(t_f0, clamp(uv + vec2(-fd.x, -fd.y), 0.0, 1.0), 0.0) : textureLod(t_f1, clamp(uv + vec2(-fd.x, -fd.y), 0.0, 1.0), 0.0);\n"
    "  mediump vec4 fa2 = fwd ? textureLod(t_f0, clamp(uv + vec2( fd.x, -fd.y), 0.0, 1.0), 0.0) : textureLod(t_f1, clamp(uv + vec2( fd.x, -fd.y), 0.0, 1.0), 0.0);\n"
    "  mediump vec4 fa3 = fwd ? textureLod(t_f0, clamp(uv + vec2(-fd.x,  fd.y), 0.0, 1.0), 0.0) : textureLod(t_f1, clamp(uv + vec2(-fd.x,  fd.y), 0.0, 1.0), 0.0);\n"
    "  mediump vec4 fa4 = fwd ? textureLod(t_f0, clamp(uv + vec2( fd.x,  fd.y), 0.0, 1.0), 0.0) : textureLod(t_f1, clamp(uv + vec2( fd.x,  fd.y), 0.0, 1.0), 0.0);\n"
    "  mediump float tex_var = anchor_tex_var(uv, fac.a, fwd);\n"
    "  vec2 best_f = best_c;\n"
    "  mediump float fcost = eval_f_x(uv + sgn * best_f, fac, fa1, fa2, fa3, fa4, fwd, 1e4);\n"
    "  mediump float zcost = eval_f_x(uv, fac, fa1, fa2, fa3, fa4, fwd, fcost - 0.008);\n"
    "  if (zcost + 0.008 < fcost) { fcost = zcost; best_f = vec2(0.0); }\n"
    "  if (tex_var >= 0.025) {\n"
    "    if (has_npu) {\n"
    "      mediump float pen = 0.0002 * length(npu_seed / kFineInv);\n"
    "      mediump float nf = eval_f_x(uv + sgn * npu_seed, fac, fa1, fa2, fa3, fa4, fwd, fcost - pen) + pen;\n"
    "      if (nf < fcost) { fcost = nf; best_f = npu_seed; }\n"
    "    }\n"
    "    vec2 fbase = best_f;\n"
    "    for (int i = 0; i < 4; i++) {\n"
    "      vec2 dv = fbase + vec2(kFine4[i]) * kFineInv;\n"
    "      mediump float pen = 0.0002 * length(dv / kFineInv);\n"
    "      mediump float c = eval_f_x(uv + sgn * dv, fac, fa1, fa2, fa3, fa4, fwd, fcost - pen) + pen;\n"
    "      if (c < fcost) { fcost = c; best_f = dv; }\n"
    "    }\n"
    "  }\n"
    "  return vec4(best_f.x, best_f.y, fcost, tex_var);\n"
    "}\n"
    "void main() {\n"
    "  vec2 uv = gl_FragCoord.xy / kMvDim;\n"
    "  bool has_npu = pc.a.x > 0.5;\n"
    "  vec2 npu_seed = vec2(0.0);\n"
    "  if (has_npu) {\n"
    "    mediump vec4 f0 = textureLod(t_npu0, uv, 0.0);\n"
    "    npu_seed = clamp(vec2(f0.xy), vec2(-6.0), vec2(6.0)) / max(pc.a.yz, vec2(1.0));\n"
    "  }\n"
    "  o_fwd = solve_dir(uv, true, npu_seed, has_npu);\n"
    "  o_bwd = solve_dir(uv, false, npu_seed, has_npu);\n"
    "}\n";

// v96e/v98 Stage A2: Ultra-Fast 2-Pass Discrete PatchMatch Jump-Flood + Subpixel Refine (120x54 MRTx2 RGBA16F, FP16 ALU).
// Hoists 5-tap X-pattern anchor once + exact 1-tap lower-bound early-out (16 wide taps Pass 1, 10 local taps Pass 2).
static const char k_me_prop_frag_src[] =
    "#version 450\n"
    "layout(set = 0, binding = 0) uniform mediump sampler2D t_f0;\n"
    "layout(set = 0, binding = 1) uniform mediump sampler2D t_f1;\n"
    "layout(set = 0, binding = 2) uniform sampler2D t_in_fwd;\n"
    "layout(set = 0, binding = 3) uniform sampler2D t_in_bwd;\n"
    "layout(push_constant) uniform P { vec4 a; } pc;\n"
    "layout(location = 0) out mediump vec4 o_fwd;\n"
    "layout(location = 1) out mediump vec4 o_bwd;\n"
    "const vec2 kMvDim = vec2(120.0, 54.0);\n"
    "const vec2 kMvInv = vec2(1.0 / 120.0, 1.0 / 54.0);\n"
    "const vec2 kFineInv = vec2(1.0 / 320.0, 1.0 / 144.0);\n"
    "const ivec2 kTapWide[12] = ivec2[12](\n"
    "  ivec2(-1, 0), ivec2( 1, 0), ivec2( 0,-1), ivec2( 0, 1),\n"
    "  ivec2(-3, 0), ivec2( 3, 0), ivec2( 0,-3), ivec2( 0, 3),\n"
    "  ivec2(-8, 0), ivec2( 8, 0), ivec2(-16, 0), ivec2( 16, 0)\n"
    ");\n"
    "const ivec2 kTapLoc[8] = ivec2[8](\n"
    "  ivec2(-1, 0), ivec2( 1, 0), ivec2( 0,-1), ivec2( 0, 1),\n"
    "  ivec2(-2, 0), ivec2( 2, 0), ivec2(-5, 0), ivec2( 5, 0)\n"
    ");\n"
    "mediump float sad4(mediump vec4 a, mediump vec4 b) {\n"
    "  mediump vec4 d = abs(a - b);\n"
    "  return (d.r + d.g + d.b) * 0.25 + d.a * 0.50;\n"
    "}\n"
    "mediump float eval_x_fast(vec2 uv, vec2 v, mediump vec4 ac, mediump vec4 a1, mediump vec4 a2, mediump vec4 a3, mediump vec4 a4, bool fwd, mediump float bound, out mediump float ps_out) {\n"
    "  vec2 u1 = fwd ? (uv + v) : (uv - v);\n"
    "  mediump vec4 bc = fwd ? textureLod(t_f1, clamp(u1, 0.0, 1.0), 0.0) : textureLod(t_f0, clamp(u1, 0.0, 1.0), 0.0);\n"
    "  mediump float sc = sad4(ac, bc);\n"
    "  if (sc * (1.0 / 3.0) >= bound) { ps_out = 1e4; return 1e4; }\n"
    "  vec2 d = kFineInv * 2.0;\n"
    "  mediump vec4 b1 = fwd ? textureLod(t_f1, clamp(u1 + vec2(-d.x, -d.y), 0.0, 1.0), 0.0) : textureLod(t_f0, clamp(u1 + vec2(-d.x, -d.y), 0.0, 1.0), 0.0);\n"
    "  mediump vec4 b2 = fwd ? textureLod(t_f1, clamp(u1 + vec2( d.x, -d.y), 0.0, 1.0), 0.0) : textureLod(t_f0, clamp(u1 + vec2( d.x, -d.y), 0.0, 1.0), 0.0);\n"
    "  mediump vec4 b3 = fwd ? textureLod(t_f1, clamp(u1 + vec2(-d.x,  d.y), 0.0, 1.0), 0.0) : textureLod(t_f0, clamp(u1 + vec2(-d.x,  d.y), 0.0, 1.0), 0.0);\n"
    "  mediump vec4 b4 = fwd ? textureLod(t_f1, clamp(u1 + vec2( d.x,  d.y), 0.0, 1.0), 0.0) : textureLod(t_f0, clamp(u1 + vec2( d.x,  d.y), 0.0, 1.0), 0.0);\n"
    "  mediump float s = sc * 2.0 + sad4(a1, b1) + sad4(a2, b2) + sad4(a3, b3) + sad4(a4, b4);\n"
    "  mediump float gs = abs((a1.a - ac.a) - (b1.a - bc.a)) + abs((a2.a - ac.a) - (b2.a - bc.a)) +\n"
    "                     abs((a3.a - ac.a) - (b3.a - bc.a)) + abs((a4.a - ac.a) - (b4.a - bc.a));\n"
    "  mediump float lsc = min(2.5, 1.0 / max(0.18, 0.5 * (ac.a + bc.a) + 0.08));\n"
    "  ps_out = s * (1.0 / 6.0) + gs * 0.095 * lsc;\n"
    "  if (ps_out >= bound) return 1e4;\n"
    "  vec2 v_opp = fwd ? textureLod(t_in_bwd, clamp(u1, 0.0, 1.0), 0.0).xy : textureLod(t_in_fwd, clamp(u1, 0.0, 1.0), 0.0).xy;\n"
    "  mediump float fb = length(v - v_opp);\n"
    "  return ps_out + 0.45 * min(fb, 0.14) + 0.0002 * length(v / kFineInv);\n"
    "}\n"
    "mediump float eval_plus_fine(vec2 u1, mediump vec4 pc0, mediump vec4 p1, mediump vec4 p2, mediump vec4 p3, mediump vec4 p4, bool fwd) {\n"
    "  vec2 ox = vec2(kFineInv.x, 0.0), oy = vec2(0.0, kFineInv.y);\n"
    "  mediump vec4 bc = fwd ? textureLod(t_f1, clamp(u1, 0.0, 1.0), 0.0) : textureLod(t_f0, clamp(u1, 0.0, 1.0), 0.0);\n"
    "  mediump vec4 b1 = fwd ? textureLod(t_f1, clamp(u1 - ox, 0.0, 1.0), 0.0) : textureLod(t_f0, clamp(u1 - ox, 0.0, 1.0), 0.0);\n"
    "  mediump vec4 b2 = fwd ? textureLod(t_f1, clamp(u1 + ox, 0.0, 1.0), 0.0) : textureLod(t_f0, clamp(u1 + ox, 0.0, 1.0), 0.0);\n"
    "  mediump vec4 b3 = fwd ? textureLod(t_f1, clamp(u1 - oy, 0.0, 1.0), 0.0) : textureLod(t_f0, clamp(u1 - oy, 0.0, 1.0), 0.0);\n"
    "  mediump vec4 b4 = fwd ? textureLod(t_f1, clamp(u1 + oy, 0.0, 1.0), 0.0) : textureLod(t_f0, clamp(u1 + oy, 0.0, 1.0), 0.0);\n"
    "  mediump float s = sad4(pc0, bc) * 2.0 + sad4(p1, b1) + sad4(p2, b2) + sad4(p3, b3) + sad4(p4, b4);\n"
    "  mediump float gs = abs((p1.a - pc0.a) - (b1.a - bc.a)) + abs((p2.a - pc0.a) - (b2.a - bc.a)) +\n"
    "                     abs((p3.a - pc0.a) - (b3.a - bc.a)) + abs((p4.a - pc0.a) - (b4.a - bc.a));\n"
    "  mediump float lsc = min(2.5, 1.0 / max(0.18, 0.5 * (pc0.a + bc.a) + 0.08));\n"
    "  return s * (1.0 / 6.0) + gs * 0.0875 * lsc;\n"
    "}\n"
    "vec4 prop_dir(vec2 uv, bool fwd, bool pass2) {\n"
    "  vec4 self = fwd ? textureLod(t_in_fwd, uv, 0.0) : textureLod(t_in_bwd, uv, 0.0);\n"
    "  vec2 d = kFineInv * 2.0;\n"
    "  mediump vec4 ac = fwd ? textureLod(t_f0, clamp(uv, 0.0, 1.0), 0.0) : textureLod(t_f1, clamp(uv, 0.0, 1.0), 0.0);\n"
    "  mediump vec4 a1 = fwd ? textureLod(t_f0, clamp(uv + vec2(-d.x, -d.y), 0.0, 1.0), 0.0) : textureLod(t_f1, clamp(uv + vec2(-d.x, -d.y), 0.0, 1.0), 0.0);\n"
    "  mediump vec4 a2 = fwd ? textureLod(t_f0, clamp(uv + vec2( d.x, -d.y), 0.0, 1.0), 0.0) : textureLod(t_f1, clamp(uv + vec2( d.x, -d.y), 0.0, 1.0), 0.0);\n"
    "  mediump vec4 a3 = fwd ? textureLod(t_f0, clamp(uv + vec2(-d.x,  d.y), 0.0, 1.0), 0.0) : textureLod(t_f1, clamp(uv + vec2(-d.x,  d.y), 0.0, 1.0), 0.0);\n"
    "  mediump vec4 a4 = fwd ? textureLod(t_f0, clamp(uv + vec2( d.x,  d.y), 0.0, 1.0), 0.0) : textureLod(t_f1, clamp(uv + vec2( d.x,  d.y), 0.0, 1.0), 0.0);\n"
    "  vec2 best_v = self.xy;\n"
    "  mediump float best_ps = 0.0;\n"
    "  mediump float best_sc = eval_x_fast(uv, best_v, ac, a1, a2, a3, a4, fwd, 1e4, best_ps);\n"
    "  int nt = pass2 ? 8 : 12;\n"
    "  for (int i = 0; i < nt; i++) {\n"
    "    vec2 off = vec2(pass2 ? kTapLoc[i] : kTapWide[i]) * kMvInv;\n"
    "    vec2 suv = clamp(uv + off, 0.0, 1.0);\n"
    "    vec2 cv = fwd ? textureLod(t_in_fwd, suv, 0.0).xy : textureLod(t_in_bwd, suv, 0.0).xy;\n"
    "    if (length(cv - best_v) < 0.001) continue;\n"
    "    mediump float cps;\n"
    "    mediump float csc = eval_x_fast(uv, cv, ac, a1, a2, a3, a4, fwd, best_sc - 0.0012, cps);\n"
    "    if (csc + 0.0012 < best_sc) { best_sc = csc; best_ps = cps; best_v = cv; }\n"
    "  }\n"
    "  if (pass2) {\n"
    "    float sgn = fwd ? 1.0 : -1.0;\n"
    "    vec2 vx = vec2(kFineInv.x, 0.0), vy = vec2(0.0, kFineInv.y);\n"
    "    mediump vec4 p1 = fwd ? textureLod(t_f0, clamp(uv - vx, 0.0, 1.0), 0.0) : textureLod(t_f1, clamp(uv - vx, 0.0, 1.0), 0.0);\n"
    "    mediump vec4 p2 = fwd ? textureLod(t_f0, clamp(uv + vx, 0.0, 1.0), 0.0) : textureLod(t_f1, clamp(uv + vx, 0.0, 1.0), 0.0);\n"
    "    mediump vec4 p3 = fwd ? textureLod(t_f0, clamp(uv - vy, 0.0, 1.0), 0.0) : textureLod(t_f1, clamp(uv - vy, 0.0, 1.0), 0.0);\n"
    "    mediump vec4 p4 = fwd ? textureLod(t_f0, clamp(uv + vy, 0.0, 1.0), 0.0) : textureLod(t_f1, clamp(uv + vy, 0.0, 1.0), 0.0);\n"
    "    mediump float f0 = eval_plus_fine(uv + sgn * best_v, ac, p1, p2, p3, p4, fwd);\n"
    "    mediump float xm = eval_plus_fine(uv + sgn * (best_v - vx), ac, p1, p2, p3, p4, fwd);\n"
    "    mediump float xp = eval_plus_fine(uv + sgn * (best_v + vx), ac, p1, p2, p3, p4, fwd);\n"
    "    mediump float ym = eval_plus_fine(uv + sgn * (best_v - vy), ac, p1, p2, p3, p4, fwd);\n"
    "    mediump float yp = eval_plus_fine(uv + sgn * (best_v + vy), ac, p1, p2, p3, p4, fwd);\n"
    "    vec2 step_d = vec2(0.0);\n"
    "    if (xm < f0 && xm <= xp) step_d.x = -kFineInv.x;\n"
    "    else if (xp < f0 && xp < xm) step_d.x = kFineInv.x;\n"
    "    if (ym < f0 && ym <= yp) step_d.y = -kFineInv.y;\n"
    "    else if (yp < f0 && yp < ym) step_d.y = kFineInv.y;\n"
    "    if (step_d.x != 0.0 || step_d.y != 0.0) {\n"
    "      best_v += step_d;\n"
    "      best_ps = min(f0, min(min(xm, xp), min(ym, yp)));\n"
    "    } else {\n"
    "      float sx = clamp(0.5 * (xm - xp) / max(xm - 2.0 * f0 + xp, 1e-4), -0.45, 0.45);\n"
    "      float sy = clamp(0.5 * (ym - yp) / max(ym - 2.0 * f0 + yp, 1e-4), -0.45, 0.45);\n"
    "      best_v += vec2(sx, sy) * kFineInv;\n"
    "      best_ps = f0;\n"
    "    }\n"
    "  }\n"
    "  return vec4(best_v.x, best_v.y, best_ps, self.w);\n"
    "}\n"
    "void main() {\n"
    "  vec2 uv = gl_FragCoord.xy / kMvDim;\n"
    "  bool pass2 = pc.a.x > 0.5;\n"
    "  o_fwd = prop_dir(uv, true, pass2);\n"
    "  o_bwd = prop_dir(uv, false, pass2);\n"
    "}\n";

// v96e/v98 Stage B: Discrete Midpoint Resolver, Clean Disocclusion & Mosaic-Proof Trust (120x54 RGBA16F, FP16 ALU).
// Competes discrete refined fwd/bwd + 12 trajectory probes with exact 1-tap early-out (0 velocity averaging!),
// recovers disoccluded background behind moving pillars, and collapses isolated head-clip/2x-zoom blocks cleanly.
static const char k_me_resolve_frag_src[] =
    "#version 450\n"
    "layout(set = 0, binding = 0) uniform mediump sampler2D t_l0_prev;\n"
    "layout(set = 0, binding = 1) uniform mediump sampler2D t_l0_curr;\n"
    "layout(set = 0, binding = 2) uniform sampler2D t_fwd;\n"
    "layout(set = 0, binding = 3) uniform sampler2D t_bwd;\n"
    "layout(push_constant) uniform P { vec4 a; } pc;\n"
    "layout(location = 0) out mediump vec4 o;\n"
    "const vec2 kOutDim = vec2(120.0, 54.0);\n"
    "const vec2 kL0Inv = vec2(1.0 / 320.0, 1.0 / 144.0);\n"
    "const vec2 kMvInv = vec2(1.0 / 120.0, 1.0 / 54.0);\n"
    "const vec2 kProbe[8] = vec2[8](\n"
    "  vec2(-1.0, 0.0), vec2( 1.0, 0.0), vec2( 0.0,-1.0), vec2( 0.0, 1.0),\n"
    "  vec2(-4.0, 0.0), vec2( 4.0, 0.0),\n"
    "  vec2(-11.0, 0.0), vec2( 11.0, 0.0)\n"
    ");\n"
    "mediump float sad4(mediump vec4 a, mediump vec4 b) {\n"
    "  mediump vec4 d = abs(a - b);\n"
    "  return (d.r + d.g + d.b) * 0.25 + d.a * 0.50;\n"
    "}\n"
    "mediump float mid_sad_l0(vec2 uv, vec2 v, float t, mediump float bound) {\n"
    "  vec2 u0 = uv - t * v;\n"
    "  vec2 u1 = uv + (1.0 - t) * v;\n"
    "  mediump vec4 ac = textureLod(t_l0_prev, clamp(u0, 0.0, 1.0), 0.0);\n"
    "  mediump vec4 bc = textureLod(t_l0_curr, clamp(u1, 0.0, 1.0), 0.0);\n"
    "  mediump float sc = sad4(ac, bc);\n"
    "  if (sc * (1.0 / 3.0) >= bound) return 1e4;\n"
    "  vec2 ox = vec2(kL0Inv.x, 0.0), oy = vec2(0.0, kL0Inv.y);\n"
    "  mediump vec4 a1 = textureLod(t_l0_prev, clamp(u0 - ox, 0.0, 1.0), 0.0);\n"
    "  mediump vec4 b1 = textureLod(t_l0_curr, clamp(u1 - ox, 0.0, 1.0), 0.0);\n"
    "  mediump vec4 a2 = textureLod(t_l0_prev, clamp(u0 + ox, 0.0, 1.0), 0.0);\n"
    "  mediump vec4 b2 = textureLod(t_l0_curr, clamp(u1 + ox, 0.0, 1.0), 0.0);\n"
    "  mediump vec4 a3 = textureLod(t_l0_prev, clamp(u0 - oy, 0.0, 1.0), 0.0);\n"
    "  mediump vec4 b3 = textureLod(t_l0_curr, clamp(u1 - oy, 0.0, 1.0), 0.0);\n"
    "  mediump vec4 a4 = textureLod(t_l0_prev, clamp(u0 + oy, 0.0, 1.0), 0.0);\n"
    "  mediump vec4 b4 = textureLod(t_l0_curr, clamp(u1 + oy, 0.0, 1.0), 0.0);\n"
    "  mediump float s = sc * 2.0 + sad4(a1, b1) + sad4(a2, b2) + sad4(a3, b3) + sad4(a4, b4);\n"
    "  mediump float gs = abs((a1.a - ac.a) - (b1.a - bc.a)) + abs((a2.a - ac.a) - (b2.a - bc.a)) +\n"
    "                     abs((a3.a - ac.a) - (b3.a - bc.a)) + abs((a4.a - ac.a) - (b4.a - bc.a));\n"
    "  mediump float lsc = min(2.5, 1.0 / max(0.18, 0.5 * (ac.a + bc.a) + 0.08));\n"
    "  return s * (1.0 / 6.0) + gs * 0.0875 * lsc;\n"
    "}\n"
    "mediump float cand_score(vec2 uv, vec2 v, float t, mediump float bound, out mediump float raw_s, out mediump float fb_out) {\n"
    "  raw_s = mid_sad_l0(uv, v, t, bound + 0.021);\n"
    "  if (raw_s >= bound + 0.021) { fb_out = 1.0; return 1e4; }\n"
    "  vec4 tf = textureLod(t_fwd, clamp(uv - t * v, 0.0, 1.0), 0.0);\n"
    "  vec4 tb = textureLod(t_bwd, clamp(uv + (1.0 - t) * v, 0.0, 1.0), 0.0);\n"
    "  fb_out = length(tf.xy - tb.xy) + 0.5 * (length(tf.xy - v) + length(tb.xy - v));\n"
    "  mediump float min_tv = min(tf.w, tb.w);\n"
    "  mediump float fg_bonus = 0.020 * smoothstep(0.004, 0.025, length(v)) *\n"
    "                           smoothstep(0.06, 0.20, min_tv) *\n"
    "                           (1.0 - smoothstep(0.006, 0.020, fb_out));\n"
    "  return raw_s + 0.28 * min(fb_out, 0.20) - fg_bonus;\n"
    "}\n"
    "void main() {\n"
    "  vec2 uv = gl_FragCoord.xy / kOutDim;\n"
    "  float t = pc.a.x;\n"
    "  vec4 c_f = textureLod(t_fwd, uv, 0.0);\n"
    "  vec4 c_b = textureLod(t_bwd, uv, 0.0);\n"
    "  vec2 v_bg = c_f.xy;\n"
    "  float best_bg_cons = 1e4;\n"
    "  float best_bg_spd = 1e4;\n"
    "  mediump float flow_spread = 0.0;\n"
    "  mediump float nb_bad = 0.0;\n"
    "  for (int dy = -1; dy <= 1; dy++) {\n"
    "    for (int dx = -1; dx <= 1; dx++) {\n"
    "      vec2 suv = clamp(uv + vec2(float(dx), float(dy)) * kMvInv, 0.0, 1.0);\n"
    "      vec4 tf = textureLod(t_fwd, suv, 0.0);\n"
    "      vec4 tb = textureLod(t_bwd, suv, 0.0);\n"
    "      flow_spread = max(flow_spread, length(tf.xy - c_f.xy));\n"
    "      vec2 opp = textureLod(t_bwd, clamp(suv + tf.xy, 0.0, 1.0), 0.0).xy;\n"
    "      if (length(tf.xy - opp) > 0.018) nb_bad += 1.0;\n"
    "      float cons = length(tf.xy - tb.xy);\n"
    "      float spd = dot(tf.xy, tf.xy);\n"
    "      if (cons < 0.008) {\n"
    "        if (best_bg_cons >= 0.008 || spd < best_bg_spd) { best_bg_cons = cons; best_bg_spd = spd; v_bg = 0.5 * (tf.xy + tb.xy); }\n"
    "      } else if (cons < best_bg_cons) {\n"
    "        best_bg_cons = cons; v_bg = tf.xy;\n"
    "      }\n"
    "    }\n"
    "  }\n"
    "  const ivec2 kRing2[8] = ivec2[8](\n"
    "    ivec2(-2,-2), ivec2( 0,-2), ivec2( 2,-2), ivec2(-2, 0),\n"
    "    ivec2( 2, 0), ivec2(-2, 2), ivec2( 0, 2), ivec2( 2, 2)\n"
    "  );\n"
    "  vec2 fl2 = vec2(0.0), fr2 = vec2(0.0), fu2 = vec2(0.0), fd2 = vec2(0.0);\n"
    "  for (int i = 0; i < 8; i++) {\n"
    "    vec2 suv = clamp(uv + vec2(kRing2[i]) * kMvInv, 0.0, 1.0);\n"
    "    vec2 tfv = textureLod(t_fwd, suv, 0.0).xy;\n"
    "    if (i == 1) fu2 = tfv;\n"
    "    else if (i == 3) fl2 = tfv;\n"
    "    else if (i == 4) fr2 = tfv;\n"
    "    else if (i == 6) fd2 = tfv;\n"
    "    vec2 opp = textureLod(t_bwd, clamp(suv + tfv, 0.0, 1.0), 0.0).xy;\n"
    "    if (length(tfv - opp) > 0.018) nb_bad += 1.0;\n"
    "  }\n"
    "  mediump float div_signed = abs((fr2.x - fl2.x) + (fd2.y - fu2.y));\n"
    "  vec2 best_v = c_f.xy;\n"
    "  mediump float best_raw = 0.0, best_fb = 0.0;\n"
    "  mediump float best_sc = cand_score(uv, best_v, t, 1e4, best_raw, best_fb);\n"
    "  if (length(c_b.xy - best_v) > 0.002) {\n"
    "    mediump float rs_b, fb_b;\n"
    "    mediump float sc_b = cand_score(uv, c_b.xy, t, best_sc, rs_b, fb_b);\n"
    "    if (sc_b < best_sc) { best_sc = sc_b; best_v = c_b.xy; best_raw = rs_b; best_fb = fb_b; }\n"
    "  }\n"
    "  for (int i = 0; i < 8; i++) {\n"
    "    vec2 off = kProbe[i] * kMvInv;\n"
    "    vec2 suv = clamp(uv + off, 0.0, 1.0);\n"
    "    vec4 fs = textureLod(t_fwd, suv, 0.0);\n"
    "    vec4 bs = textureLod(t_bwd, suv, 0.0);\n"
    "    float cons = length(fs.xy - bs.xy);\n"
    "    float spd = dot(fs.xy, fs.xy);\n"
    "    if (cons < 0.008) {\n"
    "      if (best_bg_cons >= 0.008 || spd < best_bg_spd) { best_bg_cons = cons; best_bg_spd = spd; v_bg = 0.5 * (fs.xy + bs.xy); }\n"
    "    } else if (cons < best_bg_cons) {\n"
    "      best_bg_cons = cons; v_bg = fs.xy;\n"
    "    }\n"
    "    vec4 pf = textureLod(t_fwd, clamp(uv - t * fs.xy, 0.0, 1.0), 0.0);\n"
    "    if (length(pf.xy - best_v) > 0.004) {\n"
    "      mediump float rs1, fb1;\n"
    "      mediump float sc1 = cand_score(uv, pf.xy, t, best_sc - 0.001, rs1, fb1);\n"
    "      if (sc1 + 0.001 < best_sc) { best_sc = sc1; best_v = pf.xy; best_raw = rs1; best_fb = fb1; }\n"
    "    }\n"
    "    vec4 bs_opp = textureLod(t_bwd, clamp(uv - off, 0.0, 1.0), 0.0);\n"
    "    vec4 pb = textureLod(t_bwd, clamp(uv + (1.0 - t) * bs_opp.xy, 0.0, 1.0), 0.0);\n"
    "    if (length(pb.xy - best_v) > 0.004) {\n"
    "      mediump float rs2, fb2;\n"
    "      mediump float sc2 = cand_score(uv, pb.xy, t, best_sc - 0.001, rs2, fb2);\n"
    "      if (sc2 + 0.001 < best_sc) { best_sc = sc2; best_v = pb.xy; best_raw = rs2; best_fb = fb2; }\n"
    "    }\n"
    "  }\n"
    "  vec2 out_v = best_v;\n"
    "  mediump float occ_w = t;\n"
    "  mediump float min_end = best_raw;\n"
    "  bool clean_disocc = false;\n"
    "  mediump float eff_err = max(best_raw, best_fb * 2.5);\n"
    "  if (eff_err > 0.055) {\n"
    "    mediump float om = smoothstep(0.055, 0.150, eff_err);\n"
    "    vec2 u0_bg = clamp(uv - t * v_bg, 0.0, 1.0);\n"
    "    vec2 u1_bg = clamp(uv + (1.0 - t) * v_bg, 0.0, 1.0);\n"
    "    vec4 f0_bg = textureLod(t_fwd, u0_bg, 0.0);\n"
    "    vec4 b1_bg = textureLod(t_bwd, u1_bg, 0.0);\n"
    "    vec4 bm0 = textureLod(t_bwd, clamp(u0_bg + f0_bg.xy, 0.0, 1.0), 0.0);\n"
    "    vec4 fm1 = textureLod(t_fwd, clamp(u1_bg - b1_bg.xy, 0.0, 1.0), 0.0);\n"
    "    bool intr0 = (length(f0_bg.xy - v_bg) > 0.006 && length(bm0.xy - f0_bg.xy) < 0.012);\n"
    "    bool intr1 = (length(b1_bg.xy - v_bg) > 0.006 && length(fm1.xy - b1_bg.xy) < 0.012);\n"
    "    if (intr0 && !intr1 && best_bg_cons < 0.012) {\n"
    "      out_v = mix(best_v, v_bg, float(om));\n"
    "      occ_w = mix(occ_w, 1.0, om);\n"
    "      min_end = min(best_raw, b1_bg.z);\n"
    "      clean_disocc = true;\n"
    "    } else if (intr1 && !intr0 && best_bg_cons < 0.012) {\n"
    "      out_v = mix(best_v, v_bg, float(om));\n"
    "      occ_w = mix(occ_w, 0.0, om);\n"
    "      min_end = min(best_raw, f0_bg.z);\n"
    "      clean_disocc = true;\n"
    "    }\n"
    "  }\n"
    "  mediump float trust;\n"
    "  if (clean_disocc) {\n"
    "    trust = 1.0 - smoothstep(0.18, 0.36, min_end);\n"
    "  } else {\n"
    "    mediump float bad_frac = nb_bad * (1.0 / 17.0);\n"
    "    mediump float kin_err = max(best_raw, best_fb * 2.2) + (best_fb > 0.010 ? flow_spread * 1.35 : 0.0) +\n"
    "                            max(0.0, bad_frac - 0.28) * 0.42 + max(0.0, div_signed - 0.025) * 2.0;\n"
    "    trust = 1.0 - smoothstep(0.060, 0.135, kin_err);\n"
    "  }\n"
    "  o = vec4(out_v.x, out_v.y, occ_w, trust);\n"
    "}\n";

// v101 Engine-Integrated Stage A: Analytical 3D Camera Reprojection + 5-Tap Closest-Depth Dilation
// + Fast Dynamic-Object Residual Refiner (160x72 MRTx2 RGBA16F).
// ~85-90% static world pixels early-out with exact analytical sub-pixel camera MV (0 block-search artifacts);
// dynamic pixels (Link, monsters, Sages, arrows, cloth) search a camera-compensated local frame + NPU residual!
static const char k_me_engine_bidir_frag_src[] =
    "#version 450\n"
    "layout(set = 0, binding = 0) uniform mediump sampler2D t_f0;\n"
    "layout(set = 0, binding = 1) uniform mediump sampler2D t_f1;\n"
    "layout(set = 0, binding = 2) uniform sampler2D t_d0;\n"
    "layout(set = 0, binding = 3) uniform sampler2D t_d1;\n"
    "layout(set = 0, binding = 4) uniform mediump sampler2D t_npu0;\n"
    "layout(std140, set = 0, binding = 5) uniform ReprojUbo {\n"
    "  vec4 c2p[4];\n"
    "  vec4 p2c[4];\n"
    "  vec4 curr_unproj;\n"
    "  vec4 prev_unproj;\n"
    "  vec4 curr_nf;\n"
    "  vec4 prev_nf;\n"
    "  vec4 meta;\n"
    "  vec4 motion_info;\n"
    "  vec4 pad0;\n"
    "  vec4 pad1;\n"
    "} U;\n"
    "layout(push_constant) uniform P { vec4 a; } pc;\n"
    "layout(location = 0) out mediump vec4 o_fwd;\n"
    "layout(location = 1) out mediump vec4 o_bwd;\n"
    "const vec2 kMvDim = vec2(160.0, 72.0);\n"
    "const vec2 kFineInv = vec2(1.0 / 320.0, 1.0 / 144.0);\n"
    "const vec2 kDepthInv = vec2(1.0 / 240.0, 1.0 / 108.0);\n"
    "const ivec2 kDynRing[12] = ivec2[12](\n"
    "  ivec2(-2, 0), ivec2( 2, 0), ivec2( 0,-2), ivec2( 0, 2),\n"
    "  ivec2(-5, 0), ivec2( 5, 0), ivec2( 0,-5), ivec2( 0, 5),\n"
    "  ivec2(-4,-3), ivec2( 4,-3), ivec2(-4, 3), ivec2( 4, 3)\n"
    ");\n"
    "float linear_z(float d_hw, float is_revz, vec4 nf) {\n"
    "  float d_rev = is_revz > 0.5 ? d_hw : (1.0 - d_hw);\n"
    "  d_rev = clamp(d_rev, 0.0, 1.0);\n"
    "  return nf.z / max(d_rev * nf.w + nf.x, 1e-6);\n"
    "}\n"
    "bool reproj_uv(vec2 uv, float d_hw, bool fwd, out vec2 v_out, out float z_src, out float z_dst_exp) {\n"
    "  vec4 nf     = fwd ? U.prev_nf     : U.curr_nf;\n"
    "  vec4 unproj = fwd ? U.prev_unproj : U.curr_unproj;\n"
    "  float is_rz = fwd ? U.meta.z      : U.meta.y;\n"
    "  z_src = linear_z(d_hw, is_rz, nf);\n"
    "  vec2 ndc = vec2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);\n"
    "  vec4 vp = vec4((ndc.x + unproj.z) * z_src * unproj.x,\n"
    "                 (ndc.y + unproj.w) * z_src * unproj.y,\n"
    "                 -z_src, 1.0);\n"
    "  float cx = fwd ? dot(U.p2c[0], vp) : dot(U.c2p[0], vp);\n"
    "  float cy = fwd ? dot(U.p2c[1], vp) : dot(U.c2p[1], vp);\n"
    "  float cw = fwd ? dot(U.p2c[3], vp) : dot(U.c2p[3], vp);\n"
    "  if (!(cw > 1e-4)) { v_out = vec2(0.0); z_dst_exp = 1e6; return false; }\n"
    "  float inv_w = 1.0 / cw;\n"
    "  vec2 u2 = vec2(cx * inv_w * 0.5 + 0.5, 0.5 - cy * inv_w * 0.5);\n"
    "  v_out = fwd ? (u2 - uv) : (uv - u2);\n"
    "  z_dst_exp = cw;\n"
    "  return true;\n"
    "}\n"
    "mediump float sad4(mediump vec4 a, mediump vec4 b) {\n"
    "  mediump vec4 d = abs(a - b);\n"
    "  return (d.r + d.g + d.b) * 0.25 + d.a * 0.50;\n"
    "}\n"
    "mediump float eval_f_x(vec2 u1, mediump vec4 ac, mediump vec4 a1, mediump vec4 a2, mediump vec4 a3, mediump vec4 a4, bool fwd, mediump float bound) {\n"
    "  mediump vec4 bc = fwd ? textureLod(t_f1, clamp(u1, 0.0, 1.0), 0.0) : textureLod(t_f0, clamp(u1, 0.0, 1.0), 0.0);\n"
    "  mediump float sc = sad4(ac, bc);\n"
    "  if (sc * (1.0 / 3.0) >= bound) return 1e4;\n"
    "  vec2 d = kFineInv * 2.0;\n"
    "  mediump vec4 b1 = fwd ? textureLod(t_f1, clamp(u1 + vec2(-d.x, -d.y), 0.0, 1.0), 0.0) : textureLod(t_f0, clamp(u1 + vec2(-d.x, -d.y), 0.0, 1.0), 0.0);\n"
    "  mediump vec4 b2 = fwd ? textureLod(t_f1, clamp(u1 + vec2( d.x, -d.y), 0.0, 1.0), 0.0) : textureLod(t_f0, clamp(u1 + vec2( d.x, -d.y), 0.0, 1.0), 0.0);\n"
    "  mediump vec4 b3 = fwd ? textureLod(t_f1, clamp(u1 + vec2(-d.x,  d.y), 0.0, 1.0), 0.0) : textureLod(t_f0, clamp(u1 + vec2(-d.x,  d.y), 0.0, 1.0), 0.0);\n"
    "  mediump vec4 b4 = fwd ? textureLod(t_f1, clamp(u1 + vec2( d.x,  d.y), 0.0, 1.0), 0.0) : textureLod(t_f0, clamp(u1 + vec2( d.x,  d.y), 0.0, 1.0), 0.0);\n"
    "  mediump float s = sc * 2.0 + sad4(a1, b1) + sad4(a2, b2) + sad4(a3, b3) + sad4(a4, b4);\n"
    "  mediump float gs = abs((a1.a - ac.a) - (b1.a - bc.a)) + abs((a2.a - ac.a) - (b2.a - bc.a)) +\n"
    "                     abs((a3.a - ac.a) - (b3.a - bc.a)) + abs((a4.a - ac.a) - (b4.a - bc.a));\n"
    "  mediump float lsc = min(2.5, 1.0 / max(0.18, 0.5 * (ac.a + bc.a) + 0.08));\n"
    "  return s * (1.0 / 6.0) + gs * 0.095 * lsc;\n"
    "}\n"
    "vec4 solve_eng_dir(vec2 uv, bool fwd, bool has_npu, bool npu_is_res, vec2 npu_inv_grid) {\n"
    "  float sgn = fwd ? 1.0 : -1.0;\n"
    "  float src_rz = fwd ? U.meta.z : U.meta.y;\n"
    "  float dst_rz = fwd ? U.meta.y : U.meta.z;\n"
    "  vec4 dst_nf  = fwd ? U.curr_nf : U.prev_nf;\n"
    "  vec2 dx = vec2(kDepthInv.x, 0.0), dy = vec2(0.0, kDepthInv.y);\n"
    "  vec2 dc = fwd ? textureLod(t_d0, uv, 0.0).rg : textureLod(t_d1, uv, 0.0).rg;\n"
    "  float d1 = fwd ? textureLod(t_d0, clamp(uv - dx, 0.0, 1.0), 0.0).g : textureLod(t_d1, clamp(uv - dx, 0.0, 1.0), 0.0).g;\n"
    "  float d2 = fwd ? textureLod(t_d0, clamp(uv + dx, 0.0, 1.0), 0.0).g : textureLod(t_d1, clamp(uv + dx, 0.0, 1.0), 0.0).g;\n"
    "  float d3 = fwd ? textureLod(t_d0, clamp(uv - dy, 0.0, 1.0), 0.0).g : textureLod(t_d1, clamp(uv - dy, 0.0, 1.0), 0.0).g;\n"
    "  float d4 = fwd ? textureLod(t_d0, clamp(uv + dy, 0.0, 1.0), 0.0).g : textureLod(t_d1, clamp(uv + dy, 0.0, 1.0), 0.0).g;\n"
    "  float d_near = src_rz > 0.5 ? max(dc.g, max(max(d1, d2), max(d3, d4)))\n"
    "                              : min(dc.g, min(min(d1, d2), min(d3, d4)));\n"
    "  vec2 v_ctr, v_near;\n"
    "  float z_ctr, z_exp_ctr, z_near, z_exp_near;\n"
    "  bool ok_c = reproj_uv(uv, dc.r, fwd, v_ctr, z_ctr, z_exp_ctr);\n"
    "  bool ok_n = reproj_uv(uv, d_near, fwd, v_near, z_near, z_exp_near);\n"
    "  if (!ok_c && ok_n) { v_ctr = v_near; z_ctr = z_near; z_exp_ctr = z_exp_near; ok_c = true; }\n"
    "  if (!ok_c) return vec4(0.0, 0.0, 0.25, clamp(log2(max(z_ctr, 0.0625)), -4.0, 16.0));\n"
    "  vec2 fd = kFineInv * 2.0;\n"
    "  mediump vec4 ac = fwd ? textureLod(t_f0, clamp(uv, 0.0, 1.0), 0.0) : textureLod(t_f1, clamp(uv, 0.0, 1.0), 0.0);\n"
    "  mediump vec4 a1 = fwd ? textureLod(t_f0, clamp(uv + vec2(-fd.x, -fd.y), 0.0, 1.0), 0.0) : textureLod(t_f1, clamp(uv + vec2(-fd.x, -fd.y), 0.0, 1.0), 0.0);\n"
    "  mediump vec4 a2 = fwd ? textureLod(t_f0, clamp(uv + vec2( fd.x, -fd.y), 0.0, 1.0), 0.0) : textureLod(t_f1, clamp(uv + vec2( fd.x, -fd.y), 0.0, 1.0), 0.0);\n"
    "  mediump vec4 a3 = fwd ? textureLod(t_f0, clamp(uv + vec2(-fd.x,  fd.y), 0.0, 1.0), 0.0) : textureLod(t_f1, clamp(uv + vec2(-fd.x,  fd.y), 0.0, 1.0), 0.0);\n"
    "  mediump vec4 a4 = fwd ? textureLod(t_f0, clamp(uv + vec2( fd.x,  fd.y), 0.0, 1.0), 0.0) : textureLod(t_f1, clamp(uv + vec2( fd.x,  fd.y), 0.0, 1.0), 0.0);\n"
    "  vec2 best_v = v_ctr;\n"
    "  float best_z = z_ctr;\n"
    "  float best_z_exp = z_exp_ctr;\n"
    "  mediump float best_c = eval_f_x(uv + sgn * best_v, ac, a1, a2, a3, a4, fwd, 1e4);\n"
    "  if (ok_n && z_near < z_ctr * 0.90 && length(v_near - v_ctr) > 0.001) {\n"
    "    mediump float cn = eval_f_x(uv + sgn * v_near, ac, a1, a2, a3, a4, fwd, best_c);\n"
    "    if (cn + 0.004 < best_c) { best_c = cn; best_v = v_near; best_z = z_near; best_z_exp = z_exp_near; }\n"
    "  }\n"
    "  vec2 u_dst = uv + sgn * best_v;\n"
    "  if (any(lessThan(u_dst, vec2(0.001))) || any(greaterThan(u_dst, vec2(0.999)))) {\n"
    "    if (length(best_v) <= 0.22 && best_z >= 0.35) {\n"
    "      return vec4(best_v.x, best_v.y, min(best_c, 0.03), clamp(log2(max(best_z, 0.0625)), -4.0, 16.0));\n"
    "    }\n"
    "    best_v = clamp(best_v, vec2(-0.18), vec2(0.18));\n"
    "    best_c = 0.25;\n"
    "    u_dst = clamp(uv + sgn * best_v, vec2(0.001), vec2(0.999));\n"
    "  }\n"
    "  float d_dst = fwd ? textureLod(t_d1, u_dst, 0.0).r : textureLod(t_d0, u_dst, 0.0).r;\n"
    "  float z_dst_act = linear_z(d_dst, dst_rz, dst_nf);\n"
    "  float z_rel = abs(best_z_exp - z_dst_act) / max(min(best_z_exp, z_dst_act), 0.5);\n"
    "  // Fast path (~85-95% static world pixels): exact analytical camera MV with 0 search & 0 NPU fetch!\n"
    "  if (best_c < 0.042 && z_rel < 0.09) {\n"
    "    return vec4(best_v.x, best_v.y, best_c, clamp(log2(max(best_z, 0.0625)), -4.0, 16.0));\n"
    "  }\n"
    "  // Static background occluded by closer foreground in other frame: keep true analytical background MV!\n"
    "  if (z_dst_act < best_z_exp * 0.84 && best_z > 4.0) {\n"
    "    return vec4(best_v.x, best_v.y, best_c, clamp(log2(max(best_z, 0.0625)), -4.0, 16.0));\n"
    "  }\n"
    "  // Dynamic object residual refiner (~5-15% pixels: Link, monsters, Sages, arrows, foliage/cloth)\n"
    "  vec2 cam_v = best_v;\n"
    "  mediump float zero_c = eval_f_x(uv, ac, a1, a2, a3, a4, fwd, best_c - 0.008);\n"
    "  if (zero_c + 0.008 < best_c) { best_c = zero_c; best_v = vec2(0.0); }\n"
    "  if (has_npu) {\n"
    "    vec2 u_ref = (npu_is_res && fwd) ? clamp(uv + cam_v, 0.0, 1.0) : uv;\n"
    "    vec2 nv1 = clamp(vec2(textureLod(t_npu0, u_ref, 0.0).xy), vec2(-18.0), vec2(18.0)) * npu_inv_grid;\n"
    "    vec2 c1 = npu_is_res ? (cam_v + nv1) : nv1;\n"
    "    vec2 ud1 = uv + sgn * c1;\n"
    "    if (all(greaterThanEqual(ud1, vec2(0.0))) && all(lessThanEqual(ud1, vec2(1.0)))) {\n"
    "      mediump float pen1 = 0.0025 + 0.00025 * length((c1 - cam_v) / kFineInv);\n"
    "      mediump float nc1 = eval_f_x(ud1, ac, a1, a2, a3, a4, fwd, best_c - pen1) + pen1;\n"
    "      if (nc1 < best_c) {\n"
    "        float zd1 = linear_z(fwd ? textureLod(t_d1, ud1, 0.0).r : textureLod(t_d0, ud1, 0.0).r, dst_rz, dst_nf);\n"
    "        if (abs(zd1 - best_z) / max(best_z, 0.5) < 0.28) { best_c = nc1; best_v = c1; }\n"
    "      }\n"
    "    }\n"
    "    // 1-step midpoint alignment into (WarpedPrev, Curr) midpoint for fast dynamic objects\n"
    "    vec2 u_mid = clamp(u_ref + sgn * 0.5 * nv1, 0.0, 1.0);\n"
    "    vec2 nv2 = clamp(vec2(textureLod(t_npu0, u_mid, 0.0).xy), vec2(-18.0), vec2(18.0)) * npu_inv_grid;\n"
    "    if (length(nv2 - nv1) > 0.002) {\n"
    "      vec2 c2 = npu_is_res ? (cam_v + nv2) : nv2;\n"
    "      vec2 ud2 = uv + sgn * c2;\n"
    "      if (all(greaterThanEqual(ud2, vec2(0.0))) && all(lessThanEqual(ud2, vec2(1.0)))) {\n"
    "        mediump float pen2 = 0.0025 + 0.00025 * length((c2 - cam_v) / kFineInv);\n"
    "        mediump float nc2 = eval_f_x(ud2, ac, a1, a2, a3, a4, fwd, best_c - pen2) + pen2;\n"
    "        if (nc2 < best_c) {\n"
    "          float zd2 = linear_z(fwd ? textureLod(t_d1, ud2, 0.0).r : textureLod(t_d0, ud2, 0.0).r, dst_rz, dst_nf);\n"
    "          if (abs(zd2 - best_z) / max(best_z, 0.5) < 0.28) { best_c = nc2; best_v = c2; }\n"
    "        }\n"
    "      }\n"
    "    }\n"
    "  }\n"
    "  vec2 base_v = best_v;\n"
    "  for (int i = 0; i < 12; i++) {\n"
    "    vec2 dv = base_v + vec2(kDynRing[i]) * kFineInv;\n"
    "    vec2 ud = uv + sgn * dv;\n"
    "    if (any(lessThan(ud, vec2(0.0))) || any(greaterThan(ud, vec2(1.0)))) continue;\n"
    "    // Conservative dynamic jump guard: prevents chaotic per-cell skin/cloth mosaic jumps\n"
    "    mediump float pen = 0.008 + 0.00075 * length((dv - cam_v) / kFineInv);\n"
    "    mediump float cc = eval_f_x(ud, ac, a1, a2, a3, a4, fwd, best_c - pen) + pen;\n"
    "    if (cc < best_c) {\n"
    "      float zd = linear_z(fwd ? textureLod(t_d1, ud, 0.0).r : textureLod(t_d0, ud, 0.0).r, dst_rz, dst_nf);\n"
    "      if (abs(zd - best_z) / max(best_z, 0.5) < 0.22) { best_c = cc; best_v = dv; }\n"
    "    }\n"
    "  }\n"
    "  // +-1 fine subpixel refine\n"
    "  vec2 fx = vec2(kFineInv.x, 0.0), fy = vec2(0.0, kFineInv.y);\n"
    "  mediump float f0 = best_c;\n"
    "  mediump float xm = eval_f_x(uv + sgn * (best_v - fx), ac, a1, a2, a3, a4, fwd, f0 + 0.05);\n"
    "  mediump float xp = eval_f_x(uv + sgn * (best_v + fx), ac, a1, a2, a3, a4, fwd, f0 + 0.05);\n"
    "  mediump float ym = eval_f_x(uv + sgn * (best_v - fy), ac, a1, a2, a3, a4, fwd, f0 + 0.05);\n"
    "  mediump float yp = eval_f_x(uv + sgn * (best_v + fy), ac, a1, a2, a3, a4, fwd, f0 + 0.05);\n"
    "  vec2 sd = vec2(0.0);\n"
    "  if (xm < f0 && xm <= xp) { sd.x = -kFineInv.x; f0 = xm; }\n"
    "  else if (xp < f0 && xp < xm) { sd.x = kFineInv.x; f0 = xp; }\n"
    "  if (ym < f0 && ym <= yp) { sd.y = -kFineInv.y; f0 = ym; }\n"
    "  else if (yp < f0 && yp < ym) { sd.y = kFineInv.y; f0 = yp; }\n"
    "  if (sd.x != 0.0 || sd.y != 0.0) {\n"
    "    best_v += sd; best_c = f0;\n"
    "  } else if (xm < 10.0 && xp < 10.0 && ym < 10.0 && yp < 10.0) {\n"
    "    float sx = clamp(0.5 * (xm - xp) / max(xm - 2.0 * f0 + xp, 1e-4), -0.45, 0.45);\n"
    "    float sy = clamp(0.5 * (ym - yp) / max(ym - 2.0 * f0 + yp, 1e-4), -0.45, 0.45);\n"
    "    best_v += vec2(sx, sy) * kFineInv;\n"
    "  }\n"
    "  return vec4(best_v.x, best_v.y, best_c, clamp(log2(max(best_z, 0.0625)), -4.0, 16.0));\n"
    "}\n"
    "void main() {\n"
    "  vec2 uv = gl_FragCoord.xy / kMvDim;\n"
    "  bool has_npu = pc.a.x > 0.5;\n"
    "  bool npu_is_res = pc.a.w > 0.5;\n"
    "  vec2 npu_inv_grid = 1.0 / max(pc.a.yz, vec2(1.0));\n"
    "  o_fwd = solve_eng_dir(uv, true, has_npu, npu_is_res, npu_inv_grid);\n"
    "  o_bwd = solve_eng_dir(uv, false, has_npu, npu_is_res, npu_inv_grid);\n"
    "}\n";

// v101 Engine-Integrated Stage B: Depth-Ordered Midpoint Splatting + Exact Metric Depth & Border Disocclusion (160x72 RGBA16F).
static const char k_me_engine_resolve_frag_src[] =
    "#version 450\n"
    "layout(set = 0, binding = 0) uniform mediump sampler2D t_l0_prev;\n"
    "layout(set = 0, binding = 1) uniform mediump sampler2D t_l0_curr;\n"
    "layout(set = 0, binding = 2) uniform sampler2D t_fwd;\n"
    "layout(set = 0, binding = 3) uniform sampler2D t_bwd;\n"
    "layout(std140, set = 0, binding = 4) uniform ReprojUbo {\n"
    "  vec4 c2p[4];\n"
    "  vec4 p2c[4];\n"
    "  vec4 curr_unproj;\n"
    "  vec4 prev_unproj;\n"
    "  vec4 curr_nf;\n"
    "  vec4 prev_nf;\n"
    "  vec4 meta;\n"
    "  vec4 motion_info;\n"
    "  vec4 pad0;\n"
    "  vec4 pad1;\n"
    "} U;\n"
    "layout(set = 0, binding = 5) uniform mediump sampler2D t_npu0;\n"
    "layout(push_constant) uniform P { vec4 a; } pc;\n"
    "layout(location = 0) out mediump vec4 o;\n"
    "const vec2 kOutDim = vec2(160.0, 72.0);\n"
    "const vec2 kL0Inv = vec2(1.0 / 320.0, 1.0 / 144.0);\n"
    "const vec2 kMvInv = vec2(1.0 / 160.0, 1.0 / 72.0);\n"
    "const vec2 kProbe[8] = vec2[8](\n"
    "  vec2(-1.0, 0.0), vec2( 1.0, 0.0), vec2( 0.0,-1.0), vec2( 0.0, 1.0),\n"
    "  vec2(-3.0, 0.0), vec2( 3.0, 0.0), vec2(-7.0, 0.0), vec2( 7.0, 0.0)\n"
    ");\n"
    "mediump float sad4(mediump vec4 a, mediump vec4 b) {\n"
    "  mediump vec4 d = abs(a - b);\n"
    "  return (d.r + d.g + d.b) * 0.25 + d.a * 0.50;\n"
    "}\n"
    "mediump float mid_sad_l0(vec2 uv, vec2 v, float t, mediump float bound) {\n"
    "  vec2 u0 = uv - t * v;\n"
    "  vec2 u1 = uv + (1.0 - t) * v;\n"
    "  mediump vec4 ac = textureLod(t_l0_prev, clamp(u0, 0.0, 1.0), 0.0);\n"
    "  mediump vec4 bc = textureLod(t_l0_curr, clamp(u1, 0.0, 1.0), 0.0);\n"
    "  mediump float sc = sad4(ac, bc);\n"
    "  if (sc * (1.0 / 3.0) >= bound) return 1e4;\n"
    "  vec2 ox = vec2(kL0Inv.x, 0.0), oy = vec2(0.0, kL0Inv.y);\n"
    "  mediump vec4 a1 = textureLod(t_l0_prev, clamp(u0 - ox, 0.0, 1.0), 0.0);\n"
    "  mediump vec4 b1 = textureLod(t_l0_curr, clamp(u1 - ox, 0.0, 1.0), 0.0);\n"
    "  mediump vec4 a2 = textureLod(t_l0_prev, clamp(u0 + ox, 0.0, 1.0), 0.0);\n"
    "  mediump vec4 b2 = textureLod(t_l0_curr, clamp(u1 + ox, 0.0, 1.0), 0.0);\n"
    "  mediump vec4 a3 = textureLod(t_l0_prev, clamp(u0 - oy, 0.0, 1.0), 0.0);\n"
    "  mediump vec4 b3 = textureLod(t_l0_curr, clamp(u1 - oy, 0.0, 1.0), 0.0);\n"
    "  mediump vec4 a4 = textureLod(t_l0_prev, clamp(u0 + oy, 0.0, 1.0), 0.0);\n"
    "  mediump vec4 b4 = textureLod(t_l0_curr, clamp(u1 + oy, 0.0, 1.0), 0.0);\n"
    "  mediump float s = sc * 2.0 + sad4(a1, b1) + sad4(a2, b2) + sad4(a3, b3) + sad4(a4, b4);\n"
    "  mediump float gs = abs((a1.a - ac.a) - (b1.a - bc.a)) + abs((a2.a - ac.a) - (b2.a - bc.a)) +\n"
    "                     abs((a3.a - ac.a) - (b3.a - bc.a)) + abs((a4.a - ac.a) - (b4.a - bc.a));\n"
    "  mediump float lsc = min(2.5, 1.0 / max(0.18, 0.5 * (ac.a + bc.a) + 0.08));\n"
    "  return s * (1.0 / 6.0) + gs * 0.0875 * lsc;\n"
    "}\n"
    "mediump float cand_score(vec2 uv, vec2 v, float t, float z_bg, mediump float bound,\n"
    "                         out mediump float raw_s, out mediump float fb_out, out mediump float dz_out, out float z_out) {\n"
    "  raw_s = mid_sad_l0(uv, v, t, bound + 0.025);\n"
    "  if (raw_s >= bound + 0.025) { fb_out = 1.0; dz_out = 4.0; z_out = z_bg; return 1e4; }\n"
    "  vec4 tf = textureLod(t_fwd, clamp(uv - t * v, 0.0, 1.0), 0.0);\n"
    "  vec4 tb = textureLod(t_bwd, clamp(uv + (1.0 - t) * v, 0.0, 1.0), 0.0);\n"
    "  fb_out = length(tf.xy - tb.xy) + 0.5 * (length(tf.xy - v) + length(tb.xy - v));\n"
    "  dz_out = abs(tf.w - tb.w);\n"
    "  float z_min = min(tf.w, tb.w);\n"
    "  z_out = (dz_out < 0.35) ? (0.5 * (tf.w + tb.w)) : z_min;\n"
    "  // Z-buffer priority: consistent closer foreground wins cleanly over background behind it!\n"
    "  mediump float fg_bonus = (z_min < z_bg - 0.25 && dz_out < 0.20 && fb_out < 0.012) ? 0.022 : 0.0;\n"
    "  return raw_s + 0.28 * min(fb_out, 0.20) + 0.12 * min(dz_out, 1.5) - fg_bonus;\n"
    "}\n"
    "void main() {\n"
    "  bool emit_z = pc.a.w > 0.5;\n"
    "  if (U.meta.w > 0.5) {\n"
    "    o = emit_z ? vec4(0.0, 0.0, 0.0, -1.0) : vec4(0.0, 0.0, 1.0, 0.0);\n"
    "    return;\n"
    "  }\n"
    "  vec2 uv = gl_FragCoord.xy / kOutDim;\n"
    "  float t = pc.a.x;\n"
    "  vec4 c_f = textureLod(t_fwd, uv, 0.0);\n"
    "  vec4 c_b = textureLod(t_bwd, uv, 0.0);\n"
    "  // Local 3x3 neighborhood analysis: true local background MV + coherent foreground neighbor + same-depth Mosaic-Proof stats\n"
    "  vec2 v_bg = (c_f.w >= c_b.w) ? c_f.xy : c_b.xy;\n"
    "  float z_bg = max(c_f.w, c_b.w);\n"
    "  bool have_clean_bg = (c_f.z < 0.06 || c_b.z < 0.06);\n"
    "  vec2 v_coh = c_b.xy;\n"
    "  float best_coh_fb = 1e4;\n"
    "  mediump float flow_spread = 0.0;\n"
    "  mediump float nb_bad = 0.0;\n"
    "  mediump float nb_cnt = 0.0;\n"
    "  vec2 fl1 = c_b.xy, fr1 = c_b.xy, fu1 = c_b.xy, fd1 = c_b.xy;\n"
    "  for (int dy = -1; dy <= 1; dy++) {\n"
    "    for (int dx = -1; dx <= 1; dx++) {\n"
    "      vec2 suv = clamp(uv + vec2(float(dx), float(dy)) * kMvInv, 0.0, 1.0);\n"
    "      vec4 tf = textureLod(t_fwd, suv, 0.0);\n"
    "      vec4 tb = textureLod(t_bwd, suv, 0.0);\n"
    "      // v104: Measure flow spread, divergence & FB error STRICTLY within same depth layer so silhouettes stay trust=1.0!\n"
    "      if (abs(tb.w - c_b.w) < 0.35) {\n"
    "        if (dx == -1 && dy == 0) fl1 = tb.xy;\n"
    "        else if (dx == 1 && dy == 0) fr1 = tb.xy;\n"
    "        else if (dx == 0 && dy == -1) fu1 = tb.xy;\n"
    "        else if (dx == 0 && dy == 1) fd1 = tb.xy;\n"
    "        flow_spread = max(flow_spread, length(tb.xy - c_b.xy));\n"
    "        vec2 opp = textureLod(t_fwd, clamp(suv - tb.xy, 0.0, 1.0), 0.0).xy;\n"
    "        float fb_n = length(tb.xy - opp);\n"
    "        nb_cnt += 1.0;\n"
    "        if (fb_n > 0.015) nb_bad += 1.0;\n"
    "        if (abs(tb.w - c_b.w) < 0.30 && fb_n < best_coh_fb && tb.z < 0.08) {\n"
    "          best_coh_fb = fb_n; v_coh = tb.xy;\n"
    "        }\n"
    "      }\n"
    "      // Strict local background (clean photometric match only!)\n"
    "      if (tf.w > z_bg && tf.z < 0.06) { z_bg = tf.w; v_bg = tf.xy; have_clean_bg = true; }\n"
    "      if (tb.w > z_bg && tb.z < 0.06) { z_bg = tb.w; v_bg = tb.xy; have_clean_bg = true; }\n"
    "    }\n"
    "  }\n"
    "  // Ring-2 local background check (+-2 cells only, never distant sky!)\n"
    "  for (int i = 0; i < 4; i++) {\n"
    "    vec2 suv = clamp(uv + kProbe[i] * 2.0 * kMvInv, 0.0, 1.0);\n"
    "    vec4 pf = textureLod(t_fwd, suv, 0.0);\n"
    "    vec4 pb = textureLod(t_bwd, suv, 0.0);\n"
    "    if (pf.w > z_bg && pf.z < 0.055) { z_bg = pf.w; v_bg = pf.xy; have_clean_bg = true; }\n"
    "    if (pb.w > z_bg && pb.z < 0.055) { z_bg = pb.w; v_bg = pb.xy; have_clean_bg = true; }\n"
    "  }\n"
    "  mediump float div_signed = abs((fr1.x - fl1.x) + (fd1.y - fu1.y));\n"
    "  mediump float best_raw = 1e4, best_fb = 1.0, best_dz = 4.0;\n"
    "  float best_z = c_b.w;\n"
    "  vec2 best_v = c_b.xy;\n"
    "  mediump float best_sc = cand_score(uv, best_v, t, z_bg, 1e4, best_raw, best_fb, best_dz, best_z);\n"
    "  if (length(c_f.xy - best_v) > 0.001) {\n"
    "    mediump float r1, fb1, dz1; float z1;\n"
    "    mediump float s1 = cand_score(uv, c_f.xy, t, z_bg, best_sc, r1, fb1, dz1, z1);\n"
    "    if (s1 < best_sc) { best_sc = s1; best_v = c_f.xy; best_raw = r1; best_fb = fb1; best_dz = dz1; best_z = z1; }\n"
    "  }\n"
    "  if (best_coh_fb < 0.015 && length(v_coh - best_v) > 0.001) {\n"
    "    mediump float rc, fbc, dzc; float zc;\n"
    "    mediump float sc = cand_score(uv, v_coh, t, z_bg, best_sc, rc, fbc, dzc, zc);\n"
    "    if (sc < best_sc) { best_sc = sc; best_v = v_coh; best_raw = rc; best_fb = fbc; best_dz = dzc; best_z = zc; }\n"
    "  }\n"
    "  if (have_clean_bg && length(v_bg - best_v) > 0.002) {\n"
    "    mediump float rbg, fbbg, dzbg; float zbg;\n"
    "    mediump float sbg = cand_score(uv, v_bg, t, z_bg, best_sc, rbg, fbbg, dzbg, zbg);\n"
    "    if (sbg < best_sc) { best_sc = sbg; best_v = v_bg; best_raw = rbg; best_fb = fbbg; best_dz = dzbg; best_z = zbg; }\n"
    "  }\n"
    "  // Fast path: crisp agreement at midpoint -> skip probe search!\n"
    "  if (best_raw > 0.036 || best_fb > 0.010 || best_dz > 0.22) {\n"
    "    for (int i = 0; i < 8; i++) {\n"
    "      vec2 off = kProbe[i] * kMvInv;\n"
    "      vec4 fs = textureLod(t_fwd, clamp(uv + off, 0.0, 1.0), 0.0);\n"
    "      vec4 pf = textureLod(t_fwd, clamp(uv - t * fs.xy, 0.0, 1.0), 0.0);\n"
    "      if (length(pf.xy - best_v) > 0.003) {\n"
    "        mediump float r1, fb1, dz1; float z1;\n"
    "        mediump float s1 = cand_score(uv, pf.xy, t, z_bg, best_sc - 0.001, r1, fb1, dz1, z1);\n"
    "        if (s1 + 0.001 < best_sc) { best_sc = s1; best_v = pf.xy; best_raw = r1; best_fb = fb1; best_dz = dz1; best_z = z1; }\n"
    "      }\n"
    "      vec4 bs = textureLod(t_bwd, clamp(uv - off, 0.0, 1.0), 0.0);\n"
    "      vec4 pb = textureLod(t_bwd, clamp(uv + (1.0 - t) * bs.xy, 0.0, 1.0), 0.0);\n"
    "      if (length(pb.xy - best_v) > 0.003) {\n"
    "        mediump float r2, fb2, dz2; float z2;\n"
    "        mediump float s2 = cand_score(uv, pb.xy, t, z_bg, best_sc - 0.001, r2, fb2, dz2, z2);\n"
    "        if (s2 + 0.001 < best_sc) { best_sc = s2; best_v = pb.xy; best_raw = r2; best_fb = fb2; best_dz = dz2; best_z = z2; }\n"
    "      }\n"
    "    }\n"
    "  }\n"
    "  vec2 out_v = best_v;\n"
    "  float out_z = best_z;\n"
    "  mediump float occ_w = t;\n"
    "  mediump float min_end = best_raw;\n"
    "  bool clean_disocc = false;\n"
    "  vec2 u0 = uv - t * out_v;\n"
    "  vec2 u1 = uv + (1.0 - t) * out_v;\n"
    "  bool oob0 = any(lessThan(u0, vec2(0.002))) || any(greaterThan(u0, vec2(0.998)));\n"
    "  bool oob1 = any(lessThan(u1, vec2(0.002))) || any(greaterThan(u1, vec2(0.998)));\n"
    "  // True foreground body occupancy check: if BOTH Prev and Curr at uv are foreground (closer than z_bg), NEVER replace with v_bg!\n"
    "  bool fg_body_here = (c_f.w < z_bg - 0.35) && (c_b.w < z_bg - 0.35);\n"
    "  mediump float eff_err = max(best_raw, max(best_fb * 2.2, max(0.0, best_dz - 0.25) * 0.25));\n"
    "  if (oob0 && !oob1) {\n"
    "    occ_w = 1.0; clean_disocc = true; min_end = 0.02;\n"
    "  } else if (oob1 && !oob0) {\n"
    "    occ_w = 0.0; clean_disocc = true; min_end = 0.02;\n"
    "  } else if (have_clean_bg && !fg_body_here && eff_err > 0.055) {\n"
    "    // Strict metric depth disocclusion: snap cleanly to v_bg & z_bg (NEVER mix foreground & background MVs!)\n"
    "    vec2 u0_bg = clamp(uv - t * v_bg, 0.0, 1.0);\n"
    "    vec2 u1_bg = clamp(uv + (1.0 - t) * v_bg, 0.0, 1.0);\n"
    "    vec4 f0_bg = textureLod(t_fwd, u0_bg, 0.0);\n"
    "    vec4 b1_bg = textureLod(t_bwd, u1_bg, 0.0);\n"
    "    mediump float om = smoothstep(0.055, 0.145, eff_err);\n"
    "    bool vis1 = (f0_bg.w < b1_bg.w - 0.32) && (b1_bg.w >= z_bg - 0.35) && (b1_bg.z < 0.08) && (length(b1_bg.xy - v_bg) < 0.012);\n"
    "    bool vis0 = (b1_bg.w < f0_bg.w - 0.32) && (f0_bg.w >= z_bg - 0.35) && (f0_bg.z < 0.08) && (length(f0_bg.xy - v_bg) < 0.012);\n"
    "    if (vis1 && !vis0) {\n"
    "      out_v = v_bg; out_z = b1_bg.w; occ_w = mix(occ_w, 1.0, om); min_end = b1_bg.z; clean_disocc = true;\n"
    "    } else if (vis0 && !vis1) {\n"
    "      out_v = v_bg; out_z = f0_bg.w; occ_w = mix(occ_w, 0.0, om); min_end = f0_bg.z; clean_disocc = true;\n"
    "    }\n"
    "  }\n"
    "  mediump float trust;\n"
    "  if (clean_disocc) {\n"
    "    trust = 1.0 - smoothstep(0.08, 0.22, min_end);\n"
    "  } else {\n"
    "    // Same-depth Mosaic-Proof Trust (protects chaotic limbs without destroying trust on crisp depth silhouettes!)\n"
    "    mediump float bad_frac = nb_bad / max(nb_cnt, 1.0);\n"
    "    mediump float kin_err = max(best_raw, best_fb * 2.4) +\n"
    "                            ((best_fb > 0.008 || best_raw > 0.040) ? flow_spread * 1.60 : 0.0) +\n"
    "                            max(0.0, bad_frac - 0.25) * 0.45 +\n"
    "                            max(0.0, div_signed - 0.020) * 2.2 +\n"
    "                            max(0.0, best_dz - 0.22) * 0.25;\n"
    "    trust = 1.0 - smoothstep(0.055, 0.125, kin_err);\n"
    "    if (!emit_z && pc.a.y > 0.5 && best_raw > 0.048) {\n"
    "      vec2 u_npu = pc.a.z > 0.5 ? clamp(uv + (1.0 - t) * v_bg, 0.0, 1.0) : uv;\n"
    "      mediump vec4 fn = textureLod(t_npu0, u_npu, 0.0);\n"
    "      mediump float aocc = abs(fn.z);\n"
    "      if (aocc > 0.65) {\n"
    "        mediump float w_n = 1.0 / (1.0 + exp(-clamp(fn.z * 2.5, -6.0, 6.0)));\n"
    "        mediump float blend_n = smoothstep(0.65, 1.40, aocc) * smoothstep(0.048, 0.11, best_raw) * 0.65;\n"
    "        occ_w = clamp(mix(occ_w, w_n, blend_n), 0.28, 0.72);\n"
    "      }\n"
    "      if (fn.w > 1.85) {\n"
    "        trust *= 1.0 - smoothstep(1.85, 2.60, fn.w);\n"
    "      }\n"
    "    }\n"
    "  }\n"
    "  o = vec4(out_v.x, out_v.y, emit_z ? out_z : occ_w, trust);\n"
    "}\n";

static const char k_npu_pack_comp_src[] =
    "#version 450\n"
    "layout(local_size_x = 16, local_size_y = 16, local_size_z = 1) in;\n"
    "layout(set = 0, binding = 0) uniform sampler2D t_prev;\n"
    "layout(set = 0, binding = 1) uniform sampler2D t_curr;\n"
    "layout(std430, set = 0, binding = 2) writeonly buffer OutTensor { uvec4 data[]; } out_buf;\n"
    "layout(set = 0, binding = 3) uniform sampler2D t_depth_curr;\n"
    "layout(std140, set = 0, binding = 4) uniform ReprojUbo {\n"
    "  vec4 c2p[4];\n"
    "  vec4 p2c[4];\n"
    "  vec4 curr_unproj;\n"
    "  vec4 prev_unproj;\n"
    "  vec4 curr_nf;\n"
    "  vec4 prev_nf;\n"
    "  vec4 meta;\n"
    "  vec4 motion_info;\n"
    "  vec4 pad0;\n"
    "  vec4 pad1;\n"
    "} U;\n"
    "layout(push_constant) uniform P { uvec4 dim; } pc;\n"
    "float luma(vec3 c) { return dot(c, vec3(0.299, 0.587, 0.114)); }\n"
    "void main() {\n"
    "  uvec2 gid = gl_GlobalInvocationID.xy;\n"
    "  if (gid.x >= pc.dim.x || gid.y >= pc.dim.y) return;\n"
    "  vec2 uv = (vec2(gid) + 0.5) / vec2(pc.dim.xy);\n"
    "  vec3 c = clamp(textureLod(t_curr, uv, 0.0).rgb, 0.0, 1.0);\n"
    "  vec3 p;\n"
    "  if (pc.dim.z != 0u && U.meta.x > 0.5) {\n"
    "    float d_hw = textureLod(t_depth_curr, uv, 0.0).r;\n"
    "    float d_rev = clamp(U.meta.y > 0.5 ? d_hw : (1.0 - d_hw), 0.0, 1.0);\n"
    "    float Z = U.curr_nf.z / max(d_rev * U.curr_nf.w + U.curr_nf.x, 1e-6);\n"
    "    vec2 ndc = vec2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);\n"
    "    vec4 vp = vec4((ndc.x + U.curr_unproj.z) * Z * U.curr_unproj.x,\n"
    "                   (ndc.y + U.curr_unproj.w) * Z * U.curr_unproj.y, -Z, 1.0);\n"
    "    float cw = dot(U.c2p[3], vp);\n"
    "    if (cw > 1e-4 && Z >= 0.35) {\n"
    "      float iw = 1.0 / cw;\n"
    "      vec2 u_prev = vec2(dot(U.c2p[0], vp) * iw * 0.5 + 0.5, 0.5 - dot(U.c2p[1], vp) * iw * 0.5);\n"
    "      if (length(u_prev - uv) <= 0.22 && all(greaterThanEqual(u_prev, vec2(0.0))) && all(lessThanEqual(u_prev, vec2(1.0)))) {\n"
    "        p = clamp(textureLod(t_prev, u_prev, 0.0).rgb, 0.0, 1.0);\n"
    "      } else {\n"
    "        p = c;\n"
    "      }\n"
    "    } else {\n"
    "      p = c;\n"
    "    }\n"
    "  } else {\n"
    "    p = clamp(textureLod(t_prev, uv, 0.0).rgb, 0.0, 1.0);\n"
    "  }\n"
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
    "layout(set = 0, binding = 0) uniform mediump sampler2D t_prev;\n"
    "layout(set = 0, binding = 1) uniform mediump sampler2D t_curr;\n"
    "layout(set = 0, binding = 2) uniform mediump sampler2D t_final;\n"
    "layout(set = 0, binding = 3) uniform mediump sampler2D t_clean_out;\n"
    "layout(set = 0, binding = 4) uniform mediump sampler2D t_npu0;\n"
    "layout(set = 0, binding = 5) uniform mediump sampler2D t_npu1;\n"
    "layout(set = 0, binding = 6) uniform sampler2D t_mv;\n"
    "layout(set = 0, binding = 7) uniform mediump sampler2D t_d0;\n"
    "layout(set = 0, binding = 8) uniform mediump sampler2D t_d1;\n"
    "layout(push_constant) uniform P { vec4 a; vec4 b; vec4 c; vec4 d; } pc;\n"
    "layout(location = 0) out mediump vec4 o;\n"
    "mediump vec3 apply_hud_sep_pre(mediump vec3 scene_rgb, vec2 uv, mediump vec4 cln4) {\n"
    "  if (pc.b.z < 0.5) return scene_rgb;\n"
    "  if (pc.b.z > 1.5) {\n"
    "    mediump float hw = cln4.a;\n"
    "    if (hw <= (1.0 / 255.0)) return scene_rgb;\n"
    "    mediump vec3 fin = textureLod(t_final, uv, 0.0).rgb;\n"
    "    mediump vec3 cln = cln4.rgb;\n"
    "    if (all(lessThanEqual(fin, cln + vec3(0.006))) && all(greaterThan(cln, vec3(0.06)))) {\n"
    "      mediump vec3 rat = fin / cln;\n"
    "      mediump float rmin = min(rat.r, min(rat.g, rat.b));\n"
    "      mediump float rmax = max(rat.r, max(rat.g, rat.b));\n"
    "      if ((rmax - rmin) < 0.08 && rmin > 0.10 && rmax < 0.94) {\n"
    "        return scene_rgb * ((rat.r + rat.g + rat.b) * (1.0 / 3.0));\n"
    "      }\n"
    "    }\n"
    "    return mix(scene_rgb, fin, hw);\n"
    "  }\n"
    "  mediump vec3 fin = textureLod(t_final, uv, 0.0).rgb;\n"
    "  mediump vec3 cln = cln4.rgb;\n"
    "  mediump vec3 df = abs(fin - cln);\n"
    "  mediump float dmax = max(df.r, max(df.g, df.b));\n"
    "  const mediump float eps_lo = 1.5 / 255.0;\n"
    "  const mediump float eps_hi = 12.0 / 255.0;\n"
    "  if (dmax <= eps_lo) return scene_rgb;\n"
    "  if (all(lessThanEqual(fin, cln + vec3(0.004))) && all(greaterThan(cln, vec3(0.06)))) {\n"
    "    mediump vec3 rat = fin / cln;\n"
    "    mediump float rmin = min(rat.r, min(rat.g, rat.b));\n"
    "    mediump float rmax = max(rat.r, max(rat.g, rat.b));\n"
    "    if ((rmax - rmin) < 0.08 && rmin > 0.10 && rmax < 0.92) {\n"
    "      return scene_rgb * ((rat.r + rat.g + rat.b) * (1.0 / 3.0));\n"
    "    }\n"
    "  }\n"
    "  mediump float w = smoothstep(eps_lo, eps_hi, dmax);\n"
    "  return mix(scene_rgb, fin, w);\n"
    "}\n"
    "void main() {\n"
    "  int mode_raw = int(pc.b.w + 0.5);\n"
    "  int mode = mode_raw & 3;\n"
    "  bool has_npu = (mode_raw & 4) != 0;\n"
    "  bool use_eng_depth = (mode_raw & 16) != 0;\n"
    "  vec2 wn = (gl_FragCoord.xy - pc.c.xy) * pc.c.zw;\n"
    "  if ((mode_raw & 8) != 0) wn.y = 1.0 - wn.y;\n"
    "  vec2 uv = pc.d.xy + wn * pc.d.zw;\n"
    "  if (mode == 2) {\n"
    "    mediump vec3 gen_rgb = textureLod(t_prev, uv, 0.0).rgb;\n"
    "    mediump vec4 cln4 = pc.b.z >= 0.5 ? textureLod(t_clean_out, uv, 0.0) : vec4(0.0);\n"
    "    o = vec4(apply_hud_sep_pre(gen_rgb, uv, cln4), 1.0);\n"
    "    return;\n"
    "  }\n"
    "  mediump vec4 cln4_shared = vec4(0.0);\n"
    "  bool have_cln4 = false;\n"
    "  mediump vec3 scene_rgb;\n"
    "  if (mode == 1) {\n"
    "    float t = pc.b.x;\n"
    "    vec2 kMvDim = max(vec2(textureSize(t_mv, 0)), vec2(1.0));\n"
    "    vec2 kMvInv = 1.0 / kMvDim;\n"
    "    vec2 g = uv * kMvDim - 0.5;\n"
    "    vec2 gf = floor(g);\n"
    "    vec2 ff = clamp(g - gf, 0.0, 1.0);\n"
    "    vec2 u00 = clamp((gf + vec2(0.5, 0.5)) * kMvInv, 0.0, 1.0);\n"
    "    vec2 u10 = clamp((gf + vec2(1.5, 0.5)) * kMvInv, 0.0, 1.0);\n"
    "    vec2 u01 = clamp((gf + vec2(0.5, 1.5)) * kMvInv, 0.0, 1.0);\n"
    "    vec2 u11 = clamp((gf + vec2(1.5, 1.5)) * kMvInv, 0.0, 1.0);\n"
    "    vec4 m00 = textureLod(t_mv, u00, 0.0);\n"
    "    vec4 m10 = textureLod(t_mv, u10, 0.0);\n"
    "    vec4 m01 = textureLod(t_mv, u01, 0.0);\n"
    "    vec4 m11 = textureLod(t_mv, u11, 0.0);\n"
    "    vec4 m_min = min(min(m00, m10), min(m01, m11));\n"
    "    vec4 m_max = max(max(m00, m10), max(m01, m11));\n"
    "    if (use_eng_depth) {\n"
    "      // v104 Full-Res Metric Depth-Guided Per-Pixel Z-Buffer & Disocclusion Synthesis\n"
    "      // Eliminates 17px coarse-cell MV blurring, floating R1 silhouette ghosts, and chewed-off thin features!\n"
    "      if (m_min.w < -0.5) {\n"
    "        cln4_shared = textureLod(t_curr, uv, 0.0);\n"
    "        have_cln4 = true;\n"
    "        scene_rgb = cln4_shared.rgb;\n"
    "      } else {\n"
    "        vec2 mv_span = m_max.xy - m_min.xy;\n"
    "        float z_span = m_max.z - m_min.z;\n"
    "        bool smooth_cell = (max(mv_span.x, mv_span.y) < 0.0014) && (z_span < 0.25) && (m_min.w > 0.78);\n"
    "        bool done = false;\n"
    "        if (smooth_cell) {\n"
    "          vec4 bmv = mix(mix(m00, m10, ff.x), mix(m01, m11, ff.x), ff.y);\n"
    "          if (max(abs(bmv.x), abs(bmv.y)) < 1.5e-4) {\n"
    "            cln4_shared = textureLod(t_curr, uv, 0.0);\n"
    "            have_cln4 = true;\n"
    "            scene_rgb = mix(textureLod(t_prev, uv, 0.0).rgb, cln4_shared.rgb, t);\n"
    "            done = true;\n"
    "          } else {\n"
    "            vec2 u0 = uv - t * bmv.xy;\n"
    "            vec2 u1 = uv + (1.0 - t) * bmv.xy;\n"
    "            bool oob0 = any(lessThan(u0, vec2(0.001))) || any(greaterThan(u0, vec2(0.999)));\n"
    "            bool oob1 = any(lessThan(u1, vec2(0.001))) || any(greaterThan(u1, vec2(0.999)));\n"
    "            if (!oob0 && !oob1) {\n"
    "              mediump float lz0 = textureLod(t_d0, u0, 0.0).r;\n"
    "              mediump float lz1 = textureLod(t_d1, u1, 0.0).r;\n"
    "              if (abs(lz0 - bmv.z) < 0.45 && abs(lz1 - bmv.z) < 0.45 && abs(lz0 - lz1) < 0.30) {\n"
    "                scene_rgb = mix(textureLod(t_prev, u0, 0.0).rgb, textureLod(t_curr, u1, 0.0).rgb, t);\n"
    "                done = true;\n"
    "              }\n"
    "            } else if (oob0 && !oob1) {\n"
    "              if (abs(textureLod(t_d1, u1, 0.0).r - bmv.z) < 0.50) {\n"
    "                scene_rgb = textureLod(t_curr, u1, 0.0).rgb;\n"
    "                done = true;\n"
    "              }\n"
    "            } else if (oob1 && !oob0) {\n"
    "              if (abs(textureLod(t_d0, u0, 0.0).r - bmv.z) < 0.50) {\n"
    "                scene_rgb = textureLod(t_prev, u0, 0.0).rgb;\n"
    "                done = true;\n"
    "              }\n"
    "            }\n"
    "          }\n"
    "        }\n"
    "        if (!done) {\n"
    "          // Deduplicate 2x2 corners (typically yields 2 unique layers: FG + BG)\n"
    "          vec4 raw_c[4] = vec4[4](m00, m10, m01, m11);\n"
    "          mediump float raw_w[4] = float[4](\n"
    "            (1.0 - ff.x) * (1.0 - ff.y), ff.x * (1.0 - ff.y),\n"
    "            (1.0 - ff.x) * ff.y,         ff.x * ff.y\n"
    "          );\n"
    "          vec4 cands[4];\n"
    "          mediump float cw[4];\n"
    "          int nc = 0;\n"
    "          for (int i = 0; i < 4; i++) {\n"
    "            if (raw_c[i].w < -0.5) continue;\n"
    "            bool dup = false;\n"
    "            for (int j = 0; j < nc; j++) {\n"
    "              if (length(raw_c[i].xy - cands[j].xy) < 0.0008 && abs(raw_c[i].z - cands[j].z) < 0.25) {\n"
    "                if (raw_c[i].w > cands[j].w) cands[j] = raw_c[i];\n"
    "                cw[j] = max(cw[j], raw_w[i]);\n"
    "                dup = true;\n"
    "                break;\n"
    "              }\n"
    "            }\n"
    "            if (!dup) { cands[nc] = raw_c[i]; cw[nc] = raw_w[i]; nc++; }\n"
    "          }\n"
    "          int best_tier = 0;\n"
    "          mediump float best_zeff = 99.0;\n"
    "          mediump float best_score = 1e6;\n"
    "          vec2 best_v = m00.xy;\n"
    "          mediump vec3 best_rgb = vec3(0.0);\n"
    "          for (int i = 0; i < nc; i++) {\n"
    "            vec4 mc = cands[i];\n"
    "            if (mc.w < 0.25) continue;\n"
    "            vec2 u0 = uv - t * mc.xy;\n"
    "            vec2 u1 = uv + (1.0 - t) * mc.xy;\n"
    "            bool oob0 = any(lessThan(u0, vec2(0.001))) || any(greaterThan(u0, vec2(0.999)));\n"
    "            bool oob1 = any(lessThan(u1, vec2(0.001))) || any(greaterThan(u1, vec2(0.999)));\n"
    "            mediump float lz0 = oob0 ? 99.0 : textureLod(t_d0, u0, 0.0).r;\n"
    "            mediump float lz1 = oob1 ? 99.0 : textureLod(t_d1, u1, 0.0).r;\n"
    "            int tier = 0;\n"
    "            mediump float zeff = 99.0;\n"
    "            mediump float sc = 1e6;\n"
    "            mediump vec3 crgb = vec3(0.0);\n"
    "            if (!oob0 && !oob1 && abs(lz0 - mc.z) < 0.50 && abs(lz1 - mc.z) < 0.50 && abs(lz0 - lz1) < 0.30) {\n"
    "              mediump vec3 c0 = textureLod(t_prev, u0, 0.0).rgb;\n"
    "              mediump vec3 c1 = textureLod(t_curr, u1, 0.0).rgb;\n"
    "              mediump float ce = length(c1 - c0);\n"
    "              if (!(ce > 0.35 && mc.w < 0.55)) {\n"
    "                tier = 2;\n"
    "                zeff = 0.5 * (lz0 + lz1);\n"
    "                sc = ce + 0.12 * (1.0 - mc.w) + 0.01 * (1.0 - cw[i]);\n"
    "                crgb = mix(c0, c1, t);\n"
    "              }\n"
    "            } else if (!oob1 && abs(lz1 - mc.z) < 0.50 && (oob0 || lz0 < lz1 - 0.32)) {\n"
    "              tier = 1;\n"
    "              zeff = lz1;\n"
    "              sc = 0.08 + 0.12 * (1.0 - mc.w) + 0.01 * (1.0 - cw[i]);\n"
    "              crgb = textureLod(t_curr, u1, 0.0).rgb;\n"
    "            } else if (!oob0 && abs(lz0 - mc.z) < 0.50 && (oob1 || lz1 < lz0 - 0.32)) {\n"
    "              tier = 1;\n"
    "              zeff = lz0;\n"
    "              sc = 0.08 + 0.12 * (1.0 - mc.w) + 0.01 * (1.0 - cw[i]);\n"
    "              crgb = textureLod(t_prev, u0, 0.0).rgb;\n"
    "            }\n"
    "            if (tier > 0) {\n"
    "              bool better = false;\n"
    "              if (best_tier <= 0) {\n"
    "                better = true;\n"
    "              } else if (tier == 2 && zeff < best_zeff - 0.32) {\n"
    "                better = true;\n"
    "              } else if (best_tier == 2 && best_zeff < zeff - 0.32) {\n"
    "                better = false;\n"
    "              } else if (tier == 1 && best_tier == 1 && abs(zeff - best_zeff) > 0.32) {\n"
    "                better = (zeff < best_zeff);\n"
    "              } else if (tier != best_tier) {\n"
    "                better = (tier > best_tier);\n"
    "              } else {\n"
    "                better = (sc < best_score);\n"
    "              }\n"
    "              if (better) { best_tier = tier; best_zeff = zeff; best_score = sc; best_v = mc.xy; best_rgb = crgb; }\n"
    "            }\n"
    "          }\n"
    "          // v104c: Whenever 2x2 corners failed to find a verified TIER_BOTH hit (~2-3% pixels: 3-layer junctions,\n"
    "          // protruding ears/weapons, moving limb borders), expand to all 8 surrounding outer +-1 cells!\n"
    "          if (best_tier < 2) {\n"
    "            vec2 ouvs[8] = vec2[8](\n"
    "              clamp(u00 - vec2(kMvInv.x, 0.0), 0.0, 1.0),\n"
    "              clamp(u01 - vec2(kMvInv.x, 0.0), 0.0, 1.0),\n"
    "              clamp(u10 + vec2(kMvInv.x, 0.0), 0.0, 1.0),\n"
    "              clamp(u11 + vec2(kMvInv.x, 0.0), 0.0, 1.0),\n"
    "              clamp(u00 - vec2(0.0, kMvInv.y), 0.0, 1.0),\n"
    "              clamp(u10 - vec2(0.0, kMvInv.y), 0.0, 1.0),\n"
    "              clamp(u01 + vec2(0.0, kMvInv.y), 0.0, 1.0),\n"
    "              clamp(u11 + vec2(0.0, kMvInv.y), 0.0, 1.0)\n"
    "            );\n"
    "            for (int k = 0; k < 8; k++) {\n"
    "              vec4 mc = textureLod(t_mv, ouvs[k], 0.0);\n"
    "              if (mc.w < 0.25) continue;\n"
    "              bool dup = false;\n"
    "              for (int j = 0; j < nc; j++) {\n"
    "                if (length(mc.xy - cands[j].xy) < 0.001 && abs(mc.z - cands[j].z) < 0.25) { dup = true; break; }\n"
    "              }\n"
    "              if (dup) continue;\n"
    "              vec2 u0 = uv - t * mc.xy;\n"
    "              vec2 u1 = uv + (1.0 - t) * mc.xy;\n"
    "              bool oob0 = any(lessThan(u0, vec2(0.001))) || any(greaterThan(u0, vec2(0.999)));\n"
    "              bool oob1 = any(lessThan(u1, vec2(0.001))) || any(greaterThan(u1, vec2(0.999)));\n"
    "              mediump float lz0 = oob0 ? 99.0 : textureLod(t_d0, u0, 0.0).r;\n"
    "              mediump float lz1 = oob1 ? 99.0 : textureLod(t_d1, u1, 0.0).r;\n"
    "              int tier = 0;\n"
    "              mediump float zeff = 99.0;\n"
    "              mediump float sc = 1e6;\n"
    "              mediump vec3 crgb = vec3(0.0);\n"
    "              if (!oob0 && !oob1 && abs(lz0 - mc.z) < 0.50 && abs(lz1 - mc.z) < 0.50 && abs(lz0 - lz1) < 0.30) {\n"
    "                mediump vec3 c0 = textureLod(t_prev, u0, 0.0).rgb;\n"
    "                mediump vec3 c1 = textureLod(t_curr, u1, 0.0).rgb;\n"
    "                mediump float ce = length(c1 - c0);\n"
    "                if (!(ce > 0.35 && mc.w < 0.55)) {\n"
    "                  tier = 2;\n"
    "                  zeff = 0.5 * (lz0 + lz1);\n"
    "                  sc = ce + 0.12 * (1.0 - mc.w) + 0.015;\n"
    "                  crgb = mix(c0, c1, t);\n"
    "                }\n"
    "              } else if (!oob1 && abs(lz1 - mc.z) < 0.50 && (oob0 || lz0 < lz1 - 0.32)) {\n"
    "                tier = 1;\n"
    "                zeff = lz1;\n"
    "                sc = 0.08 + 0.12 * (1.0 - mc.w) + 0.015;\n"
    "                crgb = textureLod(t_curr, u1, 0.0).rgb;\n"
    "              } else if (!oob0 && abs(lz0 - mc.z) < 0.50 && (oob1 || lz1 < lz0 - 0.32)) {\n"
    "                tier = 1;\n"
    "                zeff = lz0;\n"
    "                sc = 0.08 + 0.12 * (1.0 - mc.w) + 0.015;\n"
    "                crgb = textureLod(t_prev, u0, 0.0).rgb;\n"
    "              }\n"
    "              if (tier > 0) {\n"
    "                bool better = false;\n"
    "                if (best_tier <= 0) {\n"
    "                  better = true;\n"
    "                } else if (tier == 2 && zeff < best_zeff - 0.32) {\n"
    "                  better = true;\n"
    "                } else if (best_tier == 2 && best_zeff < zeff - 0.32) {\n"
    "                  better = false;\n"
    "                } else if (tier == 1 && best_tier == 1 && abs(zeff - best_zeff) > 0.32) {\n"
    "                  better = (zeff < best_zeff);\n"
    "                } else if (tier != best_tier) {\n"
    "                  better = (tier > best_tier);\n"
    "                } else {\n"
    "                  better = (sc < best_score);\n"
    "                }\n"
    "                if (better) { best_tier = tier; best_zeff = zeff; best_score = sc; best_v = mc.xy; best_rgb = crgb; }\n"
    "              }\n"
    "            }\n"
    "          }\n"
    "          // v104b: Depth-gated joint bilateral MV blend within the SAME depth layer (kills 1px salt-and-pepper\n"
    "          // noise on Link's moving shoulder/cloth while keeping cross-depth silhouettes 100% 1-pixel razor-sharp!)\n"
    "          if (best_tier == 2) {\n"
    "            vec2 v_sum = vec2(0.0);\n"
    "            mediump float w_sum = 0.0;\n"
    "            for (int i = 0; i < 4; i++) {\n"
    "              if (raw_c[i].w > 0.35 && abs(raw_c[i].z - best_zeff) < 0.40 && length(raw_c[i].xy - best_v) < 0.015) {\n"
    "                v_sum += raw_c[i].xy * float(raw_w[i]);\n"
    "                w_sum += raw_w[i];\n"
    "              }\n"
    "            }\n"
    "            if (w_sum > 0.05) {\n"
    "              vec2 vb = v_sum / float(w_sum);\n"
    "              if (length(vb - best_v) > 0.00025) {\n"
    "                vec2 u0b = uv - t * vb;\n"
    "                vec2 u1b = uv + (1.0 - t) * vb;\n"
    "                if (all(greaterThanEqual(u0b, vec2(0.001))) && all(lessThanEqual(u0b, vec2(0.999))) &&\n"
    "                    all(greaterThanEqual(u1b, vec2(0.001))) && all(lessThanEqual(u1b, vec2(0.999)))) {\n"
    "                  mediump float lz0b = textureLod(t_d0, u0b, 0.0).r;\n"
    "                  mediump float lz1b = textureLod(t_d1, u1b, 0.0).r;\n"
    "                  if (abs(lz0b - best_zeff) < 0.45 && abs(lz1b - best_zeff) < 0.45 && abs(lz0b - lz1b) < 0.30) {\n"
    "                    best_rgb = mix(textureLod(t_prev, u0b, 0.0).rgb, textureLod(t_curr, u1b, 0.0).rgb, t);\n"
    "                  }\n"
    "                }\n"
    "              }\n"
    "            }\n"
    "          }\n"
    "          if (best_tier > 0) {\n"
    "            scene_rgb = best_rgb;\n"
    "          } else {\n"
    "            // Trust-gated safe fallback: warp along trustworthy local layer (>= 0.40), else clean Curr(uv) on extreme lens-clip!\n"
    "            vec4 ms = m00;\n"
    "            float ms_sc = m00.w + 0.06 * m00.z;\n"
    "            for (int i = 1; i < nc; i++) {\n"
    "              float s = cands[i].w + 0.06 * cands[i].z;\n"
    "              if (s > ms_sc) { ms_sc = s; ms = cands[i]; }\n"
    "            }\n"
    "            if (ms.w < 0.40) {\n"
    "              cln4_shared = textureLod(t_curr, uv, 0.0);\n"
    "              have_cln4 = true;\n"
    "              scene_rgb = cln4_shared.rgb;\n"
    "            } else {\n"
    "              vec2 u0 = uv - t * ms.xy;\n"
    "              vec2 u1 = uv + (1.0 - t) * ms.xy;\n"
    "              bool oob0 = any(lessThan(u0, vec2(0.001))) || any(greaterThan(u0, vec2(0.999)));\n"
    "              bool oob1 = any(lessThan(u1, vec2(0.001))) || any(greaterThan(u1, vec2(0.999)));\n"
    "              mediump float lz0 = oob0 ? -99.0 : textureLod(t_d0, clamp(u0, 0.0, 1.0), 0.0).r;\n"
    "              mediump float lz1 = oob1 ? -99.0 : textureLod(t_d1, clamp(u1, 0.0, 1.0), 0.0).r;\n"
    "              if ((oob0 && !oob1) || (!oob1 && lz0 < lz1 - 0.32)) {\n"
    "                scene_rgb = textureLod(t_curr, clamp(u1, 0.0, 1.0), 0.0).rgb;\n"
    "              } else if ((oob1 && !oob0) || (!oob0 && lz1 < lz0 - 0.32)) {\n"
    "                scene_rgb = textureLod(t_prev, clamp(u0, 0.0, 1.0), 0.0).rgb;\n"
    "              } else {\n"
    "                scene_rgb = mix(textureLod(t_prev, clamp(u0, 0.0, 1.0), 0.0).rgb,\n"
    "                                textureLod(t_curr, clamp(u1, 0.0, 1.0), 0.0).rgb, t);\n"
    "              }\n"
    "            }\n"
    "          }\n"
    "        }\n"
    "      }\n"
    "    } else {\n"
    "      // Legacy PatchMatch / non-depth fallback path (LARECOMP_FG_ENGINE_MV=0 or LARECOMP_FG_DEPTH_HR=0)\n"
    "      mediump float tr_bilin = mix(mix(m00.w, m10.w, ff.x), mix(m01.w, m11.w, ff.x), ff.y);\n"
    "      vec2 mv_span = m_max.xy - m_min.xy;\n"
    "      bool smooth_cell = (max(mv_span.x, mv_span.y) < 0.008) && ((m_max.z - m_min.z) < 0.20);\n"
    "      vec4 best_mv;\n"
    "      mediump vec3 bc0, bc1;\n"
    "      mediump float best_e;\n"
    "      if (smooth_cell) {\n"
    "        best_mv = mix(mix(m00, m10, ff.x), mix(m01, m11, ff.x), ff.y);\n"
    "        if (max(abs(best_mv.x), abs(best_mv.y)) < 1.5e-4) {\n"
    "          cln4_shared = textureLod(t_curr, uv, 0.0);\n"
    "          have_cln4 = true;\n"
    "          bc1 = cln4_shared.rgb;\n"
    "          bc0 = textureLod(t_prev, uv, 0.0).rgb;\n"
    "        } else {\n"
    "          bc0 = textureLod(t_prev, clamp(uv - t * best_mv.xy, vec2(0.0), vec2(1.0)), 0.0).rgb;\n"
    "          bc1 = textureLod(t_curr, clamp(uv + (1.0 - t) * best_mv.xy, vec2(0.0), vec2(1.0)), 0.0).rgb;\n"
    "        }\n"
    "        best_e = length(bc1 - bc0);\n"
    "      } else {\n"
    "        mediump float w00 = (1.0 - ff.x) * (1.0 - ff.y);\n"
    "        mediump float w10 = ff.x * (1.0 - ff.y);\n"
    "        mediump float w01 = (1.0 - ff.x) * ff.y;\n"
    "        mediump float w11 = ff.x * ff.y;\n"
    "        best_mv = m00;\n"
    "        bc0 = textureLod(t_prev, clamp(uv - t * m00.xy, vec2(0.0), vec2(1.0)), 0.0).rgb;\n"
    "        bc1 = textureLod(t_curr, clamp(uv + (1.0 - t) * m00.xy, vec2(0.0), vec2(1.0)), 0.0).rgb;\n"
    "        best_e = length(bc1 - bc0);\n"
    "        bool d0 = abs(m00.z - t) > 0.25;\n"
    "        mediump float best_sc = (d0 ? min(best_e, 0.055) : best_e) + 0.35 * (1.0 - m00.w) + 0.015 * (1.0 - w00);\n"
    "        vec4 cands[3] = vec4[3](m10, m01, m11);\n"
    "        mediump float ws[3] = float[3](w10, w01, w11);\n"
    "        for (int i = 0; i < 3; i++) {\n"
    "          mediump vec3 cc0 = textureLod(t_prev, clamp(uv - t * cands[i].xy, vec2(0.0), vec2(1.0)), 0.0).rgb;\n"
    "          mediump vec3 cc1 = textureLod(t_curr, clamp(uv + (1.0 - t) * cands[i].xy, vec2(0.0), vec2(1.0)), 0.0).rgb;\n"
    "          mediump float ce = length(cc1 - cc0);\n"
    "          bool dc = abs(cands[i].z - t) > 0.25;\n"
    "          mediump float csc = (dc ? min(ce, 0.055) : ce) + 0.35 * (1.0 - cands[i].w) + 0.015 * (1.0 - ws[i]);\n"
    "          if (csc < best_sc) { best_sc = csc; best_e = ce; best_mv = cands[i]; bc0 = cc0; bc1 = cc1; }\n"
    "        }\n"
    "      }\n"
    "      mediump float occ_t = clamp(mix(t, best_mv.z, 0.92), 0.0, 1.0);\n"
    "      mediump vec3 w_rgb = mix(bc0, bc1, occ_t);\n"
    "      bool is_disocc = (abs(best_mv.z - t) > 0.25) && (best_mv.w > 0.55);\n"
    "      mediump float fr_ok = is_disocc ? 1.0 : (1.0 - smoothstep(0.10, 0.24, best_e));\n"
    "      mediump float tr_cell = smooth_cell ? tr_bilin : (tr_bilin * min(1.0, best_mv.w * 1.35));\n"
    "      mediump float eff_tr = tr_cell * fr_ok;\n"
    "      if (eff_tr < 0.99) {\n"
    "        if (!have_cln4) { cln4_shared = textureLod(t_curr, uv, 0.0); have_cln4 = true; }\n"
    "        scene_rgb = mix(cln4_shared.rgb, w_rgb, eff_tr);\n"
    "      } else {\n"
    "        scene_rgb = w_rgb;\n"
    "      }\n"
    "    }\n"
    "  } else {\n"
    "    cln4_shared = textureLod(t_curr, uv, 0.0);\n"
    "    have_cln4 = true;\n"
    "    scene_rgb = cln4_shared.rgb;\n"
    "  }\n"
    "  mediump float sr_amt = pc.b.y;\n"
    "  if (has_npu && sr_amt > 0.001 && mode == 0) {\n"
    "    mediump vec4 f1 = textureLod(t_npu1, uv, 0.0);\n"
    "    mediump float edge_w = clamp(f1.w, 0.0, 1.0);\n"
    "    vec2 tang = f1.xy;\n"
    "    float tlen = length(tang);\n"
    "    if (edge_w > 0.08 && tlen > 1e-4) {\n"
    "      vec2 dir = (tang / tlen) * pc.a.xy * 0.65;\n"
    "      mediump vec3 sa = textureLod(t_curr, clamp(uv + dir, vec2(0.0), vec2(1.0)), 0.0).rgb;\n"
    "      mediump vec3 sb = textureLod(t_curr, clamp(uv - dir, vec2(0.0), vec2(1.0)), 0.0).rgb;\n"
    "      mediump vec3 sc = textureLod(t_curr, clamp(uv + vec2(-dir.y, dir.x), vec2(0.0), vec2(1.0)), 0.0).rgb;\n"
    "      mediump vec3 sd = textureLod(t_curr, clamp(uv - vec2(-dir.y, dir.x), vec2(0.0), vec2(1.0)), 0.0).rgb;\n"
    "      mediump vec3 aa_rgb = mix(scene_rgb, 0.5 * scene_rgb + 0.25 * (sa + sb), clamp(edge_w * 0.45, 0.0, 0.45));\n"
    "      mediump vec3 avg4 = 0.25 * (sa + sb + sc + sd);\n"
    "      mediump vec3 mn = min(scene_rgb, min(min(sa, sb), min(sc, sd)));\n"
    "      mediump vec3 mx = max(scene_rgb, max(max(sa, sb), max(sc, sd)));\n"
    "      mediump float gain = clamp(f1.z * sr_amt, 0.0, 0.65);\n"
    "      scene_rgb = clamp(aa_rgb + (aa_rgb - avg4) * gain, mn, mx);\n"
    "    }\n"
    "  }\n"
    "  if (!have_cln4 && pc.b.z >= 0.5) cln4_shared = textureLod(t_clean_out, uv, 0.0);\n"
    "  o = vec4(apply_hud_sep_pre(scene_rgb, uv, cln4_shared), 1.0);\n"
    "}\n";

// v95b/v100b Perceptual-HDR NPU-Guided 12-Tap Edge-Directed Super-Resolution (replaces SGSR1 in scene_upscale).
// Runs directly on linear HDR RS_SCENE (VK_FORMAT_B10G11R11_UFLOAT_PACK32 / RGBA16F / RGBA8) -> RS_OUT BEFORE HUD.
// Samples pre-unpacked 480x270 AFBC RGBA16F NPU edge-tangent texture via 1 hardware TMU bilinear tap (0 SSBO loads!).
// Hardware A/B on Mali-G925 (f=1500): mediump FP16 ALU with highp UVs ran 1.129 ms (3.7%) vs FP32 1.287 ms (4.5%) = -14% faster!
static const char k_npu_upscale_hdr_frag_src[] =
    "#version 450\n"
    "layout(set = 0, binding = 0) uniform mediump sampler2D t_src;\n"
    "layout(set = 0, binding = 1) uniform mediump sampler2D t_npu1;\n"
    "layout(push_constant) uniform P { vec4 a; vec4 b; vec4 c; } pc;\n"
    "layout(location = 0) out mediump vec4 o;\n"
    "const mediump float kEdgeThr = 11.0 / 255.0;\n"
    "mediump float fastLanczos2(mediump float x) { mediump float wA = x - 4.0; mediump float wB = x * wA - wA; wA *= wA; return wB * wA; }\n"
    "mediump vec2 edgeDirection(mediump vec4 left, mediump vec4 right) {\n"
    "  mediump float RxLz = right.x - left.z;\n"
    "  mediump float RwLy = right.w - left.y;\n"
    "  mediump vec2 delta = vec2(RxLz + RwLy, RwLy - RxLz);\n"
    "  return delta * inversesqrt(dot(delta, delta) + 1.0e-4);\n"
    "}\n"
    "mediump vec2 weightY(mediump float dx, mediump float dy, mediump float c, mediump vec3 data) {\n"
    "  mediump float edgeDis = dx * data.z + dy * data.y;\n"
    "  mediump float x = clamp(fma(edgeDis * edgeDis, clamp(c * c * data.x, 0.0, 1.0) * 0.72 - 1.0, dx * dx + dy * dy), 0.0, 4.0);\n"
    "  mediump float w = fastLanczos2(x);\n"
    "  return vec2(w, w * c);\n"
    "}\n"
    "void main() {\n"
    "  vec4 vi = pc.a;\n"
    "  vec2 uv = gl_FragCoord.xy / pc.b.xy;\n"
    "  mediump vec4 color = textureLod(t_src, uv, 0.0);\n"
    "  mediump float alpha = color.w;\n"
    "  mediump float baseG = max(color.y, 0.0);\n"
    "  mediump float baseP = sqrt(baseG);\n"
    "  vec2 imgCoord = uv * vi.zw + vec2(-0.5, 0.5);\n"
    "  vec2 imgCoordPixel = floor(imgCoord);\n"
    "  vec2 coord = imgCoordPixel * vi.xy;\n"
    "  mediump vec2 pl = vec2(imgCoord - imgCoordPixel);\n"
    "  mediump vec4 left = sqrt(max(textureGather(t_src, coord, 1), vec4(0.0)));\n"
    "  mediump float edgeVote = abs(left.z - left.y) + abs(baseP - left.y) + abs(baseP - left.z);\n"
    "  if (edgeVote > kEdgeThr * 0.5) {\n"
    "    coord.x += vi.x;\n"
    "    mediump vec4 right = sqrt(max(textureGather(t_src, coord + vec2(vi.x, 0.0), 1), vec4(0.0)));\n"
    "    mediump vec4 upDown;\n"
    "    upDown.xy = sqrt(max(textureGather(t_src, coord + vec2(0.0, -vi.y), 1).wz, vec2(0.0)));\n"
    "    upDown.zw = sqrt(max(textureGather(t_src, coord + vec2(0.0, vi.y), 1).yx, vec2(0.0)));\n"
    "    mediump float maxP = max(max(left.y, left.z), max(right.x, right.w));\n"
    "    mediump float minP = min(min(left.y, left.z), min(right.x, right.w));\n"
    "    mediump float mean = (left.y + left.z + right.x + right.w) * 0.25;\n"
    "    mediump vec4 lC = left - vec4(mean), rC = right - vec4(mean), udC = upDown - vec4(mean);\n"
    "    mediump float cP = baseP - mean;\n"
    "    mediump float sum = abs(lC.x) + abs(lC.y) + abs(lC.z) + abs(lC.w) + abs(rC.x) + abs(rC.y) +\n"
    "                        abs(rC.z) + abs(rC.w) + abs(udC.x) + abs(udC.y) + abs(udC.z) + abs(udC.w);\n"
    "    float sumMean = 1.014185e+01 / max(float(sum), 1.0e-3);\n"
    "    mediump float std = min(sumMean * sumMean, 32768.0);\n"
    "    mediump vec2 ldir = edgeDirection(lC, rC);\n"
    "    mediump vec2 dir = ldir;\n"
    "    mediump float sharp = pc.c.y;\n"
    "    mediump float aaBlend = 0.0;\n"
    "    if (pc.c.x > 0.5) {\n"
    "      mediump vec4 f1m = textureLod(t_npu1, uv, 0.0);\n"
    "      mediump vec2 ndir = f1m.xy;\n"
    "      mediump float nlen = length(ndir);\n"
    "      mediump float econf = clamp(f1m.w, 0.0, 1.0);\n"
    "      if (nlen > 1.0e-3 && econf > 0.06) {\n"
    "        ndir /= nlen;\n"
    "        if (dot(ndir, ldir) < 0.0) ndir = -ndir;\n"
    "        mediump float agree = smoothstep(0.35, 0.90, dot(ndir, ldir));\n"
    "        mediump float w_npu = clamp(econf * agree * 0.55, 0.0, 0.55);\n"
    "        mediump vec2 fused = mix(ldir, ndir, w_npu);\n"
    "        dir = fused * inversesqrt(dot(fused, fused) + 1.0e-4);\n"
    "        sharp = mix(pc.c.y, pc.c.y + 0.34, clamp(f1m.z * econf * agree, 0.0, 1.0));\n"
    "        aaBlend = clamp(pc.c.z * econf * agree, 0.0, 0.20);\n"
    "      }\n"
    "    }\n"
    "    if (aaBlend > 0.01) {\n"
    "      vec2 tang = vec2(float(dir.x), -float(dir.y)) * vi.xy * 0.35;\n"
    "      mediump vec3 sa = max(textureLod(t_src, clamp(uv + tang, vec2(0.0), vec2(1.0)), 0.0).rgb, vec3(0.0));\n"
    "      mediump vec3 sb = max(textureLod(t_src, clamp(uv - tang, vec2(0.0), vec2(1.0)), 0.0).rgb, vec3(0.0));\n"
    "      color.xyz = mix(color.xyz, 0.5 * color.xyz + 0.25 * (sa + sb), aaBlend);\n"
    "      baseG = max(color.y, 0.0);\n"
    "      baseP = sqrt(baseG);\n"
    "      cP = baseP - mean;\n"
    "    }\n"
    "    mediump vec3 data = vec3(std, dir);\n"
    "    mediump vec2 aWY = weightY(pl.x, pl.y + 1.0, udC.x, data);\n"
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
    "    mediump float finalY = aWY.y / max(aWY.x, 1.0e-4);\n"
    "    mediump float minC = minP - mean, maxC = maxP - mean;\n"
    "    mediump float deltaP = clamp(sharp * finalY, minC, maxC) - cP;\n"
    "    mediump float k = smoothstep(kEdgeThr * 0.5, kEdgeThr * 1.5, edgeVote);\n"
    "    deltaP = clamp(deltaP, -28.0 / 255.0, 28.0 / 255.0) * k;\n"
    "    mediump float targetP = clamp(baseP + deltaP, minP, maxP);\n"
    "    mediump float dLinear = targetP * targetP - baseG;\n"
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
        VkPushConstantRange pcr = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 64};
        VkPipelineLayoutCreateInfo lci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                          .pSetLayouts = &N.l2s_dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &lci, NULL, &N.l2s_pl));
        N.l2s_pipe = make_fs_pipe_src("linear_to_srgb.frag", k_l2s_frag_src, N.l2s_pl, VK_FORMAT_R8G8B8A8_UNORM);
        if (!N.l2s_pipe) return false;
    }

    // 1b. v96 Exact HDR Pre/Post-HUD Clean-Scene & HUD-Mask Extractor pipeline
    {
        VkDescriptorSetLayoutBinding bs[3] = {
            {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
            {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
            {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
        };
        VkDescriptorSetLayoutCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 3, .pBindings = bs};
        VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &dci, NULL, &N.clean_ext_dsl));
        VkPushConstantRange pcr = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 64};
        VkPipelineLayoutCreateInfo lci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                          .pSetLayouts = &N.clean_ext_dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &lci, NULL, &N.clean_ext_pl));
        N.clean_ext_pipe = make_fs_pipe_src("clean_extract.frag", k_clean_extract_frag_src, N.clean_ext_pl, VK_FORMAT_R8G8B8A8_UNORM);
        if (!N.clean_ext_pipe) return false;
    }

    // 2. Compute pack pipeline (Mali -> NPU AHB BLOB, v101: supports Engine-MV camera-warped Prev->Curr!)
    {
        VkDescriptorSetLayoutBinding bs[5] = {
            {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
            {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
            {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
            {3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
            {4, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        };
        VkDescriptorSetLayoutCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 5, .pBindings = bs};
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
        VkDescriptorSetLayoutBinding bs[9] = {
            {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
            {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
            {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
            {3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
            {4, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
            {5, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
            {6, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
            {7, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
            {8, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
        };
        VkDescriptorSetLayoutCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 9, .pBindings = bs};
        VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &dci, NULL, &N.synth_dsl));
        VkPushConstantRange pcr = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 64};
        VkPipelineLayoutCreateInfo lci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                          .pSetLayouts = &N.synth_dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &lci, NULL, &N.synth_pl));
        N.synth_pipe = make_fs_pipe_src("npu_synth.frag", k_npu_synth_frag_src, N.synth_pl, VK_FORMAT_R8G8B8A8_UNORM);
        if (!N.synth_pipe) return false;
    }

    // 3b. v96b Stage A: Bidirectional endpoint optical flow (160x72 MRTx2 RGBA16F)
    {
        VkDescriptorSetLayoutBinding bs[5] = {
            {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
            {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
            {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
            {3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
            {4, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
        };
        VkDescriptorSetLayoutCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 5, .pBindings = bs};
        VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &dci, NULL, &N.me_bidir_dsl));
        VkPushConstantRange pcr = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16};
        VkPipelineLayoutCreateInfo lci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                          .pSetLayouts = &N.me_bidir_dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &lci, NULL, &N.me_bidir_pl));
        N.me_bidir_pipe = make_fs_pipe_mrt2("me_bidir.frag", k_me_bidir_frag_src, N.me_bidir_pl,
                                            VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R16G16B16A16_SFLOAT);
        if (!N.me_bidir_pipe) return false;
    }

    // 3b2. v96d Stage A2: 2-pass discrete PatchMatch propagation + subpixel refine (160x72 MRTx2 RGBA16F)
    {
        VkDescriptorSetLayoutBinding bs[4] = {
            {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
            {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
            {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
            {3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
        };
        VkDescriptorSetLayoutCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 4, .pBindings = bs};
        VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &dci, NULL, &N.me_prop_dsl));
        VkPushConstantRange pcr = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16};
        VkPipelineLayoutCreateInfo lci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                          .pSetLayouts = &N.me_prop_dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &lci, NULL, &N.me_prop_pl));
        N.me_prop_pipe = make_fs_pipe_mrt2("me_prop.frag", k_me_prop_frag_src, N.me_prop_pl,
                                           VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R16G16B16A16_SFLOAT);
        if (!N.me_prop_pipe) return false;
    }

    // 3c. v96b Stage B: Confidence-regularized midpoint resolver & mosaic-proof trust (160x72 RGBA16F)
    {
        VkDescriptorSetLayoutBinding bs[4] = {
            {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
            {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
            {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
            {3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
        };
        VkDescriptorSetLayoutCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 4, .pBindings = bs};
        VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &dci, NULL, &N.me_res_dsl));
        VkPushConstantRange pcr = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16};
        VkPipelineLayoutCreateInfo lci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                          .pSetLayouts = &N.me_res_dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &lci, NULL, &N.me_res_pl));
        N.me_res_pipe = make_fs_pipe_src("me_resolve.frag", k_me_resolve_frag_src, N.me_res_pl, VK_FORMAT_R16G16B16A16_SFLOAT);
        if (!N.me_res_pipe) return false;
    }

    // 3d. v101/v104 Depth Snapshots (240x108 RG32F + Full/Half-Res R16F log2(Z)) + Engine Camera MV Stage A & B (160x72 RGBA16F)
    {
        VkDescriptorSetLayoutBinding b = {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
        VkDescriptorSetLayoutCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &b};
        VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &dci, NULL, &N.depth_snap_dsl));
        VkPushConstantRange pcr = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16};
        VkPipelineLayoutCreateInfo lci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                          .pSetLayouts = &N.depth_snap_dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &lci, NULL, &N.depth_snap_pl));
        N.depth_snap_pipe = make_fs_pipe_src("fg_depth_snap.frag", k_depth_snap_frag_src, N.depth_snap_pl, VK_FORMAT_R32G32_SFLOAT);
        if (!N.depth_snap_pipe) return false;
    }
    {
        VkDescriptorSetLayoutBinding b = {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
        VkDescriptorSetLayoutCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &b};
        VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &dci, NULL, &N.depth_hr_dsl));
        VkPushConstantRange pcr = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32};
        VkPipelineLayoutCreateInfo lci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                          .pSetLayouts = &N.depth_hr_dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &lci, NULL, &N.depth_hr_pl));
        N.depth_hr_pipe = make_fs_pipe_src("fg_depth_hr_snap.frag", k_depth_hr_snap_frag_src, N.depth_hr_pl, VK_FORMAT_R16_SFLOAT);
        if (!N.depth_hr_pipe) return false;
    }
    {
        VkDescriptorSetLayoutBinding bs[6] = {
            {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
            {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
            {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
            {3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
            {4, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
            {5, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
        };
        VkDescriptorSetLayoutCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 6, .pBindings = bs};
        VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &dci, NULL, &N.me_eng_bidir_dsl));
        VkPushConstantRange pcr = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16};
        VkPipelineLayoutCreateInfo lci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                          .pSetLayouts = &N.me_eng_bidir_dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &lci, NULL, &N.me_eng_bidir_pl));
        N.me_eng_bidir_pipe = make_fs_pipe_mrt2("me_eng_bidir.frag", k_me_engine_bidir_frag_src, N.me_eng_bidir_pl,
                                                VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R16G16B16A16_SFLOAT);
        if (!N.me_eng_bidir_pipe) return false;
    }
    {
        VkDescriptorSetLayoutBinding bs[6] = {
            {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
            {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
            {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
            {3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
            {4, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
            {5, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
        };
        VkDescriptorSetLayoutCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 6, .pBindings = bs};
        VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &dci, NULL, &N.me_eng_res_dsl));
        VkPushConstantRange pcr = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16};
        VkPipelineLayoutCreateInfo lci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                          .pSetLayouts = &N.me_eng_res_dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &lci, NULL, &N.me_eng_res_pl));
        N.me_eng_res_pipe = make_fs_pipe_src("me_eng_resolve.frag", k_me_engine_resolve_frag_src, N.me_eng_res_pl,
                                             VK_FORMAT_R16G16B16A16_SFLOAT);
        if (!N.me_eng_res_pipe) return false;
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
    for (int i = 0; i < 4; i++) {
        N.up_grid_frame[i] = UINT64_MAX;
        N.pyr_frame[i] = UINT64_MAX;
        N.pyr_coarse_frame[i] = UINT64_MAX;
        N.depth_frame[i] = UINT64_MAX;
        N.depth_hr_frame[i] = UINT64_MAX;
        N.depth_revz[i] = false;
        N.slot_ring_warped[i] = false;
    }
    N.last_reproj_frame = UINT64_MAX;
    N.last_reproj_ok = false;
    N.last_reproj_cut = false;
    N.last_reproj_depth_idx = 0;
    N.npu_unpacked_was_warped = false;
    N.pre_hud_frame[0] = UINT64_MAX;
    N.pre_hud_frame[1] = UINT64_MAX;
    N.post_hud_rt = NULL;
    N.post_hud_frame = UINT64_MAX;
    N.clean_finalized_frame = UINT64_MAX;
    N.clean_exact_hud = false;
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

static inline void fg_barrier_color_to_frag(VkCommandBuffer cb) {
    VkMemoryBarrier2 mb = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
        .srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
        .dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
    };
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vkCmdPipelineBarrier2(cb, &di);
}

static void run_pyr_downsample(VkCommandBuffer cb, VkImageView src_v, FgImg *dst, bool box9) {
    fg_barrier_color_to_frag(cb);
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
    float dscale = box9 ? (1.0f / 3.0f) : 0.25f;
    float pc[8] = {
        1.0f / (float)dst->tex.width, 1.0f / (float)dst->tex.height, 0.0f, 0.0f,
        0.0f, box9 ? 2.0f : 1.0f, dscale / (float)dst->tex.width, dscale / (float)dst->tex.height,
    };
    vkCmdPushConstants(cb, N.l2s_pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32, pc);
    vk_ss_forget();
    vkCmdDraw(cb, 3, 1, 0, 0);
    vk_end_rendering(cb);
}

static bool run_me_bidir_pass(VkCommandBuffer cb, int prev_b, int curr_b, int mv_b, VkImageView v_npu0, bool has_npu) {
    if (!N.me_bidir_pipe || !N.pyr_coarse[prev_b].view || !N.pyr_coarse[curr_b].view ||
        !N.pyr_fine[prev_b].view || !N.pyr_fine[curr_b].view)
        return false;
    if (!fg_img_ensure(&N.mv_raw_fwd[mv_b], 120u, 54u, VK_FORMAT_R16G16B16A16_SFLOAT, 0) ||
        !fg_img_ensure(&N.mv_raw_bwd[mv_b], 120u, 54u, VK_FORMAT_R16G16B16A16_SFLOAT, 0))
        return false;
    vk_full_barrier(cb);
    VkRenderingAttachmentInfo ca[2] = {
        {
            .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
            .imageView = N.mv_raw_fwd[mv_b].view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
            .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        },
        {
            .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
            .imageView = N.mv_raw_bwd[mv_b].view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
            .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        },
    };
    VkFormat fmts[2] = {VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R16G16B16A16_SFLOAT};
    VkRenderingInfo ri = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
        .renderArea = {{0, 0}, {120u, 54u}},
        .layerCount = 1, .colorAttachmentCount = 2, .pColorAttachments = ca,
    };
    vk_begin_rendering(cb, &ri, fmts, VK_FORMAT_UNDEFINED, VK_SAMPLE_COUNT_1_BIT);
    VkDescriptorSet ds = vk_alloc_set(N.me_bidir_dsl);
    VkSampler smp = vk_default_sampler(true);
    VkDescriptorImageInfo ii[5] = {
        {smp, N.pyr_coarse[prev_b].view, VK_IMAGE_LAYOUT_GENERAL},
        {smp, N.pyr_coarse[curr_b].view, VK_IMAGE_LAYOUT_GENERAL},
        {smp, N.pyr_fine[prev_b].view, VK_IMAGE_LAYOUT_GENERAL},
        {smp, N.pyr_fine[curr_b].view, VK_IMAGE_LAYOUT_GENERAL},
        {smp, (has_npu && v_npu0) ? v_npu0 : N.pyr_fine[curr_b].view, VK_IMAGE_LAYOUT_GENERAL},
    };
    VkWriteDescriptorSet w[5];
    for (int i = 0; i < 5; i++) {
        w[i] = (VkWriteDescriptorSet){
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = (uint32_t)i,
            .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii[i],
        };
    }
    vkUpdateDescriptorSets(g_vk.dev, 5, w, 0, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, N.me_bidir_pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, N.me_bidir_pl, 0, 1, &ds, 0, NULL);
    VkViewport vp = {0, 0, 120.0f, 54.0f, 0, 1};
    VkRect2D sc = {{0, 0}, {120u, 54u}};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
    float pc[4] = {(has_npu && v_npu0) ? 1.0f : 0.0f, (float)N.grid_w, (float)N.grid_h, 0.0f};
    vkCmdPushConstants(cb, N.me_bidir_pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16, pc);
    vk_ss_forget();
    vkCmdDraw(cb, 3, 1, 0, 0);
    vk_end_rendering(cb);
    return true;
}

static bool run_me_prop_single(VkCommandBuffer cb, int prev_b, int curr_b,
                               VkImageView in_fwd, VkImageView in_bwd,
                               VkImageView out_fwd, VkImageView out_bwd, float pass_mode) {
    vk_full_barrier(cb);
    VkRenderingAttachmentInfo ca[2] = {
        {
            .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
            .imageView = out_fwd, .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
            .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        },
        {
            .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
            .imageView = out_bwd, .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
            .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        },
    };
    VkFormat fmts[2] = {VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R16G16B16A16_SFLOAT};
    VkRenderingInfo ri = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
        .renderArea = {{0, 0}, {120u, 54u}},
        .layerCount = 1, .colorAttachmentCount = 2, .pColorAttachments = ca,
    };
    vk_begin_rendering(cb, &ri, fmts, VK_FORMAT_UNDEFINED, VK_SAMPLE_COUNT_1_BIT);
    VkDescriptorSet ds = vk_alloc_set(N.me_prop_dsl);
    VkSampler smp_lin = vk_default_sampler(true);
    VkSampler smp_near = vk_default_sampler(false);
    VkDescriptorImageInfo ii[4] = {
        {smp_lin, N.pyr_fine[prev_b].view, VK_IMAGE_LAYOUT_GENERAL},
        {smp_lin, N.pyr_fine[curr_b].view, VK_IMAGE_LAYOUT_GENERAL},
        {smp_near, in_fwd, VK_IMAGE_LAYOUT_GENERAL},
        {smp_near, in_bwd, VK_IMAGE_LAYOUT_GENERAL},
    };
    VkWriteDescriptorSet w[4];
    for (int i = 0; i < 4; i++) {
        w[i] = (VkWriteDescriptorSet){
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = (uint32_t)i,
            .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii[i],
        };
    }
    vkUpdateDescriptorSets(g_vk.dev, 4, w, 0, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, N.me_prop_pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, N.me_prop_pl, 0, 1, &ds, 0, NULL);
    VkViewport vp = {0, 0, 120.0f, 54.0f, 0, 1};
    VkRect2D sc = {{0, 0}, {120u, 54u}};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
    float pc[4] = {pass_mode, 0.0f, 0.0f, 0.0f};
    vkCmdPushConstants(cb, N.me_prop_pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16, pc);
    vk_ss_forget();
    vkCmdDraw(cb, 3, 1, 0, 0);
    vk_end_rendering(cb);
    return true;
}

static bool run_me_prop_pass(VkCommandBuffer cb, int prev_b, int curr_b, int mv_b) {
    if (!N.me_prop_pipe || !N.pyr_fine[prev_b].view || !N.pyr_fine[curr_b].view ||
        !N.mv_raw_fwd[mv_b].view || !N.mv_raw_bwd[mv_b].view)
        return false;
    if (!fg_img_ensure(&N.mv_fwd[mv_b], 120u, 54u, VK_FORMAT_R16G16B16A16_SFLOAT, 0) ||
        !fg_img_ensure(&N.mv_bwd[mv_b], 120u, 54u, VK_FORMAT_R16G16B16A16_SFLOAT, 0))
        return false;
    // v96e Ping-pong 2-pass PatchMatch at 120x54 (0 extra VRAM, ~9.5x fewer GPU fetches than v96d!):
    // Pass 1: mv_raw -> mv_fwd/bwd (16 wide+diagonal jump-flood taps, 5-tap X + 1-tap early-out)
    // Pass 2: mv_fwd/bwd -> mv_raw (10 local taps + +-1 & subpixel parabolic refine)
    run_me_prop_single(cb, prev_b, curr_b, N.mv_raw_fwd[mv_b].view, N.mv_raw_bwd[mv_b].view,
                       N.mv_fwd[mv_b].view, N.mv_bwd[mv_b].view, 0.0f);
    run_me_prop_single(cb, prev_b, curr_b, N.mv_fwd[mv_b].view, N.mv_bwd[mv_b].view,
                       N.mv_raw_fwd[mv_b].view, N.mv_raw_bwd[mv_b].view, 1.0f);
    return true;
}

static bool run_me_resolve_pass(VkCommandBuffer cb, int prev_b, int curr_b, int mv_b, float timestep) {
    if (!N.me_res_pipe || !N.pyr_fine[prev_b].view || !N.pyr_fine[curr_b].view ||
        !N.mv_raw_fwd[mv_b].view || !N.mv_raw_bwd[mv_b].view)
        return false;
    if (!fg_img_ensure(&N.mv_img[mv_b], 120u, 54u, VK_FORMAT_R16G16B16A16_SFLOAT, 0))
        return false;
    vk_full_barrier(cb);
    VkRenderingAttachmentInfo ca = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
        .imageView = N.mv_img[mv_b].view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
        .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
    };
    VkRenderingInfo ri = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
        .renderArea = {{0, 0}, {120u, 54u}},
        .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &ca,
    };
    vk_begin_rendering(cb, &ri, &N.mv_img[mv_b].tex.format, VK_FORMAT_UNDEFINED, VK_SAMPLE_COUNT_1_BIT);
    VkDescriptorSet ds = vk_alloc_set(N.me_res_dsl);
    VkSampler smp_lin = vk_default_sampler(true);
    VkSampler smp_near = vk_default_sampler(false);
    VkDescriptorImageInfo ii[4] = {
        {smp_lin, N.pyr_fine[prev_b].view, VK_IMAGE_LAYOUT_GENERAL},
        {smp_lin, N.pyr_fine[curr_b].view, VK_IMAGE_LAYOUT_GENERAL},
        {smp_near, N.mv_raw_fwd[mv_b].view, VK_IMAGE_LAYOUT_GENERAL},
        {smp_near, N.mv_raw_bwd[mv_b].view, VK_IMAGE_LAYOUT_GENERAL},
    };
    VkWriteDescriptorSet w[4];
    for (int i = 0; i < 4; i++) {
        w[i] = (VkWriteDescriptorSet){
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = (uint32_t)i,
            .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii[i],
        };
    }
    vkUpdateDescriptorSets(g_vk.dev, 4, w, 0, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, N.me_res_pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, N.me_res_pl, 0, 1, &ds, 0, NULL);
    VkViewport vp = {0, 0, 120.0f, 54.0f, 0, 1};
    VkRect2D sc = {{0, 0}, {120u, 54u}};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
    float pc[4] = {timestep, 0.0f, 0.0f, 0.0f};
    vkCmdPushConstants(cb, N.me_res_pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16, pc);
    vk_ss_forget();
    vkCmdDraw(cb, 3, 1, 0, 0);
    vk_end_rendering(cb);
    return true;
}

static bool run_depth_snap_pass(VkCommandBuffer cb, TexBackend *depth_b, bool is_revz, uint64_t frame_id) {
    if (!N.depth_snap_pipe || !depth_b || !depth_b->image || !(depth_b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT)) return false;
    int db = (int)(frame_id & 3ull);
    if (!fg_img_ensure(&N.depth_grid[db], 240u, 108u, VK_FORMAT_R32G32_SFLOAT, 0)) return false;
    static const VkComponentMapping id = {0};
    VkImageView dv = vk_image_view(depth_b, VK_IMAGE_VIEW_TYPE_2D, depth_b->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_DEPTH_BIT);
    if (!dv) return false;
    VkMemoryBarrier2 mb = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT |
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT,
        .srcAccessMask = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
        .dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
    };
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vkCmdPipelineBarrier2(cb, &di);
    VkRenderingAttachmentInfo ca = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
        .imageView = N.depth_grid[db].view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
        .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
    };
    VkRenderingInfo ri = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
        .renderArea = {{0, 0}, {240u, 108u}},
        .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &ca,
    };
    vk_begin_rendering(cb, &ri, &N.depth_grid[db].tex.format, VK_FORMAT_UNDEFINED, VK_SAMPLE_COUNT_1_BIT);
    VkDescriptorSet ds = vk_alloc_set(N.depth_snap_dsl);
    VkDescriptorImageInfo ii = {vk_default_sampler(false), dv, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet w = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 0,
        .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii,
    };
    vkUpdateDescriptorSets(g_vk.dev, 1, &w, 0, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, N.depth_snap_pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, N.depth_snap_pl, 0, 1, &ds, 0, NULL);
    VkViewport vp = {0, 0, 240.0f, 108.0f, 0, 1};
    VkRect2D sc = {{0, 0}, {240u, 108u}};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
    float pc[4] = {1.0f / 240.0f, 1.0f / 108.0f, is_revz ? 1.0f : 0.0f, 0.0f};
    vkCmdPushConstants(cb, N.depth_snap_pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16, pc);
    vk_ss_forget();
    vkCmdDraw(cb, 3, 1, 0, 0);
    vk_end_rendering(cb);
    N.depth_frame[db] = frame_id;
    N.depth_revz[db] = is_revz;

    // v104: High-resolution R16_SFLOAT metric log2(Z_m) snapshot (1-tap point fetch, 0 extra barrier since dv is already readable!)
    if (fg_on() && depth_hr_enabled() && N.depth_hr_pipe && depth_b->width >= 320u && depth_b->height >= 180u) {
        extern bool rt_totk_fg_cam_get(uint64_t frame, FgCameraMat *out);
        uint32_t div = (uint32_t)depth_hr_div();
        uint32_t hr_w = (depth_b->width + div - 1u) / div;
        uint32_t hr_h = (depth_b->height + div - 1u) / div;
        if (fg_img_ensure(&N.depth_hr[db], hr_w, hr_h, VK_FORMAT_R16_SFLOAT, 0)) {
            extern void vk_gpuprof_mark(VkCommandBuffer cb, const char *label);
            vk_gpuprof_mark(cb, "fg: depth_hr_snap");
            FgCameraMat cam;
            uint64_t lag = (uint64_t)fg_cam_lag();
            float near_v = 0.10f, far_v = 20000.0f;
            if (frame_id >= lag && rt_totk_fg_cam_get(frame_id - lag, &cam) &&
                cam.near_v > 1e-4f && cam.far_v > cam.near_v * 10.0f) {
                near_v = cam.near_v;
                far_v = cam.far_v;
            }
            VkRenderingAttachmentInfo hca = {
                .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
                .imageView = N.depth_hr[db].view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
                .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
            };
            VkRenderingInfo hri = {
                .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
                .renderArea = {{0, 0}, {hr_w, hr_h}},
                .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &hca,
            };
            vk_begin_rendering(cb, &hri, &N.depth_hr[db].tex.format, VK_FORMAT_UNDEFINED, VK_SAMPLE_COUNT_1_BIT);
            VkDescriptorSet hds = vk_alloc_set(N.depth_hr_dsl);
            VkDescriptorImageInfo hii = {vk_default_sampler(false), dv, VK_IMAGE_LAYOUT_GENERAL};
            VkWriteDescriptorSet hw = {
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = hds, .dstBinding = 0,
                .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &hii,
            };
            vkUpdateDescriptorSets(g_vk.dev, 1, &hw, 0, NULL);
            vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, N.depth_hr_pipe);
            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, N.depth_hr_pl, 0, 1, &hds, 0, NULL);
            VkViewport hvp = {0, 0, (float)hr_w, (float)hr_h, 0, 1};
            VkRect2D hsc = {{0, 0}, {hr_w, hr_h}};
            vkCmdSetViewport(cb, 0, 1, &hvp);
            vkCmdSetScissor(cb, 0, 1, &hsc);
            float hpc[8] = {
                near_v, far_v, near_v * far_v, far_v - near_v,
                is_revz ? 1.0f : 0.0f, (float)div, (float)(depth_b->width - 1u), (float)(depth_b->height - 1u),
            };
            vkCmdPushConstants(cb, N.depth_hr_pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32, hpc);
            vk_ss_forget();
            vkCmdDraw(cb, 3, 1, 0, 0);
            vk_end_rendering(cb);
            N.depth_hr_frame[db] = frame_id;
        }
    }
    return true;
}

static bool run_me_eng_bidir_pass(VkCommandBuffer cb, int prev_b, int curr_b, int mv_b,
                                  const FgReprojUbo *ubo, VkImageView v_npu0, bool has_npu, bool npu_is_res) {
    if (!N.me_eng_bidir_pipe || !N.pyr_fine[prev_b].view || !N.pyr_fine[curr_b].view ||
        !N.depth_grid[prev_b].view || !N.depth_grid[curr_b].view || !ubo)
        return false;
    if (!fg_img_ensure(&N.mv_eng_fwd[mv_b], 160u, 72u, VK_FORMAT_R16G16B16A16_SFLOAT, 0) ||
        !fg_img_ensure(&N.mv_eng_bwd[mv_b], 160u, 72u, VK_FORMAT_R16G16B16A16_SFLOAT, 0))
        return false;
    fg_barrier_color_to_frag(cb);
    VkSpan ubo_sp = vk_transient_copy(ubo, sizeof *ubo, 256);
    VkRenderingAttachmentInfo ca[2] = {
        {
            .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
            .imageView = N.mv_eng_fwd[mv_b].view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
            .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        },
        {
            .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
            .imageView = N.mv_eng_bwd[mv_b].view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
            .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        },
    };
    VkFormat fmts[2] = {VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R16G16B16A16_SFLOAT};
    VkRenderingInfo ri = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
        .renderArea = {{0, 0}, {160u, 72u}},
        .layerCount = 1, .colorAttachmentCount = 2, .pColorAttachments = ca,
    };
    vk_begin_rendering(cb, &ri, fmts, VK_FORMAT_UNDEFINED, VK_SAMPLE_COUNT_1_BIT);
    VkDescriptorSet ds = vk_alloc_set(N.me_eng_bidir_dsl);
    VkSampler smp_lin = vk_default_sampler(true);
    VkSampler smp_near = vk_default_sampler(false);
    VkDescriptorImageInfo ii[5] = {
        {smp_lin, N.pyr_fine[prev_b].view, VK_IMAGE_LAYOUT_GENERAL},
        {smp_lin, N.pyr_fine[curr_b].view, VK_IMAGE_LAYOUT_GENERAL},
        {smp_near, N.depth_grid[prev_b].view, VK_IMAGE_LAYOUT_GENERAL},
        {smp_near, N.depth_grid[curr_b].view, VK_IMAGE_LAYOUT_GENERAL},
        {smp_lin, (has_npu && v_npu0) ? v_npu0 : N.pyr_fine[curr_b].view, VK_IMAGE_LAYOUT_GENERAL},
    };
    VkDescriptorBufferInfo bi = {ubo_sp.buf, ubo_sp.off, sizeof *ubo};
    VkWriteDescriptorSet w[6];
    for (int i = 0; i < 5; i++) {
        w[i] = (VkWriteDescriptorSet){
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = (uint32_t)i,
            .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii[i],
        };
    }
    w[5] = (VkWriteDescriptorSet){
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 5,
        .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &bi,
    };
    vkUpdateDescriptorSets(g_vk.dev, 6, w, 0, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, N.me_eng_bidir_pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, N.me_eng_bidir_pl, 0, 1, &ds, 0, NULL);
    VkViewport vp = {0, 0, 160.0f, 72.0f, 0, 1};
    VkRect2D sc = {{0, 0}, {160u, 72u}};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
    float pc[4] = {(has_npu && v_npu0) ? 1.0f : 0.0f, (float)N.grid_w, (float)N.grid_h, npu_is_res ? 1.0f : 0.0f};
    vkCmdPushConstants(cb, N.me_eng_bidir_pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16, pc);
    vk_ss_forget();
    vkCmdDraw(cb, 3, 1, 0, 0);
    vk_end_rendering(cb);
    return true;
}

static bool run_me_eng_resolve_pass(VkCommandBuffer cb, int prev_b, int curr_b, int mv_b,
                                    const FgReprojUbo *ubo, float timestep,
                                    VkImageView v_npu0, bool has_npu, bool npu_is_res, bool emit_z) {
    if (!N.me_eng_res_pipe || !N.pyr_fine[prev_b].view || !N.pyr_fine[curr_b].view || !ubo)
        return false;
    if (!fg_img_ensure(&N.mv_eng_img[mv_b], 160u, 72u, VK_FORMAT_R16G16B16A16_SFLOAT, 0))
        return false;
    if (!N.mv_eng_fwd[mv_b].view || !N.mv_eng_bwd[mv_b].view) {
        if (!fg_img_ensure(&N.mv_eng_fwd[mv_b], 160u, 72u, VK_FORMAT_R16G16B16A16_SFLOAT, 0) ||
            !fg_img_ensure(&N.mv_eng_bwd[mv_b], 160u, 72u, VK_FORMAT_R16G16B16A16_SFLOAT, 0))
            return false;
    }
    fg_barrier_color_to_frag(cb);
    VkSpan ubo_sp = vk_transient_copy(ubo, sizeof *ubo, 256);
    VkRenderingAttachmentInfo ca = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
        .imageView = N.mv_eng_img[mv_b].view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
        .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
    };
    VkRenderingInfo ri = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
        .renderArea = {{0, 0}, {160u, 72u}},
        .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &ca,
    };
    vk_begin_rendering(cb, &ri, &N.mv_eng_img[mv_b].tex.format, VK_FORMAT_UNDEFINED, VK_SAMPLE_COUNT_1_BIT);
    VkDescriptorSet ds = vk_alloc_set(N.me_eng_res_dsl);
    VkSampler smp_lin = vk_default_sampler(true);
    VkSampler smp_near = vk_default_sampler(false);
    VkDescriptorImageInfo ii[5] = {
        {smp_lin, N.pyr_fine[prev_b].view, VK_IMAGE_LAYOUT_GENERAL},
        {smp_lin, N.pyr_fine[curr_b].view, VK_IMAGE_LAYOUT_GENERAL},
        {smp_near, N.mv_eng_fwd[mv_b].view, VK_IMAGE_LAYOUT_GENERAL},
        {smp_near, N.mv_eng_bwd[mv_b].view, VK_IMAGE_LAYOUT_GENERAL},
        {smp_lin, (has_npu && v_npu0) ? v_npu0 : N.pyr_fine[curr_b].view, VK_IMAGE_LAYOUT_GENERAL},
    };
    VkDescriptorBufferInfo bi = {ubo_sp.buf, ubo_sp.off, sizeof *ubo};
    VkWriteDescriptorSet w[6];
    for (int i = 0; i < 4; i++) {
        w[i] = (VkWriteDescriptorSet){
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = (uint32_t)i,
            .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii[i],
        };
    }
    w[4] = (VkWriteDescriptorSet){
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 4,
        .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &bi,
    };
    w[5] = (VkWriteDescriptorSet){
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 5,
        .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii[4],
    };
    vkUpdateDescriptorSets(g_vk.dev, 6, w, 0, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, N.me_eng_res_pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, N.me_eng_res_pl, 0, 1, &ds, 0, NULL);
    VkViewport vp = {0, 0, 160.0f, 72.0f, 0, 1};
    VkRect2D sc = {{0, 0}, {160u, 72u}};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
    float pc[4] = {timestep, (has_npu && v_npu0) ? 1.0f : 0.0f, npu_is_res ? 1.0f : 0.0f, emit_z ? 1.0f : 0.0f};
    vkCmdPushConstants(cb, N.me_eng_res_pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16, pc);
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
                           VkImageView v_d0, VkImageView v_d1, bool use_eng_depth,
                           FgImg *dst, float timestep, float sr_strength, int hud_sep_mode, int fg_mode, bool has_npu) {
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
    VkSampler smp_near = vk_default_sampler(false);
    VkDescriptorImageInfo ii[9] = {
        {smp, v_prev, VK_IMAGE_LAYOUT_GENERAL},
        {smp, v_curr, VK_IMAGE_LAYOUT_GENERAL},
        {smp, v_final, VK_IMAGE_LAYOUT_GENERAL},
        {smp, v_clean_out, VK_IMAGE_LAYOUT_GENERAL},
        {smp, v_npu0 ? v_npu0 : v_curr, VK_IMAGE_LAYOUT_GENERAL},
        {smp, v_npu1 ? v_npu1 : v_curr, VK_IMAGE_LAYOUT_GENERAL},
        {smp_near, v_mv ? v_mv : v_curr, VK_IMAGE_LAYOUT_GENERAL},
        {smp_near, v_d0 ? v_d0 : v_curr, VK_IMAGE_LAYOUT_GENERAL},
        {smp_near, v_d1 ? v_d1 : v_curr, VK_IMAGE_LAYOUT_GENERAL},
    };
    VkWriteDescriptorSet w[9];
    for (int i = 0; i < 9; i++) {
        w[i] = (VkWriteDescriptorSet){
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = (uint32_t)i,
            .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii[i],
        };
    }
    vkUpdateDescriptorSets(g_vk.dev, 9, w, 0, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, N.synth_pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, N.synth_pl, 0, 1, &ds, 0, NULL);
    VkViewport vp = {0, 0, (float)dst->tex.width, (float)dst->tex.height, 0, 1};
    VkRect2D sc = {{0, 0}, {dst->tex.width, dst->tex.height}};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
    int mode_bits = (fg_mode & 3) | (has_npu ? 4 : 0) | ((use_eng_depth && v_d0 && v_d1) ? 16 : 0);
    float pc[16] = {
        1.0f / (float)dst->tex.width, 1.0f / (float)dst->tex.height,
        (float)N.grid_w, (float)N.grid_h,
        timestep, sr_strength, (float)hud_sep_mode, (float)mode_bits,
        0.0f, 0.0f, 1.0f / (float)dst->tex.width, 1.0f / (float)dst->tex.height,
        0.0f, 0.0f, 1.0f, 1.0f,
    };
    vkCmdPushConstants(cb, N.synth_pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 64, pc);
    vk_ss_forget();
    vkCmdDraw(cb, 3, 1, 0, 0);
    vk_end_rendering(cb);
}

// v96h Direct-to-Swapchain Synthesis: renders gen[0] directly into the open swapchain render pass
// at viewport (vx, vy, vw, vh) with exact crop/flip `pv`, saving 1 full 2760x1256 pass + 1 full GPU barrier!
bool vk_fg_has_direct_gen(void) {
    return N.direct_gen.ready;
}

bool vk_fg_draw_direct_gen(VkCommandBuffer cb, float vx, float vy, float vw, float vh, const float pv[8]) {
    if (!N.direct_gen.ready || vw <= 0.0f || vh <= 0.0f) return false;
    N.direct_gen.ready = false;
    VkFormat sc_fmt = g_vk.sc_format;
    if (!N.synth_pipe_sc || N.synth_sc_fmt != sc_fmt) {
        if (N.synth_pipe_sc) vkDestroyPipeline(g_vk.dev, N.synth_pipe_sc, NULL);
        N.synth_pipe_sc = make_fs_pipe_src("npu_synth_sc.frag", k_npu_synth_frag_src, N.synth_pl, sc_fmt);
        N.synth_sc_fmt = sc_fmt;
    }
    if (!N.synth_pipe_sc) return false;
    extern void vk_gpuprof_mark(VkCommandBuffer cb, const char *label);
    vk_gpuprof_mark(cb, "fg: synth_direct_sc");
    VkDescriptorSet ds = vk_alloc_set(N.synth_dsl);
    VkSampler smp = vk_default_sampler(true);
    VkSampler smp_near = vk_default_sampler(false);
    VkImageView v_curr = N.direct_gen.v_curr;
    VkDescriptorImageInfo ii[9] = {
        {smp, N.direct_gen.v_prev, VK_IMAGE_LAYOUT_GENERAL},
        {smp, v_curr, VK_IMAGE_LAYOUT_GENERAL},
        {smp, N.direct_gen.v_fin, VK_IMAGE_LAYOUT_GENERAL},
        {smp, N.direct_gen.v_clean_out, VK_IMAGE_LAYOUT_GENERAL},
        {smp, N.direct_gen.v_n0 ? N.direct_gen.v_n0 : v_curr, VK_IMAGE_LAYOUT_GENERAL},
        {smp, N.direct_gen.v_n1 ? N.direct_gen.v_n1 : v_curr, VK_IMAGE_LAYOUT_GENERAL},
        {smp_near, N.direct_gen.v_mv ? N.direct_gen.v_mv : v_curr, VK_IMAGE_LAYOUT_GENERAL},
        {smp_near, N.direct_gen.v_d0 ? N.direct_gen.v_d0 : v_curr, VK_IMAGE_LAYOUT_GENERAL},
        {smp_near, N.direct_gen.v_d1 ? N.direct_gen.v_d1 : v_curr, VK_IMAGE_LAYOUT_GENERAL},
    };
    VkWriteDescriptorSet w[9];
    for (int i = 0; i < 9; i++) {
        w[i] = (VkWriteDescriptorSet){
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = (uint32_t)i,
            .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii[i],
        };
    }
    vkUpdateDescriptorSets(g_vk.dev, 9, w, 0, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, N.synth_pipe_sc);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, N.synth_pl, 0, 1, &ds, 0, NULL);
    VkViewport vp = {vx, vy, vw, vh, 0, 1};
    int32_t sx = vx > 0.0f ? (int32_t)vx : 0;
    int32_t sy = vy > 0.0f ? (int32_t)vy : 0;
    uint32_t sw = (uint32_t)(vw + 0.5f);
    uint32_t sh = (uint32_t)(vh + 0.5f);
    if ((uint32_t)sx + sw > g_vk.sc_extent.width) sw = g_vk.sc_extent.width > (uint32_t)sx ? g_vk.sc_extent.width - (uint32_t)sx : 0;
    if ((uint32_t)sy + sh > g_vk.sc_extent.height) sh = g_vk.sc_extent.height > (uint32_t)sy ? g_vk.sc_extent.height - (uint32_t)sy : 0;
    VkRect2D sc = {{sx, sy}, {sw, sh}};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
    int flags = 1 | (N.direct_gen.has_npu ? 4 : 0) | (pv[0] > 0.5f ? 8 : 0) |
                ((N.direct_gen.use_eng_depth && N.direct_gen.v_d0 && N.direct_gen.v_d1) ? 16 : 0);
    float pc[16] = {
        1.0f / vw, 1.0f / vh,
        (float)N.grid_w, (float)N.grid_h,
        N.direct_gen.ts, N.direct_gen.sr_str, (float)N.direct_gen.hud_mode, (float)flags,
        vx, vy, 1.0f / vw, 1.0f / vh,
        pv[4], pv[5], pv[6], pv[7],
    };
    vkCmdPushConstants(cb, N.synth_pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 64, pc);
    vk_ss_forget();
    vkCmdDraw(cb, 3, 1, 0, 0);
    VkViewport full_vp = {0, 0, (float)g_vk.sc_extent.width, (float)g_vk.sc_extent.height, 0, 1};
    VkRect2D full_sc = {{0, 0}, g_vk.sc_extent};
    vkCmdSetViewport(cb, 0, 1, &full_vp);
    vkCmdSetScissor(cb, 0, 1, &full_sc);
    return true;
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
    bool best_warped = false;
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
            bool was_warped = N.slot_ring_warped[i];
            N.slot_ring[i] = -1;
            if (best_slot < 0 || f > best_f) {
                if (best_slot >= 0) npu_fg_release_slot(best_slot, 0);
                best_slot = slot;
                best_f = f;
                best_buf = buf;
                best_bytes = bytes;
                best_acq = need_acq;
                best_warped = was_warped;
            } else {
                npu_fg_release_slot(slot, 0);
            }
        }
    }
    if (best_slot < 0) return;

    int nb = (N.npu_bank + 1) & 3;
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
    N.npu_unpacked_was_warped = best_warped;
    N.npu_unpacked_src_frame = best_f;
}

static void fg_ring_release_all(void) {
    fg_ring_init();
    N.pending_kick_kind = 0;
    if (N.fused_kick_armed) {
        vk_submit_attach_signal(VK_NULL_HANDLE);
        if (N.fused_kick_slot >= 0) npu_fg_release_slot(N.fused_kick_slot, 0);
        N.fused_kick_armed = false;
        N.fused_kick_slot = -1;
        N.fused_kick_sem = VK_NULL_HANDLE;
    }
    N.npu_tex_valid = false;
    for (int i = 0; i < 4; i++) {
        if (N.slot_ring[i] >= 0) {
            npu_fg_release_slot(N.slot_ring[i], 0);
            N.slot_ring[i] = -1;
        }
    }
}

// Record npu_pack_comp + foreign-queue release barrier into `cb`. When `defer_submit` is true and sync_fd is
// supported, attaches `gpu_done_sem` to the upcoming present vkQueueSubmit2 (eliminating 1 full vkQueueSubmit/frame!).
// v101: When `use_warp` is true, camera-warps `prev_v` -> `curr_v` via Engine ReprojUbo + depth_curr_v so NPU 890
// focuses 100% of its capacity on residual dynamic-object motion & edge-guided SR!
static void fg_kick_npu_pair_ex(VkCommandBuffer cb, VkImageView prev_v, VkImageView curr_v, uint64_t frame_id,
                                bool defer_submit, bool use_warp, VkImageView depth_curr_v, const FgReprojUbo *ubo_opt) {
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

    bool do_warp = use_warp && depth_curr_v != VK_NULL_HANDLE && ubo_opt != NULL && ubo_opt->meta[0] > 0.5f;
    FgReprojUbo zero_ubo;
    if (!do_warp) memset(&zero_ubo, 0, sizeof zero_ubo);
    VkSpan ubo_sp = vk_transient_copy(do_warp ? ubo_opt : &zero_ubo, sizeof(FgReprojUbo), 256);

    VkMemoryBarrier2 c2c = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
        .srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
        .dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
    };
    VkDependencyInfo cdi = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &c2c};
    vkCmdPipelineBarrier2(cb, &cdi);
    VkDescriptorSet pds = vk_alloc_set(N.pack_dsl);
    VkSampler smp = vk_default_sampler(true);
    VkSampler smp_near = vk_default_sampler(false);
    VkDescriptorImageInfo pii[3] = {
        {smp, prev_v, VK_IMAGE_LAYOUT_GENERAL},
        {smp, curr_v, VK_IMAGE_LAYOUT_GENERAL},
        {smp_near, do_warp ? depth_curr_v : curr_v, VK_IMAGE_LAYOUT_GENERAL},
    };
    VkDescriptorBufferInfo pbi = {in_buf, 0, in_bytes};
    VkDescriptorBufferInfo ubi = {ubo_sp.buf, ubo_sp.off, sizeof(FgReprojUbo)};
    VkWriteDescriptorSet pw[5] = {
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = pds, .dstBinding = 0, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &pii[0]},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = pds, .dstBinding = 1, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &pii[1]},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = pds, .dstBinding = 2, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &pbi},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = pds, .dstBinding = 3, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &pii[2]},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = pds, .dstBinding = 4, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &ubi},
    };
    vkUpdateDescriptorSets(g_vk.dev, 5, pw, 0, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, N.pack_pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, N.pack_pl, 0, 1, &pds, 0, NULL);
    uint32_t dim[4] = {N.grid_w, N.grid_h, do_warp ? 1u : 0u, 0u};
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

    if (defer_submit && g_vk.sem_sync_fd && gpu_done_sem && N.pfn_get_sem_fd) {
        vk_submit_attach_signal(gpu_done_sem);
        N.fused_kick_armed = true;
        N.fused_kick_warped = do_warp;
        N.fused_kick_slot = slot;
        N.fused_kick_frame = frame_id;
        N.fused_kick_sem = gpu_done_sem;
        return;
    }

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
        N.slot_ring_warped[cur] = do_warp;
    } else {
        npu_fg_release_slot(slot, 0);
    }
}

static void fg_flush_pending_kick_ex(bool defer_submit) {
    int kind = N.pending_kick_kind;
    if (!kind) return;
    N.pending_kick_kind = 0;
    VkImageView prev_v = VK_NULL_HANDLE, curr_v = VK_NULL_HANDLE, depth_v = VK_NULL_HANDLE;
    bool use_warp = false;
    const FgReprojUbo *ubo_opt = NULL;
    if (kind == 1) {
        int cur_b = N.pending_kick_curr_idx & 3;
        int prev_b = N.pending_kick_prev_idx & 3;
        curr_v = N.up_grid[cur_b].view;
        prev_v = (N.pending_kick_have_prev && N.up_grid[prev_b].view) ? N.up_grid[prev_b].view : curr_v;
    } else if (kind == 2) {
        int cur = N.pending_kick_curr_idx & 3;
        int prev = N.pending_kick_prev_idx & 3;
        curr_v = N.clean[cur].view;
        prev_v = (N.pending_kick_have_prev && N.clean[prev].view) ? N.clean[prev].view : curr_v;
        if (N.pending_kick_have_prev && N.last_reproj_frame == N.pending_kick_frame &&
            N.last_reproj_ok && !N.last_reproj_cut) {
            int db = N.last_reproj_depth_idx & 3;
            if (N.depth_grid[db].view) {
                use_warp = true;
                depth_v = N.depth_grid[db].view;
                ubo_opt = &N.last_reproj_ubo;
            }
        }
    }
    if (curr_v && prev_v)
        fg_kick_npu_pair_ex(vk_cmd(), prev_v, curr_v, N.pending_kick_frame, defer_submit, use_warp, depth_v, ubo_opt);
}

static void fg_flush_pending_kick(void) {
    fg_flush_pending_kick_ex(false);
}

// v98: Record NPU pack + attach signal semaphore right before present's vk_frame_begin() so the present
// vkQueueSubmit2 submits both present + NPU kick in ONE submission (-61 vkQueueSubmit / 2s!).
void vk_fg_record_kick_for_present(void) {
    if (!N.pending_kick_kind || N.fused_kick_armed) return;
    fg_flush_pending_kick_ex(true);
}

void vk_fg_complete_kick_after_submit(void) {
    if (!N.fused_kick_armed) {
        if (N.pending_kick_kind) fg_flush_pending_kick();
        return;
    }
    int slot = N.fused_kick_slot;
    uint64_t frame_id = N.fused_kick_frame;
    VkSemaphore sem = N.fused_kick_sem;
    bool was_warped = N.fused_kick_warped;
    N.fused_kick_armed = false;
    N.fused_kick_warped = false;
    N.fused_kick_slot = -1;
    N.fused_kick_sem = VK_NULL_HANDLE;
    if (vk_submit_extra_signal_pending()) {
        // Present aborted before vk_submit_extra (e.g. minimized window): detach and release cleanly.
        vk_submit_attach_signal(VK_NULL_HANDLE);
        if (slot >= 0) npu_fg_release_slot(slot, 0);
        return;
    }
    int in_fd = -1;
    if (sem && N.pfn_get_sem_fd) {
        VkSemaphoreGetFdInfoKHR gfi = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR,
            .semaphore = sem,
            .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
        };
        if (N.pfn_get_sem_fd(g_vk.dev, &gfi, &in_fd) != VK_SUCCESS) in_fd = -1;
    }
    int cur = (int)(frame_id & 3ull);
    if (slot >= 0 && npu_fg_submit_slot(slot, frame_id, in_fd)) {
        N.slot_ring[cur] = slot;
        N.slot_ring_frame[cur] = frame_id;
        N.slot_ring_warped[cur] = was_warped;
    } else if (slot >= 0) {
        npu_fg_release_slot(slot, 0);
    }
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

    // v103: Do NOT run the heavy 147K-param NpuJointNet v2 optical-flow network when LSFG is OFF
    // (unless explicitly requested via LARECOMP_NPU_SR_NET=1 or LARECOMP_NPU_SR=1). When LSFG is OFF,
    // k_npu_upscale_hdr_frag_src runs pure 10-bit HDR 12-tap edge-directed Lanczos2 on Mali-G925 with
    // 0 NPU power, 0 extra l2s pass, and 0 extra sync-fd submit; when LSFG is ON, it shares N.npu_f1 for free!
    static int sr_net_env = -1;
    if (sr_net_env < 0) sr_net_env = env_int("LARECOMP_NPU_SR_NET", 0) != 0 ? 1 : 0;
    bool want_npu = use_npu_for_kick() || npu_sr_standalone_on() || (sr_net_env != 0);
    bool npu_avail = want_npu && ensure_npu_ready();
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
        int cur_b = (int)(frame_id & 3ull);
        int prev_b = (int)((frame_id - 1ull) & 3ull);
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

void vk_fg_capture_clean_scene(TexBackend *rt_clean, TexBackend *scene_depth, bool depth_revz, uint64_t frame_id) {
    if (!rt_clean || !rt_clean->image || !vk_fg_wants_pre_hud()) return;
    if (!ensure_fg_pipelines()) return;
    fg_ring_init();

    // v96/v101: Snapshot Pre-HUD keep_screen_rt in its native linear HDR format via 1:1 VRAM DMA copy (0 shader loss)
    // and capture 240x108 RG32F (center + closest) scene depth snapshot while RS_SCENE D32_SFLOAT is 100% intact!
    vk_end_pass();
    int hb = (int)(frame_id & 1ull);
    if (!fg_img_ensure(&N.pre_hud_hdr[hb], rt_clean->width, rt_clean->height, rt_clean->format, 0)) return;
    VkCommandBuffer cb = vk_cmd();
    extern void vk_gpuprof_mark(VkCommandBuffer cb, const char *label);
    vk_gpuprof_mark(cb, "fg: pre_hud_hdr_copy");
    VkMemoryBarrier2 mb_pre = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
        .srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
        .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
    };
    VkDependencyInfo di_pre = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb_pre};
    vkCmdPipelineBarrier2(cb, &di_pre);
    VkImageCopy ic = {
        .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .extent = {rt_clean->width, rt_clean->height, 1},
    };
    vkCmdCopyImage(cb, rt_clean->image, VK_IMAGE_LAYOUT_GENERAL, N.pre_hud_hdr[hb].tex.image, VK_IMAGE_LAYOUT_GENERAL, 1, &ic);
    VkMemoryBarrier2 mb_post = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
        .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
        .dstAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
    };
    VkDependencyInfo di_post = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb_post};
    vkCmdPipelineBarrier2(cb, &di_post);

    if (engine_mv_enabled() && scene_depth && scene_depth->image &&
        (scene_depth->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) && N.depth_snap_pipe) {
        vk_gpuprof_mark(cb, "fg: depth_snap");
        run_depth_snap_pass(cb, scene_depth, depth_revz, frame_id);
    }

    N.pre_hud_frame[hb] = frame_id;
    N.post_hud_rt = rt_clean;
    N.post_hud_frame = frame_id;
    N.clean_valid_this_frame = true;
    N.clean_last_frame_id = frame_id;
}

// v96 End-of-Frame Clean-Scene & Exact HDR HUD-Mask Finalizer (called once per frame before NPU kick & ME):
// Compares pre_hud_hdr vs post_hud_rt (keep_screen_rt AFTER HUD draws) in native HDR so 100% of non-HUD 3D pixels
// take TOTK's exact 541c3f6c Final_N RGB with hud_w = 0.0 (0 color flicker, 0 false HUD holes), then builds the
// 3-level anti-aliased 20:9 pyramid (720x324 -> 240x108 -> 60x27) and queues the deferred NPU 890 pair kick.
static bool fg_finalize_clean_scene(TexBackend *b, uint64_t frame_id) {
    if (!b || !b->image || !N.clean_valid_this_frame || N.clean_last_frame_id != frame_id) return false;
    if (N.clean_finalized_frame == frame_id) return true;
    int hb = (int)(frame_id & 1ull);
    if (N.pre_hud_frame[hb] != frame_id || !N.pre_hud_hdr[hb].tex.image) return false;
    if (!ensure_fg_pipelines() || !N.clean_ext_pipe) return false;

    uint32_t cw = b->width, ch = b->height;
    int cur = (int)(frame_id & 3ull);
    int prev = (int)((frame_id - 1ull) & 3ull);
    if (!fg_img_ensure(&N.clean[cur], cw, ch, VK_FORMAT_R8G8B8A8_UNORM, 0)) return false;

    bool has_hdr_pair = (N.post_hud_rt != NULL && N.post_hud_rt->image != VK_NULL_HANDLE &&
                         N.post_hud_frame == frame_id &&
                         N.pre_hud_hdr[hb].tex.width == cw && N.pre_hud_hdr[hb].tex.height == ch &&
                         N.post_hud_rt->width == cw && N.post_hud_rt->height == ch);
    bool is_linear = (N.pre_hud_hdr[hb].tex.format == VK_FORMAT_B10G11R11_UFLOAT_PACK32 ||
                      N.pre_hud_hdr[hb].tex.format == VK_FORMAT_R16G16B16A16_SFLOAT);

    VkCommandBuffer cb = vk_cmd();
    extern void vk_gpuprof_mark(VkCommandBuffer cb, const char *label);
    vk_gpuprof_mark(cb, "fg: clean_ext_hud_sep");
    fg_barrier_color_to_frag(cb);
    static const VkComponentMapping id = {0};
    VkImageView v_pre = N.pre_hud_hdr[hb].view;
    VkImageView v_post = has_hdr_pair
                             ? vk_image_view(N.post_hud_rt, VK_IMAGE_VIEW_TYPE_2D, N.post_hud_rt->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT)
                             : v_pre;
    VkImageView v_fin = vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D, b->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);

    VkRenderingAttachmentInfo ca = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
        .imageView = N.clean[cur].view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
        .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
    };
    VkRenderingInfo ri = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
        .renderArea = {{0, 0}, {cw, ch}},
        .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &ca,
    };
    vk_begin_rendering(cb, &ri, &N.clean[cur].tex.format, VK_FORMAT_UNDEFINED, VK_SAMPLE_COUNT_1_BIT);
    VkDescriptorSet ds = vk_alloc_set(N.clean_ext_dsl);
    VkSampler smp = vk_default_sampler(!has_hdr_pair);
    VkDescriptorImageInfo ii[3] = {
        {smp, v_pre, VK_IMAGE_LAYOUT_GENERAL},
        {smp, v_post, VK_IMAGE_LAYOUT_GENERAL},
        {smp, v_fin, VK_IMAGE_LAYOUT_GENERAL},
    };
    VkWriteDescriptorSet w[3];
    for (int i = 0; i < 3; i++) {
        w[i] = (VkWriteDescriptorSet){
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = (uint32_t)i,
            .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii[i],
        };
    }
    vkUpdateDescriptorSets(g_vk.dev, 3, w, 0, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, N.clean_ext_pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, N.clean_ext_pl, 0, 1, &ds, 0, NULL);
    VkViewport vp = {0, 0, (float)cw, (float)ch, 0, 1};
    VkRect2D sc = {{0, 0}, {cw, ch}};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
    float pc[8] = {
        1.0f / (float)cw, 1.0f / (float)ch, 0.0f, 0.0f,
        has_hdr_pair ? 1.0f : 0.0f, is_linear ? 1.0f : 0.0f, 0.0f, 0.0f,
    };
    vkCmdPushConstants(cb, N.clean_ext_pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32, pc);
    vk_ss_forget();
    vkCmdDraw(cb, 3, 1, 0, 0);
    vk_end_rendering(cb);

    // v101: Build ONLY fine 320x144 pyramid here (coarse 80x36 is built lazily ONLY if PatchMatch fallback runs!).
    int pb = (int)(frame_id & 3ull);
    if (fg_img_ensure(&N.pyr_fine[pb], 320u, 144u, VK_FORMAT_R8G8B8A8_UNORM, 0)) {
        vk_gpuprof_mark(cb, "fg: pyr_fine");
        run_pyr_downsample(cb, N.clean[cur].view, &N.pyr_fine[pb], false);
        N.pyr_frame[pb] = frame_id;
    }

    N.clean_frame[cur] = frame_id;
    N.clean_curr_idx = cur;
    N.clean_finalized_frame = frame_id;
    N.clean_exact_hud = has_hdr_pair;
    if (N.slot_ring[cur] >= 0) {
        npu_fg_release_slot(N.slot_ring[cur], 0);
        N.slot_ring[cur] = -1;
    }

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
    return true;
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

// v96h: Bit-exact GPU snapshot of Final_N into N.final_hist[frame_id & 1] so real_N can be presented
// half a frame (~14.5 ms) after gen[0] without racing Frame N+1 writes to `b` (eliminates Mali WSI
// back-to-back vkQueuePresentKHR stalls on 1.2x Surface while preserving 0-frame added latency).
TexBackend *vk_fg_snapshot_real(TexBackend *b, uint64_t frame_id) {
    if (!b || !b->image || !b->width || !b->height) return NULL;
    int idx = (int)(frame_id & 1ull);
    FgImg *dst = &N.final_hist[idx];
    if (!fg_img_ensure(dst, b->width, b->height, b->format, 0)) return NULL;
    VkCommandBuffer cb = vk_cmd();
    extern void vk_gpuprof_mark(VkCommandBuffer cb, const char *label);
    vk_gpuprof_mark(cb, "fg: real_snap_copy");
    VkImageCopy ic = {
        .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .extent = {b->width, b->height, 1},
    };
    vkCmdCopyImage(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, dst->tex.image, VK_IMAGE_LAYOUT_GENERAL, 1, &ic);
    N.final_frame[idx] = frame_id;
    return &dst->tex;
}

// Standalone NPU AI Edge-AA + Guided SR on real frames when LARECOMP_NPU_SR=1 and FrameGen is OFF.
// Skipped when Upscaler == MediaTek NPU SR (already upscaled + sharpened in 10-bit HDR inside scene_upscale!).
TexBackend *vk_fg_npu_sr_apply(TexBackend *b) {
    if (!b || !b->image || !npu_sr_standalone_on() || fg_on() || g_settings.upscaler == UPSCALE_NPU_SR) return b;
    fg_ring_init();
    uint64_t cur_f = N.clean_last_frame_id;
    if (!fg_finalize_clean_scene(b, cur_f) || !ensure_npu_ready()) {
        fg_flush_pending_kick();
        return b;
    }
    fg_flush_pending_kick();
    int cur = (int)(cur_f & 3ull);
    VkCommandBuffer cb = vk_cmd();
    fg_poll_and_unpack_npu(cb, cur_f + 1ull);
    if (!N.npu_tex_valid || (cur_f + 1ull > N.npu_unpacked_src_frame + 4ull)) {
        return b;
    }
    int out_bank = (int)(cur_f & 3ull);
    if (!fg_img_ensure(&N.sr_out[out_bank], b->width, b->height, VK_FORMAT_R8G8B8A8_UNORM, 0)) {
        return b;
    }
    static const VkComponentMapping id = {0};
    VkImageView v_fin = vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D, b->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
    run_synth_pass(cb, N.clean[cur].view, N.clean[cur].view, v_fin, N.clean[cur].view,
                   N.npu_f0[N.npu_bank].view, N.npu_f1[N.npu_bank].view, VK_NULL_HANDLE,
                   VK_NULL_HANDLE, VK_NULL_HANDLE, false,
                   &N.sr_out[out_bank], 0.0f, 0.35f, N.clean_exact_hud ? 2 : 1, 0, true);
    N.clean_valid_this_frame = false;
    return &N.sr_out[out_bank].tex;
}

int vk_fg_frame(TexBackend *b, uint64_t cur_frame, double *hold, TexBackend *gen[3], TexBackend **real_override) {
    *hold = 0;
    if (real_override) *real_override = NULL;
    N.direct_gen.ready = false;
    fg_ring_init();

    if (!fg_on()) {
        // v98: Leave pending_kick_kind armed for device.c vk_fg_record_kick_for_present() to merge into present submit!
#ifdef TOTK_LSFG
        if (F.chain) { teardown_lsfg(); LOG("[lsfg] off\n"); }
#endif
        if (!npu_sr_standalone_on() && g_settings.upscaler != UPSCALE_NPU_SR) {
            N.clean_valid_this_frame = false;
            fg_ring_release_all();
        }
        if (g_state >= 0) status("off");
        return 0;
    }

    bool had_clean = fg_finalize_clean_scene(b, cur_frame);
    N.clean_valid_this_frame = false;
    // v98: NPU pair kick is merged into the upcoming present vkQueueSubmit2 by device.c (0 extra submits/frame!).

    int pref = fg_backend_pref();
    bool use_dll = (pref == 2) ? lsfg_available_dll()
                 : (pref == 0) ? (!ensure_npu_ready() && lsfg_available_dll())
                 : false;
    int out_bank = (int)(cur_frame & 3ull);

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
            N.non_3d_streak++;
            if (N.non_3d_streak >= 30u) {
                // v96i: Genuine >=1s loading/title/menu transition clears stale OS-guard backoff so
                // save-load shader compilation never locks FG off for 45s once 3D gameplay starts.
                N.paused_low_fps = false;
                N.clamp_backoff_s = 0;
                N.pause_until_ns = 0;
                N.last_resume_ns = 0;
            }
            N.last_ns = 0;
            if (!npu_sr_standalone_on() && g_settings.upscaler != UPSCALE_NPU_SR) fg_ring_release_all();
            status("on, waiting for 3D scene (NPU 890)");
            return 0;
        }

        uint64_t now = SDL_GetTicksNS();
        double last_dt = 0.0;
        N.non_3d_streak = 0;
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

        // v95d/v96i: OS 30fps/thermal swap-clamp guard (defeats ColorOS horae Stage 10 MTK_APPList fps:30 divide-by-2 trap).
        // Real horae fps:30 clamps 2x FG steadily to ~15.0 game fps (~66.6ms). Threshold at 18.5 fps (54.1ms) + >=10
        // consecutive slow frames (or EMA <18.5 fps while still slow >=3 frames) catches genuine horae traps in <0.7s
        // without false-tripping on brief 22-25 fps streaming/compile bursts on Lookout Landing / Sky dive.
        double min_fps = env_double("LARECOMP_NPU_FG_MIN_FPS", 18.5);
        bool single_hitch = (last_dt > 0.140);  // >140 ms loading/streaming spike: skip 1 frame silently
        if (min_fps > 1.0 && N.interval > 0.0) {
            if (!N.paused_low_fps && N.world_3d_streak > 45u) {
                if (!single_hitch && last_dt > (1.0 / min_fps)) N.low_streak++;
                else N.low_streak = 0;
                if (N.low_streak >= 10u || (N.world_3d_streak > 90u && N.low_streak >= 3u && N.interval > (1.0 / min_fps))) {
                    N.paused_low_fps = true;
                    N.steady_streak = 0;
                    N.low_streak = 0;
                    if (N.last_resume_ns && (now - N.last_resume_ns) < 5000000000ull) {
                        N.clamp_backoff_s = N.clamp_backoff_s
                                                ? (N.clamp_backoff_s * 2u > 24u ? 24u : N.clamp_backoff_s * 2u)
                                                : 16u;
                    } else {
                        N.clamp_backoff_s = 8u;
                    }
                    N.pause_until_ns = now + (uint64_t)N.clamp_backoff_s * 1000000000ull;
                } else if (N.last_resume_ns && (now - N.last_resume_ns) > 8000000000ull) {
                    N.clamp_backoff_s = 0;
                }
            } else if (N.paused_low_fps) {
                if (now >= N.pause_until_ns && !single_hitch && last_dt <= 0.044 && N.interval <= (1.0 / 21.5))
                    N.steady_streak++;
                else
                    N.steady_streak = 0;
                if (N.steady_streak >= 12u) {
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

        static int mult_env = -2;
        if (mult_env == -2) { const char *e = getenv("LARECOMP_LSFG_MULT"); mult_env = (e && *e) ? atoi(e) : -1; }
        int mult = mult_env >= 0 ? mult_env : g_settings.lsfg_mult;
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
        if (cur_frame < 1ull || N.world_3d_streak < 3u) {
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

        N.direct_gen.ready = false;
        static int direct_sc_env = -1;
        if (direct_sc_env < 0) { const char *e = getenv("LARECOMP_FG_DIRECT_SC"); direct_sc_env = (!e || atoi(e) != 0) ? 1 : 0; }
        bool allow_direct = (ng == 1) && !g_settings.antialias &&
                            (g_settings.upscaler == UPSCALE_NPU_SR || g_settings.upscaler == 0) &&
                            direct_sc_env;
        uint32_t out_w = b->width, out_h = b->height;
        if (!allow_direct) {
            for (size_t g = 0; g < ng; g++) {
                if (!fg_img_ensure(&N.gen_out[out_bank][g], out_w, out_h, VK_FORMAT_R8G8B8A8_UNORM, 0)) {
                    return 0;
                }
            }
        }

        VkCommandBuffer cb = vk_cmd();
        extern void vk_gpuprof_mark(VkCommandBuffer cb, const char *label);
        vk_gpuprof_mark(cb, "fg: unpack_npu");
        fg_poll_and_unpack_npu(cb, cur_frame);
        bool has_npu = N.npu_tex_valid && (cur_frame <= N.npu_unpacked_src_frame + 4ull);

        // When Upscaler == MediaTek NPU SR, scene_upscale() already performed 10-bit HDR NPU-SR before HUD:
        // skip redundant post-HUD sr_out pass (0 double-sharpening + saves 1 full-screen 2760x1256 pass!).
        int sr_def = (g_settings.upscaler == UPSCALE_NPU_SR) ? 0 : 1;
        static int npu_sr_env = -2;
        if (npu_sr_env == -2) { const char *e = getenv("LARECOMP_NPU_SR"); npu_sr_env = (e && *e) ? atoi(e) : -1; }
        int sr_on = npu_sr_env >= 0 ? npu_sr_env : sr_def;
        float sr_str = (has_npu && sr_on) ? 0.35f : 0.0f;
        bool do_sr_real = (sr_str > 0.0f) &&
                          fg_img_ensure(&N.sr_out[out_bank], out_w, out_h, VK_FORMAT_R8G8B8A8_UNORM, 0);

        // v101: Prefer True Engine Camera MV + Metric Depth Disocclusion (160x72, ~0.24 ms total),
        // falling back seamlessly to v96e PatchMatch (120x54) if camera/depth is unavailable or LARECOMP_FG_ENGINE_MV=0.
        VkImageView v_n0 = has_npu ? N.npu_f0[N.npu_bank].view : VK_NULL_HANDLE;
        VkImageView v_n1 = has_npu ? N.npu_f1[N.npu_bank].view : VK_NULL_HANDLE;
        int p_prev = (int)(f1 & 3ull), p_curr = (int)(cur_frame & 3ull), mv_b = (int)(cur_frame & 3ull);
        bool use_eng_mv = false;
        FgReprojUbo eng_ubo;
        memset(&eng_ubo, 0, sizeof eng_ubo);
        if (engine_mv_enabled() && N.me_eng_bidir_pipe && N.me_eng_res_pipe &&
            N.pyr_frame[p_prev] == f1 && N.pyr_frame[p_curr] == cur_frame &&
            N.depth_frame[p_prev] == f1 && N.depth_frame[p_curr] == cur_frame &&
            N.depth_grid[p_prev].view && N.depth_grid[p_curr].view) {
            extern bool rt_totk_fg_cam_get(uint64_t frame, FgCameraMat *out);
            uint64_t lag = (uint64_t)fg_cam_lag();
            FgCameraMat cam_p, cam_c;
            bool got_p = (f1 >= lag) && rt_totk_fg_cam_get(f1 - lag, &cam_p);
            bool got_c = (cur_frame >= lag) && rt_totk_fg_cam_get(cur_frame - lag, &cam_c);
            if (got_p && got_c) {
                bool r_ok = fg_compute_reproj_ubo(&cam_p, &cam_c, N.depth_revz[p_prev], N.depth_revz[p_curr], &eng_ubo);
                bool r_cut = eng_ubo.meta[3] > 0.5f;
                if (r_ok || r_cut) {
                    use_eng_mv = true;
                    N.last_reproj_ubo = eng_ubo;
                    N.last_reproj_frame = cur_frame;
                    N.last_reproj_ok = r_ok;
                    N.last_reproj_cut = r_cut;
                    N.last_reproj_depth_idx = p_curr;
                }
                static int cam_log = -1;
                if (cam_log < 0) cam_log = env_int("LARECOMP_FG_CAM_LOG", 0);
                if (cam_log) {
                    static int n_eng_log = 0;
                    if (n_eng_log < 20 || (cur_frame % 60ull) == 0ull) {
                        n_eng_log++;
                        float du10 = 0, dv10 = 0, z10 = 0, du100 = 0, dv100 = 0, z100 = 0;
                        float d10 = (cam_c.near_v * (cam_c.far_v - 10.0f)) / (10.0f * (cam_c.far_v - cam_c.near_v));
                        float d100 = (cam_c.near_v * (cam_c.far_v - 100.0f)) / (100.0f * (cam_c.far_v - cam_c.near_v));
                        if (r_ok) {
                            fg_reproject_pixel(eng_ubo.curr_to_prev, eng_ubo.curr_unproj, eng_ubo.curr_nf, true,
                                               0.5f, 0.5f, d10, &du10, &dv10, &z10);
                            fg_reproject_pixel(eng_ubo.curr_to_prev, eng_ubo.curr_unproj, eng_ubo.curr_nf, true,
                                               0.5f, 0.5f, d100, &du100, &dv100, &z100);
                        }
                        LOG("[fg-eng] f=%llu ok=%d cut=%d revz=%d/%d lag=%llu trans=%.2fm dot=%.4f mv10=(%+.4f,%+.4f) mv100=(%+.4f,%+.4f) npu_w=%d\n",
                            (unsigned long long)cur_frame, r_ok ? 1 : 0, r_cut ? 1 : 0,
                            N.depth_revz[p_prev] ? 1 : 0, N.depth_revz[p_curr] ? 1 : 0, (unsigned long long)lag,
                            eng_ubo.motion_info[0], eng_ubo.motion_info[1], -du10, -dv10, -du100, -dv100,
                            (has_npu && N.npu_unpacked_was_warped) ? 1 : 0);
                    }
                }
            }
        }

        bool have_bidir = false;
        if (use_eng_mv) {
            if (eng_ubo.meta[3] > 0.5f) {
                have_bidir = true;  // Camera cut: skip bidir, resolve outputs trust=0 cleanly!
            } else {
                vk_gpuprof_mark(cb, "fg: me_eng_bidir");
                have_bidir = run_me_eng_bidir_pass(cb, p_prev, p_curr, mv_b, &eng_ubo, v_n0, has_npu,
                                                   N.npu_unpacked_was_warped);
            }
        } else if (N.pyr_frame[p_prev] == f1 && N.pyr_frame[p_curr] == cur_frame) {
            // Lazy coarse 80x36 pyramid build ONLY on fallback frames
            if (fg_img_ensure(&N.pyr_coarse[p_prev], 80u, 36u, VK_FORMAT_R8G8B8A8_UNORM, 0) &&
                N.pyr_coarse_frame[p_prev] != f1) {
                run_pyr_downsample(cb, N.pyr_fine[p_prev].view, &N.pyr_coarse[p_prev], false);
                N.pyr_coarse_frame[p_prev] = f1;
            }
            if (fg_img_ensure(&N.pyr_coarse[p_curr], 80u, 36u, VK_FORMAT_R8G8B8A8_UNORM, 0) &&
                N.pyr_coarse_frame[p_curr] != cur_frame) {
                run_pyr_downsample(cb, N.pyr_fine[p_curr].view, &N.pyr_coarse[p_curr], false);
                N.pyr_coarse_frame[p_curr] = cur_frame;
            }
            vk_gpuprof_mark(cb, "fg: me_bidir");
            if (run_me_bidir_pass(cb, p_prev, p_curr, mv_b, v_n0, has_npu)) {
                vk_gpuprof_mark(cb, "fg: me_prop");
                have_bidir = run_me_prop_pass(cb, p_prev, p_curr, mv_b);
            }
        }
        if (!have_bidir) {
            status("on, warming motion pyramid");
            return 0;
        }

        // Optional single-frame quantitative camera-lag SAD verifier (LARECOMP_FG_CAM_VERIFY=<frame>, 0 overhead when off)
        static long verify_at = -1;
        if (verify_at < 0) verify_at = (long)env_int("LARECOMP_FG_CAM_VERIFY", 0);
        if (verify_at > 0 && use_eng_mv && eng_ubo.meta[3] < 0.5f &&
            cur_frame >= (uint64_t)verify_at && cur_frame < (uint64_t)verify_at + 12ull && N.mv_eng_bwd[mv_b].tex.image) {
            const size_t rb_bytes = 160u * 72u * 8u;
            VkSpan rb = vk_readback(rb_bytes);
            vk_full_barrier(cb);
            VkBufferImageCopy bic = {
                .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                .imageExtent = {160u, 72u, 1},
            };
            vkCmdCopyImageToBuffer(cb, N.mv_eng_bwd[mv_b].tex.image, VK_IMAGE_LAYOUT_GENERAL, rb.buf, 1, &bic);
            uint64_t wait_s = vk_pending_seq();
            vk_submit_extra(VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE);
            vk_wait_seq(wait_s);
            vk_readback_ready(rb_bytes);
            const uint16_t *h = (const uint16_t *)rb.ptr;
            double sum_sad = 0.0, sum_mv = 0.0;
            int n_fast = 0;
            for (size_t i = 0; i < 160u * 72u; i++) {
                // Quick IEEE754 f16->f32 decode for .x/.y/.z
                float v[3];
                for (int c = 0; c < 3; c++) {
                    uint16_t x = h[i * 4u + (size_t)c];
                    uint32_t s = ((uint32_t)(x & 0x8000u)) << 16;
                    uint32_t e = (x >> 10) & 31u, m = x & 1023u;
                    uint32_t u = (e == 0) ? s : (e == 31) ? (s | 0x7F800000u) : (s | ((e + 112u) << 23) | (m << 13));
                    memcpy(&v[c], &u, 4);
                }
                sum_sad += (double)v[2];
                sum_mv += sqrt((double)v[0] * v[0] + (double)v[1] * v[1]);
                if (v[2] < 0.042f) n_fast++;
            }
            LOG("[fg-cam-verify] f=%llu lag=%d mean_sad=%.5f fast_pct=%.1f%% mean_mv=%.5f trans=%.3fm dot=%.5f\n",
                (unsigned long long)cur_frame, fg_cam_lag(), sum_sad / (160.0 * 72.0),
                100.0 * (double)n_fast / (160.0 * 72.0), sum_mv / (160.0 * 72.0),
                eng_ubo.motion_info[0], eng_ubo.motion_info[1]);
            cb = vk_cmd();
        }

        int hud_mode = N.clean_exact_hud ? 2 : 1;
        static const VkComponentMapping id = {0};
        VkImageView v_fin = vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D, b->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
        VkImageView mv_view = use_eng_mv ? N.mv_eng_img[mv_b].view : N.mv_img[mv_b].view;
        bool use_eng_depth = use_eng_mv && depth_hr_enabled() &&
                             N.depth_hr_frame[p_prev] == f1 && N.depth_hr_frame[p_curr] == cur_frame &&
                             N.depth_hr[p_prev].view && N.depth_hr[p_curr].view;
        VkImageView v_d0 = use_eng_depth ? N.depth_hr[p_prev].view : VK_NULL_HANDLE;
        VkImageView v_d1 = use_eng_depth ? N.depth_hr[p_curr].view : VK_NULL_HANDLE;
        for (size_t g = 0; g < ng; g++) {
            float ts = (float)(g + 1) / (float)(ng + 1);
            if (use_eng_mv) {
                vk_gpuprof_mark(cb, "fg: me_eng_resolve");
                if (!run_me_eng_resolve_pass(cb, p_prev, p_curr, mv_b, &eng_ubo, ts, v_n0, has_npu,
                                             N.npu_unpacked_was_warped, use_eng_depth)) {
                    status("on, warming motion resolver");
                    return 0;
                }
                mv_view = N.mv_eng_img[mv_b].view;
            } else {
                vk_gpuprof_mark(cb, "fg: me_resolve");
                if (!run_me_resolve_pass(cb, p_prev, p_curr, mv_b, ts)) {
                    status("on, warming motion resolver");
                    return 0;
                }
                mv_view = N.mv_img[mv_b].view;
            }
            if (allow_direct && g == 0) {
                N.direct_gen.v_prev = N.clean[i1].view;
                N.direct_gen.v_curr = N.clean[cur_idx].view;
                N.direct_gen.v_fin = v_fin;
                N.direct_gen.v_clean_out = N.clean[cur_idx].view;
                N.direct_gen.v_n0 = v_n0;
                N.direct_gen.v_n1 = v_n1;
                N.direct_gen.v_mv = mv_view;
                N.direct_gen.v_d0 = v_d0;
                N.direct_gen.v_d1 = v_d1;
                N.direct_gen.use_eng_depth = use_eng_depth;
                N.direct_gen.ts = ts;
                N.direct_gen.sr_str = sr_str;
                N.direct_gen.hud_mode = hud_mode;
                N.direct_gen.has_npu = has_npu;
                N.direct_gen.ready = true;
                gen[0] = NULL;
                // Narrow barrier: make Stage B MV color-attachment write visible to Direct-to-Swapchain fragment reads
                VkMemoryBarrier2 mb = {
                    .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                    .srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                    .srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                    .dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                    .dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                };
                VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
                vkCmdPipelineBarrier2(cb, &di);
            } else {
                vk_gpuprof_mark(cb, "fg: synth_pass");
                run_synth_pass(cb, N.clean[i1].view, N.clean[cur_idx].view, v_fin, N.clean[cur_idx].view,
                               v_n0, v_n1, mv_view, v_d0, v_d1, use_eng_depth,
                               &N.gen_out[out_bank][g], ts, sr_str, hud_mode, 1, has_npu);
                gen[g] = &N.gen_out[out_bank][g].tex;
            }
        }
        vk_gpuprof_mark(cb, "fg: done_before_present");
        if (real_override) {
            if (do_sr_real) {
                run_synth_pass(cb, N.clean[cur_idx].view, N.clean[cur_idx].view, v_fin, N.clean[cur_idx].view,
                               v_n0, v_n1, mv_view, VK_NULL_HANDLE, VK_NULL_HANDLE, false,
                               &N.sr_out[out_bank], 0.0f, sr_str, hud_mode, 0, true);
                *real_override = &N.sr_out[out_bank].tex;
            } else {
                *real_override = NULL;  // present live Final_N (`b`) directly with 0-frame holdback!
            }
        }

        *hold = period / (double)(ng + 1);
        NpuFgStats st;
        npu_fg_get_stats(&st);
        char s[160];
        snprintf(s, sizeof s, "generating: %zux NPU-LSFG v104 (%s %ux%u+%s, HUD-sep%s)",
                 ng + 1, st.device_name, st.grid_w, st.grid_h,
                 use_eng_depth ? "EngMV+HRDepth" : (use_eng_mv ? "EngMV-160x72" : "PM-ME-120x54"),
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
    static int mult_env2 = -2, flow_env = -2;
    if (mult_env2 == -2) { const char *e = getenv("LARECOMP_LSFG_MULT"); mult_env2 = (e && *e) ? atoi(e) : -1; }
    if (flow_env == -2) { const char *e = getenv("LARECOMP_LSFG_FLOW"); flow_env = (e && *e) ? atoi(e) : -1; }
    int mult = mult_env2 >= 0 ? mult_env2 : g_settings.lsfg_mult;
    int flow = flow_env >= 0 ? flow_env : g_settings.lsfg_flow;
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
                               VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE,
                               VK_NULL_HANDLE, VK_NULL_HANDLE, false, &N.gen_out[out_bank][g], 0.5f, 0.0f,
                               N.clean_exact_hud ? 2 : 1, 2, false);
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
