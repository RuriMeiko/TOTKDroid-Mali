// Training pairs for S2NSR's network (tools/s2nsr_train.py): LARECOMP_S2NSR_DUMP=<count>. Each pair is one moment of the game drawn twice, its 3D scene small, as the
// network gets it, and at twice the final image's size, brought down to that size: what the network should make of it, with the detail and the clean edges of 4 samples a
// pixel. No resize stands in for the small one: it has the aliasing and the texture levels the game gives at that size.
//
// The world has to stand still between the two: the game's time step (nvn/objects.c frame_step) is short meanwhile (vk_nsr_dump_step). A pair goes: the game runs <GAP> frames; the
// clock stops, the scene goes small and is taken once it has settled; large, taken; small again, taken a second time. Where the two small ones differ something still
// moved (what counts frames, not time): the file has both, for the training to leave those places out, and a pair with much of it is dropped.
//
// The scene is taken at its composite into the final image, before the HUD (exec.c scene_upscale), in its own format and values.
// Between pairs Link walks and the camera turns by themselves when the run is a scripted one (LARECOMP_INPUT, hle/input.c).
// Switches: LARECOMP_S2NSR_DUMP_DIR (s2nsrdump); LARECOMP_S2NSR_DUMP_FROM, the first frame (1800: the title and the load are over); LARECOMP_S2NSR_DUMP_GAP (90 frames
// played between pairs); LARECOMP_S2NSR_DUMP_SETTLE (10 frames after the clock stops), _STEP (4 after a change of size); LARECOMP_S2NSR_DUMP_LOW, the small sizes in percent of the final image's, taken in
// turn ("50,66.6667,75"); LARECOMP_S2NSR_DUMP_DIFF, the largest mean difference of the two small ones, in 1/255 (4).
//
// The file, pair-<frame>.bin, little-endian: "NDSD", uint32 version 1, uint32 input w, h, VkFormat, output w, h, VkFormat, encoding (2: the values as they are in that format),
// uint32 frame, float the small ones' difference, then the input's texels, the output's and the second input's, 4 bytes each. (Swap2-Native's pairs, with an encoding of our own.)
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "s2nsr.h"
#include "s2nfg.h"
#include "../../rt.h"

uint64_t renderer_present_count(void);
void renderer_flush(void);

enum { RUN, LOW, HIGH, AGAIN };
static struct {
    int left, n, dropped, gap, settle, step, nlow, turn;
    double low[8], maxdiff;
    long from;
    int phase;
    uint64_t since, first;       // the frame the phase began; the first picture's
    uint32_t w, h;               // the final image's scene size, once seen
    TexBackend small;            // the large one brought down
    uint8_t *px[3];              // LOW, HIGH and AGAIN's texels
    size_t cap[3];
    uint32_t pw[3], ph[3];
    VkFormat fmt;
} D = {.left = -1};
static atomic_bool hold;         // the game's clock stands still (read by the game's thread)

static double num(const char *name, double def) { const char *e = getenv(name); return e && *e ? atof(e) : def; }

bool vk_nsr_dump_on(void) {
    if (D.left < 0) {
        D.left = (int)num("LARECOMP_S2NSR_DUMP", 0);
        if (D.left < 0) D.left = 0;
        D.from = (long)num("LARECOMP_S2NSR_DUMP_FROM", 1800);
        D.gap = (int)num("LARECOMP_S2NSR_DUMP_GAP", 90);
        D.settle = (int)num("LARECOMP_S2NSR_DUMP_SETTLE", 10);
        D.step = (int)num("LARECOMP_S2NSR_DUMP_STEP", 4);
        D.maxdiff = num("LARECOMP_S2NSR_DUMP_DIFF", 4);
        const char *e = getenv("LARECOMP_S2NSR_DUMP_LOW");
        for (const char *p = e && *e ? e : "50,66.6667,75"; *p && D.nlow < 8;) {
            char *q;
            double v = strtod(p, &q);
            if (q == p) break;
            if (v >= 20 && v < 100) D.low[D.nlow++] = v / 100;
            p = *q == ',' ? q + 1 : q;
        }
        if (!D.nlow) D.low[D.nlow++] = 0.5;
    }
    return D.left > 0;
}
bool vk_nsr_dump_hold(void) { return atomic_load_explicit(&hold, memory_order_relaxed); }
// The world's step (s) while the clock is held; 0 otherwise. 1/120 s, the shortest the game gets on its own (nvn/objects.c
// frame_step_update): with less, down to next to nothing or by degrees to 1/960, its physics read outside its memory or
// gave up (svcBreak) within a few frames, 2026-12-21. So the world does go on a little, 8 frames of it between a pair's two
// pictures: nobody walks or turns the camera then (vk_nsr_dump_stick), and what still moves shows between the two small ones
float vk_nsr_dump_step(void) { return vk_nsr_dump_hold() ? 1.0f / 120 : 0; }

