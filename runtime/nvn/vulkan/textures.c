// Vulkan textures: NVN formats, images, change-detected uploads from guest memory, views and samplers
// (counterpart of the texture half of metal.m and the view helpers of renderer.m).
#include <SDL3/SDL_timer.h>
#include <errno.h>
#include <float.h>
#include <math.h>
#include <pthread.h>
#include "vk_fpenv.h"
#include <stdlib.h>
#include <string.h>
#ifdef __ANDROID__
#include "../../platform.h"
#include <sys/mman.h>
#ifndef MADV_COLD  // (older NDK headers: Linux 5.4's advice values)
#define MADV_COLD 20
#endif
#ifndef MADV_PAGEOUT
#define MADV_PAGEOUT 21
#endif
#endif

#include "vk.h"
#include "settings.h"
#include <semaphore.h>
#include "../astc.h"
#include "../tex_hash.h"
#include "../nvn_pool_table.h"
#include "../renderer.h"
#include "../texpatch.h"

// ================================================================== formats
typedef struct { VkFormat vf; uint8_t expand_rgb, alpha_one, chan[4]; } VkFmt;

// DEPTH24_STENCIL8 as itself where the GPU has it for everything the game does with depth (NVIDIA, Intel): half the
// bytes of D32_SFLOAT_S8_UINT (4 instead of 8 per pixel) for every depth test, clear and copy - the game copies its
// full-size depth twice a frame. AMD has no D24S8 attachments: D32S8 there (and on Metal). LARECOMP_VK_D24=0: D32S8.
static VkFormat depth24_stencil8(void) {
    static VkFormat f;
    if (!f) {
        const char *e = getenv("LARECOMP_VK_D24");
        VkFormatProperties p;
        vkGetPhysicalDeviceFormatProperties(g_vk.phys, VK_FORMAT_D24_UNORM_S8_UINT, &p);
        VkFormatFeatureFlags want = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
                                    VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT |
                                    VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
        bool ok = (p.optimalTilingFeatures & want) == want && !(e && !atoi(e));
        f = ok ? VK_FORMAT_D24_UNORM_S8_UINT : VK_FORMAT_D32_SFLOAT_S8_UINT;
        LOG("[vk] depth24 stencil8: %s\n", ok ? "D24_UNORM_S8_UINT" : "D32_SFLOAT_S8_UINT");
    }
    return f;
}

static VkFmt fmt_of(uint32_t f) {
    switch (f) {
    case 0x01: return (VkFmt){VK_FORMAT_R8_UNORM};
    case 0x02: return (VkFmt){VK_FORMAT_R8_SNORM};
    case 0x03: return (VkFmt){VK_FORMAT_R8_UINT};
    case 0x04: return (VkFmt){VK_FORMAT_R8_SINT};
    case 0x05: return (VkFmt){VK_FORMAT_R16_SFLOAT};
    case 0x06: return (VkFmt){VK_FORMAT_R16_UNORM};
    case 0x07: return (VkFmt){VK_FORMAT_R16_SNORM};
    case 0x08: return (VkFmt){VK_FORMAT_R16_UINT};
    case 0x09: return (VkFmt){VK_FORMAT_R16_SINT};
    case 0x0A: return (VkFmt){VK_FORMAT_R32_SFLOAT};
    case 0x0B: return (VkFmt){VK_FORMAT_R32_UINT};
    case 0x0C: return (VkFmt){VK_FORMAT_R32_SINT};
    case 0x0D: return (VkFmt){VK_FORMAT_R8G8_UNORM};
    case 0x0E: return (VkFmt){VK_FORMAT_R8G8_SNORM};
    case 0x0F: return (VkFmt){VK_FORMAT_R8G8_UINT};
    case 0x10: return (VkFmt){VK_FORMAT_R8G8_SINT};
    case 0x11: return (VkFmt){VK_FORMAT_R16G16_SFLOAT};
    case 0x12: return (VkFmt){VK_FORMAT_R16G16_UNORM};
    case 0x13: return (VkFmt){VK_FORMAT_R16G16_SNORM};
    case 0x14: return (VkFmt){VK_FORMAT_R16G16_UINT};
    case 0x15: return (VkFmt){VK_FORMAT_R16G16_SINT};
    case 0x16: return (VkFmt){VK_FORMAT_R32G32_SFLOAT};
    case 0x17: return (VkFmt){VK_FORMAT_R32G32_UINT};
    case 0x18: return (VkFmt){VK_FORMAT_R32G32_SINT};
    case 0x19: return (VkFmt){VK_FORMAT_R8G8B8A8_UNORM, 1, 1};  // RGB8: expanded on upload
    case 0x25: return (VkFmt){VK_FORMAT_R8G8B8A8_UNORM};
    case 0x26: return (VkFmt){VK_FORMAT_R8G8B8A8_SNORM};
    case 0x27: return (VkFmt){VK_FORMAT_R8G8B8A8_UINT};
    case 0x28: return (VkFmt){VK_FORMAT_R8G8B8A8_SINT};
    case 0x29: return (VkFmt){VK_FORMAT_R16G16B16A16_SFLOAT};
    case 0x2A: return (VkFmt){VK_FORMAT_R16G16B16A16_UNORM};
    case 0x2B: return (VkFmt){VK_FORMAT_R16G16B16A16_SNORM};
    case 0x2C: return (VkFmt){VK_FORMAT_R16G16B16A16_UINT};
    case 0x2D: return (VkFmt){VK_FORMAT_R16G16B16A16_SINT};
    case 0x2E: return (VkFmt){VK_FORMAT_R32G32B32A32_SFLOAT};
    case 0x2F: return (VkFmt){VK_FORMAT_R32G32B32A32_UINT};
    case 0x30: return (VkFmt){VK_FORMAT_R32G32B32A32_SINT};
    case 0x31: return (VkFmt){VK_FORMAT_S8_UINT};
    case 0x32: return (VkFmt){VK_FORMAT_D16_UNORM};  // (screen-sized ones: D32 float, create_image)
    case 0x33: return (VkFmt){VK_FORMAT_D32_SFLOAT};  // DEPTH24 (as on Metal: no 24-bit depth there)
    case 0x34: return (VkFmt){VK_FORMAT_D32_SFLOAT};
    case 0x35: return (VkFmt){depth24_stencil8()};
    case 0x36: return (VkFmt){VK_FORMAT_D32_SFLOAT_S8_UINT};
    case 0x37: return (VkFmt){VK_FORMAT_R8G8B8A8_SRGB, 0, 1};
    case 0x38: return (VkFmt){VK_FORMAT_R8G8B8A8_SRGB};
    // 16-bit packed formats: NVN names components from LSB to MSB; Vulkan PACK16 names them from MSB to LSB
    // (credit: valentderah/totk-pc-recomp commit c4108c4 - TotK uses RGB5A1 and RGB565 for terrain normal/blend maps).
    case 0x39: return (VkFmt){VK_FORMAT_B4G4R4A4_UNORM_PACK16, 0, 0, {5, 2, 3, 4}};  // RGBA4 (R in low 4 bits)
    case 0x3A: return (VkFmt){VK_FORMAT_A1R5G5B5_UNORM_PACK16, 0, 1, {4, 3, 2, 5}};  // RGB5 (R in low 5 bits, A=1)
    case 0x3B: return (VkFmt){VK_FORMAT_A1R5G5B5_UNORM_PACK16, 0, 0, {4, 3, 2, 5}};  // RGB5A1 (R in low 5, A in bit 15)
    case 0x3C: return (VkFmt){VK_FORMAT_R5G6B5_UNORM_PACK16, 0, 0, {4, 3, 2, 5}};    // RGB565 (R in low 5, B in high 5)
    case 0x3D: return (VkFmt){VK_FORMAT_A2B10G10R10_UNORM_PACK32};
    case 0x3E: return (VkFmt){VK_FORMAT_A2B10G10R10_UINT_PACK32};
    case 0x3F: return (VkFmt){VK_FORMAT_B10G11R11_UFLOAT_PACK32};
    case 0x40: return (VkFmt){VK_FORMAT_E5B9G9R9_UFLOAT_PACK32};
    case 0x41: case 0x42: return (VkFmt){VK_FORMAT_BC1_RGBA_UNORM_BLOCK};
    case 0x43: return (VkFmt){VK_FORMAT_BC2_UNORM_BLOCK};
    case 0x44: return (VkFmt){VK_FORMAT_BC3_UNORM_BLOCK};
    case 0x45: case 0x46: return (VkFmt){VK_FORMAT_BC1_RGBA_SRGB_BLOCK};
    case 0x47: return (VkFmt){VK_FORMAT_BC2_SRGB_BLOCK};
    case 0x48: return (VkFmt){VK_FORMAT_BC3_SRGB_BLOCK};
    case 0x49: return (VkFmt){VK_FORMAT_BC4_UNORM_BLOCK};
    case 0x4A: return (VkFmt){VK_FORMAT_BC4_SNORM_BLOCK};
    case 0x4B: return (VkFmt){VK_FORMAT_BC5_UNORM_BLOCK};
    // 0x4C = signed RGTC2; LARECOMP_BC5_UNORM=1 decodes it unsigned (see metal.m / notes/PLAN.md)
    case 0x4C: {
        static int bc5u = -1;
        if (bc5u < 0) bc5u = getenv("LARECOMP_BC5_UNORM") != NULL;
        return (VkFmt){bc5u ? VK_FORMAT_BC5_UNORM_BLOCK : VK_FORMAT_BC5_SNORM_BLOCK};
    }
    case 0x4D: return (VkFmt){VK_FORMAT_BC7_UNORM_BLOCK};
    case 0x4E: return (VkFmt){VK_FORMAT_BC7_SRGB_BLOCK};
    case 0x4F: return (VkFmt){VK_FORMAT_BC6H_SFLOAT_BLOCK};
    case 0x50: return (VkFmt){VK_FORMAT_BC6H_UFLOAT_BLOCK};
    case 0x6D: return (VkFmt){VK_FORMAT_R8G8B8A8_UNORM, 0, 1};
    case 0x71: return (VkFmt){VK_FORMAT_R16G16B16A16_SFLOAT, 0, 1};
    case 0x76: return (VkFmt){VK_FORMAT_R32G32B32A32_SFLOAT, 0, 1};
    case 0x79: return (VkFmt){VK_FORMAT_ASTC_4x4_UNORM_BLOCK};
    case 0x7A: return (VkFmt){VK_FORMAT_ASTC_5x4_UNORM_BLOCK};
    case 0x7B: return (VkFmt){VK_FORMAT_ASTC_5x5_UNORM_BLOCK};
    case 0x7C: return (VkFmt){VK_FORMAT_ASTC_6x5_UNORM_BLOCK};
    case 0x7D: return (VkFmt){VK_FORMAT_ASTC_6x6_UNORM_BLOCK};
    case 0x7E: return (VkFmt){VK_FORMAT_ASTC_8x5_UNORM_BLOCK};
    case 0x7F: return (VkFmt){VK_FORMAT_ASTC_8x6_UNORM_BLOCK};
    case 0x80: return (VkFmt){VK_FORMAT_ASTC_8x8_UNORM_BLOCK};
    case 0x81: return (VkFmt){VK_FORMAT_ASTC_10x5_UNORM_BLOCK};
    case 0x82: return (VkFmt){VK_FORMAT_ASTC_10x6_UNORM_BLOCK};
    case 0x83: return (VkFmt){VK_FORMAT_ASTC_10x8_UNORM_BLOCK};
    case 0x84: return (VkFmt){VK_FORMAT_ASTC_10x10_UNORM_BLOCK};
    case 0x85: return (VkFmt){VK_FORMAT_ASTC_12x10_UNORM_BLOCK};
    case 0x86: return (VkFmt){VK_FORMAT_ASTC_12x12_UNORM_BLOCK};
    case 0x87: return (VkFmt){VK_FORMAT_ASTC_4x4_SRGB_BLOCK};
    case 0x88: return (VkFmt){VK_FORMAT_ASTC_5x4_SRGB_BLOCK};
    case 0x89: return (VkFmt){VK_FORMAT_ASTC_5x5_SRGB_BLOCK};
    case 0x8A: return (VkFmt){VK_FORMAT_ASTC_6x5_SRGB_BLOCK};
    case 0x8B: return (VkFmt){VK_FORMAT_ASTC_6x6_SRGB_BLOCK};
    case 0x8C: return (VkFmt){VK_FORMAT_ASTC_8x5_SRGB_BLOCK};
    case 0x8D: return (VkFmt){VK_FORMAT_ASTC_8x6_SRGB_BLOCK};
    case 0x8E: return (VkFmt){VK_FORMAT_ASTC_8x8_SRGB_BLOCK};
    case 0x8F: return (VkFmt){VK_FORMAT_ASTC_10x5_SRGB_BLOCK};
    case 0x90: return (VkFmt){VK_FORMAT_ASTC_10x6_SRGB_BLOCK};
    case 0x91: return (VkFmt){VK_FORMAT_ASTC_10x8_SRGB_BLOCK};
    case 0x92: return (VkFmt){VK_FORMAT_ASTC_10x10_SRGB_BLOCK};
    case 0x93: return (VkFmt){VK_FORMAT_ASTC_12x10_SRGB_BLOCK};
    case 0x94: return (VkFmt){VK_FORMAT_ASTC_12x12_SRGB_BLOCK};
    case 0x95: return (VkFmt){VK_FORMAT_R5G6B5_UNORM_PACK16};                        // BGR565 (B in low 5, R in high 5)
    case 0x96: return (VkFmt){VK_FORMAT_A1R5G5B5_UNORM_PACK16, 0, 1};                // BGR5 (B in low 5, R in bits 10..14)
    case 0x97: return (VkFmt){VK_FORMAT_A1R5G5B5_UNORM_PACK16};                      // BGR5A1 (B in low 5, A in bit 15)
    case 0x98: return (VkFmt){VK_FORMAT_R5G5B5A1_UNORM_PACK16};                      // A1BGR5 (A in bit 0, R in high 5)
    case 0x99: return (VkFmt){VK_FORMAT_B8G8R8A8_UNORM, 0, 1};                       // BGRX8
    case 0x9A: return (VkFmt){VK_FORMAT_B8G8R8A8_UNORM};                             // BGRA8
    case 0x9B: return (VkFmt){VK_FORMAT_B8G8R8A8_SRGB, 0, 1};                        // BGRX8_SRGB
    case 0x9C: return (VkFmt){VK_FORMAT_B8G8R8A8_SRGB};                              // BGRA8_SRGB
    default: return (VkFmt){VK_FORMAT_R8G8B8A8_UNORM};
    }
}

bool renderer_format_is_depth(uint32_t f) { return f >= 0x31 && f <= 0x36; }
bool renderer_format_has_stencil(uint32_t f) { return f == 0x31 || f == 0x35 || f == 0x36; }
VkFormat vk_format(uint32_t f) { return fmt_of(f).vf; }
bool vk_format_alpha_one(uint32_t f) { return fmt_of(f).alpha_one; }
// (sampling it reads exactly what a subpassLoad of its attachment view would: no forced alpha, channel remap or RGB expand)
bool vk_format_view_exact(uint32_t f) { VkFmt m = fmt_of(f); return !m.alpha_one && !m.chan[0] && !m.expand_rgb; }
// Number of stored color channels in the Vulkan image format (missing G/B read as 0.0, missing A reads as 1.0 in Vulkan).
int vk_format_components(uint32_t f) {
    if (f >= 0x01 && f <= 0x0C) return 1;
    if (f >= 0x0D && f <= 0x18) return 2;
    if (f == 0x3F || f == 0x40) return 3;
    return 4;
}
bool renderer_format_alpha_one(uint32_t f) { return fmt_of(f).alpha_one; }

static VkImageAspectFlags aspect_of(uint32_t f) {
    if (f == 0x31) return VK_IMAGE_ASPECT_STENCIL_BIT;
    if (f == 0x35 || f == 0x36) return VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    if (renderer_format_is_depth(f)) return VK_IMAGE_ASPECT_DEPTH_BIT;
    return VK_IMAGE_ASPECT_COLOR_BIT;
}

static bool format_supports(VkFormat f, VkFormatFeatureFlags want) {
    VkFormatProperties p;
    vkGetPhysicalDeviceFormatProperties(g_vk.phys, f, &p);
    return (p.optimalTilingFeatures & want) == want;
}

#ifdef __ANDROID__
// BC textures on a GPU without BC (Mali, and others outside Adreno): decoded on the CPU at upload (bcdec, MIT /
// Unlicense) into the smallest plain format that holds them - BC4 R8, BC5 RG8 (2x the size), BC2/3/7 RGBA8 (4x),
// BC6H RGBA16F - and BC1 into ASTC 4x4 where the GPU has it (bc1_astc), else RGBA8 (8x). They used to become RGBA8
// images left unwritten: colored 4x4 garbage on every BC texture (a Mali-G615, 2026-10-17).
#define BCDEC_STATIC
#define BCDEC_IMPLEMENTATION
#define BCDEC_BC4BC5_PRECISE  // (signed BC4 / BC5: the game's normal maps)
#include "../bcdec.h"
#include "../bc1_astc.h"

static bool astc_4x4_supported(void) {
    static int ok = -1;
    if (ok < 0) {
        VkFormatFeatureFlags need = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
        ok = format_supports(VK_FORMAT_ASTC_4x4_UNORM_BLOCK, need) &&
             format_supports(VK_FORMAT_ASTC_4x4_SRGB_BLOCK, need);
    }
    return ok;
}

// BC1 (most of BOTW's textures: ~150 MB of them around a village, ~1.1 GB as RGBA8 - the Mali phones' "low memory"
// kills and 1-5 fps after a few minutes, #143 #155 #162) into ASTC 4x4 instead where the GPU samples it (every Mali):
// the same block, 2x BC1's size, the colours within a step or two (bc1_astc.c). LARECOMP_BC1_ASTC=0: RGBA8 as before.
static bool bc1_astc(void) {
    static int ok = -1;
    if (ok < 0) {
        const char *e = getenv("LARECOMP_BC1_ASTC");
        ok = (!e || atoi(e)) && astc_4x4_supported();
        if (ok) LOG("[vk] BC1 textures as ASTC 4x4\n");
    }
    return ok;
}

// BC3 / BC4 UNORM / BC5 UNORM -> ASTC 4x4 on Mali when ASTC 4x4 is supported (LARECOMP_BCN_ASTC=0: RGBA8/R8/RG8).
static bool bcn_astc(void) {
    static int ok = -1;
    if (ok < 0) {
        const char *e = getenv("LARECOMP_BCN_ASTC");
        bool on = e ? atoi(e) != 0 : g_vk.props.vendorID == 0x13B5;
        ok = on && astc_4x4_supported();
        if (ok) LOG("[vk] BC3/BC4/BC5 textures as ASTC 4x4\n");
    }
    return ok;
}

// The format a BC texture is decoded into without BC; *bpp: its bytes per texel (0: ASTC 4x4 blocks - bc1_astc.c)
static VkFormat bc_target(VkFormat bc, uint32_t *bpp) {
    switch (bc) {
    case VK_FORMAT_BC1_RGB_UNORM_BLOCK: case VK_FORMAT_BC1_RGBA_UNORM_BLOCK:
        if (bc1_astc()) { *bpp = 0; return VK_FORMAT_ASTC_4x4_UNORM_BLOCK; }
        *bpp = 4; return VK_FORMAT_R8G8B8A8_UNORM;
    case VK_FORMAT_BC1_RGB_SRGB_BLOCK: case VK_FORMAT_BC1_RGBA_SRGB_BLOCK:
        if (bc1_astc()) { *bpp = 0; return VK_FORMAT_ASTC_4x4_SRGB_BLOCK; }
        *bpp = 4; return VK_FORMAT_R8G8B8A8_SRGB;
    case VK_FORMAT_BC3_UNORM_BLOCK:
        if (bcn_astc()) { *bpp = 0; return VK_FORMAT_ASTC_4x4_UNORM_BLOCK; }
        *bpp = 4; return VK_FORMAT_R8G8B8A8_UNORM;
    case VK_FORMAT_BC3_SRGB_BLOCK:
        if (bcn_astc()) { *bpp = 0; return VK_FORMAT_ASTC_4x4_SRGB_BLOCK; }
        *bpp = 4; return VK_FORMAT_R8G8B8A8_SRGB;
    case VK_FORMAT_BC4_UNORM_BLOCK:
        if (bcn_astc()) { *bpp = 0; return VK_FORMAT_ASTC_4x4_UNORM_BLOCK; }
        *bpp = 1; return VK_FORMAT_R8_UNORM;
    case VK_FORMAT_BC4_SNORM_BLOCK: *bpp = 1; return VK_FORMAT_R8_SNORM;
    case VK_FORMAT_BC5_UNORM_BLOCK:
        if (bcn_astc()) { *bpp = 0; return VK_FORMAT_ASTC_4x4_UNORM_BLOCK; }
        *bpp = 2; return VK_FORMAT_R8G8_UNORM;
    case VK_FORMAT_BC5_SNORM_BLOCK: *bpp = 2; return VK_FORMAT_R8G8_SNORM;
    case VK_FORMAT_BC6H_UFLOAT_BLOCK: case VK_FORMAT_BC6H_SFLOAT_BLOCK: *bpp = 8; return VK_FORMAT_R16G16B16A16_SFLOAT;
    case VK_FORMAT_BC2_SRGB_BLOCK:
    case VK_FORMAT_BC7_SRGB_BLOCK: *bpp = 4; return VK_FORMAT_R8G8B8A8_SRGB;
    default: *bpp = 4; return VK_FORMAT_R8G8B8A8_UNORM;
    }
}

static void bc_to_astc_dispatch(VkFormat bc, const uint8_t *blocks, uint8_t *out, uint64_t n) {
    switch (bc) {
    case VK_FORMAT_BC3_UNORM_BLOCK:
    case VK_FORMAT_BC3_SRGB_BLOCK: bc3_to_astc(blocks, out, n); break;
    case VK_FORMAT_BC4_UNORM_BLOCK: bc4_to_astc(blocks, out, n); break;
    case VK_FORMAT_BC5_UNORM_BLOCK: bc5_to_astc(blocks, out, n); break;
    default: bc1_to_astc(blocks, out, n); break;
    }
}

static bool is_bc(VkFormat f) { return f >= VK_FORMAT_BC1_RGB_UNORM_BLOCK && f <= VK_FORMAT_BC7_SRGB_BLOCK; }

// wb x hb blocks (bsize bytes each, rows of blocks) -> texels, rows of wb * 4 texels of bpp bytes
static void bc_decode_rows(VkFormat bc, const uint8_t *blocks, uint32_t wb, uint32_t hb, uint32_t bsize, uint8_t *out, uint32_t bpp);
// ---- BC decode in four parts at once (GPUs without BC: Mali, and the tests' LARECOMP_NO_BC): rows of blocks split
// between three helper threads and the caller (the render thread), each writing its own rows of the output. The decode
// ran on the render thread alone - on the Great Sky Island in the Mali simulation ~490 ms of its every 2 s went to the
// texture uploads, most of it this (2026-11-21). Under BC_PAR_MIN blocks: in one piece. LARECOMP_BC_THREADS=0: one
// piece always.
enum { BC_PARTS = 4, BC_PAR_MIN = 1024 };
static struct {
    pthread_t th;
    sem_t go;
    VkFormat bc;
    const uint8_t *blocks;
    uint32_t wb, hb, bsize, bpp;
    uint8_t *out;
} bc_job[BC_PARTS - 1];
static sem_t bc_done;
static pthread_once_t bc_once = PTHREAD_ONCE_INIT;
static bool bc_parallel;

static void bc_wait(sem_t *sem) {
    while (sem_wait(sem) == -1 && errno == EINTR) {}
}

static void *bc_worker(void *arg) {
    int i = (int)(intptr_t)arg;
    vk_fp_thread("vk-bcdec");
#ifdef __ANDROID__
    plat_thread_unpin();
#endif
    for (;;) {
        bc_wait(&bc_job[i].go);
        if (!bc_job[i].blocks) break;  // (stop the workers if initialization only partly succeeds)
        if (bc_job[i].bpp) bc_decode_rows(bc_job[i].bc, bc_job[i].blocks, bc_job[i].wb, bc_job[i].hb, bc_job[i].bsize, bc_job[i].out, bc_job[i].bpp);
        else bc_to_astc_dispatch(bc_job[i].bc, bc_job[i].blocks, bc_job[i].out, (uint64_t)bc_job[i].wb * bc_job[i].hb);
        sem_post(&bc_done);
    }
    return NULL;
}

static void bc_init(void) {
    if (!env_flag("LARECOMP_BC_THREADS", true) || sem_init(&bc_done, 0, 0)) return;
    int started = 0;
    for (; started < BC_PARTS - 1; started++) {
        if (sem_init(&bc_job[started].go, 0, 0)) break;
        if (pthread_create(&bc_job[started].th, NULL, bc_worker, (void *)(intptr_t)started)) {
            sem_destroy(&bc_job[started].go);
            break;
        }
    }
    if (started != BC_PARTS - 1) {
        for (int i = 0; i < started; i++) {
            sem_post(&bc_job[i].go);
            pthread_join(bc_job[i].th, NULL);
            sem_destroy(&bc_job[i].go);
        }
        sem_destroy(&bc_done);
        return;
    }
    for (int i = 0; i < started; i++) {
        pthread_detach(bc_job[i].th);
        pthread_setname_np(bc_job[i].th, "bc decode");
    }
    bc_parallel = true;
    LOG("[vk] BC decode: three workers plus the render thread\n");
}

// wb x hb blocks -> the decoded output (bpp bytes a texel; 0: BC1 -> ASTC 4x4 blocks, 16 bytes each), split by rows
static void bc_decode_par(VkFormat bc, const uint8_t *blocks, uint32_t wb, uint32_t hb, uint32_t bsize, uint8_t *out, uint32_t bpp) {
    bool large = (uint64_t)wb * hb >= BC_PAR_MIN && hb >= BC_PARTS;
    if (large) pthread_once(&bc_once, bc_init);
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;  // (the helpers serve one caller at a time; another: alone)
    uint64_t row_out = bpp ? (uint64_t)wb * 4 * bpp * 4 : (uint64_t)wb * 16;  // (one row of blocks, decoded)
    if (!large || !bc_parallel || pthread_mutex_trylock(&mu)) {
        if (bpp) bc_decode_rows(bc, blocks, wb, hb, bsize, out, bpp);
        else bc_to_astc_dispatch(bc, blocks, out, (uint64_t)wb * hb);
        return;
    }
    uint32_t part = hb / BC_PARTS;
    for (int i = 0; i < BC_PARTS - 1; i++) {
        uint32_t y0 = part * (uint32_t)(i + 1), n = i == BC_PARTS - 2 ? hb - y0 : part;
        bc_job[i].bc = bc, bc_job[i].wb = wb, bc_job[i].hb = n, bc_job[i].bsize = bsize, bc_job[i].bpp = bpp;
        bc_job[i].blocks = blocks + (uint64_t)y0 * wb * bsize;
        bc_job[i].out = out + (uint64_t)y0 * row_out;
        sem_post(&bc_job[i].go);
    }
    if (bpp) bc_decode_rows(bc, blocks, wb, part, bsize, out, bpp);
    else bc_to_astc_dispatch(bc, blocks, out, (uint64_t)wb * part);
    for (int i = 0; i < BC_PARTS - 1; i++) bc_wait(&bc_done);
    pthread_mutex_unlock(&mu);
}

static void bc_decode_rows(VkFormat bc, const uint8_t *blocks, uint32_t wb, uint32_t hb, uint32_t bsize, uint8_t *out, uint32_t bpp) {
    int pitch = (int)(wb * 4 * bpp);
    for (uint32_t y = 0; y < hb; y++)
        for (uint32_t x = 0; x < wb; x++) {
            const uint8_t *b = blocks + ((uint64_t)y * wb + x) * bsize;
            uint8_t *o = out + (uint64_t)y * 4 * (uint64_t)pitch + (uint64_t)x * 4 * bpp;
            switch (bc) {
            case VK_FORMAT_BC1_RGB_UNORM_BLOCK: case VK_FORMAT_BC1_RGB_SRGB_BLOCK:
            case VK_FORMAT_BC1_RGBA_UNORM_BLOCK: case VK_FORMAT_BC1_RGBA_SRGB_BLOCK: bcdec_bc1(b, o, pitch); break;
            case VK_FORMAT_BC2_UNORM_BLOCK: case VK_FORMAT_BC2_SRGB_BLOCK: bcdec_bc2(b, o, pitch); break;
            case VK_FORMAT_BC3_UNORM_BLOCK: case VK_FORMAT_BC3_SRGB_BLOCK: bcdec_bc3(b, o, pitch); break;
            case VK_FORMAT_BC4_UNORM_BLOCK: bcdec_bc4(b, o, pitch, 0); break;
            case VK_FORMAT_BC4_SNORM_BLOCK: bcdec_bc4(b, o, pitch, 1); break;
            case VK_FORMAT_BC5_UNORM_BLOCK: bcdec_bc5(b, o, pitch, 0); break;
            case VK_FORMAT_BC5_SNORM_BLOCK: bcdec_bc5(b, o, pitch, 1); break;
            case VK_FORMAT_BC6H_UFLOAT_BLOCK: case VK_FORMAT_BC6H_SFLOAT_BLOCK: {  // (RGB halves -> RGBA, alpha 1)
                uint16_t rgb[16 * 3];
                bcdec_bc6h_half(b, rgb, 4 * 3, bc == VK_FORMAT_BC6H_SFLOAT_BLOCK);
                for (int py = 0; py < 4; py++) {
                    uint16_t *d = (uint16_t *)(o + (uint64_t)py * (uint64_t)pitch);
                    for (int px = 0; px < 4; px++) {
                        d[px * 4 + 0] = rgb[(py * 4 + px) * 3 + 0];
                        d[px * 4 + 1] = rgb[(py * 4 + px) * 3 + 1];
                        d[px * 4 + 2] = rgb[(py * 4 + px) * 3 + 2];
                        d[px * 4 + 3] = 0x3C00;
                    }
                }
                break;
            }
            default: bcdec_bc7(b, o, pitch); break;
            }
        }
}
#endif

