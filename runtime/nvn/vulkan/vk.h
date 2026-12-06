// Vulkan backend for the NVN layer (Windows; macOS uses runtime/nvn/metal.m + renderer.m).
// Files: device.c (instance, window, swapchain, present, screenshots, ImGui hooks), textures.c (images, uploads,
// views), exec.c (command execution: passes, draws, clears, copies, compute), shaders.c (GLSL -> SPIR-V, programs,
// pipelines). Mirrors the Metal backend's behaviour; differences are noted where they happen.
//
// Synchronisation model: every image lives in VK_IMAGE_LAYOUT_GENERAL, and a full memory barrier separates
// render passes, copies and dispatches (Metal tracks these hazards itself). Submissions are numbered; a timeline
// semaphore signals each number, which is what NVN fences (renderer_fence_seq / renderer_wait_seq) wait for.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#ifdef __ANDROID__
#include <volk.h>  // (the Vulkan functions come from the driver android_driver.c loads)
#else
#include <vulkan/vulkan.h>
#endif
#if __has_include(<vma/vk_mem_alloc.h>)
#include <vma/vk_mem_alloc.h>
#else
#include <vk_mem_alloc.h>  // (Debian / Ubuntu libvulkan-memory-allocator-dev)
#endif

#include "../nvn.h"
#include "../maxwell/shader.h"

void vk_device_fault_report(void);
#include "watchdog.h"
#ifdef __ANDROID__
void vk_android_load(void);  // android_driver.c: the Vulkan driver (adrenotools / system) into volk
const char *vk_driver_rejected(void);  // (the chosen driver package the system's stood in for; "" none)
void vk_wait_ready(void);    // device.c: until the device exists (the window's thread makes it)
void vk_vamm_before_map(uint64_t addr, uint64_t size);
bool vk_vamm_buffer(uint64_t addr, uint64_t size, VkBuffer *buf, VkDeviceSize *off);
void vk_vamm_reset(void);
bool vk_mali_bda_heap_wanted(void);
bool vk_prealloc_mali_heap(uint64_t *base_out, uint64_t *size_out);
uint64_t vk_display_refresh_ns(void);
void vk_aot_start(void);
void vk_aot_save(void);
typedef struct {
    int phase;      // 0=idle, 1=aot_pipelines, 2=scanning_romfs, 3=compiling_romfs, 4=done
    int done, total;
    int built, skipped, failed;
    bool finished;
    char detail[128];
} VkPrecompProgress;
void vk_aot_progress(int *done, int *total, bool *finished);
void vk_precomp_start(const char *root);
void vk_precomp_cancel(void);
void vk_precomp_progress(VkPrecompProgress *out);
bool vk_precomp_done(void);
bool vk_precomp_env_info(uint32_t *env_flags, uint64_t *trans_hash, uint64_t *mw_id_hash, bool *bda_on);
int vk_precomp_translate_gfx(const uint8_t *vs_code, size_t vs_cmax, size_t vs_cbytes,
                             const uint8_t *fs_code, size_t fs_cmax, size_t fs_cbytes, bool fs_early_z);