static bool place(void) { return renderer_present_count() >= (uint64_t)D.from; }

// (hle/input.c, the game's thread) the first half of the frames played between pairs walks and turns the camera, up and down
// in turn; in the rest it comes to rest
void vk_nsr_dump_stick(int32_t *lx, int32_t *ly, int32_t *rx, int32_t *ry) {
    if (D.left <= 0 || !place()) return;
    *lx = *ly = *rx = *ry = 0;
    if (D.phase != RUN || (renderer_present_count() - D.since) * 2 >= (uint64_t)D.gap) return;
    static const int32_t tilt[4] = {-14000, 14000, 14000, -14000};
    *ly = 32767, *rx = 26000, *ry = tilt[(D.n + D.dropped) & 3];
}

static void go(int phase) {
    D.phase = phase, D.since = renderer_present_count();
    atomic_store_explicit(&hold, phase != RUN, memory_order_relaxed);
}

// (device.c, each present) the scene's scale of this moment, from the final image's
void vk_nsr_dump_scale(double sx, double sy, double *scene_sx, double *scene_sy) {
    if (!vk_nsr_dump_on()) return;
    uint64_t now = renderer_present_count();
    if (!place()) {
        if (D.phase != RUN) go(RUN);
        return;
    }
    if (D.phase == RUN && D.w && now - D.since >= (uint64_t)D.gap) go(LOW);
    // (a menu, a load, a movie: no composite came; the game goes on, for another try)
    if (D.phase != RUN && now - D.since > (uint64_t)D.settle + 120) go(RUN);
    if (D.phase == RUN) return;
    double k = D.phase == HIGH ? 2 : D.low[D.turn % D.nlow];
    *scene_sx = k * sx * 1920 / 1600, *scene_sy = k * sy * 1080 / 900;  // (the scene's own size is 1600x900, 896 of its rows a target)
    // (the small one's rows a multiple of 6: the truth, at a simple ratio of it, has whole rows too)
    if (D.phase != HIGH) *scene_sy = 6 * round(*scene_sy * 896 / 6) / 896;
}

static bool small_image(uint32_t w, uint32_t h, VkFormat f) {
    TexBackend *t = &D.small;
    if (t->image && t->width == w && t->height == h && t->format == f) return true;
    if (t->image) vk_views_forget(t), vk_defer_image(t->image, t->mem);
    memset(t, 0, sizeof *t);
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = f, .extent = {w, h, 1}, .mipLevels = 1,
                            .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                            .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    if (vmaCreateImage(g_vk.vma, &ci, &ai, &t->image, &t->mem, NULL)) { t->image = VK_NULL_HANDLE; return false; }
    t->format = f, t->base_type = VK_IMAGE_VIEW_TYPE_2D, t->width = w, t->height = h, t->depth = t->layers = t->levels = t->samples = 1;
    t->aspect = VK_IMAGE_ASPECT_COLOR_BIT, t->gpu_owned = t->uploaded = true;
    vk_image_init_layout(vk_cmd(), t->image, t->aspect);
    return true;
}