// ================================================================== output resolution / per-frame clears
// Render targets are allocated at one of two scales (runtime/nvn/output_scale.c sets both every presented frame;
// the rules come from SavageWindRecomp, which scales BOTW 1.8.2 the same way):
//   RS_OUT    the game's final image (1920x1080, its halves) and the display images: the screen's resolution, so the
//             HUD and menus are drawn sharp
//   RS_SCENE  the 3D scene's targets (1600x900 docked, the game's dynamic sizes down to 1280x720, their fractions):
//             the internal resolution (Video > Internal resolution)
static float g_rs[3][2] = {{1, 1}, {1, 1}, {1, 1}};
void renderer_get_scale(float *sx, float *sy) { *sx = g_rs[RS_OUT][0]; *sy = g_rs[RS_OUT][1]; }
void renderer_set_scale(float sx, float sy) { g_rs[RS_OUT][0] = sx; g_rs[RS_OUT][1] = sy; }
void renderer_get_scene_scale(float *sx, float *sy) { *sx = g_rs[RS_SCENE][0]; *sy = g_rs[RS_SCENE][1]; }
void renderer_set_scene_scale(float sx, float sy) { g_rs[RS_SCENE][0] = sx; g_rs[RS_SCENE][1] = sy; }
uint64_t renderer_present_count(void);
static bool rs_stale(const TexBackend *b) {
    return b->rs_group && (b->sx != g_rs[b->rs_group][0] || b->sy != g_rs[b->rs_group][1]);
}

// Which scale a texture takes (RS_*): the game's screen-sized targets are 16:9 2D images or 2D arrays (BOTW renders
// some half-size passes into layers of 800x450x2 arrays) with the compressible flag (render targets) or the display
// flag. Everything else keeps its guest size: shadow maps, LUTs, cubemaps, the small odd-sized steps of the bloom and
// exposure chains (sampled with normalized coordinates, they work at any size). LARECOMP_NO_SCALE=1: none scaled.
static uint8_t tex_scale_group(const NvnTexture *t) {
    static int on = -1;
    if (on < 0) on = getenv("LARECOMP_NO_SCALE") == NULL;
    if (!on) return RS_NONE;
    // (TOTK 1.4.3 makes its final 1920x1080 images - the composition, fmt 0x3f, and its copy, 0x25 - without the
    // render-target flag: left unscaled, a free aspect's wide view landed in the middle 16:9 part of the screen)
    extern int g_game_version;
    bool totk_out = g_game_version == 143 && t->target == 1 && t->samples <= 1 && !(t->flags & 9) && t->width == 1920 &&
                    t->height == 1080 && (t->format == 0x3f || t->format == 0x25);
    if (totk_out) return RS_OUT;
    if ((t->target != 1 && t->target != 4) || t->samples > 1 || !(t->flags & 9) || t->width < 32 || t->height < 16) return RS_NONE;
    float a = (float)t->width / (float)t->height;
    if (a < 1.74f || a > 1.81f) return RS_NONE;
    if (t->flags & 1) return RS_OUT;  // NVN_TEXTURE_FLAGS_DISPLAY: the images the game presents
    for (int k = 0; k < 4; k++)       // the final image's 1920x1080 and its halves (rounded either way)
        if ((t->width == 1920u >> k || t->width == (1920u + (1u << k) - 1) >> k) &&
            (t->height == 1080u >> k || t->height == (1080u + (1u << k) - 1) >> k))
            return RS_OUT;
    return RS_SCENE;
}

bool renderer_texture_first_write(NvnTexture *t) {
    TexBackend *b = t ? (TexBackend *)t->backend : NULL;
    uint64_t total_frames = renderer_present_count();
    if (!b || !b->presented || (b->sx == b->sy) || b->touched_frame == total_frames + 1) return false;
    b->touched_frame = total_frames + 1;
    return true;
}

static uint32_t g_level_gen = 1;
void vk_level_change_check(void) {
    extern const char *game_level_name(void);
    static char last[64];
    const char *lv = game_level_name();
    if (strncmp(lv, last, sizeof last - 1) != 0) {
        strlcpy(last, lv, sizeof last);
        if (!strncmp(lv, "TelephoneBox", 12) || getenv("LARECOMP_CLEAR_ALL_LEVELS")) g_level_gen++;
    }
}

// (Link's Awakening cleared its scaled scene targets at their first use in each frame. BOTW keeps data in them from
// frame to frame, as on the Switch, where nothing clears them: opt-in, LARECOMP_FRAME_CLEAR=1.)
bool renderer_texture_frame_fresh(NvnTexture *t) {
    static int on = -1;
    if (on < 0) on = getenv("LARECOMP_FRAME_CLEAR") != NULL;
    TexBackend *b = t ? (TexBackend *)t->backend : NULL;
    uint64_t total_frames = renderer_present_count();
    if (!on || !b || !b->scalable || b->frame_cleared == total_frames + 1) return false;
    b->frame_cleared = total_frames + 1;
    return true;
}

bool renderer_texture_level_fresh(NvnTexture *t) {
    TexBackend *b = t ? (TexBackend *)t->backend : NULL;
    static int keep = -1;
    if (keep < 0) keep = getenv("LARECOMP_KEEP_TARGETS") != NULL;
    if (!b || keep || b->level_gen == g_level_gen) return false;
    if (!b->scalable) { b->level_gen = g_level_gen; return false; }
    bool fresh = b->level_gen != 0;
    b->level_gen = g_level_gen;
    return fresh;
}

void renderer_texture_mark_presented(NvnTexture *t) {
    TexBackend *b = t ? (TexBackend *)t->backend : NULL;
    if (b) b->presented = true;
}

bool renderer_texture_presented(NvnTexture *t) {
    TexBackend *b = t ? (TexBackend *)t->backend : NULL;
    return b && b->presented;
}

void renderer_texture_scale(NvnTexture *t, float *sx, float *sy) {
    TexBackend *b = t ? (TexBackend *)t->backend : NULL;
    if (b && b->scalable) { *sx = b->sx; *sy = b->sy; }
    else { *sx = 1; *sy = 1; }
}

// ================================================================== images
void vk_image_init_layout(VkCommandBuffer cb, VkImage img, VkImageAspectFlags aspect) {
    VkImageMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                               .srcStageMask = VK_PIPELINE_STAGE_2_NONE, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                               .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                               .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL, .image = img,
                               .subresourceRange = {aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS},
                               .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b};
    vkCmdPipelineBarrier2(cb, &di);
}

// Images destroyed by the guest are kept until the submissions that may use them have completed.
typedef struct { VkImage img; VmaAllocation mem; VkImageView view; uint64_t seq; } Dead;
static Dead *dead;
static int ndead, cap_dead;
static void views_forget(TexBackend *b);
#ifdef __ANDROID__
// (the render thread (vulkan/async.c) collects and defers too, the game thread meanwhile: the list grew under a
// collection - a crash in free() after a level change)
static pthread_mutex_t dead_lock = PTHREAD_MUTEX_INITIALIZER;
#define DEAD_LOCK() pthread_mutex_lock(&dead_lock)
#define DEAD_UNLOCK() pthread_mutex_unlock(&dead_lock)
#else
#define DEAD_LOCK() ((void)0)
#define DEAD_UNLOCK() ((void)0)
#endif

void vk_collect_dead(void) {
    uint64_t done = vk_completed_seq();
    DEAD_LOCK();
    int k = 0;
    for (int i = 0; i < ndead; i++) {
        if (dead[i].seq > done) { dead[k++] = dead[i]; continue; }
        if (dead[i].view) vk_rp_forget_view(dead[i].view), vkDestroyImageView(g_vk.dev, dead[i].view, NULL);
        else vmaDestroyImage(g_vk.vma, dead[i].img, dead[i].mem);
    }
    ndead = k;
    DEAD_UNLOCK();
    vk_rp_collect(done);
}

#ifdef __ANDROID__
// Turnip compresses a mutable-format image (UBWC) only when it lists its view formats: render targets list their own
// format and its sRGB / UNORM twin, and views in any other format fall back to the image's own (vk_view_format). From
// LASRecomp-Android-Plus (MIT): 8% less GPU at 1x on its S20 FE. Core from Vulkan 1.2 (an older device: none).
// LARECOMP_VK_FMTLIST=0: off.
static VkFormat srgb_twin(VkFormat f) {  // (VK_FORMAT_UNDEFINED: none)
    static const VkFormat P[][2] = {{VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB},
                                    {VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_SRGB},
                                    {VK_FORMAT_A8B8G8R8_UNORM_PACK32, VK_FORMAT_A8B8G8R8_SRGB_PACK32},
                                    {VK_FORMAT_R8_UNORM, VK_FORMAT_R8_SRGB}, {VK_FORMAT_R8G8_UNORM, VK_FORMAT_R8G8_SRGB}};
    for (size_t i = 0; i < sizeof P / sizeof *P; i++) {
        if (P[i][0] == f) return P[i][1];
        if (P[i][1] == f) return P[i][0];
    }
    return VK_FORMAT_UNDEFINED;
}
static bool vk_fmt_list(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("LARECOMP_VK_FMTLIST");
        on = g_vk.api >= VK_API_VERSION_1_2 && (e ? atoi(e) != 0 : 1);
    }
    return on;
}
#endif

// The format a view of t asks for (vf), as the image can give it: fallback images keep their own; (Android) a
// format-listed one only its own or its twin (else its own, logged). Both vk_view and exec.c's pass formats use it.
VkFormat vk_view_format(NvnTexture *t, VkFormat vf) {
    TexBackend *b = t->backend;
    if (!b || vk_format(t->format) != b->format) return b ? b->format : vf;
#ifdef __ANDROID__
    if (b->fmt_listed && vf != b->format && vf != b->fmt_twin) {
        static int nlog;
        if (nlog++ < 20)
            LOG("[vk] texture %ux%u fmt %#x (vk %d) viewed as vk %d outside its format list: its own format instead\n",
                t->width, t->height, t->format, b->format, vf);
        return b->format;
    }
#endif
    return vf;
}

static uint8_t tex_compute_skip(const NvnTexture *t, VkImageType type, uint8_t rs_group, uint32_t tw, uint32_t th,
                                uint32_t levels, uint32_t samples) {
    // Low RAM (exec.c vk_low_ram, or LARECOMP_HALF_TEXTURES=1 / 0): a mipmapped texture the game only samples starts
    // at its second level - a quarter of the memory. A 4 GB tablet ran out of memory loading the world with 330 MB
    // of textures on the GPU (Galaxy Tab A9+, 2026-11-08). Not render targets, linear or small ones.
    static int half = -1;
    if (half < 0) {
        extern bool vk_low_ram(void);
        const char *e = getenv("LARECOMP_HALF_TEXTURES");
        half = e ? atoi(e) != 0 : vk_low_ram();
        if (half) LOG("[vk] textures from their second level (half size): low RAM\n");
    }
    bool depthfmt = renderer_format_is_depth(t->format);
    // Only block-compressed ones (BC / ASTC: colours, materials, most of the memory): an uncompressed one may be data
    // a shader reads texel by texel - the terrain's heights (R16, 1024x1024x8) at half size left the ground around
    // Link missing (Galaxy Tab A9+, 2026-11-13).
    bool compressed = t->layout.fmt && t->layout.fmt->bw > 1;
    if (half && compressed && !depthfmt && rs_group == RS_NONE && !(t->flags & (8 | 0x50)) && type == VK_IMAGE_TYPE_2D &&
        samples == 1 && levels >= 2 && t->layout.levels >= 2 && tw >= 128 && th >= 128)
        return 1;
    return 0;
}