int vk_precomp_translate_cs(const uint8_t *cs_code, size_t cs_cmax, size_t cs_skip);
#endif
const char *vk_fatal_hint(VkResult r);  // exec.c: what to change, after an out-of-memory error ("" none)
#define VK_CHECK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { if (r_ == VK_ERROR_DEVICE_LOST) vk_device_fault_report(); \
    FATAL("%s failed: %d (%s:%d)%s\n", #x, r_, __FILE__, __LINE__, vk_fatal_hint(r_)); } } while (0)
// The most swapchain images the renderer keeps (one view and one present semaphore each): it asks for few, but drivers
// may make more - a Mali-G57's made 12 (issue #1)
#define VK_MAX_SWAP_IMAGES 16

typedef struct {
    VkInstance inst;
    VkPhysicalDevice phys;
    VkDevice dev;
    VkQueue queue;
    uint32_t qfam;
    VmaAllocator vma;
    VkPhysicalDeviceProperties props;
    VkPipelineCache pcache;
    VkSemaphore timeline;      // value = last completed submission number
    VkCommandPool pool;        // render thread only
    bool custom_border, divisor, host_import, shader_int64;
    unsigned subgroup_stages;  // (1 << STAGE_*) the stages whose shaders may use subgroup operations (device.c)
    bool null_desc, shader_float16;  // (TOTK_LSFG) VK_EXT_robustness2's null descriptors and 16-bit floats on (framegen.c)
    bool dyn_render;              // VK_KHR_dynamic_rendering in use; without it, classic render passes (rpcompat.c)
    bool roaa_color, roaa_depth, roaa_stencil;  // VK_EXT_rasterization_order_attachment_access supported & enabled
    bool dyn_render_local_read;   // VK_KHR_dynamic_rendering_local_read supported & enabled
    bool img_comp_ctrl;           // VK_EXT_image_compression_control supported & enabled
    bool astc_decode_mode;        // VK_EXT_astc_decode_mode (LDR ASTC decoded as UNORM8 instead of FP16)
    bool store_op_none;           // VK_KHR_load_store_op_none / VK_EXT_load_store_op_none (skip read-only tile stores)
    bool fsr_pipe;                // VK_KHR_fragment_shading_rate (pipelineFragmentShadingRate dynamic VRS)
    bool dyn_vtx_input;           // VK_EXT_vertex_input_dynamic_state (vertex layout dynamic, out of PipeKey)
    bool sync2;                   // synchronization2 in use; without it, Vulkan 1.0 barriers (device.c sync1_*)
    bool eds;                     // extended dynamic state in use; without it, those states (and extended dynamic state
                                  // 2's) baked into pipelines (exec.c PipeKey.fx)
    bool eds2;                    // extended dynamic state 2 in use; without it, depth bias and primitive restart are
                                  // pipeline state (exec.c PipeKey.prim_restart)
    bool dyn_vi;                  // VK_EXT_vertex_input_dynamic_state in use: vertex attributes / bindings set per draw, not in
                                  // the pipeline (dyn_vi.h; from BOTWRecomp 8146cfa)
#ifdef __ANDROID__
    bool mem_dmabuf;              // external memory may be exported as DMA-BUF instead of OPAQUE_FD
    bool mem_ahb;                 // Android hardware buffers may be imported (gralloc heap + NPU zero-copy tensors)
    bool queue_foreign;           // VK_EXT_queue_family_foreign enabled (GPU <-> NPU buffer ownership transfer)
    bool sem_sync_fd;             // VK_KHR_external_semaphore_fd enabled (import + export SYNC_FD fences)
    bool mem_fd;                  // VK_KHR_external_memory_fd: the same through an exported file mapped there (vk_heap_place)
    bool map_placed;              // VK_EXT_map_memory_placed: the guest heap mapped as GPU memory (exec.c vk_heap_place)
    uint64_t placed_align;
    bool bda;                     // bufferDeviceAddress on: the placed heap can be reached by pointer (exec.c gmem_bda)
    bool exec_stats;              // (Android, LARECOMP_SHADER_STATS=1) the compiler's statistics of each pipeline, logged
    uint32_t api;                 // the device's Vulkan version as used: 1.3, or 1.1 / 1.2 with extensions (device.c)
#endif
    // window
    VkSurfaceKHR surface;
    VkSwapchainKHR swapchain;
    VkFormat sc_format;
    VkExtent2D sc_extent;
    uint32_t sc_count;
    VkImage sc_images[VK_MAX_SWAP_IMAGES];
    VkImageView sc_views[VK_MAX_SWAP_IMAGES];
} VkG;
extern VkG g_vk;

// ---- rendering: dynamic rendering, or classic render passes without it (rpcompat.c)
// colors / ds_format: the attachments' view formats (VK_FORMAT_UNDEFINED: an unused slot), as the pipelines get them
void vk_begin_rendering(VkCommandBuffer cb, const VkRenderingInfo *ri, const VkFormat *colors, VkFormat ds_format,
                        VkSampleCountFlagBits samples);
void vk_end_rendering(VkCommandBuffer cb);
// A render pass a pipeline is made against (VK_NULL_HANDLE with dynamic rendering: VkPipelineRenderingCreateInfo then)
VkRenderPass vk_rp_compat(uint32_t ncolor, const VkFormat *colors, VkFormat depth, VkFormat stencil, VkSampleCountFlagBits samples);
void vk_rp_forget_view(VkImageView v);  // (a view destroyed: the framebuffers holding it go)
void vk_rp_collect(uint64_t done_seq);

// ---- submissions (exec.c)
// Work is recorded into the current command buffer; uploads go into a separate one that runs first.
VkCommandBuffer vk_cmd(void);         // current command buffer (outside any rendering unless exec.c began one)
VkCommandBuffer vk_upload_cmd(void);  // upload command buffer of the pending submission
uint64_t vk_pending_seq(void);        // number the pending submission will get
uint64_t vk_completed_seq(void);
void vk_wait_seq(uint64_t seq);
void vk_full_barrier(VkCommandBuffer cb);
void vk_end_pass(void);
void vk_submit_extra(VkSemaphore wait, VkSemaphore signal, VkCommandBuffer extra);  // submit + one more cb (present)
void vk_submit_attach_signal(VkSemaphore sem);  // optional 2nd signal semaphore merged into the next vk_submit_extra
bool vk_submit_extra_signal_pending(void);

// Transient GPU-visible memory that lives until the submission it was allocated for completes.
typedef struct { VkBuffer buf; uint64_t off; void *ptr; } VkSpan;
VkSpan vk_transient(uint64_t size, uint64_t align);
VkSpan vk_transient_copy(const void *data, uint64_t size, uint64_t align);
VkSpan vk_readback(uint64_t size);  // host-cached GPU -> CPU staging (read right after the copy completes)
void vk_readback_ready(uint64_t size);  // after the copy's submission is done, before the CPU reads it
VkDescriptorSet vk_alloc_set(VkDescriptorSetLayout layout);

// ---- textures (textures.c)
enum { RS_NONE = 0, RS_SCENE = 1, RS_OUT = 2 };  // render-target scale groups (textures.c)
typedef struct { uint32_t lv, l0, l1, x0, y0, x1, y1, z0, z1; } TexCwRect;
typedef struct TexBackend {
    VkImage image;
    VmaAllocation mem;
    VkFormat format;
    VkImageViewType base_type;
    uint32_t width, height, depth, layers, levels, samples;
    VkImageAspectFlags aspect;
    _Atomic bool gpu_owned;
    bool uploaded, dynamic;
    uint64_t data_hash, sample_hash, checked_frame, full_frame;
    uint8_t skip;                 // first guest mip retained on low-RAM devices
    uint32_t wgen;  // page write tracking generation at the last upload check (textures.c)
    uint32_t flush_seq_seen;  // vk_pool_flush_seq() observed at the last upload check (same-frame dirty recheck)
    uint32_t view_gen;  // bumped on image creation, upload, or check_suspect change (invalidates view memo)
    uint32_t pool_gen, pool_flags;  // cached NVN pool table generation/flags (exec.c vk_pages_changed_cached)
    bool pool_valid;
    int wp_slot;    // texture write protection slot + 1 (platform/android.c plat_tex_wp_check; 0: none)
    uint16_t same_run;    // (a large dynamic texture: full hashes in a row that found it unchanged - textures.c)
    uint8_t check_suspect;  // (textures.c tex_check thread: its sample differed - checked on the render thread at the next
                            // use; __atomic builtins)
    uint64_t dyn_sample;  // (and its sampled hash at the last full one)
    bool discarded; // (low RAM) its guest bytes given back to the OS after the upload: zero pages there (textures.c)
    uint64_t disc_hash;  // (discarded) the full hash of its memory right after: still that one = unchanged
    bool scalable, presented;
    uint8_t rs_group;  // RS_*: which output scale its allocation follows (textures.c)
    uint64_t touched_frame, frame_cleared;
    uint64_t rt_frame;  // the last frame a draw rendered into it, + 1 (0: never) - exec.c rt_one_off
    bool rt_oneoff;     // (that frame's draws into it: not drawn into the frame before)
    uint32_t level_gen;
    float sx, sy;
    void *pending_rgba;  // host-produced pixels (video) waiting to be uploaded on the render thread
    uint32_t pending_w, pending_h, pending_stride;
    uint8_t astc_bw, astc_bh;  // ASTC without GPU support: decoded to RGBA8 on upload (runtime/nvn/astc.c)
    bool astc_srgb;
    VkFormat bc_vf;  // (Android) a BC format the GPU lacks (Mali): decoded on upload into b->format (textures.c)
    struct BcShadow *bc_shadow;  // (bc_vf) drawn into through a view of the block's size: the blocks (textures.c)
    int tp;             // runtime/nvn/texpatch.c: 0 not checked yet, -1 none, else known UI texture + 1
    uint32_t tp_gen;     // texpatch_generation() it was last uploaded with
    int reg;  // slot in textures.c's live list + 1 (a reboot destroys them all)
    VkFormat fmt_twin;  // (Android) a format-listed render target (textures.c, UBWC): the one other view format allowed
    bool fmt_listed;
    // CPU writes (WriteTexels) into it while the GPU owns it: exact per-write rectangles (inline 16 +
    // dynamic overflow array) so disjoint CPU writes never force a stale full-RAM upload over GPU pixels.
    uint8_t cw;  // 0 none, 1 exact rects (cw_rects_inline or cw_rects_dyn), 2 OOM fallback
    uint32_t cw_nrects, cw_cap;
    TexCwRect cw_rects_inline[16];
    TexCwRect *cw_rects_dyn;
    uint16_t view_slots[4];  // tracked view_tab slots for O(1) views_forget (textures.c)
    uint8_t view_count;      // 0..4 exact slots; >4 means overflow (fall back to full scan)
    bool is_revz;            // Reversed-Z [1,0] depth convention active (exec.c, LARECOMP_REVZ=1)
    uint64_t total_size;     // v98: cached tegra_total_size(&t->layout) (avoids per-frame tegra_layer_size loops)
    uint64_t last_vk1[2], last_vk2[2];  // v99: 2-slot L1 MRU VkImageView fast-path (RT + Sampled views never thrash view_tab)
    VkImageView last_view[2];
    uint64_t *strip_hashes;     // v95c: per-GOB-row-strip hashes for incremental large BC uploads
    uint32_t strip_hashes_cap;  // allocated capacity of strip_hashes
    bool strip_hashes_valid;    // true when strip_hashes matches current b->image contents
    uint64_t sampled_sub_seq;   // v98: vk_pending_seq() when b was last bound for sampling/rendering
} TexBackend;

VkFormat vk_view_format(NvnTexture *t, VkFormat vf);  // the format a view asking for vf gets (textures.c)
TexBackend *vk_tex(NvnTexture *t, bool for_render);  // backend image (uploads CPU contents unless for_render)
void vk_tex_upload_for_mips(NvnTexture *t);  // (drawn into at a level past 0: the CPU's contents first, if never uploaded)
VkFormat vk_format(uint32_t nvn_format);
bool vk_format_alpha_one(uint32_t nvn_format);
bool vk_format_view_exact(uint32_t nvn_format);
int vk_format_components(uint32_t nvn_format);
bool renderer_texture_scalable(NvnTexture *t);
uint8_t vk_texture_scale_group(NvnTexture *t);
void vk_make_scalable_like(NvnTexture *t, NvnTexture *like);  // (a pass's attachment the size of a scaled one)
void renderer_get_scene_scale(float *sx, float *sy);
void renderer_set_scene_scale(float sx, float sy);
// View of t (optionally through an NVN texture view) for rendering or sampling.
VkImageView vk_view(NvnTexture *t, const NvnTextureView *v, bool has_view, bool render, int want_textype);
// Sampled view of an alternate image (e.g. feedback snapshot copy) preserving t/v format, swizzle, and subresource range.
VkImageView vk_sampled_view_on(NvnTexture *t, TexBackend *b, const NvnTextureView *v, bool has_view, int want_textype);
VkImageView vk_image_view(TexBackend *b, VkImageViewType type, VkFormat fmt, uint32_t lv0, uint32_t nlv, uint32_t ly0,
                          uint32_t nly, VkComponentMapping sw, VkImageAspectFlags aspect);
VkImageView vk_dummy_view(int textype);
#ifdef __ANDROID__
// A render target view of a CPU-decoded BC texture in a format of the block's size (GPU compression): a view of its
// shadow image (*fmt, *w x *h: that format and level extent), else VK_NULL_HANDLE. vk_bc_shadows_resolve: the blocks
// drawn decoded into the textures, but those the next pass draws into in their shadow's format (targets through
// views[i] when has_view[i]; outside any pass, before anything reads them; waits for the GPU).
VkImageView vk_bc_shadow_view(NvnTexture *t, const NvnTextureView *v, VkFormat *fmt, uint32_t *w, uint32_t *h);
void vk_bc_shadows_resolve(NvnTexture *const *targets, const NvnTextureView *views, const uint8_t *has_view, int ntargets);
#endif
VkSampler vk_sampler(NvnSamplerDesc *d);
VkSampler vk_sampler_plain(NvnSamplerDesc *d);  // (the same without depth comparison: for non-shadow lookups)
VkSampler vk_default_sampler(bool linear);
void vk_image_init_layout(VkCommandBuffer cb, VkImage img, VkImageAspectFlags aspect);
// Destruction once every submission that may use the object has completed.
void vk_defer_image(VkImage img, VmaAllocation mem);
void vk_defer_view(VkImageView v);
void vk_views_forget(TexBackend *b);  // drop (deferred) the cached views of an image being replaced
uint64_t vk_frame_counter(void);
int vk_pages_changed(uint64_t addr, uint64_t size, uint32_t since, uint32_t *now);
int vk_pages_changed_cached(uint64_t addr, uint64_t size, uint32_t since, uint32_t *now,
                            uint32_t *cgen, uint32_t *cflags, bool *cvalid, bool allow_cached);
uint32_t vk_pool_flush_seq(void);
bool vk_pool_range_flushed_since(uint64_t addr, uint64_t size, uint32_t since, uint32_t *cur_seq_out);
bool vk_main_cmd_begun(void);
bool vk_in_pass(void);
void vk_feedback_forget_texture(NvnTexture *t);
void vk_feedback_frame_end(void);
void vk_sync_lock(void);
void vk_sync_unlock(void);
void vk_run_serialized(void (*fn)(void *), void *arg);
void vk_tex_pool_finalize(uint64_t addr, uint64_t size);
extern uint32_t g_tex_cw_pending;
bool vk_tex_flush_pending_writes(NvnTexture *t);
void renderer_flush_exclusive(void);

// ---- shaders / pipelines (shaders.c)
VkShaderModule vk_compile_glsl(const char *src, int stage, const char *name);  // NULL on failure (logged)
VkShaderModule vk_builtin_shader(const char *name);  // internal shaders (clear, copy, present)

// ---- device / window (device.c)
int vk_roaa_mode(void);
bool vk_roaa_on(void);
#ifdef __ANDROID__
void vk_ss_forget(void);
bool vk_fg_wants_pre_hud(void);
int vk_fg_active_mult(void);
bool vk_fg_wants_headroom(void);
bool vk_fg_wants_cadence_hold(void);
void vk_fg_capture_clean_scene(TexBackend *rt_clean, TexBackend *scene_depth, bool depth_revz, uint64_t frame_id);
void vk_fg_on_tex_destroy(const TexBackend *b);
void vk_exec_fg_on_tex_destroy(const TexBackend *b);
TexBackend *vk_fg_npu_sr_apply(TexBackend *b);
bool vk_fg_upscale_scene_npu(TexBackend *src, VkImageView src_view, TexBackend *dst, VkImageView dst_view, uint64_t frame_id);
bool vk_present_deferred_pending(void);
void vk_present_deferred_flush_if_tex(const TexBackend *b);
void vk_present_deferred_on_destroy(const TexBackend *b);
void vk_fg_record_kick_for_present(void);
void vk_fg_complete_kick_after_submit(void);
#endif
bool vk_roaa_for(uint32_t ncolor);
void vk_save_png(const char *path, const uint8_t *rgba, uint32_t w, uint32_t h);