// The scene's texels into px[i], at w x h (waits for the GPU)
static bool take(int i, TexBackend *b, uint32_t w, uint32_t h) {
    VkImage from = b->image;
    VkCommandBuffer cb = vk_cmd();
    const VkImageSubresourceLayers l = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    vk_full_barrier(cb);
    if (w != b->width || h != b->height) {
        if (!small_image(w, h, b->format)) return false;
        cb = vk_cmd();
        VkImageBlit r = {.srcSubresource = l, .srcOffsets = {{0, 0, 0}, {(int32_t)b->width, (int32_t)b->height, 1}},
                         .dstSubresource = l, .dstOffsets = {{0, 0, 0}, {(int32_t)w, (int32_t)h, 1}}};
        vkCmdBlitImage(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, D.small.image, VK_IMAGE_LAYOUT_GENERAL, 1, &r, VK_FILTER_LINEAR);
        vk_full_barrier(cb);
        from = D.small.image;
    }
    size_t n = (size_t)w * h * 4;
    if (n > D.cap[i]) {
        uint8_t *p = realloc(D.px[i], n);
        if (!p) return false;
        D.px[i] = p, D.cap[i] = n;
    }
    VkSpan out = vk_readback(n);
    VkBufferImageCopy c = {.bufferOffset = out.off, .imageSubresource = l, .imageExtent = {w, h, 1}};
    vkCmdCopyImageToBuffer(cb, from, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &c);
    renderer_flush();
    vk_readback_ready(n);
    memcpy(D.px[i], out.ptr, n);
    D.pw[i] = w, D.ph[i] = h, D.fmt = b->format;
    return true;
}

static float ufloat(uint32_t v, int mant) {  // (B10G11R11's 6 or 5 bits of mantissa under 5 of exponent)
    uint32_t e = v >> mant, m = v & ((1u << mant) - 1);
    float f = (float)m / (float)(1u << mant);
    return e == 31 ? 65024 : e ? ldexpf(1 + f, (int)e - 15) : ldexpf(f, -14);
}
static void rgb(uint32_t v, VkFormat fmt, float o[3]) {
    if (fmt == VK_FORMAT_B10G11R11_UFLOAT_PACK32) {  // (up to 1 counted: the size of a difference, no more)
        o[0] = ufloat(v & 2047, 6), o[1] = ufloat((v >> 11) & 2047, 6), o[2] = ufloat(v >> 22, 5);
        for (int c = 0; c < 3; c++) o[c] = fminf(o[c], 1) * 255;
        return;
    }
    for (int c = 0; c < 3; c++) o[c] = fmt == VK_FORMAT_A2B10G10R10_UNORM_PACK32 ? (float)((v >> (10 * c)) & 1023) * (255.0f / 1023) : (float)((v >> (8 * c)) & 255);
}
// the mean difference of the two small ones, 1/255 (and the picture's own mean, to leave out a black screen)
static float difference(float *mean) {
    const uint32_t *a = (const uint32_t *)D.px[0], *b = (const uint32_t *)D.px[2];
    size_t n = (size_t)D.pw[0] * D.ph[0];
    double d = 0, m = 0;
    for (size_t i = 0; i < n; i++) {
        float x[3], y[3];
        rgb(a[i], D.fmt, x), rgb(b[i], D.fmt, y);
        for (int c = 0; c < 3; c++) d += fabsf(x[c] - y[c]), m += x[c];
    }
    *mean = (float)(m / (double)(n * 3));
    return (float)(d / (double)(n * 3));
}