static void create_image(NvnTexture *t, TexBackend *b) {
    VkFmt mf = fmt_of(t->format);
    b->scalable = b->rs_group != RS_NONE;
    b->sx = g_rs[b->rs_group][0];
    b->sy = g_rs[b->rs_group][1];
    uint32_t tw = t->width ? t->width : 1, th = t->height ? t->height : 1;
    if (b->scalable) {
        tw = (uint32_t)lroundf(tw * b->sx); th = (uint32_t)lroundf(th * b->sy);
        if (tw < 1) tw = 1;
        if (th < 1) th = 1;
    }
    VkImageType type = VK_IMAGE_TYPE_2D;
    uint32_t layers = 1, depth = 1;
    switch (t->target) {
    case 0: type = VK_IMAGE_TYPE_1D; th = 1; break;
    case 2: type = VK_IMAGE_TYPE_3D; depth = t->depth ? t->depth : 1; break;
    case 3: type = VK_IMAGE_TYPE_1D; layers = t->height ? t->height : 1; th = 1; break;
    case 4: case 6: layers = t->depth ? t->depth : 1; break;
    case 8: layers = 6; break;
    case 9: layers = t->depth ? t->depth : 6; break;
    default: break;
    }
    uint32_t levels = t->levels ? t->levels : 1;
    {   // never more levels than the size allows (scaled targets, odd guest values)
        uint32_t m = 1, sz = tw > th ? tw : th;
        if (depth > sz) sz = depth;
        while (sz > 1) { sz >>= 1; m++; }
        if (levels > m) levels = m;
    }
    uint32_t samples = t->samples > 1 ? t->samples : 1;
    if (samples > 1) levels = 1;
    VkFormat vf = mf.vf;
    // A screen-sized D16 as 32-bit float. TOTK classifies its lighting tiles with an EQUAL test of a depth one pass
    // writes as gl_FragDepth = material id against quads the lighting passes rasterise at that z (kuraeow/ultratears) -
    // in a 16-bit UNORM buffer the two conversions may round apart on a non-Maxwell GPU: tiles the light skipped, black
    // squares on the Great Sky Island's grass that followed Link, the grass near him unlit (2026-10-31, the user's
    // recordings and a frame dump: every G-buffer layer right, the squares from the deferred lighting on; the same bug
    // as Eden's Issue-Reports #492). A float buffer stores both exactly. Only the screen-sized (16:9) ones: with every
    // D16 as float a shadow that walked with Link appeared - the 424x424 D16 shadow map around him, whose depth
    // compares Vulkan clamps to [0,1] only for UNORM formats (what lies past its range came out shadowed).
    // LARECOMP_VK_D16_AS_D32=0: none; =2: every D16.
    if (t->format == 0x32) {
        static int f32 = -1;
        if (f32 < 0) f32 = !getenv("LARECOMP_VK_D16_AS_D32") ? 1 : atoi(getenv("LARECOMP_VK_D16_AS_D32"));
        float a = (float)t->width / (float)(t->height ? t->height : 1);  // (its 1600x896 / 800x448; the maps: 400x400, 424x424)
        if (f32 > 1 || (f32 && (b->rs_group != RS_NONE || (a > 1.74f && a < 1.81f)))) vf = VK_FORMAT_D32_SFLOAT;
    }
    VkFormatFeatureFlags need = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    b->astc_bw = b->astc_bh = 0;
#ifdef __ANDROID__
    b->bc_vf = VK_FORMAT_UNDEFINED;
    static int no_bc = -1, no_astc;  // LARECOMP_NO_BC=1 / LARECOMP_NO_ASTC=1 (tests): as a GPU without BC / ASTC -
    if (no_bc < 0) {                 // the CPU decode on an Adreno
        no_bc = getenv("LARECOMP_NO_BC") != NULL;
        no_astc = getenv("LARECOMP_NO_ASTC") != NULL;
    }
    if (!format_supports(vf, need) || (no_bc && is_bc(vf)) ||
        (no_astc && vf >= VK_FORMAT_ASTC_4x4_UNORM_BLOCK && vf <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK)) {
#else
    if (!format_supports(vf, need)) {
#endif
        bool astc = vf >= VK_FORMAT_ASTC_4x4_UNORM_BLOCK && vf <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK;
        const FormatInfo *fi = t->layout.fmt;
#ifdef __ANDROID__
        uint32_t bpp;
        if (is_bc(vf) && fi && (fi->bpb == 8 || fi->bpb == 16) && fi->bw == 4 && fi->bh == 4 &&
            format_supports(bc_target(vf, &bpp), need)) {
            static bool told;
            if (!told) { told = true; LOG("[vk] no BC textures on this GPU: decoded on the CPU at upload\n"); }
            b->bc_vf = vf;
            vf = bc_target(vf, &bpp);
        } else
#endif
        if (astc && fi && fi->bpb == 16) {  // desktop GPUs: decoded on the CPU into an RGBA8 image of the same colour space
            b->astc_bw = fi->bw;
            b->astc_bh = fi->bh;
            b->astc_srgb = t->format >= 0x87;
            vf = b->astc_srgb ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM;
        } else {
            static int nlog;
            if (nlog++ < 20) LOG("[vk] format %d (nvn %#x) not supported: RGBA8 instead\n", vf, t->format);
            vf = VK_FORMAT_R8G8B8A8_UNORM;
        }
    }
    bool depthfmt = renderer_format_is_depth(t->format);
    VkImageUsageFlags usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (depthfmt) usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    else if (format_supports(vf, VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) {
        usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        static int ia_usage = -1;
        if (ia_usage < 0) ia_usage = getenv("LARECOMP_VK_NO_IA_USAGE") == NULL && vk_roaa_on();
        if (ia_usage) usage |= VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT;
    }
    VkImageCreateFlags flags = 0;
    static int no_mut = -1, no_mut_all = -1;  // (LARECOMP_VK_NO_MUTABLE=1, a measurement: render targets without it - Turnip's UBWC)
    if (no_mut < 0) {
        // (and by default on the Mali-G925: its render targets made mutable lost AFBC, the driver's framebuffer
        // compression - a Find X8 went 23 -> 29.9 fps in android/autotest.sh with them not mutable, the same image;
        // views in another format then take the target's own one, vk_view_format. LARECOMP_VK_NO_MUTABLE=0: mutable)
        const char *e = getenv("LARECOMP_VK_NO_MUTABLE");
        no_mut = e ? atoi(e) != 0 : g_vk.props.vendorID == 0x13B5 && strstr(g_vk.props.deviceName, "G925") != NULL;
        const char *ea = getenv("LARECOMP_VK_NO_MUTABLE_ALL_RT");
        no_mut_all = ea ? atoi(ea) : 0;  // 0: keep MUTABLE+fmtlist on non-0x8 (preserves UNORM->SRGB twin views); 1/2: opt-in A/B
    }
    bool rt_nomut = no_mut && ((t->flags & 8) || (no_mut_all > 0 && b->rs_group != RS_NONE) ||
                               (no_mut_all > 1 && (usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)));
    if (!depthfmt && !rt_nomut)
        flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;  // format views (NVN texture views, raw sRGB views)
    if (type == VK_IMAGE_TYPE_2D && layers >= 6 && tw == th && samples == 1) flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    if (type == VK_IMAGE_TYPE_3D && (usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT))
        flags |= VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT;  // (its slices rendered to through 2D views: vk_view)
    b->skip = tex_compute_skip(t, type, b->rs_group, tw, th, levels, samples);
    if (b->skip) { tw >>= 1; th >>= 1; levels--; }
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .flags = flags, .imageType = type, .format = vf,
                            .extent = {tw, th, depth}, .mipLevels = levels, .arrayLayers = layers,
                            .samples = (VkSampleCountFlagBits)samples, .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = usage,
                            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
#ifdef __ANDROID__
    VkFormat fl_fmts[2] = {vf, srgb_twin(vf)};
    VkImageFormatListCreateInfo fl = {.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO,
                                      .viewFormatCount = fl_fmts[1] ? 2 : 1, .pViewFormats = fl_fmts};
    b->fmt_listed = false;
    if (vk_fmt_list() && !depthfmt && (usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) {  // (render targets: UBWC)
        if (!(flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT)) fl.viewFormatCount = 1, fl_fmts[1] = VK_FORMAT_UNDEFINED;
        ci.pNext = &fl;
        b->fmt_listed = true;
        b->fmt_twin = fl_fmts[1];  // (not mutable: none - another format's view falls back to its own, vk_view_format)
    }
#endif
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VkResult r = vmaCreateImage(g_vk.vma, &ci, &ai, &b->image, &b->mem, NULL);
    if (r != VK_SUCCESS) {
        LOG("[vk] image creation failed (%d): nvn fmt %#x %ux%ux%u target %u\n", r, t->format, t->width, t->height, t->depth, t->target);
        ci.format = vf = VK_FORMAT_R8G8B8A8_UNORM;
        ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                   VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        ci.flags &= ~VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
#ifdef __ANDROID__
        ci.pNext = NULL;
        b->fmt_listed = false;
#endif
        VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &b->image, &b->mem, NULL));
        depthfmt = false;
    }
    b->format = vf;
#ifdef __ANDROID__
    if (g_vk.img_comp_ctrl && ((t->flags & 8) || b->rs_group != RS_NONE || depthfmt)) {
        static int log_afbc = -1, nlog;
        static PFN_vkGetImageSubresourceLayout2EXT get_layout2;
        if (log_afbc < 0) {
            log_afbc = getenv("LARECOMP_LOG_AFBC") && atoi(getenv("LARECOMP_LOG_AFBC")) != 0;
            if (log_afbc) get_layout2 = (PFN_vkGetImageSubresourceLayout2EXT)vkGetDeviceProcAddr(g_vk.dev, "vkGetImageSubresourceLayout2EXT");
        }
        if (log_afbc && get_layout2 && nlog++ < 120) {
            VkImageCompressionPropertiesEXT cp = {.sType = VK_STRUCTURE_TYPE_IMAGE_COMPRESSION_PROPERTIES_EXT};
            VkSubresourceLayout2KHR sl = {.sType = VK_STRUCTURE_TYPE_SUBRESOURCE_LAYOUT_2_EXT, .pNext = &cp};
            VkImageSubresource2KHR is = {
                .sType = VK_STRUCTURE_TYPE_IMAGE_SUBRESOURCE_2_EXT,
                .imageSubresource = {.aspectMask = depthfmt ? aspect_of(t->format) : VK_IMAGE_ASPECT_COLOR_BIT, .mipLevel = 0, .arrayLayer = 0},
            };
            get_layout2(g_vk.dev, b->image, &is, &sl);
            LOG("[afbc] %ux%ux%u fmt %#x->%d flags %#x rs %u mut %d: compFlags %#x fixed %#x size %llu\n", tw, th, layers,
                t->format, vf, t->flags, b->rs_group, !!(ci.flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT),
                cp.imageCompressionFlags, cp.imageCompressionFixedRateFlags, (unsigned long long)sl.subresourceLayout.size);
        }
    }
#endif
    if (t->format == 0x32) {  // LARECOMP_LOG_D16=1: the D16 targets as made - which became float, at what scale
        static int nlog, on = -1;
        if (on < 0) on = getenv("LARECOMP_LOG_D16") != NULL;
        if (on && nlog++ < 200)
            LOG("[vk] D16 %p %ux%ux%u flags %#x group %u -> vk %d %ux%u\n", (void *)t, t->width, t->height, layers, t->flags,
                b->rs_group, vf, tw, th);
    }
    b->width = tw; b->height = th; b->depth = depth; b->layers = layers; b->levels = levels; b->samples = samples;
    __atomic_fetch_add(&b->view_gen, 1, __ATOMIC_RELEASE);
    if (t->format != 0x34) b->is_revz = false;  // fresh / recreated image holds zeroed non-revz data
    b->aspect = depthfmt ? aspect_of(t->format) : VK_IMAGE_ASPECT_COLOR_BIT;
    b->base_type = type == VK_IMAGE_TYPE_1D ? (layers > 1 ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : VK_IMAGE_VIEW_TYPE_1D)
                 : type == VK_IMAGE_TYPE_3D ? VK_IMAGE_VIEW_TYPE_3D
                 : t->target == 8 ? VK_IMAGE_VIEW_TYPE_CUBE : t->target == 9 ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY
                 : layers > 1 || t->target == 4 || t->target == 6 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
    vk_image_init_layout(vk_upload_cmd(), b->image, b->aspect);
    if (b->scalable && !depthfmt) {  // (made again at a new scale: no stale memory in what frames keep)
        VkClearColorValue zero = {{0}};
        VkImageSubresourceRange rg = {VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
        vkCmdClearColorImage(vk_upload_cmd(), b->image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &rg);
    }
    if (depthfmt) {
        // New depth / stencil images start zeroed (as fresh memory reads on Apple GPUs). The game builds its depth
        // pyramid with depth-only copies, so the stencil of those images was never written: whatever the memory
        // held, different per image and per run, then failed or passed the depth-of-field passes' stencil test in
        // patches (flicker that came and went between runs, every other frame, below 1x internal resolution).
        VkCommandBuffer cb = vk_upload_cmd();
        VkClearDepthStencilValue zero = {0.0f, 0};
        VkImageSubresourceRange rg = {b->aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
        vkCmdClearDepthStencilImage(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &rg);
    }
    if (depthfmt || (ci.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) {
        // Render-target-capable color images start zeroed too: BOTW draws its UI layers over what the target held
        // without clearing it (on the Switch: the memory's old contents, zeros at first), and a new target's
        // VkImage held whatever memory the driver recycled - colored noise behind the save list (Turnip).
        VkCommandBuffer cb = vk_upload_cmd();
        if (!depthfmt) {
            VkClearColorValue zero = {{0}};
            VkImageSubresourceRange rg = {VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
            vkCmdClearColorImage(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &rg);
        }
        VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                               .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                               .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
        VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
        vkCmdPipelineBarrier2(cb, &di);
    }
}

static void defer(Dead d) {
    d.seq = vk_pending_seq();
    DEAD_LOCK();
    if (ndead == cap_dead) { cap_dead = cap_dead ? cap_dead * 2 : 256; dead = realloc(dead, cap_dead * sizeof *dead); }
    dead[ndead++] = d;
    DEAD_UNLOCK();
}

void vk_defer_image(VkImage img, VmaAllocation mem) { defer((Dead){.img = img, .mem = mem}); }
void vk_defer_view(VkImageView v) { defer((Dead){.view = v}); }

void vk_dl_note_upload(void *img, uint32_t w, uint32_t h, uint32_t lv);  // (exec.c: LARECOMP_VK_DEVLOST_TRACE)

static uint32_t level_w(const TexBackend *b, uint32_t lv) { uint32_t v = b->width >> lv; return v ? v : 1; }
static uint32_t level_h(const TexBackend *b, uint32_t lv) { uint32_t v = b->height >> lv; return v ? v : 1; }

#ifdef __ANDROID__
static void bc_shadow_destroy(TexBackend *b);

// wb x hb blocks of a BC texture the GPU lacks (bsize bytes each, rows of blocks) decoded into level lv of its image,
// starting at texel row y_tex (multiple of 4), at layer (3D: slice z); the decoded size. *decode_ns (when given): decode time.
static uint64_t bc_upload_blocks_y(VkCommandBuffer cb, TexBackend *b, const uint8_t *blocks, uint32_t wb, uint32_t hb,
                                   uint32_t y_tex, uint32_t bsize, uint32_t lv, uint32_t layer, uint32_t z, uint64_t *decode_ns) {
    uint32_t iw = level_w(b, lv), ih = level_h(b, lv);
    if (y_tex >= ih || !wb || !hb) return 0;
    uint32_t bpp;
    bc_target(b->bc_vf, &bpp);
    uint64_t out_size = bpp ? (uint64_t)wb * 4 * hb * 4 * bpp : (uint64_t)wb * hb * 16;
    VkSpan s = vk_transient(out_size, 16);
    uint64_t decode_start = decode_ns ? SDL_GetTicksNS() : 0;
    bc_decode_par(b->bc_vf, blocks, wb, hb, bsize, s.ptr, bpp);  // (bpp 0: BC1 -> ASTC 4x4)
    if (decode_ns) *decode_ns = SDL_GetTicksNS() - decode_start;
    uint32_t copy_h = hb * 4;
    if (y_tex + copy_h > ih) copy_h = ih - y_tex;
    VkBufferImageCopy rg = {.bufferOffset = s.off, .bufferRowLength = wb * 4, .bufferImageHeight = hb * 4,
                            .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, lv, layer, 1},
                            .imageOffset = {0, (int32_t)y_tex, (int32_t)z},
                            .imageExtent = {iw < wb * 4 ? iw : wb * 4, copy_h, 1}};
    vk_dl_note_upload((void *)b->image, rg.imageExtent.width, rg.imageExtent.height, lv);
    vkCmdCopyBufferToImage(cb, s.buf, b->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
    return out_size;
}

static uint64_t bc_upload_blocks(VkCommandBuffer cb, TexBackend *b, const uint8_t *blocks, uint32_t wb, uint32_t hb,
                                 uint32_t bsize, uint32_t lv, uint32_t layer, uint32_t z, uint64_t *decode_ns) {
    return bc_upload_blocks_y(cb, b, blocks, wb, hb, 0, bsize, lv, layer, z, decode_ns);
}
#endif

static void destroy_image(TexBackend *b) {
#ifdef __ANDROID__
    vk_present_deferred_on_destroy(b);
    vk_fg_on_tex_destroy(b);
    vk_exec_fg_on_tex_destroy(b);
    bc_shadow_destroy(b);
#endif
    b->strip_hashes_valid = false;
    views_forget(b);
    if (b->image || b->mem) defer((Dead){.img = b->image, .mem = b->mem});  // (never the same allocation twice)
    b->image = VK_NULL_HANDLE;
    b->mem = VK_NULL_HANDLE;
}

// Live game textures: an in-place reboot (vk_textures_reset) destroys them all.
static NvnTexture **g_live;
static int g_nlive, g_cap_live;

// ================================================================== retired sampled texture content cache
// Keeps immutable block-compressed sampled VkImages in VRAM across TexToGo finalize/re-init cycles
// so reloading the exact same asset skips vmaCreateImage + deswizzle + CPU BC->ASTC decode + upload.
enum { TEX_CACHE_MAX = 2048, TEX_CACHE_BUCKETS = 4096 };
typedef struct {
    uint64_t data_hash;
    uint64_t sample_hash;
    uint64_t total_bytes;
    uint32_t nvn_format;
    uint32_t width, height, depth, layers, levels;
    uint8_t target, skip, bh_log2, bd_log2;
} TexCacheKey;

typedef struct {
    TexCacheKey key;
    VkImage image;
    VmaAllocation mem;
    uint64_t alloc_bytes;
    VkFormat format, bc_vf, fmt_twin;
    VkImageViewType base_type;
    VkImageAspectFlags aspect;
    uint32_t width, height, depth, layers, levels, samples;
    uint8_t astc_bw, astc_bh, skip;
    bool astc_srgb, fmt_listed;
    int32_t lru_prev, lru_next, hnext;
    bool used;
} TexCacheEnt;

static TexCacheEnt tex_cache_pool[TEX_CACHE_MAX];
static int32_t tex_cache_buckets[TEX_CACHE_BUCKETS];
static int32_t tex_cache_free_head;
static int32_t tex_cache_lru_head = -1, tex_cache_lru_tail = -1;
static int tex_cache_count;
static uint64_t tex_cache_bytes;
static bool tex_cache_inited;
static bool g_in_textures_reset;
static uint64_t tc_stat_hits, tc_stat_misses, tc_stat_clones, tc_stat_evicts, tc_stat_saved_bytes, tc_stat_last_ns;

static bool tex_live_clone_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("LARECOMP_TEX_LIVE_CLONE");
        on = e ? atoi(e) != 0 : 1;
    }
    return on != 0;
}

static uint64_t tex_cache_cap_bytes(void) {
    static int64_t cap = -1;
    if (cap < 0) {
        extern bool vk_low_ram(void);
        const char *e = getenv("LARECOMP_TEX_CACHE_MB");
        if (e) {
            int mb = atoi(e);
            if (mb < 0) mb = 0;
            if (mb > 1024) mb = 1024;
            cap = (int64_t)mb << 20;
        } else {
#ifdef __ANDROID__
            cap = vk_low_ram() ? 0 : (int64_t)(256ull << 20);
#else
            cap = vk_low_ram() ? 0 : (int64_t)(256ull << 20);
#endif
        }
        LOG("[vk] texture content reuse cache: %llu MB (max %d entries)\n",
            (unsigned long long)(cap >> 20), TEX_CACHE_MAX);
    }
    return (uint64_t)cap;
}

static void tex_cache_init_once(void) {
    if (tex_cache_inited) return;
    tex_cache_inited = true;
    for (int i = 0; i < TEX_CACHE_BUCKETS; i++) tex_cache_buckets[i] = -1;
    for (int i = 0; i < TEX_CACHE_MAX; i++) {
        tex_cache_pool[i].lru_next = (i + 1 < TEX_CACHE_MAX) ? i + 1 : -1;
        tex_cache_pool[i].hnext = -1;
        tex_cache_pool[i].used = false;
    }
    tex_cache_free_head = 0;
}

static uint32_t tex_cache_hash(const TexCacheKey *k) {
    uint64_t h = k->data_hash ^ (k->sample_hash * 0x9E3779B97F4A7C15ull) ^
                 ((uint64_t)k->nvn_format * 0xC2B2AE3D27D4EB4Full) ^
                 (((uint64_t)k->width << 32) | k->height) ^
                 ((uint64_t)k->layers << 16) ^ ((uint64_t)k->levels << 8) ^ k->skip;
    return (uint32_t)((h ^ (h >> 32)) & (TEX_CACHE_BUCKETS - 1));
}

static bool tex_cache_key_eq(const TexCacheKey *a, const TexCacheKey *b) {
    return a->data_hash == b->data_hash && a->sample_hash == b->sample_hash &&
           a->total_bytes == b->total_bytes && a->nvn_format == b->nvn_format &&
           a->width == b->width && a->height == b->height && a->depth == b->depth &&
           a->layers == b->layers && a->levels == b->levels && a->target == b->target &&
           a->skip == b->skip && a->bh_log2 == b->bh_log2 && a->bd_log2 == b->bd_log2;
}

static TexCacheKey tex_cache_make_key(const NvnTexture *t, uint64_t total, uint64_t h, uint64_t sh, uint8_t skip) {
    TexCacheKey k = {
        .data_hash = h,
        .sample_hash = sh,
        .total_bytes = total,
        .nvn_format = t->format,
        .width = t->width,
        .height = t->height,
        .depth = t->depth,
        .layers = t->layout.layers,
        .levels = t->levels,
        .target = t->target,
        .skip = skip,
        .bh_log2 = t->layout.block_height_log2,
        .bd_log2 = t->layout.block_depth_log2,
    };
    return k;
}

static uint8_t tex_cache_skip_for(const NvnTexture *t) {
    uint32_t tw = t->width ? t->width : 1, th = t->height ? t->height : 1;
    VkImageType type = VK_IMAGE_TYPE_2D;
    uint32_t depth = 1;
    if (t->target == 0 || t->target == 3) { type = VK_IMAGE_TYPE_1D; th = 1; }
    else if (t->target == 2) { type = VK_IMAGE_TYPE_3D; depth = t->depth ? t->depth : 1; }
    uint32_t levels = t->levels ? t->levels : 1;
    uint32_t m = 1, sz = tw > th ? tw : th;
    if (depth > sz) sz = depth;
    while (sz > 1) { sz >>= 1; m++; }
    if (levels > m) levels = m;
    uint32_t samples = t->samples > 1 ? t->samples : 1;
    return tex_compute_skip(t, type, RS_NONE, tw, th, levels, samples);
}

static bool tex_cache_eligible(const NvnTexture *t, uint64_t total) {
    if (!tex_cache_cap_bytes()) return false;
    if (!t || !t->addr || t->target == 10 || t->samples > 1) return false;
    if (t->flags & (8 | 0x50)) return false;
    if (renderer_format_is_depth(t->format)) return false;
    if (!t->layout.fmt || t->layout.fmt->bw <= 1 || !t->layout.fmt->bpb) return false;
    if (total < 4096 || total > (16u << 20)) return false;
    if (tex_scale_group(t) != RS_NONE) return false;
    return true;
}

static void tex_cache_lru_unlink(int32_t idx) {
    TexCacheEnt *e = &tex_cache_pool[idx];
    if (e->lru_prev >= 0) tex_cache_pool[e->lru_prev].lru_next = e->lru_next;
    else tex_cache_lru_head = e->lru_next;
    if (e->lru_next >= 0) tex_cache_pool[e->lru_next].lru_prev = e->lru_prev;
    else tex_cache_lru_tail = e->lru_prev;
    e->lru_prev = e->lru_next = -1;
}

static void tex_cache_lru_push_front(int32_t idx) {
    TexCacheEnt *e = &tex_cache_pool[idx];
    e->lru_prev = -1;
    e->lru_next = tex_cache_lru_head;
    if (tex_cache_lru_head >= 0) tex_cache_pool[tex_cache_lru_head].lru_prev = idx;
    tex_cache_lru_head = idx;
    if (tex_cache_lru_tail < 0) tex_cache_lru_tail = idx;
}

static int32_t tex_cache_find_idx(const TexCacheKey *k, uint32_t *bucket_out) {
    uint32_t bkt = tex_cache_hash(k);
    if (bucket_out) *bucket_out = bkt;
    for (int32_t idx = tex_cache_buckets[bkt]; idx >= 0; idx = tex_cache_pool[idx].hnext)
        if (tex_cache_key_eq(&tex_cache_pool[idx].key, k)) return idx;
    return -1;
}

static void tex_cache_evict_idx(int32_t idx, bool destroy_vk) {
    TexCacheEnt *e = &tex_cache_pool[idx];
    uint32_t bkt = tex_cache_hash(&e->key);
    for (int32_t *p = &tex_cache_buckets[bkt]; *p >= 0; p = &tex_cache_pool[*p].hnext) {
        if (*p == idx) { *p = e->hnext; break; }
    }
    e->hnext = -1;
    tex_cache_lru_unlink(idx);
    if (destroy_vk && (e->image || e->mem)) defer((Dead){.img = e->image, .mem = e->mem});
    __atomic_sub_fetch(&tex_cache_bytes, e->alloc_bytes, __ATOMIC_RELAXED);
    tex_cache_count--;
    e->used = false;
    e->image = VK_NULL_HANDLE;
    e->mem = VK_NULL_HANDLE;
    e->lru_next = tex_cache_free_head;
    tex_cache_free_head = idx;
}

static bool tex_cache_put(const NvnTexture *t, TexBackend *b) {
    bool is_gpu = atomic_load_explicit(&b->gpu_owned, memory_order_acquire);
    bool has_pending = __atomic_load_n(&b->pending_rgba, __ATOMIC_ACQUIRE) != NULL;
    if (g_in_textures_reset || !b->image || !b->mem || !b->uploaded || is_gpu || b->dynamic || b->scalable ||
        b->rs_group != RS_NONE || b->presented || has_pending || __atomic_load_n(&b->cw, __ATOMIC_ACQUIRE) ||
        b->discarded || b->tp > 0 || !b->data_hash)
        return false;
#ifdef __ANDROID__
    if (b->bc_shadow) return false;
#endif
    uint64_t total = tegra_total_size(&t->layout);
    if (!tex_cache_eligible(t, total)) return false;
    uint64_t cap = tex_cache_cap_bytes();
    VmaAllocationInfo info;
    vmaGetAllocationInfo(g_vk.vma, b->mem, &info);
    uint64_t alloc_bytes = info.size;
    if (!alloc_bytes || alloc_bytes > cap / 2) return false;

    tex_cache_init_once();
    TexCacheKey key = tex_cache_make_key(t, total, b->data_hash, b->sample_hash, b->skip);
    uint32_t bkt = tex_cache_hash(&key);
    int dup = 0;
    int32_t last_match = -1;
    for (int32_t idx = tex_cache_buckets[bkt]; idx >= 0; idx = tex_cache_pool[idx].hnext) {
        if (tex_cache_key_eq(&tex_cache_pool[idx].key, &key)) {
            dup++;
            last_match = idx;
        }
    }
    if (dup >= 2) {
        tex_cache_lru_unlink(last_match);
        tex_cache_lru_push_front(last_match);
        return false;  // up to 2 cached instances per asset; destroy extra duplicates
    }
    while (tex_cache_lru_tail >= 0 && (tex_cache_count >= TEX_CACHE_MAX || tex_cache_bytes + alloc_bytes > cap)) {
        tc_stat_evicts++;
        tex_cache_evict_idx(tex_cache_lru_tail, true);
    }
    if (tex_cache_free_head < 0) return false;
    views_forget(b);

    int32_t idx = tex_cache_free_head;
    tex_cache_free_head = tex_cache_pool[idx].lru_next;
    TexCacheEnt *e = &tex_cache_pool[idx];
    memset(e, 0, sizeof *e);
    e->key = key;
    e->image = b->image;
    e->mem = b->mem;
    e->alloc_bytes = alloc_bytes;
    e->format = b->format;
#ifdef __ANDROID__
    e->bc_vf = b->bc_vf;
    e->fmt_twin = b->fmt_twin;
    e->fmt_listed = b->fmt_listed;
#endif
    e->base_type = b->base_type;
    e->aspect = b->aspect;
    e->width = b->width;
    e->height = b->height;
    e->depth = b->depth;
    e->layers = b->layers;
    e->levels = b->levels;
    e->samples = b->samples;
    e->astc_bw = b->astc_bw;
    e->astc_bh = b->astc_bh;
    e->skip = b->skip;
    e->astc_srgb = b->astc_srgb;
    e->used = true;
    e->hnext = tex_cache_buckets[bkt];
    tex_cache_buckets[bkt] = idx;
    tex_cache_lru_push_front(idx);
    __atomic_add_fetch(&tex_cache_bytes, alloc_bytes, __ATOMIC_RELAXED);
    tex_cache_count++;
    b->image = VK_NULL_HANDLE;
    b->mem = VK_NULL_HANDLE;
    return true;
}

static TexBackend *tex_cache_take(const TexCacheKey *key, int tp, uint64_t frame) {
    if (!tex_cache_count) return NULL;
    tex_cache_init_once();
    int32_t idx = tex_cache_find_idx(key, NULL);
    if (idx < 0) return NULL;
    TexCacheEnt ent = tex_cache_pool[idx];
    tex_cache_evict_idx(idx, false);
    tc_stat_hits++;
    tc_stat_saved_bytes += ent.key.total_bytes;

    TexBackend *b = calloc(1, sizeof *b);
    b->image = ent.image;
    b->mem = ent.mem;
    b->format = ent.format;
#ifdef __ANDROID__
    b->bc_vf = ent.bc_vf;
    b->fmt_twin = ent.fmt_twin;
    b->fmt_listed = ent.fmt_listed;
#endif
    b->base_type = ent.base_type;
    b->aspect = ent.aspect;
    b->width = ent.width;
    b->height = ent.height;
    b->depth = ent.depth;
    b->layers = ent.layers;
    b->levels = ent.levels;
    b->samples = ent.samples;
    b->astc_bw = ent.astc_bw;
    b->astc_bh = ent.astc_bh;
    b->skip = ent.skip;
    b->astc_srgb = ent.astc_srgb;
    b->sx = 1.0f;
    b->sy = 1.0f;
    b->rs_group = RS_NONE;
    b->scalable = false;
    b->uploaded = true;
    b->data_hash = ent.key.data_hash;
    b->sample_hash = ent.key.sample_hash;
    b->tp = tp;
    b->checked_frame = frame;
    b->full_frame = frame;
    return b;
}

static void tex_cache_clear(void) {
    if (!tex_cache_inited) return;
    while (tex_cache_lru_tail >= 0) tex_cache_evict_idx(tex_cache_lru_tail, true);
}

// Their images' bytes on the GPU (the memory mappings log), *targets: the render targets' share (any thread: a racy sum)
uint64_t vk_texture_bytes(uint64_t *targets) {
    uint64_t all = __atomic_load_n(&tex_cache_bytes, __ATOMIC_RELAXED), rt = 0;
    for (int i = 0; i < g_nlive; i++) {
        TexBackend *b = g_live[i] ? g_live[i]->backend : NULL;
        if (!b || !b->mem) continue;
        VmaAllocationInfo info;
        vmaGetAllocationInfo(g_vk.vma, b->mem, &info);
        all += info.size;
        if (vk_texture_scale_group(g_live[i]) != RS_NONE || renderer_format_is_depth(g_live[i]->format)) rt += info.size;
    }
    if (targets) *targets = rt;
    return all;
}
int vk_texture_count(void) {
    if (tex_cache_cap_bytes()) {
        uint64_t now = SDL_GetTicksNS();
        if (!tc_stat_last_ns) tc_stat_last_ns = now;
        if (now - tc_stat_last_ns >= 10000000000ull) {
            if (tc_stat_hits || tc_stat_misses || tc_stat_clones || tex_cache_count) {
                LOG("[tex-cache] hits=%llu clones=%llu misses=%llu saved=%.1fMB cached=%d (%.1fMB) evicts=%llu (10s)\n",
                    (unsigned long long)tc_stat_hits, (unsigned long long)tc_stat_clones, (unsigned long long)tc_stat_misses,
                    tc_stat_saved_bytes / 1048576.0, tex_cache_count, tex_cache_bytes / 1048576.0,
                    (unsigned long long)tc_stat_evicts);
            }
            tc_stat_hits = tc_stat_clones = tc_stat_misses = tc_stat_evicts = tc_stat_saved_bytes = 0;
            tc_stat_last_ns = now;
        }
    }
    static int log_diag = -1;
    if (log_diag < 0) log_diag = getenv("LARECOMP_LOG_TEXDIAG") ? 1 : 0;
    if (log_diag) {
        extern uint64_t g_tex_stat_init, g_tex_stat_reinit, g_tex_stat_reused, g_tex_stat_fin_owner, g_tex_stat_fin_copy, g_tex_stat_reg;
        int fin_held = 0, dup_addr = 0, gpu_own = 0, upl = 0;
        for (int i = 0; i < g_nlive; i++) {
            NvnTexture *t = g_live[i];
            TexBackend *b = t->backend;
            if (t->finalized) fin_held++;
            if (b && b->gpu_owned) gpu_own++;
            if (b && b->uploaded) upl++;
            for (int j = 0; j < i; j++) {
                if (g_live[j]->addr && g_live[j]->addr == t->addr) { dup_addr++; break; }
            }
        }
        LOG("[tex-diag] live_vk=%d (fin_held=%d dup_addr=%d gpu_own=%d upl=%d) init=%llu reused=%llu reinit=%llu fin_own=%llu fin_copy=%llu reg=%llu\n",
            g_nlive, fin_held, dup_addr, gpu_own, upl,
            (unsigned long long)g_tex_stat_init, (unsigned long long)g_tex_stat_reused, (unsigned long long)g_tex_stat_reinit,
            (unsigned long long)g_tex_stat_fin_owner, (unsigned long long)g_tex_stat_fin_copy,
            (unsigned long long)g_tex_stat_reg);
        for (int i = g_nlive >= 3 ? g_nlive - 3 : 0; i < g_nlive; i++) {
            NvnTexture *t = g_live[i];
            LOG("[tex-sample #%d] addr=%llx %ux%ux%u fmt=%#x tgt=%u flags=%#x refs=%u fin=%d label=%s\n",
                i, (unsigned long long)t->addr, t->width, t->height, t->depth, t->format, t->target, t->flags, t->refs, t->finalized, t->label);
        }
    }
    return g_nlive;
}
// (diagnosis, exec.c vk_dump_watch_frame) the live texture over guest address addr with the most levels x layers
NvnTexture *vk_texture_at(uint64_t addr) {
    NvnTexture *best = NULL;
    for (int i = 0; i < g_nlive; i++) {
        NvnTexture *t = g_live[i];
        if (t->addr != addr || !t->backend) continue;
        if (!best || t->levels * t->layout.layers > best->levels * best->layout.layers) best = t;
    }
    return best;
}

static void live_add(NvnTexture *t, TexBackend *b) {
    if (g_nlive == g_cap_live) { g_cap_live = g_cap_live ? g_cap_live * 2 : 1024; g_live = realloc(g_live, g_cap_live * sizeof *g_live); }
    g_live[g_nlive++] = t;
    b->reg = g_nlive;
}
static void live_remove(TexBackend *b) {
    if (!b->reg) return;
    NvnTexture *last = g_live[--g_nlive];
    g_live[b->reg - 1] = last;
    if (last->backend) ((TexBackend *)last->backend)->reg = b->reg;
    b->reg = 0;
}

static pthread_mutex_t pending_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t cw_mu = PTHREAD_MUTEX_INITIALIZER;

static void adopt_early_rgba_locked(NvnTexture *t, TexBackend *b) {
    if (!t || !b || !t->early_rgba) return;
    free(__atomic_load_n(&b->pending_rgba, __ATOMIC_RELAXED));
    __atomic_store_n(&b->pending_rgba, t->early_rgba, __ATOMIC_RELEASE);
    b->pending_w = t->early_w;
    b->pending_h = t->early_h;
    b->pending_stride = t->early_stride;
    t->early_rgba = NULL;
    atomic_store_explicit(&b->gpu_owned, true, memory_order_release);
    __atomic_fetch_add(&b->view_gen, 1, __ATOMIC_RELEASE);
}

static inline uint64_t tex_total_size(const NvnTexture *t, TexBackend *b) {
    if (b && b->total_size) return b->total_size;
    uint64_t sz = tegra_total_size(&t->layout);
    if (b) b->total_size = sz;
    return sz;
}

static TexBackend *tex_backend(NvnTexture *t) {
    TexBackend *b = t->backend;
    if (b) {
        if (rs_stale(b)) {  // output resolution changed: reallocate
            destroy_image(b);
            create_image(t, b);
        }
        return b;
    }
    vk_collect_dead();
    b = calloc(1, sizeof *b);
    b->total_size = tegra_total_size(&t->layout);
    b->rs_group = tex_scale_group(t);
    create_image(t, b);
    pthread_mutex_lock(&pending_lock);
    t->backend = b;
    adopt_early_rgba_locked(t, b);
    pthread_mutex_unlock(&pending_lock);
    live_add(t, b);
    return b;
}

static void texture_snapshot_forget(TexBackend *b);
static void texture_snapshot_reset_all(void);
static void tex_check_forget(TexBackend *b);

static void texture_destroyed_now(void *arg) {
    NvnTexture *t = (NvnTexture *)arg;
    TexBackend *b = t ? (TexBackend *)t->backend : NULL;
    if (!b) return;
    extern void vk_alias_texture_destroyed(NvnTexture *t);  // (exec.c copy aliases: a source's contents handed over)
    vk_alias_texture_destroyed(t);
    vk_feedback_forget_texture(t);
    live_remove(b);
#ifdef __ANDROID__
    vk_present_deferred_on_destroy(b);
    vk_fg_on_tex_destroy(b);
    vk_exec_fg_on_tex_destroy(b);
#endif
    if (!tex_cache_put(t, b)) destroy_image(b);
#ifdef __ANDROID__
    if (b->wp_slot > 0 && t->addr) {
        extern void plat_tex_wp_release(int *slot, uint64_t addr, uint64_t size);
        plat_tex_wp_release(&b->wp_slot, t->addr, tex_total_size(t, b));
    }
#endif
    texture_snapshot_forget(b);
    tex_check_forget(b);
    pthread_mutex_lock(&cw_mu);
    TexCwRect *cw_dyn = b->cw_rects_dyn;
    b->cw_rects_dyn = NULL;
    b->cw_nrects = 0;
    b->cw_cap = 0;
    if (b->cw) {
        __atomic_store_n(&b->cw, 0, __ATOMIC_RELEASE);
        __atomic_fetch_sub(&g_tex_cw_pending, 1u, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&cw_mu);
    free(cw_dyn);
    pthread_mutex_lock(&pending_lock);
    void *prgba = __atomic_load_n(&b->pending_rgba, __ATOMIC_RELAXED);
    __atomic_store_n(&b->pending_rgba, NULL, __ATOMIC_RELEASE);
    void *ergba = t->early_rgba;
    t->early_rgba = NULL;
    t->backend = NULL;
    pthread_mutex_unlock(&pending_lock);
    free(prgba);
    free(ergba);
    free(b->strip_hashes);
    b->strip_hashes = NULL;
    b->strip_hashes_cap = 0;
    b->strip_hashes_valid = false;
    free(b);
}

void backend_texture_destroyed(NvnTexture *t) {
    if (!t) return;
    if (!t->backend) {
        pthread_mutex_lock(&pending_lock);
        void *ergba = t->early_rgba;
        t->early_rgba = NULL;
        pthread_mutex_unlock(&pending_lock);
        free(ergba);
        return;
    }
    vk_run_serialized(texture_destroyed_now, t);
}

// Reboot (device.c backend_reset; GPU idle): every game texture and its views go.
void vk_textures_reset(void) {
    int n = g_nlive;
    extern void vk_alias_reset(void);
    vk_alias_reset();
    g_in_textures_reset = true;
    while (g_nlive > 0) backend_texture_destroyed(g_live[g_nlive - 1]);
    texture_snapshot_reset_all();
    tex_cache_clear();
    g_in_textures_reset = false;
    vk_collect_dead();
    LOG("[vk] reboot: %d textures released\n", n);
}

// ================================================================== uploads (same change detection as metal.m)
static uint64_t full_hash_budget, full_hash_budget_frame;

// Low RAM (exec.c vk_low_ram): the periodic full hash of textures the page write tracking saw unwritten is left out
// (LARECOMP_TEX_PERIODIC=1 / 0); on a 4 GB tablet the game's memory is mostly in swap, and the safety net read every
// texture back in.
static bool tex_periodic(void) {
    static int on = -1;
    if (on < 0) {
        extern bool vk_low_ram(void);
        const char *e = getenv("LARECOMP_TEX_PERIODIC");
        on = e ? atoi(e) != 0 : !vk_low_ram();
        if (!on) LOG("[vk] textures: no periodic full hash of unwritten ones (low RAM)\n");
    }
    return on;
}

// Low RAM (exec.c vk_low_ram: the automatic 4 GB mode, or Video > "RAM saving" On; LARECOMP_TEX_DISCARD=1 / 0 / 2): a
// sampled texture's guest bytes go back to the OS once uploaded - the guest copy of every texture otherwise sat in RAM
// next to its image. On a Galaxy Tab A9+ (3.4 GB) ~190 MB, and ~14.5 fps after 9 minutes instead of ~10 (2026-11-13).
// Only where the page write tracking watches it, so a CPU write (new contents) is still seen.
// Given back with MADV_PAGEOUT (from BOTWRecomp dec8130): the pages go to swap (zram) with their contents kept.
// MADV_DONTNEED (LARECOMP_TEX_DISCARD=2: as before) left zero pages, and TOTK makes new textures over the memory of
// others it still has - mip views, streamed pools - uploaded from those zeros, ASTC's error colour: magenta squares over
// the Sky Islands with RAM saving on (#57, Mali-G615 MC2; "[discard] ... first uploaded over the discarded" ~100 times
// a run, also in #50 #54). That is why it was off from 0.3.1 until the contents were kept. Kernels without
// MADV_PAGEOUT (before Linux 5.4): MADV_COLD, the same contents kept, reclaimed first under pressure.
static int tex_discard_mode(void) {  // 0 off, 1 contents kept (pageout / cold), 2 zero pages (DONTNEED)
    static int on = -1;
    if (on < 0) {
        extern bool vk_low_ram(void);
        const char *e = getenv("LARECOMP_TEX_DISCARD");
        on = e ? atoi(e) : vk_low_ram() ? 1 : 0;
        if (on < 0 || on > 2) on = 1;
        LOG("[vk] textures: guest bytes %s\n", on == 2 ? "given back after upload (zero pages, LARECOMP_TEX_DISCARD=2)"
                                               : on ? "given back after upload (to swap, contents kept)" : "kept (no discard)");
    }
    return on;
}
static bool tex_discard(void) { return tex_discard_mode() != 0; }
static uint64_t tex_discarded_bytes;
static int tex_alias_logs;

// The guest bytes of the textures uploaded from memory, and of those discarded (the memory log)
uint64_t vk_texture_guest_bytes(uint64_t *discarded) {
    uint64_t all = 0;
    for (int i = 0; i < g_nlive; i++) {
        NvnTexture *t = g_live[i];
        TexBackend *b = t ? t->backend : NULL;
        if (!b || !b->uploaded || b->gpu_owned || !t->addr) continue;
        all += tegra_total_size(&t->layout);
    }
    if (discarded) *discarded = tex_discarded_bytes;
    return all;
}

// Four independent lanes (one serial multiply chain ran at ~1.5 bytes/cycle; dynamic textures are hashed every
// frame). Values are only compared within a run.
static uint64_t hash_full(const uint8_t *p, uint64_t n) {
    uint64_t h0 = 0x9E3779B97F4A7C15ull ^ n, h1 = 0xC2B2AE3D27D4EB4Full, h2 = 0x165667B19E3779F9ull, h3 = 0x27D4EB2F165667C5ull;
    uint64_t i = 0;
    for (; i + 32 <= n; i += 32) {
        uint64_t v[4];
        memcpy(v, p + i, 32);
        h0 = (h0 ^ v[0]) * 0x100000001B3ull; h0 ^= h0 >> 29;
        h1 = (h1 ^ v[1]) * 0x100000001B3ull; h1 ^= h1 >> 29;
        h2 = (h2 ^ v[2]) * 0x100000001B3ull; h2 ^= h2 >> 29;
        h3 = (h3 ^ v[3]) * 0x100000001B3ull; h3 ^= h3 >> 29;
    }
    uint64_t h = h0 ^ (h1 * 0x9E3779B97F4A7C15ull) ^ (h2 * 0xC2B2AE3D27D4EB4Full) ^ (h3 * 0x165667B19E3779F9ull);
    for (; i < n; i++) h = (h ^ p[i]) * 0x100000001B3ull;
    return h ^ (h >> 31);
}

// (1024 bytes spread over the texture: without page write tracking (Android) every check samples, and 4096 a texture -
// cache misses mostly - were ~10% of the render thread in the overworld; the periodic full hash stays the safety net)
static uint64_t fnv_sample(const uint8_t *p, uint64_t n) {
    uint64_t h = 1469598103934665603ull;
    uint64_t step = n > 1024 ? n / 1024 : 1;
    for (uint64_t i = 0; i < n; i += step) { h ^= p[i]; h *= 1099511628211ull; }
    return h ^ n;
}

// (pending_lock declared above texture_destroyed_now)

// Guest texels for a scaled image (the CPU filled a render target: the title screen's save pictures): they go into a
// guest-size image of their own, then a filtered blit brings them to the allocation's size (SavageWindRecomp's).
static void upload_scaled(VkCommandBuffer cb, TexBackend *b, VkSpan s, VkBufferImageCopy rg, uint32_t gw, uint32_t gh) {
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = b->format,
                            .extent = {gw, gh, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                            .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VkImage img;
    VmaAllocation mem;
    if (vmaCreateImage(g_vk.vma, &ci, &ai, &img, &mem, NULL) != VK_SUCCESS) return;
    vk_image_init_layout(cb, img, VK_IMAGE_ASPECT_COLOR_BIT);
    uint32_t lv = rg.imageSubresource.mipLevel, layer = rg.imageSubresource.baseArrayLayer;
    rg.imageSubresource.mipLevel = 0;
    rg.imageSubresource.baseArrayLayer = 0;
    rg.imageExtent = (VkExtent3D){gw, gh, 1};
    vkCmdCopyBufferToImage(cb, s.buf, img, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
    vk_full_barrier(cb);
    VkImageBlit bl = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .srcOffsets = {{0, 0, 0}, {(int32_t)gw, (int32_t)gh, 1}},
                      .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, lv, layer, 1},
                      .dstOffsets = {{0, 0, 0}, {(int32_t)level_w(b, lv), (int32_t)level_h(b, lv), 1}}};
    bool lin = format_supports(b->format, VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT);
    vkCmdBlitImage(cb, img, VK_IMAGE_LAYOUT_GENERAL, b->image, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, lin ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
    vk_full_barrier(cb);
    vk_defer_image(img, mem);
}

static void upload_pending(NvnTexture *t, TexBackend *b) {
    pthread_mutex_lock(&pending_lock);
    void *px = __atomic_load_n(&b->pending_rgba, __ATOMIC_RELAXED);
    uint32_t w = b->pending_w, h = b->pending_h, stride = b->pending_stride;
    __atomic_store_n(&b->pending_rgba, NULL, __ATOMIC_RELEASE);
    if (px) atomic_store_explicit(&b->gpu_owned, true, memory_order_release);
    pthread_mutex_unlock(&pending_lock);
    if (!px) return;
    b->is_revz = false;  // host RGBA video upload overwrites color image with standard data
    // Mid-submission video frame replacement: retire old VkImage so already-buffered draws still sample the old frame!
    if (b->image && vk_main_cmd_begun()) {
        destroy_image(b);
        create_image(t, b);
    } else {
        __atomic_fetch_add(&b->view_gen, 1, __ATOMIC_RELEASE);
    }
    bool scaled = b->scalable && (w != b->width || h != b->height);
    if (!scaled && w > b->width) w = b->width;
    if (!scaled && h > b->height) h = b->height;
    VkSpan s = vk_transient_copy(px, (uint64_t)stride * h, 16);
    free(px);
    VkBufferImageCopy rg = {.bufferOffset = s.off, .bufferRowLength = stride / 4,
                            .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {w, h, 1}};
    VkCommandBuffer cb = vk_upload_cmd();
    if (scaled) { upload_scaled(cb, b, s, rg, w, h); return; }
    vk_dl_note_upload((void *)b->image, rg.imageExtent.width, rg.imageExtent.height, rg.imageSubresource.mipLevel);
                vkCmdCopyBufferToImage(cb, s.buf, b->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
}

// Upload conversion runs on the render thread. Keep one scratch allocation instead of one per mip/layer.
static uint8_t *upload_scratch;
static size_t upload_scratch_size;
static uint8_t *texture_scratch(size_t size) {
    if (size > upload_scratch_size) {
        uint8_t *next = realloc(upload_scratch, size);
        if (!next) abort();
        upload_scratch = next;
        upload_scratch_size = size;
    }
    return upload_scratch;
}

// Exact comparisons replace repeated hashing for small stable dynamic textures without relying on page tracking.
// v98: 4-way set-associative LRU (64 sets x 4 ways = 256 slots, <=256 KB per texture, 24 MB total budget, 0 on low-RAM).
// Larger dynamic textures (>=32 KB) use hardware MMU write-protection (plat_tex_wp_check) or 1x-read ARMv8 CRC32 hash.
enum { TEX_SNAP_SETS = 64, TEX_SNAP_WAYS = 4, TEX_SNAP_MAX_ONE = 256u << 10, TEX_SNAP_BUDGET = 24u << 20 };
typedef struct { TexBackend *owner; uint64_t hash, size, alloc_sz; uint32_t lru; uint8_t *bytes; } TextureSnapshot;
static TextureSnapshot texture_snapshots[TEX_SNAP_SETS][TEX_SNAP_WAYS];
static uint64_t tex_snap_total_bytes;
static uint32_t tex_snap_tick;
static void texture_snapshot_clear_slot(TextureSnapshot *e) {
    if (e->bytes) {
        free(e->bytes);
        e->bytes = NULL;
        tex_snap_total_bytes = tex_snap_total_bytes > e->alloc_sz ? tex_snap_total_bytes - e->alloc_sz : 0;
        e->alloc_sz = 0;
    }
    e->owner = NULL;
    e->size = 0;
    e->hash = 0;
}
static void texture_snapshot_forget(TexBackend *b) {
    uint32_t set = ((uintptr_t)b >> 6) & (TEX_SNAP_SETS - 1);
    for (int w = 0; w < TEX_SNAP_WAYS; w++) {
        TextureSnapshot *e = &texture_snapshots[set][w];
        if (e->owner == b) texture_snapshot_clear_slot(e);
    }
}
static void texture_snapshot_reset_all(void) {
    for (int s = 0; s < TEX_SNAP_SETS; s++)
        for (int w = 0; w < TEX_SNAP_WAYS; w++) texture_snapshot_clear_slot(&texture_snapshots[s][w]);
}
static bool texture_unchanged(TexBackend *b, const uint8_t *mem, uint64_t size) {
    extern bool vk_low_ram(void);
    static int enabled = -1;
    if (enabled < 0) { const char *e = getenv("LARECOMP_TEX_SNAPSHOTS"); enabled = !e || atoi(e) != 0; }
    if (!enabled || !size || size > TEX_SNAP_MAX_ONE || vk_low_ram()) return false;
    uint32_t set = ((uintptr_t)b >> 6) & (TEX_SNAP_SETS - 1);
    TextureSnapshot *row = texture_snapshots[set];
    TextureSnapshot *hit = NULL, *victim = &row[0];
    for (int w = 0; w < TEX_SNAP_WAYS; w++) {
        if (row[w].owner == b) { hit = &row[w]; break; }
        if (!row[w].owner && victim->owner) victim = &row[w];
        else if (victim->owner && row[w].owner && (int32_t)(row[w].lru - victim->lru) < 0) victim = &row[w];
    }
    TextureSnapshot *e = hit ? hit : victim;
    bool mine = hit && e->hash == b->data_hash && e->size == size && e->bytes;
    bool same = mine && !memcmp(e->bytes, mem, size);
    {   // LARECOMP_LOG_TEX_SNAP=1 (diagnosis): every 2 s, the snapshot compares - same, changed, or the slot another's
        static int on = -1;
        static uint64_t n_same, n_changed, n_other, bytes, last;
        if (on < 0) on = getenv("LARECOMP_LOG_TEX_SNAP") != NULL;
        if (on) {
            if (!mine) n_other++; else if (same) n_same++; else n_changed++;
            bytes += size;
            uint64_t now = SDL_GetTicksNS();
            if (now - last > 2000000000ull) {
                last = now;
                LOG("[texsnap] 2 s: %llu same, %llu changed, %llu slot taken by another; %.1f MB (cached %.1f MB)\n",
                    (unsigned long long)n_same, (unsigned long long)n_changed, (unsigned long long)n_other,
                    bytes / 1048576.0, tex_snap_total_bytes / 1048576.0);
                n_same = n_changed = n_other = bytes = 0;
            }
        }
    }
    if (same) {
        e->lru = ++tex_snap_tick;
        return true;
    }
    // Enforce global snapshot memory budget by evicting oldest live slots if needed.
    uint64_t need_grow = size > e->alloc_sz ? size - e->alloc_sz : 0;
    while (tex_snap_total_bytes + need_grow > TEX_SNAP_BUDGET) {
        TextureSnapshot *oldest = NULL;
        for (int s = 0; s < TEX_SNAP_SETS; s++)
            for (int w = 0; w < TEX_SNAP_WAYS; w++) {
                TextureSnapshot *c = &texture_snapshots[s][w];
                if (c == e || !c->bytes) continue;
                if (!oldest || (int32_t)(c->lru - oldest->lru) < 0) oldest = c;
            }
        if (!oldest) return false;
        texture_snapshot_clear_slot(oldest);
    }
    if (size > e->alloc_sz || (e->alloc_sz > size * 2 && e->alloc_sz > (256u << 10))) {
        uint8_t *next = realloc(e->bytes, size ? size : 1);
        if (!next) return false;
        tex_snap_total_bytes = tex_snap_total_bytes - e->alloc_sz + size;
        e->bytes = next;
        e->alloc_sz = size;
    }
    memcpy(e->bytes, mem, size);
    e->owner = b; e->hash = b->data_hash; e->size = size; e->lru = ++tex_snap_tick;
    return false;
}

uint64_t prof_tex_checks, prof_tex_samples, prof_tex_full, prof_tex_full_bytes, prof_tex_dyn, prof_tex_watch_skips,
    prof_tex_same_bytes, prof_tex_snap_bytes, prof_tex_calm_bytes;  // (LARECOMP_VK_PROF: full hashes that found no change;
                                                                    // snapshot compares; calm dynamic textures only sampled)
// Opt-in CPU measurements only: no GPU queries, flushes or waits. Called on the texture upload path.
static bool texture_trace_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("LARECOMP_TEXTURE_TRACE"); on = e && atoi(e) != 0; }
    return on;
}
enum { TEX_TRACE_NATIVE, TEX_TRACE_BC, TEX_TRACE_ASTC };
static void texture_trace_record(int kind, uint64_t source, uint64_t upload, uint64_t decode_ns) {
    if (!texture_trace_on()) return;
    static uint64_t since, levels[3], source_bytes[3], upload_bytes[3], decode[3], max_decode[3];
    uint64_t now = SDL_GetTicksNS();
    if (!since) since = now;
    levels[kind]++; source_bytes[kind] += source; upload_bytes[kind] += upload; decode[kind] += decode_ns;
    if (decode_ns > max_decode[kind]) max_decode[kind] = decode_ns;
    if (now - since < 2000000000ull) return;
    static const char *const names[] = {"native", "bc-cpu", "astc-cpu"};
    for (int i = 0; i < 3; i++) {
        LOG("[texture-trace] window %.2fs frame %llu kind %s levels %llu source %.2fMiB staging %.2fMiB cpu-decode %.3fms max-level %.3fms\n",
            (now - since) / 1e9, (unsigned long long)vk_frame_counter(), names[i], (unsigned long long)levels[i],
            source_bytes[i] / 1048576.0, upload_bytes[i] / 1048576.0, decode[i] / 1e6, max_decode[i] / 1e6);
        levels[i] = source_bytes[i] = upload_bytes[i] = decode[i] = max_decode[i] = 0;
    }
    since = now;
}
// ---- the whole hash of a large texture, in four parts at once: three helper threads and the caller (the render
// thread). Without page write tracking (the heap placed in GPU memory) a large linear texture is hashed whole each
// frame it's used - the font's 8 MB glyph cache, ~1.2 ms of the render thread on the POCO F7 Ultra (simpleperf,
// 2026-11-14); a read only, so it splits. Each part is tex_hash_full of its own bytes, the four folded in order:
// a change anywhere still changes the result. Textures under 2 MB: in one piece, as before.
// LARECOMP_TEX_HASH_THREADS=0: one piece always.
enum { HASH_PARTS = 4, HASH_PAR_MIN = 2 << 20 };
static struct {
    pthread_t th;
    sem_t go;
    const uint8_t *p;
    uint64_t n, h;
} hash_job[HASH_PARTS - 1];
static sem_t hash_done;
static int hash_par = -1;
static void *hash_worker(void *arg) {
    int i = (int)(intptr_t)arg;
    vk_fp_thread("vk-hash");
#ifdef __ANDROID__
    plat_thread_unpin();
#endif
    for (;;) {
        sem_wait(&hash_job[i].go);
        hash_job[i].h = tex_hash_full(hash_job[i].p, hash_job[i].n);
        sem_post(&hash_done);
    }
    return NULL;
}
static uint64_t tex_hash_big_alone(const uint8_t *p, uint64_t n) {  // (the same value, the four parts in turn)
    uint64_t part = (n / HASH_PARTS) & ~63ull, r = tex_hash_full(p, part);
    for (int i = 1; i < HASH_PARTS; i++) {
        uint64_t h = tex_hash_full(p + part * i, i == HASH_PARTS - 1 ? n - part * (HASH_PARTS - 1) : part);
        r = (r ^ h) * 0x9E3779B97F4A7C15ull, r ^= r >> 32;
    }
    return r ^ n;
}
static uint64_t tex_hash_big(const uint8_t *p, uint64_t n) {
    if (hash_par < 0) {
        const char *e = getenv("LARECOMP_TEX_HASH_THREADS");
        hash_par = !e || atoi(e) != 0;
        if (hash_par) {
            sem_init(&hash_done, 0, 0);
            for (int i = 0; i < HASH_PARTS - 1 && hash_par; i++) {
                sem_init(&hash_job[i].go, 0, 0);
                if (pthread_create(&hash_job[i].th, NULL, hash_worker, (void *)(intptr_t)i)) hash_par = 0;
                else pthread_setname_np(hash_job[i].th, "tex hash");
            }
        }
    }
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;  // (the helpers serve one caller at a time; another: alone)
    if (!hash_par || n < HASH_PAR_MIN || pthread_mutex_trylock(&mu)) return hash_par && n >= HASH_PAR_MIN ? tex_hash_big_alone(p, n) : tex_hash_full(p, n);
    uint64_t part = (n / HASH_PARTS) & ~63ull;
    for (int i = 0; i < HASH_PARTS - 1; i++) {
        hash_job[i].p = p + part * (i + 1);
        hash_job[i].n = i == HASH_PARTS - 2 ? n - part * (HASH_PARTS - 1) : part;
        sem_post(&hash_job[i].go);
    }
    uint64_t r = tex_hash_full(p, part);
    for (int i = 0; i < HASH_PARTS - 1; i++) sem_wait(&hash_done);
    for (int i = 0; i < HASH_PARTS - 1; i++) r = (r ^ hash_job[i].h) * 0x9E3779B97F4A7C15ull, r ^= r >> 32;
    pthread_mutex_unlock(&mu);
    return r ^ n;
}

// ---- the sampled checks of textures not seen changing, on a helper thread (the render thread queues them and goes
// on): a sample that differs marks the texture (check_suspect), and its next use checks it on the render thread at once
// - instead of at its turn, one frame in eight. A change shows up a frame later at most than when the render thread
// sampled it itself. Destroying a texture waits for the helper to be done with it (tex_check_forget). Their strided
// reads, a cache miss each, were ~3% of the render thread on TOTK's surface; moved, −0.38 ms a frame (55-80 checks a
// frame, POCO F7 Ultra, 2026-11-15; prefetching the reads instead gained nothing). LARECOMP_TEX_CHECK_THREAD=0: on the
// render thread, as before; LARECOMP_AB=<frames>:texhelper alternates it.
enum { TCHECK_N = 1024 };
static struct { TexBackend *b; const uint8_t *mem; uint64_t size, expect; } tcheck_q[TCHECK_N];
static unsigned tcheck_head, tcheck_tail;  // (head: next to take; tail: next free - under tcheck_lock)
static TexBackend *tcheck_cur;             // (the one the helper is hashing now)
static const uint8_t *tcheck_cur_mem;
static uint64_t tcheck_cur_size;
static pthread_mutex_t tcheck_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t tcheck_more = PTHREAD_COND_INITIALIZER, tcheck_idle = PTHREAD_COND_INITIALIZER;
static int tcheck_started;
uint64_t prof_tex_helper_jobs, prof_tex_helper_hits;  // (LARECOMP_VK_PROF-style counters: queued, found differing)
static void *tcheck_main(void *arg) {
    (void)arg;
    vk_fp_thread("vk-tcheck");
#ifdef __ANDROID__
    plat_thread_unpin();
#endif
    pthread_mutex_lock(&tcheck_lock);
    for (;;) {
        while (tcheck_head == tcheck_tail) pthread_cond_wait(&tcheck_more, &tcheck_lock);
        unsigned i = tcheck_head++ % TCHECK_N;
        TexBackend *b = tcheck_q[i].b;
        if (!b) continue;  // (forgotten: tex_check_forget / vk_tex_pool_finalize)
        const uint8_t *mem = tcheck_q[i].mem;
        uint64_t size = tcheck_q[i].size, expect = tcheck_q[i].expect;
        tcheck_cur = b;
        tcheck_cur_mem = mem;
        tcheck_cur_size = size;
        pthread_mutex_unlock(&tcheck_lock);
        bool differs = tex_hash_sample(mem, size) != expect;
        pthread_mutex_lock(&tcheck_lock);
        if (differs) {
            __atomic_store_n(&b->check_suspect, 1, __ATOMIC_RELEASE);
            __atomic_fetch_add(&b->view_gen, 1, __ATOMIC_RELEASE);
            prof_tex_helper_hits++;
        }
        tcheck_cur = NULL;
        tcheck_cur_mem = NULL;
        tcheck_cur_size = 0;
        pthread_cond_broadcast(&tcheck_idle);
    }
    return NULL;
}
static bool tex_check_thread_on(void) {
    static int on = -1;
    if (on < 0) on = !getenv("LARECOMP_TEX_CHECK_THREAD") || atoi(getenv("LARECOMP_TEX_CHECK_THREAD"));
    extern int vk_ab(const char *what);
    int ab = vk_ab("texhelper");
    return ab >= 0 ? ab == 1 : on;
}
static bool tex_check_queue(TexBackend *b, const uint8_t *mem, uint64_t size, uint64_t expect) {  // false: full queue
    pthread_mutex_lock(&tcheck_lock);
    if (!tcheck_started) {
        pthread_t th;
        tcheck_started = pthread_create(&th, NULL, tcheck_main, NULL) == 0 ? 1 : -1;
        if (tcheck_started > 0) pthread_setname_np(th, "tex check");
    }
    bool ok = tcheck_started > 0 && tcheck_tail - tcheck_head < TCHECK_N;
    if (ok) {
        tcheck_q[tcheck_tail++ % TCHECK_N] = (typeof(tcheck_q[0])){b, mem, size, expect};
        prof_tex_helper_jobs++;
        pthread_cond_signal(&tcheck_more);
    }
    pthread_mutex_unlock(&tcheck_lock);
    return ok;
}
static void tex_check_forget(TexBackend *b) {  // (before b is freed)
    pthread_mutex_lock(&tcheck_lock);
    for (unsigned i = tcheck_head; i != tcheck_tail; i++)
        if (tcheck_q[i % TCHECK_N].b == b) tcheck_q[i % TCHECK_N].b = NULL;
    while (tcheck_cur == b) pthread_cond_wait(&tcheck_idle, &tcheck_lock);
    pthread_mutex_unlock(&tcheck_lock);
}

// Cancel queued texture-check entries and wait for any active hash reading guest memory in [addr, addr + size).
void vk_tex_pool_finalize(uint64_t addr, uint64_t size) {
    if (!addr || !size || addr > UINT64_MAX - size) return;
    uint64_t end = addr + size;
    pthread_mutex_lock(&tcheck_lock);
    for (unsigned i = tcheck_head; i != tcheck_tail; i++) {
        unsigned idx = i % TCHECK_N;
        if (!tcheck_q[idx].b) continue;
        uint64_t lo = (uint64_t)(uintptr_t)tcheck_q[idx].mem;
        uint64_t sz = tcheck_q[idx].size;
        uint64_t hi = (sz && lo <= UINT64_MAX - sz) ? (lo + sz) : UINT64_MAX;
        if (lo < end && addr < hi) tcheck_q[idx].b = NULL;
    }
    while (tcheck_cur) {
        uint64_t lo = (uint64_t)(uintptr_t)tcheck_cur_mem;
        uint64_t sz = tcheck_cur_size;
        uint64_t hi = (sz && lo <= UINT64_MAX - sz) ? (lo + sz) : UINT64_MAX;
        if (!(lo < end && addr < hi)) break;
        pthread_cond_wait(&tcheck_idle, &tcheck_lock);
    }
    pthread_mutex_unlock(&tcheck_lock);
}
#include "terrain_sync_policy.h"

#ifdef __ANDROID__
// v95c: Bit-exact incremental 1D horizontal Tegra GOB-row-strip upload for large dynamic BC textures
// (e.g. TOTK's 5120x5120 BC4 streaming megatexture). Each horizontal GOB block-row is a contiguous
// strip in Tegra block-linear memory and deswizzles bit-identically via tegra_deswizzle() with height shb.
// LARECOMP_TEX_STRIP_DIFF=0 disables (falls back to full-texture upload).
static bool bc_strip_diff_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("LARECOMP_TEX_STRIP_DIFF");
        on = !e || atoi(e) != 0;
    }
    return on != 0;
}

static bool bc_strip_diff_eligible(const NvnTexture *t, const TexBackend *b, uint64_t total, bool linear) {
    (void)t;
    if (!bc_strip_diff_on()) return false;
    if (!b->bc_vf || b->bc_shadow || linear || b->gpu_owned || b->scalable || b->discarded) return false;
    if (b->depth != 1 || b->samples != 1 || b->tp > 0 || total < (512u << 10)) return false;
    return true;
}

static bool bc_strip_count(const NvnTexture *t, uint32_t layers, uint32_t skip, uint32_t levels, uint32_t bsize,
                           uint32_t *out_total) {
    uint32_t per_layer = 0;
    for (uint32_t lv = skip; lv < levels; lv++) {
        LevelLayout l = tegra_level(&t->layout, lv);
        if (l.block_depth_log2 != 0 || l.d != 1 || !l.wb || !l.hb) return false;
        uint32_t gob_rows = 8u << l.block_height_log2;
        uint32_t nstrips = (l.hb + gob_rows - 1) / gob_rows;
        uint64_t gob_cols = ((uint64_t)l.wb * bsize + 63u) / 64u;
        uint64_t strip_sz = gob_cols * (512ull << l.block_height_log2);
        if ((uint64_t)nstrips * strip_sz != l.storage_size) return false;
        if (nstrips > 65536u - per_layer) return false;
        per_layer += nstrips;
    }
    if (!per_layer || !layers || per_layer > 65536u / layers) return false;
    *out_total = per_layer * layers;
    return true;
}

static void bc_populate_strip_hashes(const NvnTexture *t, TexBackend *b, uint32_t layers, uint32_t levels,
                                     uint64_t layer_size, uint32_t bsize) {
    uint32_t total_strips = 0;
    if (!bc_strip_count(t, layers, b->skip, levels, bsize, &total_strips)) {
        b->strip_hashes_valid = false;
        return;
    }
    if (b->strip_hashes_cap < total_strips) {
        uint64_t *nh = realloc(b->strip_hashes, (size_t)total_strips * sizeof *nh);
        if (!nh) { b->strip_hashes_valid = false; return; }
        b->strip_hashes = nh;
        b->strip_hashes_cap = total_strips;
    }
    uint32_t idx = 0;
    for (uint32_t layer = 0; layer < layers; layer++) {
        for (uint32_t lv = b->skip; lv < levels; lv++) {
            LevelLayout l = tegra_level(&t->layout, lv);
            uint32_t gob_rows = 8u << l.block_height_log2;
            uint32_t nstrips = (l.hb + gob_rows - 1) / gob_rows;
            uint64_t gob_cols = ((uint64_t)l.wb * bsize + 63u) / 64u;
            uint64_t strip_sz = gob_cols * (512ull << l.block_height_log2);
            const uint8_t *src = (const uint8_t *)(uintptr_t)t->addr + layer * layer_size + l.offset;
            for (uint32_t by = 0; by < nstrips; by++)
                b->strip_hashes[idx++] = tex_hash_full(src + (uint64_t)by * strip_sz, strip_sz);
        }
    }
    b->strip_hashes_valid = true;
}

static bool bc_try_incremental_strip_upload(NvnTexture *t, TexBackend *b, uint32_t layers, uint32_t levels,
                                            uint64_t layer_size, uint32_t bsize, uint64_t total) {
    if (!b->image || !b->strip_hashes_valid || !b->strip_hashes) return false;
    uint32_t total_strips = 0;
    if (!bc_strip_count(t, layers, b->skip, levels, bsize, &total_strips) || total_strips > b->strip_hashes_cap)
        return false;
    static uint64_t *tmp_hashes;
    static uint8_t *tmp_dirty;
    static uint32_t tmp_cap;
    if (tmp_cap < total_strips) {
        uint64_t *nh = realloc(tmp_hashes, (size_t)total_strips * sizeof *nh);
        if (!nh) return false;
        tmp_hashes = nh;
        uint8_t *nd = realloc(tmp_dirty, (size_t)total_strips * sizeof *nd);
        if (!nd) return false;
        tmp_dirty = nd;
        tmp_cap = total_strips;
    }
    uint32_t idx = 0, dirty_strips = 0;
    uint64_t dirty_bytes = 0, total_bytes = 0, max_dirty_strip_sz = 0;
    for (uint32_t layer = 0; layer < layers; layer++) {
        for (uint32_t lv = b->skip; lv < levels; lv++) {
            LevelLayout l = tegra_level(&t->layout, lv);
            uint32_t gob_rows = 8u << l.block_height_log2;
            uint32_t nstrips = (l.hb + gob_rows - 1) / gob_rows;
            uint64_t gob_cols = ((uint64_t)l.wb * bsize + 63u) / 64u;
            uint64_t strip_sz = gob_cols * (512ull << l.block_height_log2);
            const uint8_t *src = (const uint8_t *)(uintptr_t)t->addr + layer * layer_size + l.offset;
            for (uint32_t by = 0; by < nstrips; by++) {
                uint64_t sh = tex_hash_full(src + (uint64_t)by * strip_sz, strip_sz);
                tmp_hashes[idx] = sh;
                bool dirty = (sh != b->strip_hashes[idx]);
                tmp_dirty[idx] = dirty ? 1 : 0;
                if (dirty) {
                    dirty_strips++;
                    dirty_bytes += strip_sz;
                    if (strip_sz > max_dirty_strip_sz) max_dirty_strip_sz = strip_sz;
                }
                total_bytes += strip_sz;
                idx++;
            }
        }
    }
    if (dirty_strips == 0) {
        // upload_texture_ex only invokes this path when h != old_data_hash; 0 dirty strips means
        // strip_hashes drifted out of sync with b->image (interleaved CPU write) -> force clean full upload.
        b->strip_hashes_valid = false;
        return false;
    }
    if (dirty_bytes * 4 >= total_bytes * 3) return false;  // >=75% changed: full upload is cheaper
    static uint8_t *strip_raw;
    static size_t strip_raw_cap;
    if (strip_raw_cap < (size_t)max_dirty_strip_sz) {
        uint8_t *nr = realloc(strip_raw, (size_t)max_dirty_strip_sz);
        if (!nr) return false;
        strip_raw = nr;
        strip_raw_cap = (size_t)max_dirty_strip_sz;
    }

    VkCommandBuffer cb = vk_upload_cmd();
    // v98: vk_upload_cmd() executes BEFORE main_cmd in submission order; only need copy+patch new VkImage
    // when b->image was ALREADY bound by an earlier draw/pass in this same submission (sampled_sub_seq == pend).
    bool mid_sub = vk_main_cmd_begun() && (b->sampled_sub_seq == vk_pending_seq());
    if (mid_sub) {
        VkImage old_img = b->image;
        VmaAllocation old_mem = b->mem;
        VkFormat old_fmt = b->format;
        uint32_t old_w = b->width, old_h = b->height, old_lv = b->levels, old_ly = b->layers;
        views_forget(b);
        b->image = VK_NULL_HANDLE;
        b->mem = VK_NULL_HANDLE;
        create_image(t, b);
        vk_defer_image(old_img, old_mem);
        bool shape_ok = (b->format == old_fmt && b->width == old_w && b->height == old_h &&
                         b->levels == old_lv && b->layers == old_ly);
        if (!shape_ok) {
            memset(tmp_dirty, 1, total_strips);
        } else {
            // Ensure any prior vkCmdCopyBufferToImage into old_img within this upload_cb (and new b->image init)
            // completes before vkCmdCopyImage reads old_img and writes b->image.
            if (g_vk.sync2) {
                VkMemoryBarrier2 mb = {
                    .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                    .srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                    .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
                    .dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                    .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
                };
                VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
                vkCmdPipelineBarrier2(cb, &di);
            } else {
                vk_full_barrier(cb);
            }
            uint32_t ci_idx = 0;
            bool copied_any = false;
            for (uint32_t layer = 0; layer < layers; layer++) {
                for (uint32_t lv = b->skip; lv < levels; lv++) {
                    LevelLayout l = tegra_level(&t->layout, lv);
                    uint32_t gob_rows = 8u << l.block_height_log2;
                    uint32_t nstrips = (l.hb + gob_rows - 1) / gob_rows;
                    uint32_t lvl_dirty = 0;
                    for (uint32_t by = 0; by < nstrips; by++) lvl_dirty += tmp_dirty[ci_idx + by];
                    ci_idx += nstrips;
                    if (lvl_dirty < nstrips) {
                        uint32_t il = lv - b->skip;
                        VkImageCopy ic = {
                            .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, il, layer, 1},
                            .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, il, layer, 1},
                            .extent = {level_w(b, il), level_h(b, il), 1},
                        };
                        vkCmdCopyImage(cb, old_img, VK_IMAGE_LAYOUT_GENERAL, b->image, VK_IMAGE_LAYOUT_GENERAL, 1, &ic);
                        copied_any = true;
                    }
                }
            }
            if (copied_any) {
                if (g_vk.sync2) {
                    VkMemoryBarrier2 mb = {
                        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                        .srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                        .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
                        .dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                        .dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
                    };
                    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
                    vkCmdPipelineBarrier2(cb, &di);
                } else {
                    vk_full_barrier(cb);
                }
            }
        }
    } else {
        __atomic_fetch_add(&b->view_gen, 1, __ATOMIC_RELEASE);
        if (g_vk.sync2) {
            VkMemoryBarrier2 mb = {
                .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                .srcAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                .dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                .dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
            };
            VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
            vkCmdPipelineBarrier2(cb, &di);
        } else {
            vk_full_barrier(cb);
        }
    }

    idx = 0;
    for (uint32_t layer = 0; layer < layers; layer++) {
        for (uint32_t lv = b->skip; lv < levels; lv++) {
            LevelLayout l = tegra_level(&t->layout, lv);
            uint32_t il = lv - b->skip;
            uint32_t gob_rows = 8u << l.block_height_log2;
            uint32_t nstrips = (l.hb + gob_rows - 1) / gob_rows;
            uint64_t gob_cols = ((uint64_t)l.wb * bsize + 63u) / 64u;
            uint64_t strip_sz = gob_cols * (512ull << l.block_height_log2);
            const uint8_t *src = (const uint8_t *)(uintptr_t)t->addr + layer * layer_size + l.offset;
            for (uint32_t by = 0; by < nstrips; by++, idx++) {
                if (!tmp_dirty[idx]) continue;
                uint32_t yb0 = by * gob_rows;
                uint32_t shb = l.hb - yb0 < gob_rows ? l.hb - yb0 : gob_rows;
                uint8_t *blocks = texture_scratch((uint64_t)l.wb * shb * bsize);
                // Snapshot strip once so tmp_hashes[idx] matches the exact bytes uploaded to b->image
                // even if TOTK's TexToGo streaming thread concurrently mutates guest RAM.
                memcpy(strip_raw, src + (uint64_t)by * strip_sz, (size_t)strip_sz);
                tmp_hashes[idx] = tex_hash_full(strip_raw, strip_sz);
                tegra_deswizzle(strip_raw, blocks, l.wb, shb, 1, bsize, l.block_height_log2, 0);
                uint64_t decode_ns = 0;
                uint64_t out_size = bc_upload_blocks_y(cb, b, blocks, l.wb, shb, yb0 * 4, bsize, il, layer, 0,
                                                       texture_trace_on() ? &decode_ns : NULL);
                texture_trace_record(TEX_TRACE_BC, (uint64_t)l.wb * shb * bsize, out_size, decode_ns);
            }
        }
    }
    memcpy(b->strip_hashes, tmp_hashes, (size_t)total_strips * sizeof(uint64_t));
    b->strip_hashes_valid = true;
    const uint8_t *mem = (const uint8_t *)(uintptr_t)t->addr;
    uint64_t post_h = tex_fast_hash() ? tex_hash_big(mem, total) : hash_full(mem, total);
    if (post_h != b->data_hash) {
        // Guest streaming thread wrote during strip upload: force immediate re-check on next frame while
        // keeping strip_hashes accurate for the exact snapshots uploaded above.
        b->data_hash = post_h ^ 1ull;
        __atomic_store_n(&b->check_suspect, 1, __ATOMIC_RELEASE);
    }
    static int diff_logs;
    if (diff_logs++ < 32) {
        LOG("[tex-diff] %ux%u fmt %#x (%llu KB): %u/%u strips dirty (%.2f/%.2f MB, %s%s)\n",
            t->width, t->height, t->format, (unsigned long long)(total >> 10),
            dirty_strips, total_strips, dirty_bytes / 1048576.0, total_bytes / 1048576.0,
            mid_sub ? "copy+patch" : "in-place", post_h != b->data_hash ? ", raced" : "");
    }
    return true;
}
#endif

static void upload_texture_ex(NvnTexture *t, TexBackend *b, bool has_prehash, uint64_t pre_h, uint64_t pre_sh, int pre_tp, bool force_upload) {
    if (!t->addr || t->target == 10) return;
    uint64_t frame = vk_frame_counter();
    // Linear textures (flag 0x40 / 0x10), array terrain clipmaps, and 2D terrain patch tiles (260x260) checked every
    // frame synchronously; CPU_UNCACHED every 2nd frame; ordinary static textures every 8th frame unless pool flush bumped wgen.
    static int lin_every = -1;
    if (lin_every < 0) lin_every = !getenv("LARECOMP_LIN_STAGGER");
    static int terrain_tile_sync = -1;
    if (terrain_tile_sync < 0) {
        const char *e = getenv("LARECOMP_TERRAIN_TILE_SYNC");
        terrain_tile_sync = !(e && strcmp(e, "0") == 0);
    }
    const FormatInfo *fi = t->layout.fmt;
    if (!fi || !fi->bpb) return;
    VkFmt mf = fmt_of(t->format);
    uint64_t total = tex_total_size(t, b);
    uint32_t cur_flush_seq = vk_pool_flush_seq();
    bool cpu_watched = !b->gpu_owned;
    uint32_t eff_flush_seq = cur_flush_seq;
    // v98: Check whether THIS texture's own heap range [t->addr, t->addr + total) was flushed since flush_seq_seen
    // (O(1) 256 KB chunk check) instead of invalidating all 1,985 textures on every unrelated CMD_UPDATE_UNIFORM_BUFFER!
    if (cpu_watched && cur_flush_seq != b->flush_seq_seen) {
        uint32_t safe_seq = cur_flush_seq;
        if (!vk_pool_range_flushed_since(t->addr, total, b->flush_seq_seen, &safe_seq)) {
            b->flush_seq_seen = safe_seq;
            eff_flush_seq = safe_seq;
        }
    }
    bool pool_maybe_dirty = b->wgen && b->pool_valid &&
                            ((b->pool_flags & NVN_POOL_FLAG_CPU_MASK) == NVN_POOL_FLAG_CPU_CACHED) &&
                            !(t->flags & 0x10) && eff_flush_seq != b->wgen &&
                            vk_pool_range_flushed_since(t->addr, total, b->wgen, NULL);
    bool is_array = (t->target == 4 || t->layout.layers > 1);
    bool is_terrain_tile = terrain_tile_is_260(terrain_tile_sync != 0, t->target, t->layout.layers, t->width, t->height);
    bool suspect_now = __atomic_load_n(&b->check_suspect, __ATOMIC_ACQUIRE) != 0;
    if (!force_upload && tex_same_frame_can_skip(b->uploaded, b->checked_frame, frame, suspect_now, pool_maybe_dirty,
                                                 eff_flush_seq, b->flush_seq_seen, cpu_watched))
        return;
    bool uncached_pool = b->pool_valid && ((b->pool_flags & NVN_POOL_FLAG_CPU_MASK) == NVN_POOL_FLAG_CPU_UNCACHED);
    uint64_t check_mask = (is_array || is_terrain_tile || (lin_every && (t->flags & 0x50))) ? 0u : (uncached_pool ? 1u : 7u);
    if (!force_upload && b->uploaded && !b->dynamic && !pool_maybe_dirty &&
        ((frame + ((uintptr_t)b >> 6)) & check_mask) && !suspect_now &&
        !(cpu_watched && eff_flush_seq != b->flush_seq_seen))
        return;
    b->checked_frame = frame;
    b->flush_seq_seen = eff_flush_seq;
    prof_tex_checks++;
    bool suspect = suspect_now && __atomic_exchange_n(&b->check_suspect, 0, __ATOMIC_ACQ_REL);
    if (terrain_tile_mark_dynamic_eager(t->flags, is_terrain_tile)) b->dynamic = true;
    if (full_hash_budget_frame != frame) { full_hash_budget_frame = frame; full_hash_budget = 4 << 20; }
    const uint8_t *mem = (const uint8_t *)(uintptr_t)t->addr;
    static int always_full = -1;
    if (always_full < 0) always_full = getenv("LARECOMP_TEX_FULLHASH") ? 1 : 0;
    bool full = force_upload || b->dynamic || !b->uploaded || always_full;
    bool identified_now = !b->tp;  // (button prompts / Hero Mode icon: re-uploaded when their look changes)
    if (identified_now) b->tp = has_prehash ? pre_tp : texpatch_marker(t);
    bool restyle = b->tp > 0 && b->uploaded && b->tp_gen != texpatch_generation();
    // The OS's page write tracking (exec.c vk_pages_changed, shared with the vertex cache): texture memory the CPU
    // hasn't written since the last check is not hashed at all (dynamic textures were fully hashed every frame,
    // ~2.4 MB a frame in the overworld). The periodic full hash stays as a safety net. LARECOMP_VK_TEX_WATCH=0: off.
    static int watch = -1;
    if (watch < 0) { const char *e = getenv("LARECOMP_VK_TEX_WATCH"); watch = !e || atoi(e) != 0; }
    // Pages the CPU wrote: hashed whole, never only sampled - the check below takes the written-since mark, so a change
    // a sample missed then was never seen again until the periodic full hash, which an 8 MB texture waits long for (the
    // budget): the font atlas (R8 2048x4096) kept new letters unseen, "Pr n esa de   r le" for "Princesa de Hyrule"
    // in the opening and "I  DE" for "FIM DE JOGO" (2026-11-14). LARECOMP_TEX_WATCH_FULL=0: sampled, as before.
    static int watch_full = -1;
    if (watch_full < 0) { const char *e = getenv("LARECOMP_TEX_WATCH_FULL"); watch_full = !e || atoi(e) != 0; }
    bool written = false;
    bool tracked = false;
    bool periodic = false;
    uint32_t watch_now = 0;
    bool watch_wp = false;
    bool watch_baseline = false;
    if (watch && !always_full) {
        uint32_t now = 0;
        int ch = vk_pages_changed_cached(t->addr, total, b->wgen, &now,
                                         &b->pool_gen, &b->pool_flags, &b->pool_valid, !(t->flags & 0x10));
#ifdef __ANDROID__
        // (no page tracking over this memory - the Mali BDA heap: the texture's own pages write-protected instead, for
        // the dynamic ones big enough that sampling them was the alternative; platform/android.c plat_tex_wp_check)
        extern int plat_tex_wp_check(int *slot, uint64_t addr, uint64_t size, uint64_t frame);
        // v98b: Default OFF (opt-in via LARECOMP_TEX_WP_STATIC=1). Hardware A/B on Find X8 5,816f journey proved
        // arming ~1,300 streaming static textures caused 3,780 VMA splits + 2,366 mprotect + 1,685 SIGSEGV faults/30s
        // (+6 to +14 ms/frame CPU regression & OplusCpuLimitManager mngLevel=2). Zero-syscall calm periodic backoff
        // below eliminates 80% of static unchanged hashes with 0 syscalls, 0 faults, and 0 VMAs.
        static int tex_wp_static = -1;
        if (tex_wp_static < 0) { const char *e = getenv("LARECOMP_TEX_WP_STATIC"); tex_wp_static = e && atoi(e) != 0; }
        bool wp = false;
        uint64_t wp_min = b->dynamic ? (32u << 10) : (64u << 10);
        if (ch < 0 && !now && b->wp_slot >= 0 && (b->dynamic || tex_wp_static) && total >= wp_min) {
            ch = plat_tex_wp_check(&b->wp_slot, t->addr, total, frame);
            wp = ch >= 0;
        }
        watch_wp = wp;
#endif
        watch_now = now;
        if (ch < 0 && now) {
            watch_baseline = true;
            full = true;
        }
        if (ch > 0 && watch_full) written = full = true;
        // (safety net: a full hash now and then - skip completely for CPU_NO_ACCESS pools, relax to 600 frames for
        // non-linear CPU_CACHED pools with FlushMappedRange tracking OR calm non-dynamic swizzled textures that passed
        // >=3 consecutive full hashes unchanged, keep 120 frames for dynamic/linear textures)
        static int calm_periodic = -1;
        if (calm_periodic < 0) { const char *e = getenv("LARECOMP_TEX_CALM_PERIODIC"); calm_periodic = !e || atoi(e) != 0; }
        uint32_t cpu_access = b->pool_valid ? (b->pool_flags & NVN_POOL_FLAG_CPU_MASK) : 0u;
        bool noaccess_pool = b->pool_valid && cpu_access == NVN_POOL_FLAG_CPU_NO_ACCESS;
        bool cached_pool = b->pool_valid && cpu_access == NVN_POOL_FLAG_CPU_CACHED && !(t->flags & 0x10);
        bool calm_static = calm_periodic && !b->dynamic && !(t->flags & 0x10) && b->same_run >= 3;
        uint64_t periodic_every = (cached_pool || calm_static) ? 600 : 120;
        periodic = !noaccess_pool && (frame - b->full_frame >= periodic_every) &&
                   (full_hash_budget >= total || full_hash_budget == (4u << 20));
        {   static int lw = -2, lh, n;  // LARECOMP_LOG_TEXWATCH=<w>x<h> (diagnosis): that texture's page checks
            static uint64_t wa0, wa1;  // (and those of every other texture over its memory)
            if (lw == -2) { const char *e = getenv("LARECOMP_LOG_TEXWATCH"); lw = e ? atoi(e) : 0; lh = e && strchr(e, 'x') ? atoi(strchr(e, 'x') + 1) : 0; }
            bool target = lw && t->width == (uint32_t)lw && t->height == (uint32_t)lh;
            if (target) wa0 = t->addr, wa1 = t->addr + total;
            bool over = !target && wa0 && t->addr < wa1 && t->addr + total > wa0;
            if ((target || over) && n++ < 4000) {
                uint64_t h = tex_hash_big(mem, total);
                LOG("[texwatch] frame %llu: %s %ux%u f%#x flags %#x @%llx+%llx: pages %d periodic %d dynamic %d calm-run %u, memory %s\n",
                    (unsigned long long)frame, target ? "atlas" : "OVER", t->width, t->height, t->format, t->flags,
                    (unsigned long long)t->addr, (unsigned long long)total, ch, periodic, b->dynamic, b->same_run,
                    h == b->data_hash ? "as uploaded" : "DIFFERS from the upload");
                // LARECOMP_DUMP_TEXWATCH=<frame>: from that frame, the texture's memory (level 0, linear) into the debug
                // folder each time it differs from the upload, 8 times at most (texwatch_<frame>.raw)
                static int dumps;
                const char *df = getenv("LARECOMP_DUMP_TEXWATCH"), *dir = getenv("LARECOMP_DEBUG_DIR");
                if (target && df && dir && frame >= (uint64_t)atoll(df) && h != b->data_hash && dumps < 8) {
                    LevelLayout l = tegra_level(&t->layout, 0);
                    uint64_t row = (uint64_t)l.wb * fi->bpb;
                    uint8_t *lin = malloc(row * l.hb);
                    if (lin) {
                        tegra_copy_region((uint8_t *)mem + l.offset, lin, row, row * l.hb, &l, fi->bpb, 0, 0, 0, l.wb, l.hb, 1, true);
                        char path[512];
                        snprintf(path, sizeof path, "%s/texwatch_%llu.raw", dir, (unsigned long long)frame);
                        FILE *f = fopen(path, "wb");
                        if (f) fwrite(lin, 1, row * l.hb, f), fclose(f), dumps++;
                        LOG("[texwatch] dumped %s (%ux%u blocks)\n", path, l.wb, l.hb);
                        free(lin);
                    }
                }
            }
        }
        if (ch >= 0) {
            tracked = true;
            if (!watch_wp) b->wgen = now;
            if (ch && b->discarded && tex_discard_mode() == 2) {  // (written after its bytes were zeroed: the rest of it reads zeros now)
                static int n;
                if (n++ < 60)
                    LOG("[discard] frame %llu: written after discard: %ux%ux%u fmt %#x levels %u layers %u flags %#x target %u at %llx+%llx\n",
                        (unsigned long long)frame, t->width, t->height, t->depth, t->format, t->layout.levels,
                        t->layout.layers, t->flags, t->target, (unsigned long long)t->addr, (unsigned long long)total);
            }
            if (!ch && !force_upload && b->uploaded && !restyle) {
                // v98: When hardware MMU write-protection (watch_wp) is physically armed and returned ch==0,
                // any CPU byte write triggers SIGSEGV immediately (0-frame lag) -> skip redundant periodic full-hashes!
                if (watch_wp || !periodic || !tex_periodic()) { prof_tex_watch_skips++; return; }
                if (b->dynamic) full_hash_budget = full_hash_budget > total ? full_hash_budget - total : 0;  // (the others took theirs below)
            }
        }
    } else {
        periodic = frame - b->full_frame >= 120 && (full_hash_budget >= total || full_hash_budget == (4u << 20));
    }
    if (!full && periodic) { full = true; full_hash_budget = full_hash_budget > total ? full_hash_budget - total : 0; }
    if (!force_upload && b->uploaded && (b->dynamic || is_terrain_tile) && !always_full && !restyle && !periodic && total <= TEX_SNAP_MAX_ONE) {
        prof_tex_snap_bytes += total;
        if (texture_unchanged(b, mem, total)) {
            if (watch_now && !watch_wp && !b->wgen) b->wgen = watch_now;
            return;
        }
    }
    bool fast = tex_fast_hash();  // (runtime/nvn/tex_hash.h; LARECOMP_TEX_FASTHASH=0: the previous hashes)
    // A large dynamic texture seen unchanged DYN_CALM full hashes in a row: hashed whole only every dyn_every frames
    // (spread by its address), and sampled in between - a sample that differs hashes it whole at once. Without page
    // write tracking (the placed heap) TOTK's cave hashed two of them every frame, ~25 MB: a 5120x5120 BC atlas that
    // changed once while loading, and a 2048x4096 R8 one (flags 0x14) that changed once in ~38 looks - ~1 GB per 2 s,
    // 97% unchanged (LARECOMP_VK_PROF, 2026-10-30). A change the sample misses shows up to dyn_every - 1 frames late.
    // LARECOMP_TEX_DYN_EVERY=<n> (1: every frame, as before); LARECOMP_AB=<frames>:texcalm alternates it.
    // Not for a linear texture (flags 0x10): those the CPU updates a piece at a time, and a sample misses a piece. That
    // R8 one is the font's glyph cache: the game draws new text once into a layout image of its own, so letters added
    // to the cache on a sampled frame stayed missing until the text changed - "Pr n esa de   r le" for "Princesa de
    // Hyrule" in the opening, "I  DE" for "FIM DE JOGO" (POCO, placed heap: no write tracking; 2026-11-14). It is hashed
    // whole when used, ~8 MB. LARECOMP_TEX_CALM_LINEAR=1: sampled as before.
    enum { DYN_CALM = 30 };
    static int dyn_every = -1, calm_linear = -1, calm_min_kb = -1;
    if (dyn_every < 0) {
        const char *e = getenv("LARECOMP_TEX_DYN_EVERY");
        dyn_every = e ? atoi(e) : 4;  // v100: unify Mali with Adreno (4 frames; linear/font textures remain excluded!)
    }
    if (calm_linear < 0) calm_linear = getenv("LARECOMP_TEX_CALM_LINEAR") && atoi(getenv("LARECOMP_TEX_CALM_LINEAR"));
    if (calm_min_kb < 0) {
        const char *e = getenv("LARECOMP_TEX_CALM_MIN_KB");
        calm_min_kb = e && atoi(e) > 0 ? atoi(e) : 2048;
    }
    uint64_t calm_min = (uint64_t)calm_min_kb << 10;
    extern int vk_ab(const char *what);
    extern bool vk_menu_close_warm_active(void);
    bool calm = !force_upload && fast && dyn_every > 1 && b->dynamic && b->uploaded && total >= calm_min && b->same_run >= DYN_CALM &&
                !restyle && !always_full && !written && !periodic && !watch_baseline && (calm_linear || !(t->flags & 0x10)) &&
                !vk_menu_close_warm_active() && vk_ab("texcalm") != 0;
    if (calm && (frame + ((uintptr_t)b >> 6)) % (uint64_t)dyn_every && tex_hash_sample(mem, total) == b->dyn_sample) {
        prof_tex_calm_bytes += total;
        return;
    }
    if (!full && !restyle) {
        prof_tex_samples++;
        // (a texture not seen changing: its sample on the helper thread, unless that already found it differing)
        if (fast && !suspect && b->uploaded && !b->dynamic && !is_array && !is_terrain_tile && tex_check_thread_on() &&
            tex_check_queue(b, mem, total, b->sample_hash))
            return;
        uint64_t sh = has_prehash ? pre_sh : (fast ? tex_hash_sample(mem, total) : fnv_sample(mem, total));
        if (sh == b->sample_hash) return;
    }
    prof_tex_full++; prof_tex_full_bytes += total; if (b->dynamic) prof_tex_dyn++;
    {   // (LARECOMP_DRV_TIMES' line: whole hashes by size - under 256 KB, to 2 MB, more - and bytes)
        extern uint64_t drvt_tex_full[3], drvt_tex_full_bytes;
        drvt_tex_full[total < (256u << 10) ? 0 : total < (2u << 20) ? 1 : 2]++, drvt_tex_full_bytes += total;
    }
    uint64_t h = has_prehash ? pre_h : (fast ? tex_hash_big(mem, total) : hash_full(mem, total)), last_full = b->full_frame,
             old_sample = b->sample_hash;
    b->full_frame = frame;
    if (watch_now && !watch_wp && !b->wgen) b->wgen = watch_now;
    // (the sample is only compared while the texture isn't dynamic, and a dynamic one stays so: none for those)
    if (!fast) b->sample_hash = has_prehash ? pre_sh : fnv_sample(mem, total);
    else if (!b->dynamic && !(b->uploaded && h != b->data_hash)) b->sample_hash = has_prehash ? pre_sh : tex_hash_sample(mem, total);
    {   // LARECOMP_LOG_TEX_DYN=1 (diagnosis): the large textures hashed whole every frame, and whether they changed
        static int on = -1, n;
        if (on < 0) on = getenv("LARECOMP_LOG_TEX_DYN") != NULL;
        if (on && b->dynamic && total >= (1u << 20) && n < 400 && !(frame % 30)) {
            n++;
            LOG("[texdyn] frame %llu: %ux%ux%u fmt %#x flags %#x target %u levels %u at %llx+%llx %s%s\n", (unsigned long long)frame,
                t->width, t->height, t->depth, t->format, t->flags, t->target, t->levels, (unsigned long long)t->addr,
                (unsigned long long)total, h == b->data_hash ? "unchanged" : "CHANGED", b->gpu_owned ? " gpu-owned" : "");
        }
    }
    if (written && b->uploaded && h != b->data_hash) {  // (a change the samples alone would have missed)
        static int n;
        uint64_t sh = fast ? tex_hash_sample(mem, total) : fnv_sample(mem, total);
        if (sh == (b->dynamic && total >= calm_min && fast ? b->dyn_sample : old_sample) && n++ < 12)
            LOG("[tex] CPU-written %ux%u fmt %#x flags %#x (%llu KB): a change its samples missed, uploaded now\n", t->width,
                t->height, t->format, t->flags, (unsigned long long)(total >> 10));
    }
    // v100: Update same_run for calm non-dynamic swizzled textures too (previously gated on b->dynamic only,
    // which prevented calm_static's 600-frame periodic backoff from ever activating!).
    if (fast && (b->dynamic ? total >= calm_min : !(t->flags & 0x10))) {
        b->same_run = b->uploaded && h == b->data_hash ? (b->same_run < 0xFFFF ? b->same_run + 1 : b->same_run) : 0;
        if (b->dynamic) b->dyn_sample = tex_hash_sample(mem, total);
    }
    if (!force_upload && b->discarded && h == b->disc_hash && !restyle) return;  // (its zero pages, as discarded: nothing new)
    if (!force_upload && b->uploaded && h == b->data_hash && !restyle) { prof_tex_same_bytes += total; return; }
    if (!b->uploaded && tex_discard_mode() == 2 && tex_alias_logs < 40) {  // (a new texture over discarded bytes: it reads zeros)
        for (int i = 0; i < g_nlive; i++) {
            NvnTexture *e = g_live[i];
            TexBackend *eb = e ? e->backend : NULL;
            if (!eb || eb == b || !eb->discarded || !e->addr) continue;
            uint64_t ee = e->addr + tex_total_size(e, eb);
            if (e->addr >= t->addr + total || ee <= t->addr) continue;
            tex_alias_logs++;
            LOG("[discard] frame %llu: %ux%ux%u fmt %#x levels %u at %llx+%llx first uploaded over the discarded %ux%ux%u fmt "
                "%#x levels %u at %llx+%llx\n", (unsigned long long)frame, t->width, t->height, t->depth, t->format,
                t->layout.levels, (unsigned long long)t->addr, (unsigned long long)total, e->width, e->height, e->depth,
                e->format, e->layout.levels, (unsigned long long)e->addr, (unsigned long long)(ee - e->addr));
            break;
        }
    }
    if (b->uploaded && h != b->data_hash && !b->dynamic && !always_full) {
        // LARECOMP_LOG_TEX_MISS=1 (diagnosis): a change the sampled check didn't see, found by the periodic full hash -
        // the texture showed its old contents meanwhile (the stretched-terrain curtains after a tower: gone with
        // LARECOMP_TEX_FULLHASH=1, 2026-10-26)
        static int on = -1, n;
        if (on < 0) on = getenv("LARECOMP_LOG_TEX_MISS") != NULL;
        if (on && n++ < 200)
            LOG("[texmiss] frame %llu: %ux%ux%u fmt %#x flags %#x target %u levels %u at %llx+%llx changed, found %llu frames "
                "after the last full hash; the samples %s\n", (unsigned long long)frame, t->width, t->height, t->depth,
                t->format, t->flags, t->target, t->levels, (unsigned long long)t->addr, (unsigned long long)total,
                (unsigned long long)(frame - last_full), b->sample_hash == old_sample ? "unchanged (missed)" : "changed");
    }
    if (b->uploaded && h != b->data_hash) b->dynamic = true;
    // new contents (the game reused the memory for another image, or the data arrived after the first check): which
    // known texture it is, if any, is decided again before this upload patches it
    if (!identified_now && h != b->data_hash) b->tp = texpatch_marker(t);
    if (b->tp > 0) b->tp_gen = texpatch_generation();
    {   // LARECOMP_LOG_STALE_UPLOAD=1 (diagnosis): an upload from guest memory that a render target the GPU drew into
        // covers - its object's own image, where the drawing never reaches memory: the texture reads what was there
        // before (MacNativeGames PR #511: BOTW's terrain height map, drawn through one object and sampled through
        // another, kept zeros - Link's feet under the ground). Each pair once, 60 at most. =<frame> (above 1): from that
        // frame on (the weapon wheel's icons, #76, come long after the terrain's height maps fill the 60)
        static long on = -1;
        static int n;
        if (on < 0) on = getenv("LARECOMP_LOG_STALE_UPLOAD") ? atol(getenv("LARECOMP_LOG_STALE_UPLOAD")) : 0;
        for (int i = 0; on && (long)frame >= on && n < 60 && i < g_nlive; i++) {
            NvnTexture *e = g_live[i];
            if (e == t || !e->addr || !e->backend || !((TexBackend *)e->backend)->gpu_owned) continue;
            uint64_t ee = e->addr + tex_total_size(e, (TexBackend *)e->backend);
            if (e->addr >= t->addr + total || ee <= t->addr) continue;
            n++;
            LOG("[stale] frame %llu: %ux%u fmt %#x flags %#x at %llx+%llx uploaded from memory under the drawn target "
                "%ux%u fmt %#x flags %#x at %llx+%llx\n", (unsigned long long)frame, t->width, t->height, t->format, t->flags,
                (unsigned long long)t->addr, (unsigned long long)total, e->width, e->height, e->format, e->flags,
                (unsigned long long)e->addr, (unsigned long long)(ee - e->addr));
        }
    }
    bool was_uploaded = b->uploaded;
    b->data_hash = h;
    b->uploaded = true;
    if (t->format != 0x34) b->is_revz = false;  // CPU upload replaces image contents with standard data
#ifdef __ANDROID__
    if (b->format != mf.vf && !b->astc_bw && !b->bc_vf) return;  // unsupported format: nothing sensible to copy
#else
    if (b->format != mf.vf && !b->astc_bw) return;  // unsupported format: nothing sensible to copy
#endif
    uint32_t layers = t->layout.layers ? t->layout.layers : 1;
    if (layers > b->layers && b->depth == 1) layers = b->layers;
    uint64_t layer_size = tegra_layer_size(&t->layout);
    // Linear render targets use the row alignment reported by device property 57, just as CPU writeback does.
    // Their builder stride is not authoritative. TotK's 260-wide R16 height maps have 520 useful bytes per row
    // but a 640-byte pitch; treating them as packed rows feeds unrelated heights to the displacement shader.
    extern uint64_t nvn_linear_rt_pitch(uint64_t row_bytes);
    bool linear = (t->flags & 0x50) != 0;
#define LIN_STRIDE(row_bytes) ((t->flags & 0x10) ? t->stride : nvn_linear_rt_pitch(row_bytes))
    uint32_t levels = t->layout.levels < b->levels + b->skip ? t->layout.levels : b->levels + b->skip;  // (guest levels; b->skip: the image starts at that one)
#ifdef __ANDROID__
    if (was_uploaded && !force_upload && bc_strip_diff_eligible(t, b, total, linear) &&
        bc_try_incremental_strip_upload(t, b, layers, levels, layer_size, fi->bpb, total))
        return;
#endif
    // Mid-submission replacement: upload_cb executes BEFORE main_cb draws! Retire the old VkImage onto
    // dead[] and allocate a fresh VkImage so earlier draws in main_cb still read the old contents while
    // subsequent draws bind the fresh uploaded image cleanly.
    if ((was_uploaded || b->gpu_owned) && b->image && vk_main_cmd_begun()) {
        destroy_image(b);
        create_image(t, b);
    } else {
        __atomic_fetch_add(&b->view_gen, 1, __ATOMIC_RELEASE);
    }
    VkCommandBuffer cb = vk_upload_cmd();
    for (uint32_t layer = 0; layer < layers; layer++) {
        for (uint32_t lv = b->skip; lv < levels; lv++) {
            LevelLayout l = tegra_level(&t->layout, lv);
            uint32_t il = lv - b->skip;  // (the image's level)
            if (b->astc_bw) {  // blocks -> linear block rows -> RGBA8 texels
                const uint8_t *src = (const uint8_t *)(uintptr_t)t->addr + layer * layer_size + l.offset;
                uint8_t *blocks = texture_scratch((uint64_t)l.wb * l.hb * 16);
                if (linear) for (uint32_t y = 0; y < l.hb; y++) memcpy(blocks + (uint64_t)y * l.wb * 16, src + (uint64_t)y * LIN_STRIDE(l.wb * 16), l.wb * 16);
                else tegra_deswizzle(src, blocks, l.wb, l.hb, 1, 16, l.block_height_log2, l.block_depth_log2);
                if (b->tp > 0 && layer == 0) texpatch_apply(b->tp - 1, lv, blocks, l.w, l.h, l.wb * 16);
                VkSpan s = vk_transient((uint64_t)l.w * l.h * 4, 16);
                uint64_t decode_start = texture_trace_on() ? SDL_GetTicksNS() : 0;
                astc_decode_ldr(blocks, l.w, l.h, b->astc_bw, b->astc_bh, b->astc_srgb, s.ptr);
                uint64_t decode_ns = decode_start ? SDL_GetTicksNS() - decode_start : 0;
                VkBufferImageCopy rg = {.bufferOffset = s.off, .bufferRowLength = l.w, .bufferImageHeight = l.h,
                                        .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, il, layer, 1},
                                        .imageExtent = {l.w < level_w(b, il) ? l.w : level_w(b, il), l.h < level_h(b, il) ? l.h : level_h(b, il), 1}};
                vk_dl_note_upload((void *)b->image, rg.imageExtent.width, rg.imageExtent.height, rg.imageSubresource.mipLevel);
                vkCmdCopyBufferToImage(cb, s.buf, b->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
                texture_trace_record(TEX_TRACE_ASTC, (uint64_t)l.wb * l.hb * 16, (uint64_t)l.w * l.h * 4, decode_ns);
                continue;
            }
#ifdef __ANDROID__
            if (b->bc_vf) {  // blocks -> linear block rows -> texels (bc_upload_blocks)
                uint32_t bsize = fi->bpb;
                const uint8_t *src = (const uint8_t *)(uintptr_t)t->addr + layer * layer_size + l.offset;
                uint8_t *blocks = texture_scratch((uint64_t)l.wb * l.hb * bsize);
                if (linear) for (uint32_t y = 0; y < l.hb; y++) memcpy(blocks + (uint64_t)y * l.wb * bsize, src + (uint64_t)y * LIN_STRIDE(l.wb * bsize), l.wb * bsize);
                else tegra_deswizzle(src, blocks, l.wb, l.hb, 1, bsize, l.block_height_log2, l.block_depth_log2);
                if (b->tp > 0 && layer == 0) texpatch_apply(b->tp - 1, lv, blocks, l.w, l.h, l.wb * bsize);
                uint64_t decode_ns = 0;
                uint64_t out_size = bc_upload_blocks(cb, b, blocks, l.wb, l.hb, bsize, il, layer, 0, texture_trace_on() ? &decode_ns : NULL);
                texture_trace_record(TEX_TRACE_BC, (uint64_t)l.wb * l.hb * bsize, out_size, decode_ns);
                continue;
            }
#endif
            uint32_t row = l.wb * fi->bpb;
            uint64_t sz = (uint64_t)row * l.hb * l.d;
            bool expand = mf.expand_rgb && fi->bpb == 3;
            uint32_t out_row = expand ? l.wb * 4 : row;
            VkSpan s = vk_transient((uint64_t)out_row * l.hb * l.d, 16);
            uint8_t *lin = expand ? texture_scratch(sz) : s.ptr;
            const uint8_t *src = (const uint8_t *)(uintptr_t)t->addr + layer * layer_size + l.offset;
            if (linear) {
                for (uint32_t y = 0; y < l.hb; y++) memcpy(lin + (uint64_t)y * row, src + (uint64_t)y * LIN_STRIDE(row), row);
            } else {
                tegra_deswizzle(src, lin, l.wb, l.hb, l.d, fi->bpb, l.block_height_log2, l.block_depth_log2);
            }
            {   // LARECOMP_DUMP_TEX=<w>x<h>x<d>,<path prefix>: level 0 of each upload of that shape, guest bytes (.raw)
                // and deswizzled (.lin), the first 8 (diagnosis)
                static int dw = -1, dh, dd, ndump;
                static char dpre[256];
                if (dw < 0) {
                    dw = 0;
                    const char *e = getenv("LARECOMP_DUMP_TEX");
                    if (e && sscanf(e, "%dx%dx%d,%255s", &dw, &dh, &dd, dpre) != 4) dw = 0;
                }
                if (dw && lv == 0 && layer == 0 && (int)t->width == dw && (int)t->height == dh && (int)t->depth == dd &&
                    ndump < 8) {
                    char p[300];
                    snprintf(p, sizeof p, "%s%d.lin", dpre, ndump);
                    FILE *f = fopen(p, "wb");
                    if (f) { fwrite(lin, 1, sz, f); fclose(f); }
                    snprintf(p, sizeof p, "%s%d.raw", dpre, ndump);
                    f = fopen(p, "wb");
                    if (f) { fwrite(src, 1, tegra_level(&t->layout, 0).offset + tegra_layer_size(&t->layout), f); fclose(f); }
                    LOG("[tex] dump %d: %ux%ux%u fmt %#x bh %u bd %u linear %d at %llx -> %s\n", ndump, t->width, t->height,
                        t->depth, t->format, l.block_height_log2, l.block_depth_log2, linear, (unsigned long long)t->addr, p);
                    ndump++;
                }
            }
            {   // LARECOMP_LOG_ASTC_ZERO=1 (diagnosis): ASTC levels uploaded with all-zero blocks, which decode to the
                // error colour (magenta) - storage nothing filled (TOTK's mips, while nvnTextureGetViewOffset said 0)
                static int lz = -1, nlz;
                if (lz < 0) lz = getenv("LARECOMP_LOG_ASTC_ZERO") != NULL;
                if (lz && t->format >= 0x79 && t->format <= 0x94 && layer == 0 && nlz < 400) {
                    static const uint8_t z16[16];
                    uint64_t n = (uint64_t)l.wb * l.hb * l.d, nz = 0;
                    for (uint64_t i = 0; i < n; i++) nz += !memcmp(lin + i * 16, z16, 16);
                    if (nz) {
                        nlz++;
                        LOG("[tex] astc zero blocks: %ux%u fmt %#x level %u/%u: %llu of %llu (at %llx, frame %llu)\n", t->width,
                            t->height, t->format, lv, levels, (unsigned long long)nz, (unsigned long long)n,
                            (unsigned long long)t->addr, (unsigned long long)renderer_present_count());
                    }
                }
            }
            if (b->tp > 0 && layer == 0) texpatch_apply(b->tp - 1, lv, lin, l.w, l.h, row);
            if (expand) {  // RGB8 -> RGBA8
                uint8_t *o = s.ptr;
                uint64_t n = (uint64_t)l.wb * l.hb * l.d;
                for (uint64_t i = 0; i < n; i++) { o[i * 4] = lin[i * 3]; o[i * 4 + 1] = lin[i * 3 + 1]; o[i * 4 + 2] = lin[i * 3 + 2]; o[i * 4 + 3] = 255; }
            }
            uint32_t w = l.w, hh = l.h, d = l.d;
            // the copy stays inside the image's level: a texture allocated at the internal resolution (16:9, render
            // target sized) can still be filled from the CPU - the save slots' screenshots on the title screen. Its
            // full-size data overran the scaled image (only the width was clamped): GPU writes past the allocation,
            // a device loss below 1x after a seed switch.
            if (w > level_w(b, il)) w = level_w(b, il);
            if (hh > level_h(b, il)) hh = level_h(b, il);
            VkBufferImageCopy rg = {.bufferOffset = s.off, .bufferRowLength = l.wb * fi->bw, .bufferImageHeight = l.hb * fi->bh,
                                    .imageSubresource = {b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : b->aspect, il,
                                                         b->depth > 1 ? 0 : layer, 1},
                                    .imageExtent = {w, b->base_type == VK_IMAGE_VIEW_TYPE_1D || b->base_type == VK_IMAGE_VIEW_TYPE_1D_ARRAY ? 1 : hh,
                                                    b->depth > 1 ? d : 1}};
            if (b->aspect == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) continue;  // packed D/S: no CPU layout
            if (b->scalable && b->aspect == VK_IMAGE_ASPECT_COLOR_BIT && b->depth == 1 &&
                (l.w != level_w(b, il) || l.h != level_h(b, il))) {  // (guest-size texels into a scaled allocation)
                upload_scaled(cb, b, s, rg, l.w, l.h);
                continue;
            }
            vk_dl_note_upload((void *)b->image, rg.imageExtent.width, rg.imageExtent.height, rg.imageSubresource.mipLevel);
                vkCmdCopyBufferToImage(cb, s.buf, b->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
            texture_trace_record(TEX_TRACE_NATIVE, sz, (uint64_t)out_row * l.hb * l.d, 0);
        }
    }
#ifdef __ANDROID__
    if (bc_strip_diff_eligible(t, b, total, linear)) {
        uint64_t post_h = fast ? tex_hash_big(mem, total) : hash_full(mem, total);
        if (post_h == h) {
            bc_populate_strip_hashes(t, b, layers, levels, layer_size, fi->bpb);
        } else {
            // Guest TexToGo streaming thread mutated RAM during full upload: do NOT populate strip_hashes
            // with post-upload bytes that were not uploaded to b->image; schedule immediate re-upload next frame.
            b->strip_hashes_valid = false;
            b->data_hash = post_h ^ 1ull;
            __atomic_store_n(&b->check_suspect, 1, __ATOMIC_RELEASE);
        }
    } else {
        b->strip_hashes_valid = false;
    }
#endif
#ifdef __ANDROID__
    // (low RAM: tex_discard) its guest bytes back to the OS: the whole pages inside it, once its
    // contents are in the image (the copies above took them). Not dynamic, linear, drawn-into or restyled ones.
    if (tex_discard() && tracked && !b->pool_valid && !b->dynamic && !linear && b->rs_group == RS_NONE && !b->gpu_owned &&
        !b->scalable && b->tp <= 0 && total >= (64u << 10)) {
        uint64_t lo = (t->addr + 0xFFF) & ~0xFFFull, hi = (t->addr + total) & ~0xFFFull;
        bool zero = tex_discard_mode() == 2;
        static int pageout = 1;  // (MADV_PAGEOUT refused once - EINVAL, an older kernel: MADV_COLD from then on)
        int adv = zero ? MADV_DONTNEED : pageout ? MADV_PAGEOUT : MADV_COLD;
        int r = hi > lo ? madvise((void *)(uintptr_t)lo, hi - lo, adv) : -1;
        if (r && !zero && pageout && hi > lo && errno == EINVAL) {
            pageout = 0;
            LOG("[vk] textures: MADV_PAGEOUT not supported, MADV_COLD instead\n");
            r = madvise((void *)(uintptr_t)lo, hi - lo, MADV_COLD);
        }
        if (!r) {
            if (!b->discarded) tex_discarded_bytes += hi - lo;
            b->discarded = true;
            if (zero) {
                b->disc_hash = hash_full(mem, total);
                b->sample_hash = fnv_sample(mem, total);
            } else
                b->disc_hash = h;  // (the contents stay: reading them now would only bring the pages straight back)
        }
    }
#endif
}

// ---- CPU writes into a texture the GPU owns. A texture drawn into (or copied into) on the GPU is no longer uploaded
// from memory: its image holds what the GPU made. But the game also writes texels into some of those with the CPU
// (nvnTextureWriteTexels): TOTK's Game Over title came out "I DE" for "FIM DE JOGO" - only the letters already in
// its glyph texture showed, the new ones never reached the image (2026-11-14). objects.c texels_region tells the
// rectangle it wrote (game thread); its next use on the render thread (vk_tex) sends that rectangle up from memory -
// only it, so what the GPU drew elsewhere stays. Texels that need a decode (ASTC, BC on Mali, RGB8) or several levels
// written: the whole texture from memory. LARECOMP_NO_TEXEL_WRITES=1: off, as before.
// (cw_mu declared above texture_destroyed_now)
uint32_t g_tex_cw_pending;
static void tex_flush_cw_serialized(void *arg) {
    vk_tex_flush_pending_writes((NvnTexture *)arg);
}
void renderer_texels_written(NvnTexture *t, uint32_t level, uint32_t layer0, uint32_t nlayers, uint32_t xb, uint32_t yb,
                             uint32_t wb, uint32_t hb, uint32_t z0, uint32_t nz) {
    static int off = -1;
    if (off < 0) off = getenv("LARECOMP_NO_TEXEL_WRITES") != NULL;
    if (off || !t || !wb || !hb || !nlayers || !nz) return;
    pthread_mutex_lock(&pending_lock);
    TexBackend *b = (TexBackend *)t->backend;
    bool ready = b && atomic_load_explicit(&b->gpu_owned, memory_order_acquire) && b->image != VK_NULL_HANDLE;
    pthread_mutex_unlock(&pending_lock);
    if (!ready) return;  // (not drawn: the memory checks find it)
    TexCwRect rec = {.lv = level, .l0 = layer0, .l1 = layer0 + nlayers - 1, .x0 = xb, .y0 = yb,
                     .x1 = xb + wb, .y1 = yb + hb, .z0 = z0, .z1 = z0 + nz};
    for (int attempt = 0; attempt < 2; attempt++) {
        pthread_mutex_lock(&cw_mu);
        if (!b->cw_rects_dyn && b->cw_nrects < 16) {
            b->cw_rects_inline[b->cw_nrects++] = rec;
            if (!b->cw) __atomic_fetch_add(&g_tex_cw_pending, 1u, __ATOMIC_RELEASE);
            __atomic_store_n(&b->cw, 1, __ATOMIC_RELEASE);
            __atomic_fetch_add(&b->view_gen, 1, __ATOMIC_RELEASE);
            pthread_mutex_unlock(&cw_mu);
            break;
        }
        uint32_t need = b->cw_nrects + 1;
        bool room = need <= b->cw_cap && b->cw_rects_dyn != NULL;
        if (!room) {
            uint32_t ncap = b->cw_cap ? b->cw_cap * 2 : 32;
            if (ncap < need) ncap = need;
            TexCwRect *nb = b->cw_rects_dyn ? realloc(b->cw_rects_dyn, (size_t)ncap * sizeof *nb)
                                            : malloc((size_t)ncap * sizeof *nb);
            if (nb) {
                if (!b->cw_rects_dyn && b->cw_nrects)
                    memcpy(nb, b->cw_rects_inline, (size_t)b->cw_nrects * sizeof *nb);
                b->cw_rects_dyn = nb;
                b->cw_cap = ncap;
                room = true;
            }
        }
        if (room) {
            b->cw_rects_dyn[b->cw_nrects++] = rec;
            if (!b->cw) __atomic_fetch_add(&g_tex_cw_pending, 1u, __ATOMIC_RELEASE);
            __atomic_store_n(&b->cw, 1, __ATOMIC_RELEASE);
            __atomic_fetch_add(&b->view_gen, 1, __ATOMIC_RELEASE);
            pthread_mutex_unlock(&cw_mu);
            break;
        }
        pthread_mutex_unlock(&cw_mu);
        // On rect-list growth OOM, flush already-queued exact rects synchronously on the render thread
        // so cw_rects empties back to 0 without EVER clobbering GPU-owned pixels with a full-RAM upload!
        if (attempt == 0) vk_run_serialized(tex_flush_cw_serialized, t);
    }
    static int nlog;
    if (nlog++ < 12)
        LOG("[tex] texels written into a GPU-drawn %ux%u fmt %#x: level %u, %ux%u blocks at %u,%u - sent up on its next use\n",
            t->width, t->height, t->format, level, wb, hb, xb, yb);
}
static void upload_texture(NvnTexture *t, TexBackend *b) {
    upload_texture_ex(t, b, false, 0, 0, 0, false);
}
static void upload_scaled_subrect(VkCommandBuffer cb, TexBackend *b, VkSpan s, uint32_t il, uint32_t layer,
                                  uint32_t px, uint32_t py, uint32_t w, uint32_t h, uint32_t guest_w, uint32_t guest_h) {
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = b->format,
                            .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                            .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VkImage img = VK_NULL_HANDLE;
    VmaAllocation mem = NULL;
    if (vmaCreateImage(g_vk.vma, &ci, &ai, &img, &mem, NULL) != VK_SUCCESS) return;
    VkImageMemoryBarrier2 bar = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                                 .srcStageMask = VK_PIPELINE_STAGE_2_NONE, .dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                                 .dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                 .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                                 .image = img, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkDependencyInfo dep = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &bar};
    vkCmdPipelineBarrier2(cb, &dep);
    VkBufferImageCopy rg = {.bufferOffset = s.off, .bufferRowLength = w, .bufferImageHeight = h,
                            .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {w, h, 1}};
    vkCmdCopyBufferToImage(cb, s.buf, img, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
    vk_full_barrier(cb);
    uint32_t dw = level_w(b, il), dh = level_h(b, il);
    int32_t dx0 = (int32_t)((uint64_t)px * dw / (guest_w ? guest_w : 1));
    int32_t dy0 = (int32_t)((uint64_t)py * dh / (guest_h ? guest_h : 1));
    int32_t dx1 = (int32_t)(((uint64_t)(px + w) * dw + (guest_w ? guest_w : 1) - 1) / (guest_w ? guest_w : 1));
    int32_t dy1 = (int32_t)(((uint64_t)(py + h) * dh + (guest_h ? guest_h : 1) - 1) / (guest_h ? guest_h : 1));
    if (dx1 <= dx0) dx1 = dx0 + 1;
    if (dy1 <= dy0) dy1 = dy0 + 1;
    if ((uint32_t)dx1 > dw) dx1 = (int32_t)dw;
    if ((uint32_t)dy1 > dh) dy1 = (int32_t)dh;
    VkImageBlit bl = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .srcOffsets = {{0, 0, 0}, {(int32_t)w, (int32_t)h, 1}},
                      .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, il, layer, 1},
                      .dstOffsets = {{dx0, dy0, 0}, {dx1, dy1, 1}}};
    bool lin = format_supports(b->format, VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT);
    vkCmdBlitImage(cb, img, VK_IMAGE_LAYOUT_GENERAL, b->image, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, lin ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
    vk_full_barrier(cb);
    vk_defer_image(img, mem);
}
static void upload_texels_written(NvnTexture *t, TexBackend *b, bool can_end_pass) {
    TexCwRect inline_rects[16];
    TexCwRect *rects = inline_rects;
    TexCwRect *dyn_rects = NULL;
    pthread_mutex_lock(&cw_mu);
    uint8_t cw = b->cw;
    uint32_t nrects = b->cw_nrects;
    if (cw == 1 && nrects) {
        if (b->cw_rects_dyn) {
            dyn_rects = b->cw_rects_dyn;
            rects = dyn_rects;
            b->cw_rects_dyn = NULL;
            b->cw_cap = 0;
        } else {
            if (nrects > 16) nrects = 16;
            memcpy(inline_rects, b->cw_rects_inline, (size_t)nrects * sizeof inline_rects[0]);
        }
    }
    if (cw) {
        __atomic_store_n(&b->cw, 0, __ATOMIC_RELEASE);
        __atomic_fetch_sub(&g_tex_cw_pending, 1u, __ATOMIC_RELEASE);
    }
    b->cw_nrects = 0;
    pthread_mutex_unlock(&cw_mu);
    if (!cw) { free(dyn_rects); return; }
    const FormatInfo *fi = t->layout.fmt;
    VkFmt mf = fmt_of(t->format);
    bool is_3d = b->depth > 1;
    bool can_subrect = cw == 1 && nrects > 0 && fi && fi->bpb &&
                       b->aspect != (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT) &&
                       (b->format == mf.vf || (!is_3d && (b->astc_bw != 0 ||
#ifdef __ANDROID__
                        b->bc_vf != 0 ||
#endif
                        fi->bpb == 3)));
    if (!can_subrect) {  // never overwrite untouched GPU-owned pixels/layers/mips on unstageable combined DS!
        free(dyn_rects);
        if (atomic_load_explicit(&b->gpu_owned, memory_order_acquire)) {
            static int nlog_unsup;
            if (nlog_unsup++ < 8)
                LOG("[tex] WriteTexels sub-rect skipped on GPU-owned %ux%ux%u fmt %#x aspect %#x (preserving GPU pixels)\n",
                    t->width, t->height, t->depth, t->format, b->aspect);
            return;
        }
        b->dynamic = true;
        upload_texture_ex(t, b, false, 0, 0, 0, true);
        return;
    }
    if (t->format != 0x34) b->is_revz = false;  // CPU WriteTexels upload is standard (non-revz) data
    uint64_t layer_size = tegra_layer_size(&t->layout);
    uint32_t layers = b->layers ? b->layers : 1;
    bool linear = (t->flags & 0x50) != 0;
    bool scaled = b->scalable && (b->width != t->width || b->height != t->height);
    extern uint64_t nvn_linear_rt_pitch(uint64_t row_bytes);
    // Mid-submission partial update into a GPU-owned image: whenever main_cb has begun and we are not
    // mid-render-pass (can_end_pass == true), record onto main_cb after vk_full_barrier so earlier draws
    // into `t` on main_cb execute BEFORE this CPU update, and subsequent draws/copies see the update!
    bool in_main = can_end_pass && vk_main_cmd_begun();
    VkCommandBuffer cb;
    if (in_main) {
        vk_end_pass();
        cb = vk_cmd();
        vk_full_barrier(cb);
    } else {
        cb = vk_upload_cmd();
    }
    VkImageAspectFlags asp = b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : b->aspect;
    for (uint32_t ri = 0; ri < nrects; ri++) {
        uint32_t lv = rects[ri].lv, l0 = rects[ri].l0, l1 = rects[ri].l1;
        uint32_t x0 = rects[ri].x0, y0 = rects[ri].y0, x1 = rects[ri].x1, y1 = rects[ri].y1;
        if (lv < b->skip || lv >= t->layout.levels) continue;
        LevelLayout l = tegra_level(&t->layout, lv);
        if (x1 > l.wb) x1 = l.wb;
        if (y1 > l.hb) y1 = l.hb;
        if (x0 >= x1 || y0 >= y1) continue;
        uint32_t wb = x1 - x0, hb = y1 - y0, il = lv - b->skip;
        uint64_t row = (uint64_t)wb * fi->bpb;
        uint32_t px = x0 * fi->bw, py = y0 * fi->bh, w = wb * fi->bw, h = hb * fi->bh;
        uint32_t gw = l.w ? l.w : 1, gh = l.h ? l.h : 1;
        if (px + w > gw) w = gw > px ? gw - px : 0;
        if (py + h > gh) h = gh > py ? gh - py : 0;
        if (!scaled) {
            if (px + w > level_w(b, il)) w = level_w(b, il) > px ? level_w(b, il) - px : 0;
            if (py + h > level_h(b, il)) h = level_h(b, il) > py ? level_h(b, il) - py : 0;
        }
        if (!w || !h) continue;
        uint64_t lin_stride = (t->flags & 0x10) ? t->stride : nvn_linear_rt_pitch((uint64_t)l.wb * fi->bpb);
        for (uint32_t layer = l0; layer <= l1 && layer < layers; layer++) {
            const uint8_t *surface = (const uint8_t *)(uintptr_t)t->addr + layer * layer_size + l.offset;
            if (b->astc_bw) {
                uint8_t *blocks = texture_scratch((uint64_t)wb * hb * 16);
                if (linear) {
                    for (uint32_t y = 0; y < hb; y++)
                        memcpy(blocks + (uint64_t)y * wb * 16, surface + (uint64_t)(y0 + y) * lin_stride + (uint64_t)x0 * 16, (uint64_t)wb * 16);
                } else {
                    tegra_copy_region((uint8_t *)surface, blocks, (uint64_t)wb * 16, (uint64_t)wb * hb * 16, &l, 16, x0, y0, 0, wb, hb, 1, true);
                }
                uint32_t dw = wb * b->astc_bw, dh = hb * b->astc_bh;
                VkSpan s = vk_transient((uint64_t)dw * dh * 4, 16);
                astc_decode_ldr(blocks, dw, dh, b->astc_bw, b->astc_bh, b->astc_srgb, s.ptr);
                if (scaled) {
                    upload_scaled_subrect(cb, b, s, il, layer, px, py, w, h, gw, gh);
                } else {
                    VkBufferImageCopy rg = {.bufferOffset = s.off, .bufferRowLength = dw, .bufferImageHeight = dh,
                                            .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, il, layer, 1},
                                            .imageOffset = {(int32_t)px, (int32_t)py, 0}, .imageExtent = {w, h, 1}};
                    vkCmdCopyBufferToImage(cb, s.buf, b->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
                }
#ifdef __ANDROID__
            } else if (b->bc_vf) {
                uint8_t *blocks = texture_scratch(row * hb);
                if (linear) {
                    for (uint32_t y = 0; y < hb; y++)
                        memcpy(blocks + (uint64_t)y * row, surface + (uint64_t)(y0 + y) * lin_stride + (uint64_t)x0 * fi->bpb, row);
                } else {
                    tegra_copy_region((uint8_t *)surface, blocks, row, row * hb, &l, fi->bpb, x0, y0, 0, wb, hb, 1, true);
                }
                uint32_t bpp = 0;
                bc_target(b->bc_vf, &bpp);
                uint64_t out_size = bpp ? (uint64_t)wb * 4 * hb * 4 * bpp : (uint64_t)wb * hb * 16;
                VkSpan s = vk_transient(out_size, 16);
                bc_decode_par(b->bc_vf, blocks, wb, hb, fi->bpb, s.ptr, bpp);
                VkBufferImageCopy rg = {.bufferOffset = s.off, .bufferRowLength = wb * 4, .bufferImageHeight = hb * 4,
                                        .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, il, layer, 1},
                                        .imageOffset = {(int32_t)px, (int32_t)py, 0}, .imageExtent = {w, h, 1}};
                vkCmdCopyBufferToImage(cb, s.buf, b->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
#endif
            } else if (fi->bpb == 3) {
                uint8_t *tmp = texture_scratch(row * hb);
                if (linear) {
                    for (uint32_t y = 0; y < hb; y++)
                        memcpy(tmp + (uint64_t)y * row, surface + (uint64_t)(y0 + y) * lin_stride + (uint64_t)x0 * 3, row);
                } else {
                    tegra_copy_region((uint8_t *)surface, tmp, row, row * hb, &l, 3, x0, y0, 0, wb, hb, 1, true);
                }
                VkSpan s = vk_transient((uint64_t)wb * hb * 4, 16);
                uint8_t *dst = (uint8_t *)s.ptr;
                for (uint64_t k = 0; k < (uint64_t)wb * hb; k++) {
                    dst[k * 4 + 0] = tmp[k * 3 + 0];
                    dst[k * 4 + 1] = tmp[k * 3 + 1];
                    dst[k * 4 + 2] = tmp[k * 3 + 2];
                    dst[k * 4 + 3] = 255;
                }
                if (scaled) {
                    upload_scaled_subrect(cb, b, s, il, layer, px, py, w, h, gw, gh);
                } else {
                    VkBufferImageCopy rg = {.bufferOffset = s.off, .bufferRowLength = wb, .bufferImageHeight = hb,
                                            .imageSubresource = {asp, il, layer, 1},
                                            .imageOffset = {(int32_t)px, (int32_t)py, 0}, .imageExtent = {w, h, 1}};
                    vkCmdCopyBufferToImage(cb, s.buf, b->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
                }
            } else {
                uint32_t z0 = is_3d ? rects[ri].z0 : 0u;
                uint32_t z1 = is_3d ? rects[ri].z1 : 1u;
                uint32_t ld = is_3d ? ((b->depth >> il) ? (b->depth >> il) : 1u) : 1u;
                if (z1 > ld) z1 = ld;
                if (z0 >= z1) continue;
                uint32_t nz = z1 - z0;
                VkSpan s = vk_transient(row * hb * nz, 16);
                if (linear) {
                    for (uint32_t y = 0; y < hb; y++)
                        memcpy((uint8_t *)s.ptr + (uint64_t)y * row, surface + (uint64_t)(y0 + y) * lin_stride + (uint64_t)x0 * fi->bpb, row);
                } else {
                    tegra_copy_region((uint8_t *)surface, s.ptr, row, row * hb, &l, fi->bpb, x0, y0, z0, wb, hb, nz, true);
                }
                if (!is_3d && scaled && fi->bw == 1 && fi->bh == 1 && asp == VK_IMAGE_ASPECT_COLOR_BIT) {
                    upload_scaled_subrect(cb, b, s, il, layer, px, py, w, h, gw, gh);
                } else {
                    VkBufferImageCopy rg = {.bufferOffset = s.off, .bufferRowLength = wb * fi->bw, .bufferImageHeight = hb * fi->bh,
                                            .imageSubresource = {asp, il, layer, 1},
                                            .imageOffset = {(int32_t)px, (int32_t)py, (int32_t)z0}, .imageExtent = {w, h, nz}};
                    vkCmdCopyBufferToImage(cb, s.buf, b->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
                }
            }
        }
    }
    if (in_main) vk_full_barrier(cb);
    free(dyn_rects);
}

bool vk_tex_flush_pending_writes(NvnTexture *t) {
    if (!t) return false;
    TexBackend *b = t->backend;
    if (!b || !atomic_load_explicit(&b->gpu_owned, memory_order_acquire)) return false;
    if (!__atomic_load_n(&b->cw, __ATOMIC_ACQUIRE)) return false;
    upload_texels_written(t, b, true);
    return true;
}

// GPU-to-GPU clone from an already-uploaded immutable live texture (avoids re-transcoding BC->ASTC when TOTK
// creates a fresh texture object while the previous identical one is still live or awaiting RETIRE_FRAMES).
static TexBackend *tex_live_clone(NvnTexture *t, const TexCacheKey *key, int tp, uint64_t frame,
                                  bool gen_ok, uint32_t gen0, uint32_t pg, uint32_t pf, bool pv) {
    if (!tex_live_clone_on()) return NULL;
    NvnTexture *src_t = NULL;
    TexBackend *sb = NULL;
    for (int i = 0; i < g_nlive; i++) {
        NvnTexture *st = g_live[i];
        TexBackend *b = st ? st->backend : NULL;
        if (!b || !b->image || !b->uploaded || atomic_load_explicit(&b->gpu_owned, memory_order_acquire) ||
            b->dynamic || b->scalable || b->rs_group != RS_NONE || b->presented ||
            __atomic_load_n(&b->pending_rgba, __ATOMIC_ACQUIRE) || __atomic_load_n(&b->cw, __ATOMIC_ACQUIRE) ||
            b->discarded || b->tp > 0)
            continue;
#ifdef __ANDROID__
        if (b->bc_shadow) continue;
#endif
        if (b->data_hash != key->data_hash || b->sample_hash != key->sample_hash) continue;
        if (st->format == t->format && st->width == t->width && st->height == t->height && st->depth == t->depth &&
            st->layout.layers == t->layout.layers && st->levels == t->levels && st->target == t->target &&
            st->samples == t->samples && st->layout.block_height_log2 == t->layout.block_height_log2 &&
            st->layout.block_depth_log2 == t->layout.block_depth_log2 && b->skip == key->skip) {
            src_t = st;
            sb = b;
            break;
        }
    }
    if (!src_t) return NULL;
    TexBackend *b = tex_backend(t);
    if (!b->image || b->format != sb->format || b->width != sb->width || b->height != sb->height || b->depth != sb->depth ||
        b->layers != sb->layers || b->levels != sb->levels || b->samples != sb->samples || b->skip != sb->skip ||
        b->aspect != sb->aspect || b->astc_bw != sb->astc_bw || b->astc_bh != sb->astc_bh ||
        b->astc_srgb != sb->astc_srgb
#ifdef __ANDROID__
        || b->bc_vf != sb->bc_vf
#endif
    )
        return NULL;
    VkCommandBuffer cb = vk_upload_cmd();
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                           .srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                           .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
                           .dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                           .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vkCmdPipelineBarrier2(cb, &di);
    VkImageAspectFlags asp = (b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) ? VK_IMAGE_ASPECT_DEPTH_BIT : b->aspect;
    for (uint32_t il = 0; il < b->levels; il++) {
        uint32_t d = b->depth > 1 ? (b->depth >> il) : 1;
        if (!d) d = 1;
        VkImageCopy rg = {
            .srcSubresource = {asp, il, 0, b->layers},
            .dstSubresource = {asp, il, 0, b->layers},
            .extent = {level_w(b, il), level_h(b, il), d},
        };
        vkCmdCopyImage(cb, sb->image, VK_IMAGE_LAYOUT_GENERAL, b->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
    }
    b->uploaded = true;
    b->data_hash = key->data_hash;
    b->sample_hash = key->sample_hash;
    b->tp = tp;
    b->checked_frame = frame;
    b->full_frame = frame;
    if (gen_ok) {
        b->wgen = gen0;  // (taken before the key was hashed)
        b->pool_gen = pg;
        b->pool_flags = pf;
        b->pool_valid = pv;
    }
    tc_stat_clones++;
    tc_stat_saved_bytes += key->total_bytes;
    return b;
}

TexBackend *vk_tex(NvnTexture *t, bool for_render) {
    TexBackend *b = t->backend;
    if (!b && !for_render && tex_cache_cap_bytes() > 0 && (tex_cache_count > 0 || tex_live_clone_on()) &&
        t->layout.fmt && t->layout.fmt->bpb) {
        uint64_t total = tegra_total_size(&t->layout);
        if (tex_cache_eligible(t, total)) {
            extern uint64_t prof_up_ns;
            uint64_t t0 = prof_up_ns != ~0ull ? SDL_GetTicksNS() : 0;
            int tp = texpatch_marker(t);
            if (tp <= 0) {
                bool fast = tex_fast_hash();
                const uint8_t *mem = (const uint8_t *)(uintptr_t)t->addr;
                // The page generation is taken before hashing, as upload_texture does: a CPU write while hashing is
                // then seen by the texture's next check. One that lands during the hash makes the hash unreliable:
                // no cache lookup and no prehash, the normal upload below.
                uint32_t gen0 = 0, gen1 = 0, pg = 0, pf = 0;
                bool pv = false;
                int r0 = vk_pages_changed_cached(t->addr, total, 0, &gen0, &pg, &pf, &pv, true);
                bool gen_ok = (r0 >= 0 || gen0 != 0) && gen0 != 0;
                uint64_t h = fast ? tex_hash_big(mem, total) : hash_full(mem, total);
                uint64_t sh = fast ? tex_hash_sample(mem, total) : fnv_sample(mem, total);
                if (!gen_ok || vk_pages_changed_cached(t->addr, total, gen0, &gen1, &pg, &pf, &pv, true) == 0) {
                    TexCacheKey key = tex_cache_make_key(t, total, h, sh, tex_cache_skip_for(t));
                    uint64_t frame = vk_frame_counter();
                    b = tex_cache_take(&key, tp, frame);
                    if (b) {
                        vk_collect_dead();
                        if (gen_ok) {
                            b->wgen = gen0;
                            b->pool_gen = pg;
                            b->pool_flags = pf;
                            b->pool_valid = pv;
                        }
                        pthread_mutex_lock(&pending_lock);
                        t->backend = b;
                        adopt_early_rgba_locked(t, b);
                        pthread_mutex_unlock(&pending_lock);
                        if (__atomic_load_n(&b->pending_rgba, __ATOMIC_ACQUIRE)) upload_pending(t, b);
                        live_add(t, b);
                        if (prof_up_ns != ~0ull) {
                            extern uint64_t prof_up_cum;
                            uint64_t d = SDL_GetTicksNS() - t0;
                            prof_up_ns += d, prof_up_cum += d;
                        }
                        return b;
                    }
                    b = tex_live_clone(t, &key, tp, frame, gen_ok, gen0, pg, pf, pv);
                    if (b) {
                        if (prof_up_ns != ~0ull) {
                            extern uint64_t prof_up_cum;
                            uint64_t d = SDL_GetTicksNS() - t0;
                            prof_up_ns += d, prof_up_cum += d;
                        }
                        return b;
                    }
                    tc_stat_misses++;
                    b = tex_backend(t);
                    if (!b->uploaded) {
                        upload_texture_ex(t, b, true, h, sh, tp, false);
                        if (gen_ok) {
                            b->wgen = gen0;  // (not the later one upload_texture_ex took)
                            b->pool_gen = pg;
                            b->pool_flags = pf;
                            b->pool_valid = pv;
                        }
                        if (prof_up_ns != ~0ull) {
                            extern uint64_t prof_up_cum;
                            uint64_t d = SDL_GetTicksNS() - t0;
                            prof_up_ns += d, prof_up_cum += d;
                        }
                        return b;
                    }
                } else {
                    static uint64_t tex_race_cnt = 0;
                    tex_race_cnt++;
                    if (tex_race_cnt <= 20)
                        LOG("[tex-race] frame %llu: CPU wrote %ux%u at %llx during hash, bypassing cache\n",
                            (unsigned long long)vk_frame_counter(), t->width, t->height, (unsigned long long)t->addr);
                }
            }
        }
    }
    b = tex_backend(t);
    if (__atomic_load_n(&b->pending_rgba, __ATOMIC_ACQUIRE)) upload_pending(t, b);
    bool is_gpu = atomic_load_explicit(&b->gpu_owned, memory_order_acquire);
    if (is_gpu && __atomic_load_n(&b->pending_rgba, __ATOMIC_ACQUIRE)) upload_pending(t, b);
    if (__atomic_load_n(&b->cw, __ATOMIC_ACQUIRE) && is_gpu) upload_texels_written(t, b, !vk_in_pass());
    if (for_render && !is_gpu && t->addr) {  // (LARECOMP_LOG_STALE_UPLOAD: textures uploaded before, over it)
        static int on = -1, n;
        if (on < 0) on = getenv("LARECOMP_LOG_STALE_UPLOAD") != NULL;
        if (on && n < 60) {
            uint64_t te = t->addr + tex_total_size(t, b);
            for (int i = 0; n < 60 && i < g_nlive; i++) {
                NvnTexture *e = g_live[i];
                TexBackend *eb = e->backend;
                if (e == t || !e->addr || !eb || eb->gpu_owned || !eb->uploaded) continue;
                uint64_t ee = e->addr + tex_total_size(e, eb);
                if (e->addr >= te || ee <= t->addr) continue;
                n++;
                LOG("[stale] frame %llu: target %ux%u fmt %#x flags %#x at %llx+%llx first drawn over %ux%u fmt %#x flags %#x "
                    "at %llx+%llx, uploaded from memory\n", (unsigned long long)vk_frame_counter(), t->width, t->height, t->format,
                    t->flags, (unsigned long long)t->addr, (unsigned long long)(te - t->addr), e->width, e->height, e->format,
                    e->flags, (unsigned long long)e->addr, (unsigned long long)(ee - e->addr));
            }
        }
    }
    if (for_render) {
        atomic_store_explicit(&b->gpu_owned, true, memory_order_release);
#ifdef __ANDROID__
        if (b->wp_slot > 0 && t->addr) {
            extern void plat_tex_wp_release(int *slot, uint64_t addr, uint64_t size);
            plat_tex_wp_release(&b->wp_slot, t->addr, tex_total_size(t, b));
        }
#endif
    }
    else if (!atomic_load_explicit(&b->gpu_owned, memory_order_acquire)) {
        extern uint64_t prof_up_ns;
        uint64_t t0 = prof_up_ns != ~0ull ? SDL_GetTicksNS() : 0;
        upload_texture(t, b);
        if (prof_up_ns != ~0ull) {
            extern uint64_t prof_up_cum;  // (exec.c: per-frame in LARECOMP_LOG_PACE)
            uint64_t d = SDL_GetTicksNS() - t0;
            prof_up_ns += d, prof_up_cum += d;
        }
    }
    return b;
}

void renderer_mark_gpu_owned(NvnTexture *t) {
    TexBackend *b = tex_backend(t);
    atomic_store_explicit(&b->gpu_owned, true, memory_order_release);
#ifdef __ANDROID__
    if (b->wp_slot > 0 && t->addr) {
        extern void plat_tex_wp_release(int *slot, uint64_t addr, uint64_t size);
        plat_tex_wp_release(&b->wp_slot, t->addr, tex_total_size(t, b));
    }
#endif
}
bool renderer_is_gpu_owned(NvnTexture *t) {
    TexBackend *b = t ? (TexBackend *)t->backend : NULL;
    return b && atomic_load_explicit(&b->gpu_owned, memory_order_acquire);
}

// ReadTexels of a texture the GPU drew in (from totk-android's read_texels, MIT; the code is ours): its contents live in
// the Vulkan image, and the guest's memory holds only what the CPU put there (or the small targets' write-backs) - so
// objects.c texels_region read stale texels. Here the region is copied image -> readback buffer and waited for, the
// texels in the layout the guest expects (the inverse of upload_texels_written's "plain" case: the image format is
// NVN's own, 1x1 blocks, one level / layer slice at a time). "": not a GPU-drawn texture (the caller reads memory, as
// before); another string: why this one can't be read back (logged once each, memory is read then).
// LARECOMP_READTEXELS_GPU=0: off.
static const char *readtex_gpu_check(NvnTexture *t, TexBackend *b, uint32_t level, uint32_t first, uint32_t n, uint32_t x0,
                                     uint32_t y0, uint32_t wb, uint32_t hb, uint64_t row) {
    if (!b || !b->image || !b->gpu_owned) return "";
    const FormatInfo *fi = t->layout.fmt;
    if (!fi || !fi->bpb || fi->bw != 1 || fi->bh != 1 || fi->bpb == 3) return "format with blocks or 3-byte texels";
    if (__atomic_load_n(&b->pending_rgba, __ATOMIC_ACQUIRE) || __atomic_load_n(&b->cw, __ATOMIC_ACQUIRE))
        return "CPU texels waiting to go up (memory is newer)";
    if (b->astc_bw || b->format != fmt_of(t->format).vf) return "image decoded / in another format than NVN's";
#ifdef __ANDROID__
    if (b->bc_vf) return "BC decoded on the GPU";
#endif
    if ((t->flags & 0x50) || b->depth != 1 || t->depth > 1) return "linear or 3D texture";
    if (b->samples > 1 || b->aspect != VK_IMAGE_ASPECT_COLOR_BIT) return "multisampled, depth or stencil";
    if (b->width != t->width || b->height != t->height) return "scaled image";
    if (level < b->skip || level - b->skip >= b->levels) return "level not in the image";
    uint32_t il = level - b->skip;
    if (first + n > (b->layers ? b->layers : 1)) return "layer past the image's";
    if (x0 + wb > level_w(b, il) || y0 + hb > level_h(b, il)) return "region past the level";
    if (row < (uint64_t)wb * fi->bpb) return "row stride below the row's bytes";
    if ((uint64_t)wb * hb * fi->bpb * n > (32u << 20)) return "region over 32 MB";
    return NULL;
}

typedef struct {
    NvnTexture *t;
    uint32_t level, first_layer, nlayers, x0, y0, wb, hb;
    uint8_t *dst;
    uint64_t row, img;
    bool ok;
} ReadTexelsArgs;

static void read_texels_serialized(void *arg) {
    ReadTexelsArgs *a = (ReadTexelsArgs *)arg;
    NvnTexture *t = a->t;
    TexBackend *tb = t ? (TexBackend *)t->backend : NULL;
    if (tb && atomic_load_explicit(&tb->gpu_owned, memory_order_acquire)) {
        if (__atomic_load_n(&tb->pending_rgba, __ATOMIC_ACQUIRE)) upload_pending(t, tb);
        if (__atomic_load_n(&tb->cw, __ATOMIC_ACQUIRE)) upload_texels_written(t, tb, true);
    }
    const char *why = readtex_gpu_check(t, t->backend, a->level, a->first_layer, a->nlayers, a->x0, a->y0, a->wb, a->hb, a->row);
    if (why) {
        if (*why) {
            static const char *reasons[32];
            uint32_t i = 0;
            while (i < 32 && reasons[i] && reasons[i] != why) i++;
            if (i < 32 && !reasons[i]) {
                reasons[i] = why;
                LOG("[tex] ReadTexels of a GPU-drawn %ux%u fmt %#x from memory: %s\n", t->width, t->height, t->format, why);
            }
        }
        a->ok = false;
        return;
    }
    TexBackend *b = t->backend;
    uint32_t bpb = t->layout.fmt->bpb, il = a->level - b->skip;
    uint64_t one = (uint64_t)a->wb * a->hb * bpb, total = one * a->nlayers;
    vk_end_pass();
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkSpan out = vk_readback(total);
    for (uint32_t k = 0; k < a->nlayers; k++) {
        VkBufferImageCopy c = {.bufferOffset = out.off + one * k, .bufferRowLength = a->wb, .bufferImageHeight = a->hb,
                               .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, il, a->first_layer + k, 1},
                               .imageOffset = {(int32_t)a->x0, (int32_t)a->y0, 0}, .imageExtent = {a->wb, a->hb, 1}};
        vkCmdCopyImageToBuffer(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &c);
    }
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                           .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT,
                           .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vkCmdPipelineBarrier2(cb, &di);
    renderer_flush();  // serialized on render thread (async) or under vk_sync_lock (sync)
    vk_readback_ready(total);
    for (uint32_t k = 0; k < a->nlayers; k++)
        for (uint32_t y = 0; y < a->hb; y++)
            memcpy(a->dst + k * a->img + (uint64_t)y * a->row, (const uint8_t *)out.ptr + one * k + (uint64_t)y * a->wb * bpb,
                   (uint64_t)a->wb * bpb);
    static int nlog;
    if (nlog++ < 8)
        LOG("[tex] ReadTexels of a GPU-drawn %ux%u fmt %#x level %u: %ux%u x %u read back from the image\n", t->width, t->height,
            t->format, a->level, a->wb, a->hb, a->nlayers);
    a->ok = true;
}

bool vk_texture_read_texels(NvnTexture *t, uint32_t level, uint32_t first_layer, uint32_t nlayers, uint32_t x0, uint32_t y0,
                            uint32_t wb, uint32_t hb, uint8_t *dst, uint64_t row, uint64_t img) {
    static int on = -1;
    if (on < 0) on = !getenv("LARECOMP_READTEXELS_GPU") || atoi(getenv("LARECOMP_READTEXELS_GPU"));
    if (!on || !t || !t->layout.fmt) return false;
    ReadTexelsArgs args = {t, level, first_layer, nlayers, x0, y0, wb, hb, dst, row, img, false};
    vk_run_serialized(read_texels_serialized, &args);
    return args.ok;
}

bool renderer_texture_scalable(NvnTexture *t) { return tex_backend(t)->scalable; }
uint8_t vk_texture_scale_group(NvnTexture *t) { return tex_backend(t)->rs_group; }

// Render at the scale of `like` from now on (another attachment of the same pass): a target drawn into together with
// scaled ones (its contents so far, kept at the guest size, are dropped: the pass about to run writes it)
void vk_make_scalable_like(NvnTexture *t, NvnTexture *like) {
    TexBackend *b = tex_backend(t);
    uint8_t g = tex_backend(like)->rs_group;
    if (b->rs_group || !g || (t->target != 1 && t->target != 4) || t->samples > 1) return;  // (a group stays)
    b->rs_group = g;
    destroy_image(b);
    create_image(t, b);
}

// Host-produced texel data (decoded video, any thread): applied on the render thread at the texture's next use.
void renderer_upload_rgba(NvnTexture *t, const void *rgba, uint32_t w, uint32_t h, uint32_t stride) {
    if (!t || !rgba || !w || !h || !stride) return;
    void *copy = malloc((size_t)stride * h);
    if (!copy) return;
    memcpy(copy, rgba, (size_t)stride * h);
    pthread_mutex_lock(&pending_lock);
    TexBackend *b = t->backend;
    if (!b) {
        // Early movie frame delivered before first vk_tex(t) backend creation: retain on NvnTexture
        // until tex_backend(t) / cache-hit adopts it so the frame is never silently dropped!
        free(t->early_rgba);
        t->early_rgba = copy;
        t->early_w = w;
        t->early_h = h;
        t->early_stride = stride;
        pthread_mutex_unlock(&pending_lock);
        return;
    }
    free(__atomic_load_n(&b->pending_rgba, __ATOMIC_RELAXED));
    __atomic_store_n(&b->pending_rgba, copy, __ATOMIC_RELEASE);
    b->pending_w = w; b->pending_h = h; b->pending_stride = stride;
    atomic_store_explicit(&b->gpu_owned, true, memory_order_release);
    __atomic_fetch_add(&b->view_gen, 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&pending_lock);
}

// ================================================================== views
#define VIEW_TAB 16384
typedef struct { TexBackend *b; uint64_t k1, k2; VkImageView view; } ViewEnt;
static ViewEnt view_tab[VIEW_TAB];

// Views may still be referenced by submitted or pending work: destroyed once that has completed.
static void view_slot_detach(TexBackend *b, uint16_t slot) {
    if (!b || b->view_count == 0 || b->view_count > 4) return;
    for (uint8_t i = 0; i < b->view_count; i++) {
        if (b->view_slots[i] == slot) {
            b->view_slots[i] = b->view_slots[--b->view_count];
            return;
        }
    }
}
void vk_views_forget(TexBackend *b) { views_forget(b); }
uint32_t vk_view_gen;  // bumped whenever a cached view may be destroyed (exec.c's per-frame texture memo)
static void views_forget(TexBackend *b) {
    if (!b) return;
    b->last_view[0] = VK_NULL_HANDLE;
    b->last_view[1] = VK_NULL_HANDLE;
    if (!b->view_count) return;
    bool freed = false;
    if (b->view_count <= 4) {
        for (uint8_t i = 0; i < b->view_count; i++) {
            uint16_t s = b->view_slots[i];
            if (view_tab[s].b == b) {
                defer((Dead){.view = view_tab[s].view});
                view_tab[s].b = NULL;
                view_tab[s].view = VK_NULL_HANDLE;
                freed = true;
            }
        }
    } else {
        for (int i = 0; i < VIEW_TAB; i++)
            if (view_tab[i].b == b) {
                defer((Dead){.view = view_tab[i].view});
                view_tab[i].b = NULL;
                view_tab[i].view = VK_NULL_HANDLE;
                freed = true;
            }
    }
    b->view_count = 0;
    if (freed) vk_view_gen++;
}

VkImageView vk_image_view(TexBackend *b, VkImageViewType type, VkFormat fmt, uint32_t lv0, uint32_t nlv, uint32_t ly0,
                          uint32_t nly, VkComponentMapping sw, VkImageAspectFlags aspect) {
    b->sampled_sub_seq = vk_pending_seq();
    uint64_t k1 = (uint64_t)type | (uint64_t)fmt << 8 | (uint64_t)lv0 << 40 | (uint64_t)nlv << 48 | (uint64_t)aspect << 56;
    uint64_t k2 = (uint64_t)ly0 | (uint64_t)nly << 16 | (uint64_t)sw.r << 32 | (uint64_t)sw.g << 40 | (uint64_t)sw.b << 48 | (uint64_t)sw.a << 56;
    if (b->last_view[0] && b->last_vk1[0] == k1 && b->last_vk2[0] == k2) return b->last_view[0];
    if (b->last_view[1] && b->last_vk1[1] == k1 && b->last_vk2[1] == k2) {
        VkImageView v = b->last_view[1];
        b->last_view[1] = b->last_view[0];
        b->last_vk1[1] = b->last_vk1[0];
        b->last_vk2[1] = b->last_vk2[0];
        b->last_view[0] = v;
        b->last_vk1[0] = k1;
        b->last_vk2[0] = k2;
        return v;
    }
    uint64_t h = ((uint64_t)(uintptr_t)b * 0x9E3779B97F4A7C15ull) ^ (k1 * 0xC2B2AE3D27D4EB4Full) ^ (k2 * 0x165667B19E3779F9ull);
    uint32_t slot = (uint32_t)(h ^ (h >> 32)) & (VIEW_TAB - 1);
    for (int probe = 0; probe < 16; probe++, slot = (slot + 1) & (VIEW_TAB - 1)) {
        ViewEnt *e = &view_tab[slot];
        if (e->b == b && e->k1 == k1 && e->k2 == k2) {
            b->last_view[1] = b->last_view[0];
            b->last_vk1[1] = b->last_vk1[0];
            b->last_vk2[1] = b->last_vk2[0];
            b->last_vk1[0] = k1;
            b->last_vk2[0] = k2;
            b->last_view[0] = e->view;
            return e->view;
        }
        if (!e->b) break;
    }
    extern uint64_t prof_views_created;
    prof_views_created++;
    VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = b->image, .viewType = type,
                                .format = fmt, .components = sw, .subresourceRange = {aspect, lv0, nlv, ly0, nly}};
#ifdef __ANDROID__
    VkImageViewASTCDecodeModeEXT astc_mode = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_ASTC_DECODE_MODE_EXT,
        .decodeMode = VK_FORMAT_R8G8B8A8_UNORM,
    };
    if (g_vk.astc_decode_mode && fmt >= VK_FORMAT_ASTC_4x4_UNORM_BLOCK && fmt <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK)
        vi.pNext = &astc_mode;
#endif
    VkImageView v;
    if (vkCreateImageView(g_vk.dev, &vi, NULL, &v) != VK_SUCCESS) {
        static int nfail;
        if (nfail++ < 20) LOG("[vk] view failed: type %d fmt %d (image fmt %d) levels %u+%u layers %u+%u\n", type, fmt, b->format, lv0, nlv, ly0, nly);
        return VK_NULL_HANDLE;
    }
    ViewEnt *e = &view_tab[slot];
    if (e->b) {
        if (e->b->last_view[0] == e->view) e->b->last_view[0] = VK_NULL_HANDLE;
        if (e->b->last_view[1] == e->view) e->b->last_view[1] = VK_NULL_HANDLE;
        view_slot_detach(e->b, (uint16_t)slot);
        defer((Dead){.view = e->view});
        vk_view_gen++;
    }  // evict (16 probes taken)
    *e = (ViewEnt){b, k1, k2, v};
    b->last_view[1] = b->last_view[0];
    b->last_vk1[1] = b->last_vk1[0];
    b->last_vk2[1] = b->last_vk2[0];
    b->last_vk1[0] = k1;
    b->last_vk2[0] = k2;
    b->last_view[0] = v;
    if (b->view_count < 4) b->view_slots[b->view_count++] = (uint16_t)slot;
    else b->view_count = 5;
    return v;
}