static void save(float diff) {
    const char *dir = getenv("LARECOMP_S2NSR_DUMP_DIR");
    if (!dir || !*dir) dir = "s2nsrdump";
    if (!D.n) mkdir(dir, 0770);
    char path[600];
    uint32_t frame = (uint32_t)renderer_present_count();
    snprintf(path, sizeof path, "%s/pair-%08u.bin", dir, frame);
    FILE *f = fopen(path, "wb");
    uint32_t hd[9] = {1, D.pw[0], D.ph[0], (uint32_t)D.fmt, D.pw[1], D.ph[1], (uint32_t)D.fmt, 2, frame};
    size_t a = (size_t)D.pw[0] * D.ph[0] * 4, b = (size_t)D.pw[1] * D.ph[1] * 4;
    bool ok = f && fwrite("NDSD", 1, 4, f) == 4 && fwrite(hd, 4, 9, f) == 9 && fwrite(&diff, 4, 1, f) == 1 &&
              fwrite(D.px[0], 1, a, f) == a && fwrite(D.px[1], 1, b, f) == b && fwrite(D.px[2], 1, a, f) == a;
    if (f && fclose(f)) ok = false;
    if (!ok) { LOG("[s2nsr] %s was not written (disk full?): the pairs stop\n", path); if (f) remove(path); D.left = 0; return; }
    D.n++, D.left--;
    LOG("[s2nsr] pair %d: %ux%u -> %ux%u, still to %.3f/255 (%d dropped)%s\n", D.n, D.pw[0], D.ph[0], D.pw[1], D.ph[1], diff, D.dropped, D.left ? "" : "; that was the last");
}

// (exec.c scene_upscale) the scene's texture, about to be drawn into the final image at ow x oh
void vk_nsr_dump_scene(TexBackend *b, uint32_t ow, uint32_t oh) {
    if (!vk_nsr_dump_on()) return;
    D.w = ow, D.h = oh;
    uint64_t now = renderer_present_count();
    // (the bushes and Link's hair move a little each frame whatever the clock: after the first picture only a few frames
    // a size, always an even number of them, as the grass's textures take turns)
    if (D.phase == RUN || now - D.since < (uint64_t)(D.phase == LOW ? D.settle : D.step)) return;
    if (D.phase != LOW && ((now - D.first) & 1)) return;
    if (b->format != VK_FORMAT_A2B10G10R10_UNORM_PACK32 && b->format != VK_FORMAT_R8G8B8A8_UNORM && b->format != VK_FORMAT_B10G11R11_UFLOAT_PACK32) {
        LOG("[s2nsr] the scene's format is %d: no pairs from it\n", b->format);
        D.left = 0, go(RUN);
        return;
    }
    // (the size asked for has not come yet)
    bool big = b->width + 8 >= 2 * ow && b->height * 1.01 + 8 >= 2 * oh;
    if (D.phase == HIGH ? !big : b->width >= ow) return;
    // (the game drew a part of its target only, its own dynamic resolution: the two would not show the same)
    const SceneNow *c = s2_scene();
    uint32_t dw = 0, dh = 0;
    if (!c || !s2_scene_depth(&dw, &dh) || c->w + 1.5f < (float)dw || c->h + 1.5f < (float)dh) {
        static int told;
        if (told++ < 5) LOG("[s2nsr] no pair here: %s (%.0fx%.0f of %ux%u)\n", c ? "a part of the target is drawn" : "no camera", c ? c->w : 0, c ? c->h : 0, dw, dh);
        go(RUN);
        return;
    }
    int i = D.phase - LOW;
    // (the truth: the small one at the ratio asked for, exactly; the final image is a few rows taller than that, all of it
    // the same picture stretched)
    double r = 1 / D.low[D.turn % D.nlow];
    if (i == 1) ow = (uint32_t)lround(D.pw[0] * r), oh = (uint32_t)lround(D.ph[0] * r);
    if (!take(i, b, i == 1 ? ow : b->width, i == 1 ? oh : b->height)) { LOG("[s2nsr] out of memory for a pair\n"); D.left = 0, go(RUN); return; }
    if (D.phase == LOW) D.first = now;
    if (D.phase != AGAIN) { go(D.phase + 1); return; }
    float mean = 0, diff = D.pw[0] == D.pw[2] && D.ph[0] == D.ph[2] ? difference(&mean) : 1e9f;
    if (diff <= D.maxdiff && mean > 1) save(diff);
    else {
        if (D.dropped++ < 20) LOG("[s2nsr] a pair dropped: its two small ones differ by %.3f/255, mean %.1f\n", diff, mean);
    }
    D.turn++;
    go(RUN);
}