static VkImageViewType view_type_for(int textype) {
    switch (textype) {
    case TEXTYPE_1D: return VK_IMAGE_VIEW_TYPE_1D;
    case TEXTYPE_3D: return VK_IMAGE_VIEW_TYPE_3D;
    case TEXTYPE_CUBE: return VK_IMAGE_VIEW_TYPE_CUBE;
    case TEXTYPE_2D_ARRAY: return VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    case TEXTYPE_CUBE_ARRAY: return VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
    case TEXTYPE_1D_ARRAY: return VK_IMAGE_VIEW_TYPE_1D_ARRAY;
    default: return VK_IMAGE_VIEW_TYPE_2D;
    }
}

static const VkComponentMapping IDENTITY = {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                                            VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY};

// Draws into 3D textures (vk_view): LARECOMP_3D_RT=0 none / 1 level 0 only / 2 every level (default: 2, 0 on
// Qualcomm's driver, which lost the device on them)
static int rt3d_mode(void) {
    static int rt3d = -1;
    if (rt3d < 0) {
        extern bool vk_driver_is_qualcomm(void);
        const char *e = getenv("LARECOMP_3D_RT");
        rt3d = e ? atoi(e) : vk_driver_is_qualcomm() ? 0 : 2;
    }
    return rt3d;
}

// Internal helper shared by vk_view() and vk_sampled_view_on(): builds a sampled image view on `b`
// preserving t/v view format reinterpretation, component swizzle (including BGR/alpha_one), and mip/layer range.
static VkImageView vk_view_on_backend(NvnTexture *t, TexBackend *b, const NvnTextureView *v, bool has_view,
                                      bool render, int want_textype) {
    if (!has_view) v = NULL;
    VkFormat fmt = b->format;
    if (v && (v->setmask & 4) && !(b->aspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT))) {
        VkFormat vf = fmt_of(v->format).vf;
        if (vk_format(t->format) == b->format) {
#ifdef __ANDROID__
            if (b->fmt_listed && vf != b->format && vf != b->fmt_twin) fmt = b->format;
            else fmt = vf;
#else
            fmt = vf;
#endif
        }
#ifdef __ANDROID__
        else if (b->bc_vf && is_bc(vf)) { uint32_t bpp; fmt = bc_target(vf, &bpp); }  // (decoded BC: its sRGB / UNORM view)
#endif
    }
    uint32_t lv0 = v && (v->setmask & 1) ? v->base_level : 0;
    uint32_t nlv = v && (v->setmask & 1) && v->num_levels ? v->num_levels : b->levels + b->skip - lv0;
    if (b->skip) {  // (the guest's levels, the image's from b->skip on: create_image)
        uint32_t cut = lv0 < b->skip ? b->skip - lv0 : 0;
        lv0 = lv0 > b->skip ? lv0 - b->skip : 0;
        nlv = nlv > cut ? nlv - cut : 1;
    }
    if (!b->skip && !(v && (v->setmask & 1) && v->num_levels)) nlv = b->levels - (lv0 < b->levels ? lv0 : 0);
    uint32_t ly0 = v && (v->setmask & 2) ? v->min_layer : 0;
    uint32_t nly = v && (v->setmask & 2) && v->num_layers ? v->num_layers : b->layers - (ly0 < b->layers ? ly0 : 0);
    if (lv0 >= b->levels) lv0 = b->levels - 1;
    if (lv0 + nlv > b->levels) nlv = b->levels - lv0;
    if (ly0 >= b->layers) ly0 = b->layers - 1;
    if (ly0 + nly > b->layers) nly = b->layers - ly0;
#ifdef __ANDROID__
    if (render && b->bc_vf) {  // (a BC texture this GPU lacks, drawn into without a shadow image - vk_bc_shadow_view: the
        static int logged;     // draw lands in the decoded texels)
        if (logged++ < 4)
            LOG("[vk] BC texture decoded on the CPU drawn into without a shadow: %ux%u fmt %d, view fmt %d, level %u layer %u\n",
                b->width, b->height, (int)b->bc_vf, v && (v->setmask & 4) ? (int)fmt_of(v->format).vf : -1, lv0, ly0);
    }
#endif
    if (render) {
        if (b->base_type == VK_IMAGE_VIEW_TYPE_3D) {
            // A 3D target: one slice (the view's layer is its depth index at that level) as a 2D view - the image is
            // made 2D_ARRAY_COMPATIBLE. BOTW draws its colour LUT so (8x8x8, the 8 slices as the 8 targets of one draw:
            // the pause menu's background and its panels go through it - empty, they were black) and the mips of a
            // 32x32x32 volume, slice by slice.
            // Qualcomm's own driver lost the device on these draws (at the title screen, 2026-10-25: bisected to
            // bde9d0e): there, as before it, no view - those draws are skipped and the menu's background stays black.
            int rt3d = rt3d_mode();
            static int n3d;  // (which games draw so: TOTK's first frames on Qualcomm's driver lost the device too)
            if (n3d++ < 4) LOG("[vk] 3D target %ux%ux%u level %u: %s\n", t->width, t->height, b->depth, lv0,
                               rt3d == 0 || (rt3d == 1 && lv0 > 0) ? "skipped (LARECOMP_3D_RT)" : "a slice as 2D");
            if (rt3d == 0 || (rt3d == 1 && lv0 > 0)) return VK_NULL_HANDLE;
            uint32_t d = b->depth >> lv0, z = v && (v->setmask & 2) ? v->min_layer : 0;
            if (!d) d = 1;
            if (z >= d) z = d - 1;
            static int log_3d_rt = -1;
            if (log_3d_rt < 0) log_3d_rt = getenv("LARECOMP_LOG_3D_RT") != NULL;
            if (log_3d_rt)  // (which slices a 3D target's draws land in: one view per slice, or one for all)
                LOG("[vk] 3D target %p %ux%ux%u fmt %d level %u slice %u (view layers %u)\n", (void *)t, t->width, t->height,
                    b->depth, fmt, lv0, z, v && (v->setmask & 2) ? v->num_layers : 0);
            return vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D, fmt, lv0, 1, z, 1, IDENTITY, b->aspect);
        }
        return vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D, fmt, lv0, 1, ly0, 1, IDENTITY, b->aspect);
    }
    VkImageAspectFlags aspect = b->aspect;
    if ((b->aspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) ==
        (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) {
        uint32_t ds_mode = (v && (v->setmask & 16)) ? (uint32_t)v->ds_mode : t->ds_mode;
        aspect = (ds_mode == 1) ? VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_DEPTH_BIT;
    } else if (b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) {
        aspect = VK_IMAGE_ASPECT_DEPTH_BIT;
    }
    {   // sampled formats the GPU can't filter (Maxwell filters them all): a linear sampler on them is undefined in Vulkan
        static uint8_t told[256];
        VkFormatProperties fp;
        if (fmt < 256 && !told[fmt]) {
            vkGetPhysicalDeviceFormatProperties(g_vk.phys, fmt, &fp);
            told[fmt] = 1;
            if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT))
                LOG("[vk] sampled format %d (nvn %#x, %ux%u) has no linear filtering here\n", fmt, t->format, t->width, t->height);
        }
    }
    VkComponentMapping sw = IDENTITY;
    if (!(b->aspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) && b->samples == 1) {
        VkFmt mf = fmt_of(v && (v->setmask & 4) ? v->format : t->format);
        const uint8_t *s = v && (v->setmask & 8) ? v->swizzle : t->swizzle;
        uint8_t c[4];
        for (int i = 0; i < 4; i++) c[i] = s[i] <= 5 ? s[i] : (uint8_t)(2 + i);
        if (!(c[0] || c[1] || c[2] || c[3])) { c[0] = 2; c[1] = 3; c[2] = 4; c[3] = 5; }
#ifdef __ANDROID__
        if (b->format == VK_FORMAT_ASTC_4x4_UNORM_BLOCK && !mf.chan[0]) {
            if (b->bc_vf == VK_FORMAT_BC4_UNORM_BLOCK) { mf.chan[0] = 2; mf.chan[1] = 0; mf.chan[2] = 0; mf.chan[3] = 1; }
            else if (b->bc_vf == VK_FORMAT_BC5_UNORM_BLOCK) { mf.chan[0] = 2; mf.chan[1] = 5; mf.chan[2] = 0; mf.chan[3] = 1; }
        }
#endif
        for (int i = 0; i < 4; i++) {
            if (mf.alpha_one && c[i] == 5) c[i] = 1;
            else if (mf.chan[0] && c[i] >= 2 && c[i] <= 5) c[i] = mf.chan[c[i] - 2];
        }
        if (c[0] != 2 || c[1] != 3 || c[2] != 4 || c[3] != 5)
            // NVN swizzle 0 zero, 1 one, 2..5 r,g,b,a == VkComponentSwizzle - 1
            sw = (VkComponentMapping){(VkComponentSwizzle)(c[0] + 1), (VkComponentSwizzle)(c[1] + 1), (VkComponentSwizzle)(c[2] + 1),
                                      (VkComponentSwizzle)(c[3] + 1)};
    }
    VkImageViewType want = view_type_for(want_textype);
    VkImageViewType have = b->base_type;
    if (b->samples > 1) return vk_dummy_view(want_textype);  // multisampled images can't be sampled as 2D
    if (want == have) {
        if (have == VK_IMAGE_VIEW_TYPE_CUBE) nly = 6;
        else if (have == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY) nly = nly >= 6 ? nly - (nly % 6) : 6;
        return vk_image_view(b, want, fmt, lv0, nlv, ly0, nly, sw, aspect);
    }
    if (want == VK_IMAGE_VIEW_TYPE_2D &&
        (have == VK_IMAGE_VIEW_TYPE_2D_ARRAY || have == VK_IMAGE_VIEW_TYPE_CUBE || have == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY))
        return vk_image_view(b, want, fmt, lv0, nlv, ly0, 1, sw, aspect);
    if (want == VK_IMAGE_VIEW_TYPE_2D_ARRAY &&
        (have == VK_IMAGE_VIEW_TYPE_2D || have == VK_IMAGE_VIEW_TYPE_CUBE || have == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY))
        return vk_image_view(b, want, fmt, lv0, nlv, ly0, have == VK_IMAGE_VIEW_TYPE_2D ? 1 : nly, sw, aspect);
    if (want == VK_IMAGE_VIEW_TYPE_CUBE && (have == VK_IMAGE_VIEW_TYPE_2D_ARRAY || have == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY) &&
        b->layers >= 6 && b->width == b->height)
        return vk_image_view(b, want, fmt, lv0, nlv, ly0 + 6 <= b->layers ? ly0 : 0, 6, sw, aspect);
    if (want == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY && (have == VK_IMAGE_VIEW_TYPE_CUBE || have == VK_IMAGE_VIEW_TYPE_2D_ARRAY) &&
        b->layers >= 6 && b->width == b->height) {
        uint32_t cly = nly >= 6 ? nly - (nly % 6) : 6;
        return vk_image_view(b, want, fmt, lv0, nlv, ly0 + cly <= b->layers ? ly0 : 0, cly, sw, aspect);
    }
    if (want == VK_IMAGE_VIEW_TYPE_1D_ARRAY && have == VK_IMAGE_VIEW_TYPE_1D)
        return vk_image_view(b, want, fmt, lv0, nlv, 0, 1, sw, aspect);
    static int nlog;
    if (nlog++ < 30) LOG("[tex] type mismatch: want %d have %d (%ux%ux%u target %u fmt %#x layers %u)\n", want, have, t->width,
                         t->height, t->depth, t->target, t->format, b->layers);
    return vk_dummy_view(want_textype);
}

// render: attachment view (one level, one layer). Otherwise a sampled view of type want_textype (TEXTYPE_*),
// with the NVN component swizzle, converting between compatible types the way renderer.m does.
VkImageView vk_view(NvnTexture *t, const NvnTextureView *v, bool has_view, bool render, int want_textype) {
    TexBackend *b = vk_tex(t, render);
    return vk_view_on_backend(t, b, v, has_view, render, want_textype);
}

// Sampled view of an alternate image `b` (e.g. a feedback snapshot copy) preserving t/v view format,
// component swizzle (including BGR/alpha_one remaps), and subresource range.
VkImageView vk_sampled_view_on(NvnTexture *t, TexBackend *b, const NvnTextureView *v, bool has_view, int want_textype) {
    if (!t || !b || !b->image) return vk_dummy_view(want_textype);
    return vk_view_on_backend(t, b, v, has_view, false, want_textype);
}

#ifdef __ANDROID__
// ---- BC textures the GPU compresses into, on a GPU without BC. BOTW makes its 32x32x32 BC4 noise volume so, once
// after loading: each slice and mip drawn through a view in a format of the block's size (8 bytes: a texel a block).
// Its image here holds the decoded texels (R8), and those block texels went into it as colours - the volume read
// zero, and the fast-travel dissolve lost its noise: a flat dark-blue Link that vanished all at once, never breaking
// up (Mali-G925, 2026-11-03). Such draws go to a shadow image in the view's format at the block grid instead; before
// the texture is next read (a pass that doesn't draw into it, a dispatch, a copy, the present) the blocks drawn come
// back to the CPU (one wait on the GPU each time) and are decoded into the image.
typedef struct BcShadow {
    TexBackend img;      // level lv holds bc_blocks() of the texture's level lv (wider when that isn't a power of two)
    uint32_t bsize;      // bytes a block
    uint32_t first[16];  // level lv's slices (3D) / layers: drawn[first[lv] + z]
    uint8_t *drawn;      // drawn into since the last decode - only those decoded (the rest of the shadow is undefined)
    bool dirty;
} BcShadow;
static TexBackend *bc_dirty[16];  // (the textures with a dirty shadow: a pass's targets at most)
static int nbc_dirty;

static uint32_t bc_blocks(uint32_t v, uint32_t lv) { v >>= lv; return ((v ? v : 1) + 3) / 4; }  // (a level's extent in blocks)
static uint32_t level_slices(const TexBackend *b, uint32_t lv) {
    if (b->base_type != VK_IMAGE_VIEW_TYPE_3D) return b->layers;
    uint32_t v = b->depth >> lv;
    return v ? v : 1;
}

static void bc_shadow_destroy(TexBackend *b) {
    BcShadow *s = b->bc_shadow;
    for (int i = 0; i < nbc_dirty; i++)
        if (bc_dirty[i] == b) bc_dirty[i--] = bc_dirty[--nbc_dirty];
    if (!s) return;
    views_forget(&s->img);
    defer((Dead){.img = s->img.image, .mem = s->img.mem});
    free(s->drawn);
    free(s);
    b->bc_shadow = NULL;
}

// A new shadow holds the texture's blocks before anything is drawn into it: a draw may cover only part of a slice,
// and the whole slice is decoded. From guest memory (the CPU's blocks; tegra layout as upload_texture reads it), or
// from the shadow in another format it replaces (`from`: the blocks drawn since, same size).
static void bc_shadow_fill(NvnTexture *t, TexBackend *b, BcShadow *s, const BcShadow *from) {
    bool is3d = b->base_type == VK_IMAGE_VIEW_TYPE_3D;
    uint32_t nlv = s->img.levels;
    if (from) {
        VkImageCopy c[16];
        for (uint32_t lv = 0; lv < nlv; lv++)
            c[lv] = (VkImageCopy){.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, lv, 0, b->layers},
                                  .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, lv, 0, b->layers},
                                  .extent = {bc_blocks(b->width, lv), bc_blocks(b->height, lv), is3d ? level_slices(b, lv) : 1}};
        VkCommandBuffer cb = vk_cmd();
        vkCmdCopyImage(cb, from->img.image, VK_IMAGE_LAYOUT_GENERAL, s->img.image, VK_IMAGE_LAYOUT_GENERAL, nlv, c);
        vk_full_barrier(cb);
        return;
    }
    if (!t->addr) return;
    VkCommandBuffer cb = vk_upload_cmd();
    uint32_t layers = t->layout.layers ? t->layout.layers : 1, levels = t->layout.levels < nlv ? t->layout.levels : nlv;
    if (layers > b->layers) layers = b->layers;
    uint64_t layer_size = tegra_layer_size(&t->layout);
    for (uint32_t layer = 0; layer < layers; layer++)
        for (uint32_t lv = 0; lv < levels; lv++) {
            LevelLayout l = tegra_level(&t->layout, lv);
            uint32_t d = is3d ? l.d : 1, row = l.wb * s->bsize;
            VkSpan sp = vk_transient((uint64_t)row * l.hb * d, 16);
            const uint8_t *src = (const uint8_t *)(uintptr_t)t->addr + layer * layer_size + l.offset;
            if (t->flags & 0x50)  // (linear: rows t->stride apart with flag 0x10, packed with 0x40 - upload_texture)
                for (uint32_t y = 0; y < l.hb * d; y++)
                    memcpy((uint8_t *)sp.ptr + (uint64_t)y * row, src + (uint64_t)y * ((t->flags & 0x10) ? t->stride : row), row);
            else tegra_deswizzle(src, sp.ptr, l.wb, l.hb, d, s->bsize, l.block_height_log2, l.block_depth_log2);
            VkBufferImageCopy r = {.bufferOffset = sp.off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, lv, layer, 1},
                                   .imageExtent = {l.wb, l.hb, d}};
            vkCmdCopyBufferToImage(cb, sp.buf, s->img.image, VK_IMAGE_LAYOUT_GENERAL, 1, &r);
        }
}

static BcShadow *bc_shadow_create(NvnTexture *t, TexBackend *b, VkFormat vf, uint32_t bsize, BcShadow *from) {
    bool is3d = b->base_type == VK_IMAGE_VIEW_TYPE_3D;
    uint32_t nlv = b->levels < 16 ? b->levels : 16, w = 1, h = 1, nslices = 0;
    BcShadow *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    for (uint32_t lv = 0; lv < nlv; lv++) {  // (level 0 wide enough that each level's blocks fit: 20 texels - 5, 3, 2, 1, 1;
        uint32_t bw = bc_blocks(b->width, lv), bh = bc_blocks(b->height, lv);  // a level of one block fits any: its extent is
        if (bw > 1 && bw << lv > w) w = bw << lv;                               // at least 1)
        if (bh > 1 && bh << lv > h) h = bh << lv;
        s->first[lv] = nslices;
        nslices += level_slices(b, lv);
    }
    {   // (as many levels as the image's largest side allows: that side at least 2^(levels - 1))
        uint32_t big = w > h ? w : h;
        if (is3d && b->depth > big) big = b->depth;
        if (big < 1u << (nlv - 1)) *(w >= h ? &w : &h) = 1u << (nlv - 1);
    }
    TexBackend *i = &s->img;
    i->width = w, i->height = h, i->depth = b->depth, i->layers = b->layers, i->levels = nlv, i->samples = 1;
    i->format = vf, i->aspect = VK_IMAGE_ASPECT_COLOR_BIT, i->base_type = b->base_type;
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                            .flags = is3d ? VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT : 0,  // (slices drawn through 2D views)
                            .imageType = is3d ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D, .format = vf,
                            .extent = {w, h, b->depth}, .mipLevels = nlv, .arrayLayers = b->layers,
                            .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                            .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                     VK_IMAGE_USAGE_TRANSFER_DST_BIT};  // (bc_shadow_fill)
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    if (!(s->drawn = calloc(nslices, 1)) || vmaCreateImage(g_vk.vma, &ci, &ai, &i->image, &i->mem, NULL) != VK_SUCCESS) {
        static int nfail;
        if (nfail++ < 4) LOG("[vk] BC %ux%ux%u drawn into as %d: no shadow image\n", t->width, t->height, t->depth, vf);
        free(s->drawn);
        free(s);
        return NULL;
    }
    vk_image_init_layout(vk_upload_cmd(), i->image, VK_IMAGE_ASPECT_COLOR_BIT);
    s->bsize = bsize;
    bc_shadow_fill(t, b, s, from);
    if (from) {  // (replaced: not dirty - vk_bc_shadows_resolve decoded it)
        views_forget(&from->img);
        defer((Dead){.img = from->img.image, .mem = from->img.mem});
        free(from->drawn);
        free(from);
    }
    b->bc_shadow = s;
    static int nlog;
    if (nlog++ < 8) LOG("[vk] BC texture %ux%ux%u (nvn %#x) drawn into as %d: blocks decoded after the draws\n",
                        t->width, t->height, t->depth, t->format, vf);
    return s;
}

// The format of the shadow a render target view of t draws into, VK_FORMAT_UNDEFINED when it draws without one
static VkFormat bc_shadow_format(const NvnTexture *t, const NvnTextureView *v) {
    const TexBackend *b = t->backend;
    static int off = -1;  // (LARECOMP_NO_BC_SHADOW=1: none - the draws land in the decoded texels, as before)
    if (off < 0) off = getenv("LARECOMP_NO_BC_SHADOW") != NULL;
    if (off || !b || !b->bc_vf || !v || !(v->setmask & 4) || b->samples > 1) return VK_FORMAT_UNDEFINED;
    const FormatInfo *bf = t->layout.fmt, *vfi = nvn_format_info(v->format);
    if (!bf || !vfi || bf->bw != 4 || bf->bh != 4 || vfi->bw != 1 || vfi->bh != 1 || vfi->bpb != bf->bpb) return VK_FORMAT_UNDEFINED;
    uint32_t lv = v->setmask & 1 ? v->base_level : 0;
    int rt3d = rt3d_mode();
    if (lv >= b->levels || lv >= 16 || (b->base_type == VK_IMAGE_VIEW_TYPE_3D && (rt3d == 0 || (rt3d == 1 && lv > 0))))
        return VK_FORMAT_UNDEFINED;  // (LARECOMP_3D_RT: as vk_view)
    return vk_format(v->format);
}

VkImageView vk_bc_shadow_view(NvnTexture *t, const NvnTextureView *v, VkFormat *fmt, uint32_t *w, uint32_t *h) {
    TexBackend *b = t->backend;
    VkFormat vf = bc_shadow_format(t, v);
    if (!vf) return VK_NULL_HANDLE;
    const FormatInfo *bf = t->layout.fmt;
    uint32_t lv = v->setmask & 1 ? v->base_level : 0, z = v->setmask & 2 ? v->min_layer : 0;
    BcShadow *s = b->bc_shadow, *from = NULL;
    if (s && s->img.format != vf) {  // (one drawn into in another format: vk_bc_shadows_resolve decoded it, unless it is
        if (s->dirty) return VK_NULL_HANDLE;  // a target of this pass too; a new one takes its blocks)
        from = s, s = NULL;
    }
    if (!s && nbc_dirty < (int)(sizeof bc_dirty / sizeof *bc_dirty)) s = bc_shadow_create(t, b, vf, bf->bpb, from);
    if (!s || (!s->dirty && nbc_dirty == (int)(sizeof bc_dirty / sizeof *bc_dirty))) return VK_NULL_HANDLE;
    uint32_t n = level_slices(b, lv);
    if (z >= n) z = n - 1;
    VkImageView view = vk_image_view(&s->img, VK_IMAGE_VIEW_TYPE_2D, vf, lv, 1, z, 1, IDENTITY, VK_IMAGE_ASPECT_COLOR_BIT);
    if (!view) return VK_NULL_HANDLE;
    *fmt = vf;
    *w = bc_blocks(b->width, lv), *h = bc_blocks(b->height, lv);
    s->drawn[s->first[lv] + z] = 1;
    if (!s->dirty) s->dirty = true, bc_dirty[nbc_dirty++] = b;
    return view;
}

// The blocks drawn into b's shadow, back on the CPU and decoded into its image
static void bc_shadow_resolve(TexBackend *b) {
    BcShadow *s = b->bc_shadow;
    bool is3d = b->base_type == VK_IMAGE_VIEW_TYPE_3D;
    uint32_t nlv = s->img.levels, nslices = s->first[nlv - 1] + level_slices(b, nlv - 1), n = 0;
    VkBufferImageCopy *rg = malloc(nslices * sizeof *rg);
    if (!rg) {
        LOG("[vk] BC %ux%ux%u: no memory to decode its shadow\n", b->width, b->height, b->depth);
        memset(s->drawn, 0, nslices);  // (what was drawn is lost; the shadow stays usable)
        s->dirty = false;
        return;
    }
    uint64_t total = 0;
    for (uint32_t lv = 0; lv < nlv; lv++)
        for (uint32_t z = 0; z < level_slices(b, lv); z++) {
            if (!s->drawn[s->first[lv] + z]) continue;
            uint32_t wb = bc_blocks(b->width, lv), hb = bc_blocks(b->height, lv);
            rg[n++] = (VkBufferImageCopy){.bufferOffset = total, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, lv, is3d ? 0 : z, 1},
                                          .imageOffset = {0, 0, is3d ? (int32_t)z : 0}, .imageExtent = {wb, hb, 1}};
            total += (uint64_t)wb * hb * s->bsize;
        }
    if (n) {
        VkSpan rb = vk_readback(total);
        for (uint32_t i = 0; i < n; i++) rg[i].bufferOffset += rb.off;
        VkCommandBuffer cb = vk_cmd();
        vk_full_barrier(cb);
        vkCmdCopyImageToBuffer(cb, s->img.image, VK_IMAGE_LAYOUT_GENERAL, rb.buf, n, rg);
        VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                               .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT,
                               .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT};
        VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
        vkCmdPipelineBarrier2(cb, &di);
        uint64_t t0 = SDL_GetTicksNS();
        renderer_flush();  // (the blocks on the CPU right after)
        vk_readback_ready(total);
        uint64_t t1 = SDL_GetTicksNS();
        cb = vk_cmd();
        for (uint32_t i = 0; i < n; i++) {
            const VkBufferImageCopy *r = &rg[i];
            bc_upload_blocks(cb, b, (const uint8_t *)rb.ptr + (r->bufferOffset - rb.off), r->imageExtent.width,
                             r->imageExtent.height, s->bsize, r->imageSubresource.mipLevel,
                             r->imageSubresource.baseArrayLayer, (uint32_t)r->imageOffset.z, NULL);
        }
        vk_full_barrier(cb);
        // (each decode: the GPU waited for - the render thread blocked - and the CPU's decode; the first 8, then every 64th)
        static uint64_t nres;
        if (nres++ < 8 || nres % 64 == 0) {
            uint64_t nonzero = 0, t2 = SDL_GetTicksNS();
            for (uint64_t i = 0; i < total; i++) nonzero += ((const uint8_t *)rb.ptr)[i] != 0;
            LOG("[vk] BC %ux%ux%u: decode %llu at frame %llu: %u slices (%llu of %llu bytes nonzero), GPU wait %.2f ms, decode %.2f ms\n",
                b->width, b->height, b->depth, (unsigned long long)nres, (unsigned long long)vk_frame_counter(), n,
                (unsigned long long)nonzero, (unsigned long long)total, (t1 - t0) / 1e6, (t2 - t1) / 1e6);
        }
    }
    free(rg);
    memset(s->drawn, 0, nslices);
    s->dirty = false;
}

void vk_bc_shadows_resolve(NvnTexture *const *targets, const NvnTextureView *views, const uint8_t *has_view, int ntargets) {
    for (int k = 0; k < nbc_dirty; k++) {
        TexBackend *b = bc_dirty[k];
        bool drawn = false;  // (still being drawn into: the next pass's target, through a view in the shadow's format -
                             // another one replaces the shadow, vk_bc_shadow_view)
        for (int i = 0; i < ntargets; i++)
            drawn |= targets[i] && targets[i]->backend == b && has_view[i] &&
                     bc_shadow_format(targets[i], &views[i]) == b->bc_shadow->img.format;
        if (drawn) continue;
        bc_shadow_resolve(b);
        bc_dirty[k--] = bc_dirty[--nbc_dirty];
    }
}
#endif

// A texture first drawn into at a level past 0, its mips made from the level the CPU filled: that level uploaded
// before the texture becomes the GPU's. BOTW fills its 32x32x32 noise volume on the CPU and draws the mips from it (then
// compresses it to BC4); never uploaded, it stayed zero - the fast-travel dissolve without its noise.
void vk_tex_upload_for_mips(NvnTexture *t) {
    TexBackend *b = t->backend;
    if (b && (b->gpu_owned || b->uploaded)) return;
    static int nlog;
    if (nlog++ < 8) LOG("[vk] %ux%ux%u (nvn %#x) first drawn into at a level past 0: its CPU contents uploaded first\n",
                        t->width, t->height, t->depth, t->format);
    vk_tex(t, false);
}

// 1x1 black textures for unbound slots, per type
VkImageView vk_dummy_view(int textype) {
    static TexBackend dummies[10];
    static VkImageView views[10];
    if (textype < 0 || textype >= 10) textype = TEXTYPE_2D;
    if (views[textype]) return views[textype];
    TexBackend *b = &dummies[textype];
    VkImageViewType vt = view_type_for(textype);
    bool cube = vt == VK_IMAGE_VIEW_TYPE_CUBE || vt == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .flags = cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0,
                            .imageType = vt == VK_IMAGE_VIEW_TYPE_3D ? VK_IMAGE_TYPE_3D
                                       : vt == VK_IMAGE_VIEW_TYPE_1D || vt == VK_IMAGE_VIEW_TYPE_1D_ARRAY ? VK_IMAGE_TYPE_1D : VK_IMAGE_TYPE_2D,
                            .format = VK_FORMAT_R8G8B8A8_UNORM, .extent = {1, 1, 1}, .mipLevels = 1, .arrayLayers = cube ? 6 : 1,
                            .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                            .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &b->image, &b->mem, NULL));
    VkCommandBuffer cb = vk_upload_cmd();
    vk_image_init_layout(cb, b->image, VK_IMAGE_ASPECT_COLOR_BIT);
    VkClearColorValue zero = {{0, 0, 0, 0}};
    VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, cube ? 6 : 1};
    vkCmdClearColorImage(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &all);
    b->format = VK_FORMAT_R8G8B8A8_UNORM;
    b->levels = 1;
    b->layers = cube ? 6 : 1;
    views[textype] = vk_image_view(b, vt, b->format, 0, 1, 0, cube ? 6 : 1, IDENTITY, VK_IMAGE_ASPECT_COLOR_BIT);
    return views[textype];
}

// ================================================================== samplers
static VkCompareOp compare_op(uint32_t f) {
    switch (f) {
    case 1: return VK_COMPARE_OP_NEVER;
    case 2: return VK_COMPARE_OP_LESS;
    case 3: return VK_COMPARE_OP_EQUAL;
    case 4: return VK_COMPARE_OP_LESS_OR_EQUAL;
    case 5: return VK_COMPARE_OP_GREATER;
    case 6: return VK_COMPARE_OP_NOT_EQUAL;
    case 7: return VK_COMPARE_OP_GREATER_OR_EQUAL;
    default: return VK_COMPARE_OP_ALWAYS;
    }
}

static VkSampler make_sampler(const NvnSamplerDesc *d, bool compare);

VkSampler vk_sampler(NvnSamplerDesc *d) {
    if (!d->backend) d->backend = (void *)make_sampler(d, true);
    return (VkSampler)d->backend;
}

// The sampler for a lookup without depth comparison (a plain texture() in the shader): a comparison sampler there is
// undefined in Vulkan. Turnip ignores the comparison; Qualcomm's driver applies it - BOTW's linear-depth pass samples
// its depth buffer through a comparison sampler and got 0 everywhere: no lighting, Link a black silhouette. Kept per
// comparison sampler (the slot's VkSampler), so the descriptor struct the game sees stays as it is.
VkSampler vk_sampler_plain(NvnSamplerDesc *d) {
    VkSampler s = vk_sampler(d);
    if (!d->compare_mode) return s;
    static struct { VkSampler cmp, plain; } tab[256];
    static int n, next;
    for (int i = 0; i < n; i++) if (tab[i].cmp == s) return tab[i].plain;
    VkSampler p = make_sampler(d, false);
    int i = n < 256 ? n++ : next++ % 256;  // (full: the oldest pair goes; its sampler stays alive, as the slots' do)
    tab[i].cmp = s; tab[i].plain = p;
    return p;
}

// The sampler for a lookup without depth comparison of a depth texture: point sampled, mip included. The game binds a
// trilinear sampler for such reads, but on the Switch they land on one texel; filtered, TOTK's 200x112 shadow mask
// rebuilt positions in mid-air at object edges and shadowed them - a dark halo around Link on the wall behind him
// (MacNativeGames PR #104). LARECOMP_DEPTH_FILTERED=1: as the game's sampler says.
VkSampler vk_sampler_point(NvnSamplerDesc *d) {
    static int off = -1;
    if (off < 0) off = getenv("LARECOMP_DEPTH_FILTERED") != NULL;
    VkSampler s = vk_sampler_plain(d);
    if (off || (d->mag_filter != 1 && d->min_filter != 1 && d->min_filter < 3 && d->max_aniso <= 1)) return s;
    static struct { VkSampler from, point; } tab[256];
    static int n, next;
    for (int i = 0; i < n; i++) if (tab[i].from == s) return tab[i].point;
    NvnSamplerDesc p = *d;
    p.mag_filter = 0;
    p.min_filter = p.min_filter <= 1 ? 0 : 2;  // (nearest, or nearest of the nearest level)
    p.max_aniso = 1;
    VkSampler q = make_sampler(&p, false);
    int i = n < 256 ? n++ : next++ % 256;
    tab[i].from = s; tab[i].point = q;
    return q;
}

// A format the GPU can't filter linearly (no SAMPLED_IMAGE_FILTER_LINEAR): undefined through a linear sampler. Mali's
// drivers list R16G16B16A16_UNORM so - BOTW's grass reads one in its vertex shader, and an older driver returned
// garbage: the grass stretched and black (#307 Immortalis-G715, #258 G68; #244, Propinbo). Those take the sampler's
// nearest twin instead (exec.c). LARECOMP_NO_FILTER_FALLBACK=1: as before.
bool vk_format_filters_linear(VkFormat f) {
    // (asked for every texture a draw binds: the core formats, < 256, answered from a table - a search of the list
    // below was 1% of the render thread on the POCO F7 Ultra, simpleperf 2026-11-14)
    static int8_t direct[256];  // 0 not asked yet, 1 filters, -1 doesn't
    if ((unsigned)f < 256 && direct[f]) return direct[f] > 0;
    static struct { VkFormat f; bool ok; } cache[64];
    static int n;
    for (int i = 0; i < n; i++) if (cache[i].f == f) return cache[i].ok;
    bool ok = format_supports(f, VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) || getenv("LARECOMP_NO_FILTER_FALLBACK");
    if (!ok) LOG("[vk] format %d can't be filtered linearly on this GPU: its textures sampled nearest\n", f);
    if ((unsigned)f < 256) direct[f] = ok ? 1 : -1;
    else if (n < 64) cache[n].f = f, cache[n].ok = ok, n++;
    return ok;
}

VkSampler vk_sampler_nearest(NvnSamplerDesc *d, bool compare) {
    // Pool descriptors can be rewritten at the same address: cache their values, not their pointers.
    static struct { NvnSamplerDesc d; bool compare; VkSampler s; } tab[256];
    static int n, next;
    NvnSamplerDesc point = *d;
    point.mag_filter = 0;
    point.min_filter = point.min_filter <= 1 ? 0 : 2;
    point.max_aniso = 1;
    for (int i = 0; i < n; i++)
        if (tab[i].compare == compare && !memcmp(&tab[i].d, &point, sizeof point)) return tab[i].s;
    VkSampler s = make_sampler(&point, compare);
    int i = n < 256 ? n++ : next++ % 256;
    tab[i].d = point; tab[i].compare = compare; tab[i].s = s;
    return s;
}

static VkSampler make_sampler(const NvnSamplerDesc *d, bool compare) {
    VkSamplerCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.magFilter = d->mag_filter == 1 ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    uint32_t mf = d->min_filter;
    si.minFilter = (mf == 1 || mf == 3 || mf == 5) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    si.mipmapMode = mf == 4 || mf == 5 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    VkSamplerAddressMode modes[3];
    bool border = false;
    for (int i = 0; i < 3; i++) {
        switch (d->wrap[i]) {
        // NVN wrap modes: 0 clamp, 1 repeat, 2 mirror clamp, 3 mirror clamp to edge, 4 mirror clamp to border, 5 clamp to
        // border, 6 mirrored repeat, 7 clamp to edge. BOTW's agl table (main + 0x1c21ccc, agl wrap -> NVN: [1, 6, 7, 5, 3,
        // 0, 3, 4]) is in agl's own order, not GX2's: read as GX2 it swapped 3 and 5, and the sun's shadow map (wrap 5,
        // clamp to border) turned mirror-once - sunlight through the shrine's walls.
        case 0: case 7: modes[i] = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE; break;
        case 1: modes[i] = VK_SAMPLER_ADDRESS_MODE_REPEAT; break;
        case 2: case 3: modes[i] = VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE; break;
        case 4: case 5: modes[i] = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER; border = true; break;
        case 6: modes[i] = VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT; break;
        default: modes[i] = VK_SAMPLER_ADDRESS_MODE_REPEAT;
        }
    }
    si.addressModeU = modes[0]; si.addressModeV = modes[1]; si.addressModeW = modes[2];
    si.minLod = d->lod_min;
    si.maxLod = d->lod_max > 1000 ? VK_LOD_CLAMP_NONE : d->lod_max;
    if (mf <= 1) si.maxLod = si.minLod + 0.25f;  // not mipmapped: stay on the base level
    if (si.maxLod < si.minLod) si.maxLod = si.minLod;
    si.mipLodBias = d->lod_bias;
    float aniso = d->max_aniso;
    {   // Only boost anisotropic filtering on samplers where the game already enabled anisotropy (d->max_aniso > 1):
        // forcing anisotropy onto non-anisotropic mipmapped LUTs / sky domes causes concentric seam rings in the sky!
        static float min_aniso = -1.0f;
        if (min_aniso < 0.0f) {
            const char *e = getenv("LARECOMP_MIN_ANISO");
            bool mali_g925 = g_vk.props.vendorID == 0x13B5 && strstr(g_vk.props.deviceName, "G925") != NULL;
            min_aniso = e ? (float)atof(e) : (mali_g925 ? 4.0f : 0.0f);
        }
        if (d->max_aniso > 1.0f && min_aniso > aniso && mf >= 3 && !d->compare_mode) aniso = min_aniso;
    }
    if (aniso > 1 && g_vk.props.limits.maxSamplerAnisotropy >= 2.0f) {
        si.anisotropyEnable = VK_TRUE;
        si.maxAnisotropy = fminf(aniso, fminf(16.0f, g_vk.props.limits.maxSamplerAnisotropy));
    }
    static float lodmin = -1;
    if (lodmin < 0) lodmin = getenv("LARECOMP_LOD_MIN") ? (float)atof(getenv("LARECOMP_LOD_MIN")) : 0;
    if (lodmin > 0 && mf > 1) si.minLod = fmaxf(si.minLod, lodmin);
    static int stest = -1;
    if (stest < 0) stest = getenv("LARECOMP_SAMPLER_TEST") != NULL;
    if (stest && mf > 1) { si.minLod = 0; si.maxLod = VK_LOD_CLAMP_NONE; si.anisotropyEnable = VK_TRUE; si.maxAnisotropy = 16; }
    if (d->compare_mode && compare) {
        si.compareEnable = VK_TRUE;
        si.compareOp = getenv("LARECOMP_NO_SHADOW") ? VK_COMPARE_OP_ALWAYS : compare_op(d->compare_func);
    }
    VkSamplerCustomBorderColorCreateInfoEXT cb = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT};
    if (border) {
        const float *c = d->border;
        if (c[0] == 0 && c[1] == 0 && c[2] == 0 && c[3] == 0) si.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
        else if (c[0] == 0 && c[1] == 0 && c[2] == 0 && c[3] == 1) si.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
        else if (c[0] == 1 && c[1] == 1 && c[2] == 1 && c[3] == 1) si.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
        else if (g_vk.custom_border) {
            memcpy(cb.customBorderColor.float32, c, 16);
            si.borderColor = VK_BORDER_COLOR_FLOAT_CUSTOM_EXT;
            si.pNext = &cb;
        } else si.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    }
    VkSampler s;
    VK_CHECK(vkCreateSampler(g_vk.dev, &si, NULL, &s));
    return s;
}

VkSampler vk_default_sampler(bool linear) {
    static VkSampler s[2];
    if (!s[linear]) {
        VkSamplerCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
                                  .magFilter = linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
                                  .minFilter = linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
                                  .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                  .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                  .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .maxLod = 0.25f};
        VK_CHECK(vkCreateSampler(g_vk.dev, &si, NULL, &s[linear]));
    }
    return s[linear];
}
