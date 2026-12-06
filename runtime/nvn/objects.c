// NVN objects, builders, and state objects (everything except command recording).
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../kernel.h"
#include "../settings.h"
#include "../framepace.h"
#include "../platform.h"
#include "nvn.h"
#include "nvn_pool_table.h"
#include "vulkan/watchdog.h"
#include "vulkan/writeback_policy.h"

void renderer_sync(void);

static uint64_t next_debug_id = 1;

// ================================================================== device
// NVNdeviceInfo -> value
static uint32_t device_integer(uint32_t which) {
    static const uint32_t v[] = {
        [0] = 52, [1] = 32,            // API version: BOTW 1.0.0 was built against NVN 52.32 (it needs 52.x, >= 32)
        [2] = 14, [3] = 65536, [4] = 256, [5] = 8, [6] = 16, [7] = 4, [8] = 16, [9] = 32,
        [10] = 16, [11] = 4, [12] = 4, [13] = 4, [14] = 16, [15] = 32, [16] = 32,
        [17] = 256, [18] = 256,        // reserved texture / sampler descriptors
        [19] = 4, [20] = 8, [21] = 0x10000, [22] = 0x1000,
        [23] = 256, [24] = 256, [25] = 4096, [26] = 0x20000, [27] = 16,
        [28] = 1536, [29] = 1024, [30] = 64, [31] = 1536,
        [32] = 0x7FFFFFFF, [33] = 65535, [34] = 65535,
        [35] = 8, [36] = 1048576, [37] = 4096, [38] = 16, [39] = 0x10000,
        [40] = 1, [41] = 1, [42] = 1,  // min/max filtering, stencil8, ASTC
        [43] = 0x40000, [44] = 15, [45] = 2048,
        [46] = 1, [47] = 5, [48] = 1, [49] = 15,
        // [57]: a linear render target's row alignment (NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET: rows of
        // align(width x bytes per texel, this)). BOTW addresses its terrain height tiles (256x256 R16, 128 KB apart)
        // on the CPU with it: 4096 put rows 4 KB apart, reading past each tile - the foot placement got heights of 0
        // (or garbage) and sank Link and the NPCs into the ground (nvn_linear_rt_pitch)
        [50] = 256, [51] = 1, [52] = 0, [53] = 0, [54] = 0, [55] = 256, [56] = 1, [57] = 128,
        [58] = 1, [59] = 1, [60] = 1, [61] = 1, [62] = 1, [63] = 1, [64] = 1,
    };
    {   // LARECOMP_DEVINFO=<index>=<value>[+<index>=<value>...]: override (test what the game sizes from them)
        static int n = -1;
        static uint32_t idx[16], val[16];
        if (n < 0) {
            n = 0;
            for (const char *e = getenv("LARECOMP_DEVINFO"); e && *e && n < 16;) {
                char *q;
                idx[n] = (uint32_t)strtoul(e, &q, 0);
                if (*q != '=') break;
                val[n++] = (uint32_t)strtoul(q + 1, &q, 0);
                e = *q == '+' ? q + 1 : q;
                if (!*q || *q != '+') break;
            }
        }
        for (int i = 0; i < n; i++) if (idx[i] == which) return val[i];
    }
    static uint32_t asked[4];  // (log each index the game asks for, once)
    if (which < 128 && !(asked[which / 32] & (1u << (which % 32)))) {
        asked[which / 32] |= 1u << (which % 32);
        LOG("[nvn] device info %u -> %u\n", which, which < sizeof v / sizeof *v ? v[which] : 0);
    }
    return which < sizeof v / sizeof *v ? v[which] : 0;
}

NVN(nvnDeviceBuilderSetDefaults) { G(uint32_t, A(0), 0) = 0; }
NVN(nvnDeviceBuilderSetFlags) { G(uint32_t, A(0), 0) = (uint32_t)A(1); }
NVN(nvnDeviceBuilderGetFlags) { RET(G(uint32_t, A(0), 0)); }
NVN(nvnDeviceInitialize) {
    static bool once;
    if (!once) { once = true; backend_init(); }
    LOG("[nvn] device initialized\n");
    RET(1);
}
NVN(nvnDeviceFinalize) { (void)c; }
// The GPU never reports an error here. BOTW calls this (a thread waiting for GPU errors): each call waits a while
// (100 ms; on the Switch it blocks until an error) and says "none", so such a thread doesn't spin.
NVN(nvnDeviceWaitForError) {
    plat_sleep_until_ns(plat_now_ns() + 100000000ull);
    RET(0);
}
NVN(nvnDeviceSetDebugLabel) { (void)c; }
// NVNdeviceInfo -> value as the NVN 55.15 driver in BOTW 1.8.2's sdk answers (SavageWindRecomp, MIT): a constant
// table, with what a Tegra X1 reports for the per-device entries. BOTW 1.8.2 creates its graphics system only when
// the device reports 55.15 or later, and reads entries past NVN 53's (82, 85, 92: default command, compute and
// queue control memory sizes).
static uint32_t device_integer_v55(uint32_t which) {
    static const uint32_t v[] = {
        [0] = 55, [1] = 15,
        [2] = 14, [3] = 0x10000, [4] = 0x100, [5] = 8, [6] = 0x10, [7] = 4, [8] = 0x10, [9] = 0x20,
        [10] = 0x10, [11] = 4, [12] = 4, [13] = 4, [14] = 0x10, [15] = 0x20, [16] = 0x20,
        [17] = 0x100, [18] = 0x100, [19] = 4, [20] = 8, [21] = 0x200, [22] = 0x100,
        [23] = 256, [24] = 256,                    // scratch memory scale factors (per device)
        [25] = 0x1000, [26] = 0x20000, [27] = 0x10, [28] = 0x600, [29] = 0x400, [30] = 0x40, [31] = 0x600,
        [32] = 0xffff, [33] = 0xffff, [34] = 0xffff, [35] = 8, [36] = 0x100000, [37] = 0x1000, [38] = 0x10,
        [39] = 0x1000, [40] = 1, [41] = 1, [42] = 1,
        [43] = 0x40000,                            // L2 size (per device)
        [44] = 0xf, [45] = 0x800, [46] = 1, [47] = 1, [48] = 0x10, [49] = 5, [50] = 1, [51] = 8, [52] = 8,
        [53] = 4, [54] = 0x20,
        [55] = 256, [56] = 0x20,                   // (per device)
        [57] = 0x80,
        [58] = 0x1000, [59] = 1,                   // memory pool page size, zero-filled unmapped pages (per device)
        [60] = 4,
        [61] = 16384, [62] = 0x8000000, [63] = 2048, [64] = 16384, [65] = 16384,  // texture limits (per device)
        [66] = 1, [67] = 1, [68] = 1, [69] = 1, [70] = 5, [71] = 1, [72] = 1, [73] = 1, [74] = 1, [75] = 1,
        [76] = 1, [77] = 0x10, [78] = 0x400, [79] = 0x20, [80] = 0x1000, [81] = 0x10000, [82] = 0x10000,
        [83] = 0x100, [84] = 0x4000, [85] = 0x40000, [86] = 0x1000, [87] = 1, [88] = 4, [89] = 2, [90] = 0,
        [91] = 0x1000, [92] = 0x4000, [93] = 0x1000, [94] = 0x80, [95] = 0x20, [96] = 0xffff, [97] = 1,
        [98] = 0x20,                               // (per device)
        [99] = 0x100, [100] = 0x10, [101] = 0xffff, [102] = 0xffff, [103] = 0x100, [104] = 0x3fff,
    };
    return which < sizeof v / sizeof *v ? v[which] : 0;
}

NVN(nvnDeviceGetInteger) {
    uint32_t which = (uint32_t)A(1);
    uint32_t v = game_new_sdk() ? device_integer_v55(which) : device_integer(which);  // (NVN 55.15: TOTK too)
    if (g_game_version == 160 && which <= 1) v = which ? 311 : 53;  // (v1.6.0 needs NVN 53.x, minor >= 311: its SDK 7.3.2)
    *(int32_t *)AP(2) = (int32_t)v;
}
NVN(nvnDeviceGetCurrentTimestampInNanoseconds) {
    RET(plat_now_ns());
}
NVN(nvnDeviceGetTimestampInNanoseconds) {  // counter.timestamp: Switch GPU ticks (614.4 MHz, as the counters are written)
    if (getenv("LARECOMP_LOG_TS_CALLERS")) {  // (diagnosis) each caller once: who times the GPU (dynamic resolution, 30/60)
        static uint64_t seen[32];
        static int nseen;
        bool found = false;
        for (int i = 0; i < nseen && !found; i++) found = seen[i] == c->x[30];
        if (!found && nseen < 32) {
            seen[nseen++] = c->x[30];
            LOG("[nvn] GetTimestampInNanoseconds called from %llx\n", (unsigned long long)c->x[30]);
        }
    }
    RET((uint64_t)((unsigned __int128)G(uint64_t, A(1), 8) * 625 / 384));
}
NVN(nvnDeviceSetIntermediateShaderCache) { (void)c; }
int nvn_watch_texid(void) {  // LARECOMP_WATCH_HANDLE_TEX=<hex texture id>: handles made / bound with it (diagnosis)
    static int w = -2;
    if (w == -2) w = getenv("LARECOMP_WATCH_HANDLE_TEX") ? (int)strtol(getenv("LARECOMP_WATCH_HANDLE_TEX"), NULL, 16) : -1;
    return w;
}
NVN(nvnDeviceGetTextureHandle) {
    if ((int)(A(1) & 0xFFFFF) == nvn_watch_texid()) {
        LOG("[watch] GetTextureHandle tex %#llx sampler %llu (lr %llx)\n", (unsigned long long)A(1), (unsigned long long)A(2), (unsigned long long)c->x[30]);
        // (BOTW's eft emitter draw f_70009dc924 -> f_700119992c: x23 the emitter, its +0x1e0 the texture binding with the
        // particle file's bytes at +0x40/42/44 and the sampler object at +0x60; x25 that sampler object)
        static int told;
        if (told++ < 4 && c->x[23] > 0x100000000ull && c->x[25] > 0x100000000ull) {
            const uint8_t *res = (const uint8_t *)(uintptr_t)*(const uint64_t *)(uintptr_t)(c->x[23] + 0x1e0);
            const uint8_t *so = (const uint8_t *)(uintptr_t)c->x[25];
            LOG("[watch]   binding %p: +40 %u +42 %u +44 %u +48 %llx +60 %llx | sampler object %p:", (void *)res, *(const uint16_t *)(res + 0x40),
                *(const uint16_t *)(res + 0x42), *(const uint16_t *)(res + 0x44), (unsigned long long)*(const uint64_t *)(res + 0x48),
                (unsigned long long)*(const uint64_t *)(res + 0x60), (void *)so);
            for (int i = 0; i < 0x40; i += 4) LOG(" %08x", *(const uint32_t *)(so + i));
            LOG("\n");
        }
    }
    RET((A(1) & 0xFFFFF) | ((A(2) & 0xFFF) << 20));
}
NVN(nvnDeviceGetTexelFetchHandle) { RET(A(1) & 0xFFFFF); }
NVN(nvnDeviceGetImageHandle) { RET(A(1) & 0xFFFFF); }
NVN(nvnDeviceGetSeparateTextureHandle) { RET(A(1) & 0xFFFFF); }
NVN(nvnDeviceGetSeparateSamplerHandle) { RET((A(1) & 0xFFF) << 20); }
NVN(nvnDeviceInstallDebugCallback) { (void)c; }
NVN(nvnDeviceGenerateDebugDomainId) { RET(1); }
static uint32_t window_origin, depth_mode;
RT_ON_RESET(nvn_device_reset) { window_origin = depth_mode = 0; }  // (the next boot sets its own)
NVN(nvnDeviceSetWindowOriginMode) { window_origin = (uint32_t)A(1); LOG("[nvn] window origin mode %u\n", window_origin); }
uint64_t nvn_linear_rt_pitch(uint64_t row_bytes) {  // (a linear render target's rows in memory, as the game sees them)
    uint64_t a = device_integer(57);
    return a ? (row_bytes + a - 1) / a * a : row_bytes;
}
uint32_t nvn_window_origin(void) { return window_origin; }
uint32_t nvn_depth_mode(void) { return depth_mode; }
NVN(nvnDeviceGetWindowOriginMode) { RET(window_origin); }
NVN(nvnDeviceSetDepthMode) { depth_mode = (uint32_t)A(1); LOG("[nvn] depth mode %u\n", depth_mode); }
NVN(nvnDeviceGetDepthMode) { RET(depth_mode); }
NVN(nvnDeviceRegisterFastClearColor) { RET(1); }
NVN(nvnDeviceRegisterFastClearColori) { RET(1); }
NVN(nvnDeviceRegisterFastClearColorui) { RET(1); }
NVN(nvnDeviceRegisterFastClearDepth) { RET(1); }
NVN(nvnDeviceApplyDeferredFinalizes) { (void)c; }
NVN(nvnDeviceFinalizeCommandHandle) { (void)c; }
NVN(nvnDeviceIsExternalDebuggerAttached) { RET(0); }
NVN(nvnDeviceWalkDebugDatabase) { (void)c; }

// ================================================================== queue
// QueueBuilder layout: device@0 flags@8 cmd@0xC compute@0x10 control@0x14 mem@0x18 memsize@0x20
//                      flush@0x28 priority@0x2C
NVN(nvnQueueBuilderSetDevice) { G(uint64_t, A(0), 0) = A(1); }
NVN(nvnQueueBuilderSetDefaults) {
    memset(AP(0), 0, 0x30);
    G(uint32_t, A(0), 0x0C) = 0x10000;
    G(uint32_t, A(0), 0x10) = 0x40000;
    G(uint32_t, A(0), 0x14) = 0x4000;
    G(uint32_t, A(0), 0x28) = 0x8000;
    G(uint32_t, A(0), 0x2C) = 1;
}
NVN(nvnQueueBuilderSetFlags) { G(uint32_t, A(0), 8) = (uint32_t)A(1); }
NVN(nvnQueueBuilderSetCommandMemorySize) { G(uint32_t, A(0), 0x0C) = (uint32_t)A(1); }
NVN(nvnQueueBuilderSetComputeMemorySize) { G(uint32_t, A(0), 0x10) = (uint32_t)A(1); }
NVN(nvnQueueBuilderSetControlMemorySize) { G(uint32_t, A(0), 0x14) = (uint32_t)A(1); }
NVN(nvnQueueBuilderSetQueueMemory) { G(uint64_t, A(0), 0x18) = A(1); G(uint64_t, A(0), 0x20) = A(2); }
NVN(nvnQueueBuilderSetCommandFlushThreshold) { G(uint32_t, A(0), 0x28) = (uint32_t)A(1); }
NVN(nvnQueueBuilderSetQueuePriority) { G(uint32_t, A(0), 0x2C) = (uint32_t)A(1); }
NVN(nvnQueueBuilderGetDevice) { RET(G(uint64_t, A(0), 0)); }
NVN(nvnQueueBuilderGetFlags) { RET(G(uint32_t, A(0), 8)); }
NVN(nvnQueueBuilderGetCommandMemorySize) { *(int32_t *)AP(1) = G(int32_t, A(0), 0x0C); RET(1); }
NVN(nvnQueueBuilderGetComputeMemorySize) { *(int32_t *)AP(1) = G(int32_t, A(0), 0x10); RET(1); }
NVN(nvnQueueBuilderGetControlMemorySize) { *(int32_t *)AP(1) = G(int32_t, A(0), 0x14); RET(1); }
NVN(nvnQueueBuilderGetCommandFlushThreshold) { *(int32_t *)AP(1) = G(int32_t, A(0), 0x28); RET(1); }
NVN(nvnQueueBuilderGetQueuePriority) { RET(G(uint32_t, A(0), 0x2C)); }
NVN(nvnQueueBuilderGetMemorySize) { RET(0x10000); }  // required queue memory
NVN(nvnQueueBuilderGetQueueMemorySize) { RET(G(uint64_t, A(0), 0x20)); }
NVN(nvnQueueBuilderGetMemory) { RET(G(uint64_t, A(0), 0x18)); }

NVN(nvnQueueInitialize) { RET(1); }
NVN(nvnQueueFinalize) { (void)c; }
NVN(nvnQueueSetDebugLabel) { (void)c; }
NVN(nvnQueueGetError) { RET(0); }
NVN(nvnQueueGetTotalCommandMemoryUsed) { RET(0); }
NVN(nvnQueueGetTotalControlMemoryUsed) { RET(0); }
NVN(nvnQueueGetTotalComputeMemoryUsed) { RET(0); }
NVN(nvnQueueResetMemoryUsageCounts) { (void)c; }
NVN(nvnQueueSubmitCommands) {
    int n = (int)A(1);
    const uint64_t *handles = AP(2);
    extern void nvn_check_handles(Cpu *c, const char *what, int n, const uint64_t *h);  // cmdbuf.c
    nvn_check_handles(c, "SubmitCommands", n, handles);
    extern void nvn_check_list(uint64_t h, int depth);  // cmdbuf.c
    for (int i = 0; i < n; i++) nvn_check_list(handles[i], 0);
    for (int i = 0; i < n; i++) backend_execute(handles[i]);
}
NVN(nvnQueueFlush) { (void)c; }
#ifdef __ANDROID__
bool vk_async_on(void);
void vk_async_drain(void);
uint64_t vk_async_fence(uint64_t guest_sync);
void vk_async_wait_id(uint64_t id);
void kernel_blocking_begin(void);
void kernel_blocking_end(void);
NVN(nvnQueueFinish) {
    (void)c;
    kernel_blocking_begin();  // (a long wait: core 0 to the game's other threads, kernel.c)
    if (vk_async_on()) vk_async_drain();  // (the render thread's translation first: vulkan/async.c)
    renderer_sync();
    kernel_blocking_end();
}
#else
NVN(nvnQueueFinish) { (void)c; renderer_sync(); }
#endif

static NvnSync *sync_of(uint64_t guest) {
    NvnSync *s = HOST(NvnSync, guest);
    if (!s) { s = calloc(1, sizeof *s); SET_HOST(guest, s); }
    return s;
}
uint64_t renderer_fence_seq(void);
void renderer_wait_seq(uint64_t seq);
#ifdef __ANDROID__
static uint64_t g_newest_fence_lseq;  // (sync lag, nvnSyncWait: the render thread's request of the newest fence placed)
NVN(nvnQueueFenceSync) {
    NvnSync *s = sync_of(A(1));
    s->signaled = 1;
    if (vk_async_on()) s->lseq = g_newest_fence_lseq = vk_async_fence(A(1));  // (its submission: once the render thread gets there)
    else s->seq = renderer_fence_seq();
    extern uint64_t renderer_present_count(void);
    s->frame = renderer_present_count();
}
#else
NVN(nvnQueueFenceSync) { NvnSync *s = sync_of(A(1)); s->signaled = 1; s->seq = renderer_fence_seq(); }
#endif
void nvn_sync_set_seq(uint64_t guest, uint64_t seq) { NvnSync *s = sync_of(guest); s->signaled = 1; s->seq = seq; }
NVN(nvnQueueWaitSync) { RET(1); }

// ================================================================== sync / event
NVN(nvnSyncInitialize) { SET_HOST(A(0), calloc(1, sizeof(NvnSync))); RET(1); }
NVN(nvnSyncFinalize) { free(HOST(NvnSync, A(0))); SET_HOST(A(0), 0); }
NVN(nvnSyncSetDebugLabel) { (void)c; }
void renderer_flush(void);
static bool rt_cutscene(void);
NVN(nvnSyncWait) {  // NVN_SYNC_WAIT_RESULT_ALREADY_SIGNALED
    static int flush = -1;
    static uint64_t n;
    if (flush < 0) flush = getenv("LARECOMP_SYNC_FLUSH") ? 1 : 0;
    if (getenv("LARECOMP_LOG_SYNC") && n++ % 60 == 0) LOG("[nvn] SyncWait #%llu (lr %llx)\n", (unsigned long long)n, c->x[30]);
    static int whole = -1;  // LARECOMP_SYNC_ALL=1: old behaviour, wait for all submitted work
    if (whole < 0) whole = getenv("LARECOMP_SYNC_ALL") ? 1 : 0;
#ifdef __ANDROID__
    uint64_t t0 = plat_now_ns();
    extern void vk_tl(const char *what, uint64_t a, uint64_t b);  // (vulkan/exec.c: LARECOMP_FRAME_TIMELINE)
    vk_tl("game: SyncWait begin (fence id, submission)", sync_of(A(0))->lseq, sync_of(A(0))->seq);
    {   // (that thread's blocking SVCs into the timeline too, kernel.c)
        extern uint64_t g_sync_tid;
        KThread *kt = kernel_current_thread();
        if (kt) g_sync_tid = kt->id;
    }
    WdMark wd_mark = vk_wd_enter(WD_G_SYNCWAIT, sync_of(A(0))->lseq);  // (freeze watchdog: the waits inside show on top of it; from BOTWRecomp 3f9d546)
    kernel_blocking_begin();  // (a long wait: core 0 to the game's other threads, kernel.c)
    if (vk_async_on()) {  // the render thread's translation of the fence first (vulkan/async.c)
        if (flush || whole) vk_async_drain();
        else vk_async_wait_id(sync_of(A(0))->lseq);
    }
    uint64_t t1 = plat_now_ns();
#endif
#ifdef __ANDROID__
    // Sync lag (MacNativeGames PR #680, for TOTK): every frame the game waits for the fence it placed with the frame it
    // has just sent, so its next frame never overlaps the GPU's work on this one (~2.7 ms a frame of an idle GPU while
    // it records, LARECOMP_FRAME_TIMELINE). For that newest fence the wait goes to the GPU's end of the previous frame's
    // newest fence instead - one frame of lag at most. Its translation is waited for above (vk_async_wait_id): every copy
    // of the frame's constants and textures is made before the game writes them again, and the lists were copied when
    // sent (vulkan/async.c snap_list). What the GPU reads in place (vertices in the heap) or writes for the CPU
    // (readbacks, queries) may be a frame apart - and in play they were: the water turned white and the cliffs showed
    // stretched "curtains" (2026-10-26, POCO F7 Ultra; BOTW reads GPU results back right after this wait - the water's
    // colour from a tiny render target, MacNativeGames PR #239). The water came from write-backs dropped when their slots
    // were full (the curtains show without the lag too, README); since they wait for the GPU instead (vulkan wb_queue)
    // the water is right with the lag (Turnip V38, 2026-10-26: in-run A/B 46.6 -> 53.6 fps on 1.8.2's Great Plateau).
    // But the CPU reads GPU results right after this wait, and with the lag they are a frame old: Link's legs sank into
    // the ground standing still (2026-10-27, 1.9.0; not with the lag off). Every write-back the CPU reads - the terrain
    // heights, the 1x1 linear targets, the depth bounds, the exposure - is copied in the frame's last one or two of ~10
    // submissions (LARECOMP_LOG_WB_FRAME), so waiting for them leaves nothing to overlap: 38.1 -> 37.8 fps with that
    // guard, 42.3 -> 44.4 without (same run each, POCO, 1.9.0's Plateau). So the lag is the player's choice: Video >
    // Sync lag (settings.sync_lag, on by default: a few more fps, the legs may sink).
    // LARECOMP_SYNC_LAG=<n> (measurements, over the setting): 0 off, 1 on, 2 the wait also covers the newest frame's last
    // store to global memory (vk_last_gmem_store_seq), 3 the wait covers its write-backs (vk_last_writeback_seq);
    // LARECOMP_AB=<frames>:synclag alternates.
    static int env_lag = -2;
    if (env_lag == -2) env_lag = getenv("LARECOMP_SYNC_LAG") ? atoi(getenv("LARECOMP_SYNC_LAG")) : -1;
    int lag = env_lag >= 0 ? env_lag : (g_settings.sync_lag ? 1 : 0);
    // Only once the world has been on screen for a while (LAG_SETTLE frames, the pause menu and map counting): with the
    // lag on from the start, some ponds stayed white for the whole session, and turned on later in play they were right
    // (2026-10-28, POCO F7 Ultra; issue #43 on an Adreno 740) - the water's colour taken once, while loading, from a GPU
    // result the lag made a frame old. So each load (the save, a fast travel) runs its first 30 frames without it (300 until
    // BOTWRecomp eefafaf: ~12 s at 17-20 fps after every load on a slower GPU, #465; its pond check holds with 30).
    // Away from the world for 15 s in a row before that, not at once: TOTK's menus can't be told from a load
    // (framepace_in_menu is BOTW 1.8.2's; the inventory, the map and a loading screen all leave the 3D scene undrawn),
    // so every menu counted as leaving the world and cost the next 300 frames their lag - after closing the inventory
    // the CPU waited for the GPU, 21-25 fps for 12-14 s on the POCO F7 Ultra (#53 #24; on its own save copy 2026-11-16,
    // a menu opened 3 times: 27.3-29.8 fps after each, steady 30.0 with LARECOMP_SYNC_LAG=1). After BOTWRecomp e7df205
    // (45 frames there: its menus are known). The first load of a session settles as before; a load shorter than that
    // keeps the lag. LARECOMP_LAG_AWAY_S=<s> (0: as before).
    static int force_lag = -1;
    if (force_lag < 0) force_lag = getenv("LARECOMP_SYNC_LAG_FORCE") && atoi(getenv("LARECOMP_SYNC_LAG_FORCE")) != 0;
    if (lag > 0 && !force_lag) {
        enum { BOOT_SETTLE = 30 };  // (from BOTWRecomp eefafaf: pond check holds with 30 frames)
        static int settle_frames = -1, away_s = -1;
        if (settle_frames < 0) settle_frames = getenv("LARECOMP_LAG_SETTLE") ? atoi(getenv("LARECOMP_LAG_SETTLE")) : 15;
        if (away_s < 0) away_s = getenv("LARECOMP_LAG_AWAY_S") ? atoi(getenv("LARECOMP_LAG_AWAY_S")) : 15;
        extern uint64_t vk_scene_frame(void), vk_render_frame(void), renderer_present_count(void);
        static uint64_t world_since, away_since_ns, menu_resumed_at;
        static int resume_need;
        static bool settled_once, was_paused;
        uint64_t now = renderer_present_count(), rnow = vk_render_frame(), seen = vk_scene_frame(), now_ns = plat_now_ns();
        bool in_menu = framepace_in_menu();
        // g_scene_frame is stamped with total_frames on the render thread; compare against vk_render_frame()
        // so normal 1-2 frame async queue lead on g_game_frames never falsely trips !scene_active -> lag=0.
        bool scene_active = seen && rnow >= seen && rnow - seen <= 1;
        bool world = !framepace_on_title() && scene_active && !in_menu;
        if (!world) {
            if (settled_once) was_paused = true;
            if (!away_since_ns) away_since_ns = now_ns;
            if (world_since && !in_menu && now_ns - away_since_ns >= (uint64_t)away_s * 1000000000ull) {
                int need = settle_frames < 45 ? 45 : settle_frames;
                LOG("[synclag] off until the world has been back for %d frames (away %d s: title %d, scene %llu frames "
                    "ago)\n", need, away_s, framepace_on_title(), (unsigned long long)(seen && rnow >= seen ? rnow - seen : 0));
                world_since = 0;
                resume_need = need;
                was_paused = true;
            }
        } else {
            away_since_ns = 0;
            if (!world_since) world_since = now;
            if (was_paused) {
                menu_resumed_at = now;
                if (!resume_need) resume_need = settle_frames;
                was_paused = false;
            }
            if (!settled_once && now - world_since >= BOOT_SETTLE) settled_once = true;
            if (menu_resumed_at && now - menu_resumed_at >= (uint64_t)resume_need) {
                menu_resumed_at = 0;
                resume_need = 0;
            }
        }
        if (!world_since || !world || (!settled_once && now - world_since < BOOT_SETTLE) ||
            (menu_resumed_at && now - menu_resumed_at < (uint64_t)resume_need))
            lag = 0;
        // Opt-in only (LARECOMP_SYNCLAG_UI_SAFE=1): forcing lag=0 when !widescreen_world_play() || rt_cutscene()
        // spiked SyncWait from 25 ms to 1,269 ms/2s (27.5 fps in dialogue, 18.8-28.2 fps when minimap hidden)
        // without fixing nn::font text flicker (handled directly via BDA/vtx snapshotting in exec.c).
        static int ui_safe = -1;
        if (ui_safe < 0) ui_safe = env_flag("LARECOMP_SYNCLAG_UI_SAFE", false);
        if (lag > 0 && ui_safe) {
            extern bool widescreen_world_play(void);
            if (!widescreen_world_play() || rt_cutscene()) lag = 0;
        }
        static bool was_on;
        if ((lag > 0) != was_on && (was_on = lag > 0))
            LOG("[synclag] on at frame %llu (the world back since frame %llu)\n", (unsigned long long)now,
                (unsigned long long)world_since);
    }
    extern int vk_ab(const char *what);
    int ab = vk_ab("synclag");
    bool lag_now = vk_async_on() && !flush && !whole && (ab >= 0 ? ab == 1 : lag > 0);
    static uint64_t prev_newest_seq;  // (kept with the lag off too: turned on, it waits one frame back, not more)
    bool newest = vk_async_on() && sync_of(A(0))->lseq == g_newest_fence_lseq;
    uint64_t newest_prev = prev_newest_seq;
    if (newest) prev_newest_seq = sync_of(A(0))->seq;
    if (lag_now && newest) {
        uint64_t seq = sync_of(A(0))->seq, target = newest_prev < seq ? newest_prev : seq;
        // (3: the newest frame's write-backs waited for - they land once their submission is done, vulkan/exec.c wb_apply)
        extern uint64_t vk_last_writeback_seq(void);
        static uint64_t n, wb_n, wb_pos, st_n, st_pos;  // (LARECOMP_LOG_SYNC_LAG: how often, how far into the frame)
        static int log = -1;
        if (log < 0) log = getenv("LARECOMP_LOG_SYNC_LAG") != NULL;
        n++;
        uint64_t wb = vk_last_writeback_seq();
        {   // (LARECOMP_LOG_WB_FRAME=<n>: the newest frame's submissions, beside vulkan/exec.c's [wb-frame] lines)
            static int every = -1;
            if (every < 0) every = getenv("LARECOMP_LOG_WB_FRAME") ? atoi(getenv("LARECOMP_LOG_WB_FRAME")) : 0;
            extern uint64_t renderer_present_count(void);
            if (every > 0 && renderer_present_count() % (uint64_t)every == 0)
                LOG("[synclag-frame] %llu: submissions %llu..%llu\n", (unsigned long long)renderer_present_count(),
                    (unsigned long long)newest_prev, (unsigned long long)seq);
        }
        if (wb > target && lag == 3) {
            wb_n++;
            if (seq > newest_prev) wb_pos += 100 * ((wb < seq ? wb : seq) - newest_prev) / (seq - newest_prev);
            target = wb < seq ? wb : seq;
        }
        if (lag == 2) {  // (the stores guarded)
            extern uint64_t vk_last_gmem_store_seq(void);
            uint64_t st = vk_last_gmem_store_seq();
            if (st > target) {
                st_n++;
                if (seq > newest_prev) st_pos += 100 * ((st < seq ? st : seq) - newest_prev) / (seq - newest_prev);
                target = st < seq ? st : seq;
            }
        }
        if (log && n % 120 == 0) {
            LOG("[synclag] of 120 frames: %llu waited for a write-back (at %llu%% of the newest frame's submissions), %llu for "
                "a store (at %llu%%)\n", (unsigned long long)wb_n, (unsigned long long)(wb_n ? wb_pos / wb_n : 0),
                (unsigned long long)st_n, (unsigned long long)(st_n ? st_pos / st_n : 0));
            wb_n = wb_pos = st_n = st_pos = 0;
        }
        // TotK reads small CPU-visible targets without an explicit invalidate.
        // Their current results must land even when frame sync lag is enabled.
        extern uint64_t vk_last_small_writeback_seq(void);
        static uint64_t raised_wb, raised_vamm;  // (LARECOMP_LOG_SYNC_LAG: how often each guard moved the wait)
        uint64_t t0w = target;
        // The two guards below (the newest frame's small write-backs, its alias reads) are off by default: one or the
        // other moved the wait to the newest frame's end every frame - the small write-backs land in its last few
        // submissions - so there was no lag left and the GPU and the render thread ran in series again. In-run A/B at
        // Frame rate 60 in the user's cave save (2026-10-31): 52.5 -> 57.1 fps without them; walking and swimming
        // looked the same (the water's wakes, the geometry). LARECOMP_SYNCLAG_GUARDS=1: both on.
        static int guards = -1;
        if (guards < 0) {
            const char *ge = getenv("LARECOMP_SYNCLAG_GUARDS");
            guards = ge ? atoi(ge) != 0 : 0;
        }
        int ab_none = vk_ab("lagnone");
        bool no_guards = ab_none >= 0 ? ab_none == 1 : !guards;
        if (vk_ab("lagwb") != 1 && !no_guards) target = wb_small_wait_target(target, vk_last_small_writeback_seq(), seq);
        raised_wb += target > t0w;
        // A copied vertex stream is a snapshot; a placed alias stream is read
        // directly. Complete those reads before sync lag lets the CPU rewrite it.
        extern uint64_t vk_vamm_last_read_seq(void);
        uint64_t t1w = target;
        if (vk_ab("lagvamm") != 1 && !no_guards) target = wb_small_wait_target(target, vk_vamm_last_read_seq(), seq);
        raised_vamm += target > t1w;
        if (log && n % 120 == 0) {
            LOG("[synclag] of 120 frames: the small write-backs moved the wait %llu times, the alias reads %llu\n",
                (unsigned long long)raised_wb, (unsigned long long)raised_vamm);
            raised_wb = raised_vamm = 0;
        }
        // Lỗi A (Find X8, 2026-12-02): with the lag, single frames drew terrain/sky geometry from wrong data (giant
        // planes, the ground gone) while new terrain streamed in; never with the lag off (race1, lag0, async0). The big
        // write-backs - the terrain's height tiles and mip levels drawn on the GPU into memory the CPU then reads and
        // moves (resource defragmentation memcpy, wb_level_eligible) - land only after their submission: one frame late
        // under the lag. LARECOMP_SYNCLAG_BIG=1: opt-in wait covering the newest frame's big write-backs (default 0:
        // a per-frame >4 KB RT triggered g_wb_big_seq every frame in grass, serializing CPU and GPU).
        static int big = -1;
        if (big < 0) { const char *be = getenv("LARECOMP_SYNCLAG_BIG"); big = be ? atoi(be) != 0 : 0; }
        static uint64_t raised_big, big_frames;
        if (big) {
            extern uint64_t vk_last_big_writeback_seq(void);
            uint64_t bw = vk_last_big_writeback_seq(), t2w = target;
            if (bw > target) target = bw < seq ? bw : seq;
            if (target > t2w) raised_big++;
            if (log && ++big_frames % 120 == 0) {
                LOG("[synclag] of 120 frames: the big write-backs moved the wait %llu times\n", (unsigned long long)raised_big);
                raised_big = 0;
            }
        }
        renderer_wait_seq(target);
    } else
#endif
    if (flush) {
        extern void renderer_flush_exclusive(void);
        renderer_flush_exclusive();
    }
    else if (whole) renderer_sync();
    else renderer_wait_seq(sync_of(A(0))->seq);  // only the submission that holds this fence
#ifdef __ANDROID__
    kernel_blocking_end();
    vk_wd_leave(wd_mark);
    vk_tl("game: SyncWait end", sync_of(A(0))->lseq, sync_of(A(0))->seq);
    // LARECOMP_LOG_SYNC: waits over a millisecond in the world (frame 1500 on, 40 of them) - how old the fence was,
    // the waits for its translation and its GPU work
    static int log = -1, logged;
    if (log < 0) log = getenv("LARECOMP_LOG_SYNC") != NULL;
    extern uint64_t renderer_present_count(void);
    if (log && plat_now_ns() - t0 > 1000000 && renderer_present_count() > 1500 && logged++ < 40) {
        LOG("[nvn] SyncWait (lr %llx): fence from %lld frames ago, waited %.2f ms for the render thread, %.2f ms for the GPU\n",
            (unsigned long long)c->x[30], (long long)(renderer_present_count() - sync_of(A(0))->frame), (t1 - t0) / 1e6,
            (plat_now_ns() - t1) / 1e6);
    }
#endif
    RET(0);
}
NVN(nvnSyncCreateGLSync) { RET(0); }
NVN(nvnSyncInitializeFromFencedGLSync) { RET(0); }

// EventBuilder: pool@0 offset@8 ; Event: storage address (u32 value lives in guest memory)
NVN(nvnEventBuilderSetDefaults) { G(uint64_t, A(0), 0) = 0; G(uint64_t, A(0), 8) = 0; }
NVN(nvnEventBuilderSetStorage) { G(uint64_t, A(0), 0) = A(1); G(uint64_t, A(0), 8) = A(2); }
NVN(nvnEventBuilderGetStorage) { RET(G(uint64_t, A(0), 0)); }
NVN(nvnEventBuilderGetMemoryPool) { RET(G(uint64_t, A(0), 0)); }
NVN(nvnEventBuilderGetMemoryOffset) { RET(G(uint64_t, A(0), 8)); }
static uint64_t event_addr(uint64_t ev) { return G(uint64_t, ev, 0); }
NVN(nvnEventInitialize) {
    uint64_t pool = G(uint64_t, A(1), 0), off = G(uint64_t, A(1), 8);
    G(uint64_t, A(0), 0) = HOST(NvnPool, pool)->storage + off;
    G(uint64_t, A(0), 8) = pool;
    G(uint64_t, A(0), 16) = off;
    RET(1);
}
NVN(nvnEventFinalize) { (void)c; }
void renderer_events_poll(void);  // (vulkan/exec.c: the values of finished submissions' SignalEvents)
NVN(nvnEventGetValue) {
    renderer_events_poll();
    uint32_t v = __atomic_load_n((uint32_t *)(uintptr_t)event_addr(A(0)), __ATOMIC_ACQUIRE);
    static int nlog;
    if (ENV("LARECOMP_LOG_EVENTS") && nlog++ < 60)
        LOG("[nvn] EventGetValue %llx -> %u (lr %llx)\n", (unsigned long long)event_addr(A(0)), v, (unsigned long long)c->x[30]);
    RET(v);
}
NVN(nvnEventSignal) { *(uint32_t *)(uintptr_t)event_addr(A(0)) = (uint32_t)A(2); }
NVN(nvnEventGetMemoryPool) { RET(G(uint64_t, A(0), 8)); }
NVN(nvnEventGetMemoryOffset) { RET(G(uint64_t, A(0), 16)); }

// ================================================================== memory pools
// Builder: device@0 flags@8 storage@0x10 size@0x18
static NvnPoolTable g_nvn_pool_table = NVN_POOL_TABLE_INIT;

uint32_t nvn_pool_flags_at_gen(uint64_t addr, uint64_t size, uint32_t *gen_out) {
    return nvn_pool_table_flags_at(&g_nvn_pool_table, addr, size, gen_out);
}
uint32_t nvn_pool_flags_at_span(uint64_t addr, uint64_t size, uint32_t *gen_out, uint64_t *lo_out, uint64_t *hi_out) {
    return nvn_pool_table_flags_at_span(&g_nvn_pool_table, addr, size, gen_out, lo_out, hi_out);
}
uint32_t nvn_pool_flags_at(uint64_t addr, uint64_t size) {
    return nvn_pool_table_flags_at(&g_nvn_pool_table, addr, size, NULL);
}
uint32_t nvn_pool_table_generation(void) {
    return atomic_load_explicit(&g_nvn_pool_table.gen, memory_order_acquire);
}
bool nvn_pool_bounds_at(uint64_t addr, uint64_t *lo_out, uint64_t *hi_out) {
    return nvn_pool_table_bounds_at(&g_nvn_pool_table, addr, lo_out, hi_out);
}
RT_ON_RESET(nvn_pool_table_reset) { nvn_pool_table_clear(&g_nvn_pool_table); }

NVN(nvnMemoryPoolBuilderSetDevice) { G(uint64_t, A(0), 0) = A(1); }
NVN(nvnMemoryPoolBuilderSetDefaults) { memset(AP(0), 0, 0x20); G(uint32_t, A(0), 8) = 0x9; }
NVN(nvnMemoryPoolBuilderSetFlags) { G(uint32_t, A(0), 8) = (uint32_t)A(1); }
NVN(nvnMemoryPoolBuilderSetStorage) { G(uint64_t, A(0), 0x10) = A(1); G(uint64_t, A(0), 0x18) = A(2); }
NVN(nvnMemoryPoolBuilderGetDevice) { RET(G(uint64_t, A(0), 0)); }
NVN(nvnMemoryPoolBuilderGetFlags) { RET(G(uint32_t, A(0), 8)); }
NVN(nvnMemoryPoolBuilderGetMemory) { RET(G(uint64_t, A(0), 0x10)); }
NVN(nvnMemoryPoolBuilderGetSize) { RET(G(uint64_t, A(0), 0x18)); }

NVN(nvnMemoryPoolInitialize) {
    NvnPool *p = calloc(1, sizeof *p);
    p->storage = G(uint64_t, A(1), 0x10);
    p->size = G(uint64_t, A(1), 0x18);
    p->flags = G(uint32_t, A(1), 8);
    if (ENV("LARECOMP_LOG_POOLS"))
        LOG("[nvn] pool %llx storage=%llx size=%llx flags=%x\n", A(0), p->storage, p->size, p->flags);
    nvn_pool_table_upsert(&g_nvn_pool_table, p, p->storage, p->size, p->flags);
    SET_HOST(A(0), p);
    RET(1);
}
static pthread_mutex_t g_live_lock;
static void texture_detach_pool_locked(NvnPool *p);
static void texture_purge_pool(NvnPool *p);
NVN(nvnMemoryPoolFinalize) {
    // Step 1: atomically detach guest handle + mark p->finalizing + mark pool textures pool_finalized
    // under g_live_lock so concurrent nvnTextureInitialize can never capture a finalizing/freed pool.
    pthread_mutex_lock(&g_live_lock);
    NvnPool *p = HOST(NvnPool, A(0));
    if (p) {
        SET_HOST(A(0), 0);
        p->finalizing = true;
        texture_detach_pool_locked(p);
    }
    pthread_mutex_unlock(&g_live_lock);
    if (p) {
        // Remove from pool table before draining so gres_learn / pool watch immediately stop covering [storage, end).
        nvn_pool_table_remove(&g_nvn_pool_table, p);
        // Step 2: drain all queued commands, GPU work, and TexContentCache entries over [storage, storage+size).
        // Virtual pools alias physical pools whose underlying storage stays alive.
        if (p->storage && p->size && !(p->flags & NVN_POOL_FLAG_VIRTUAL))
            backend_pool_finalize(p->storage, p->size);
        // Step 3: now that all in-flight command buffers referencing `p`'s retired textures have drained,
        // release matching g_retired entries (destroying backends OUTSIDE g_live_lock) and null out e->pool before free(p).
        texture_purge_pool(p);
        free(p);
    }
}
NVN(nvnMemoryPoolSetDebugLabel) { (void)c; }
NVN(nvnMemoryPoolMap) { RET(HOST(NvnPool, A(0))->storage); }
NVN(nvnMemoryPoolGetBufferAddress) { RET(HOST(NvnPool, A(0))->storage); }  // GPU address == CPU address
NVN(nvnMemoryPoolGetSize) { RET(HOST(NvnPool, A(0))->size); }
NVN(nvnMemoryPoolGetFlags) { RET(HOST(NvnPool, A(0))->flags); }
NVN(nvnMemoryPoolFlushMappedRange) {
    NvnPool *p = HOST(NvnPool, A(0));
    if (p && p->storage && A(2) && A(1) <= UINT64_MAX - p->storage)
        backend_pool_written(p->storage + A(1), A(2));
}
NVN(nvnMemoryPoolInvalidateMappedRange) {
    NvnPool *p = HOST(NvnPool, A(0));
    if (p && p->storage && A(2) && A(1) <= UINT64_MAX - p->storage)
        backend_pool_invalidated(p->storage + A(1), A(2));
}
NVN(nvnMemoryPoolMapVirtual) {
    // BOTW maps its whole 120 MiB virtual texture heap onto one physical pool before creating textures. GPU
    // addresses in this runtime are CPU pointers: a contiguous whole-pool alias needs no allocation or copy.
    // Sparse/partial remapping needs a separate address translation layer; never pretend it succeeded.
    typedef struct { uint64_t pool, physical_offset, virtual_offset, size; uint32_t storage_class, pad; } Mapping;
    NvnPool *dst = HOST(NvnPool, A(0));
    const Mapping *maps = AP(2);
    uint64_t base = 0, covered = 0;
    if (!A(1)) { RET(1); return; }
    bool valid = dst && (dst->flags & 0x200) && maps;
    for (uint64_t i = 0; valid && i < A(1); i++) {
        const Mapping *m = &maps[i];
        NvnPool *src = m->pool ? HOST(NvnPool, m->pool) : NULL;
        valid = src && src->storage && m->size && m->virtual_offset == covered &&
                m->physical_offset <= src->size && m->size <= src->size - m->physical_offset &&
                covered <= dst->size && m->size <= dst->size - covered;
        if (!valid) break;
        uint64_t addr = src->storage + m->physical_offset;
        if (!i) base = addr;
        else if (addr != base + covered) { valid = false; break; }
        covered += m->size;
    }
    if (!valid || covered != dst->size) {
        LOG("[nvn] MapVirtual %llx: unsupported non-contiguous/partial mapping (%llu requests)\n", A(0), A(1));
        RET(0);
        return;
    }
    dst->storage = base;
    nvn_pool_table_upsert(&g_nvn_pool_table, dst, dst->storage, dst->size, dst->flags);
    if (ENV("LARECOMP_LOG_POOLS"))
        LOG("[nvn] MapVirtual %llx: %llx bytes aliased at %llx\n", A(0), covered, base);
    RET(1);
}

// ================================================================== buffers
// Builder: device@0 pool@8 offset@0x10 size@0x18. Buffer: address@0 pool@8 offset@0x10 size@0x18 id@0x20
NVN(nvnBufferBuilderSetDevice) { G(uint64_t, A(0), 0) = A(1); }
NVN(nvnBufferBuilderSetDefaults) { memset(AP(0) + 8, 0, 0x18); }
NVN(nvnBufferBuilderSetStorage) {
    G(uint64_t, A(0), 8) = A(1); G(uint64_t, A(0), 0x10) = A(2); G(uint64_t, A(0), 0x18) = A(3);
}
NVN(nvnBufferBuilderGetDevice) { RET(G(uint64_t, A(0), 0)); }
NVN(nvnBufferBuilderGetMemoryPool) { RET(G(uint64_t, A(0), 8)); }
NVN(nvnBufferBuilderGetMemoryOffset) { RET(G(uint64_t, A(0), 0x10)); }
NVN(nvnBufferBuilderGetSize) { RET(G(uint64_t, A(0), 0x18)); }
NVN(nvnBufferInitialize) {
    uint64_t pool = G(uint64_t, A(1), 8), off = G(uint64_t, A(1), 0x10);
    G(uint64_t, A(0), 0) = HOST(NvnPool, pool)->storage + off;
    G(uint64_t, A(0), 8) = pool;
    G(uint64_t, A(0), 0x10) = off;
    G(uint64_t, A(0), 0x18) = G(uint64_t, A(1), 0x18);
    G(uint64_t, A(0), 0x20) = next_debug_id++;
    RET(1);
}
NVN(nvnBufferFinalize) { (void)c; }
NVN(nvnBufferSetDebugLabel) { (void)c; }
NVN(nvnBufferMap) { RET(G(uint64_t, A(0), 0)); }
NVN(nvnBufferGetAddress) { RET(G(uint64_t, A(0), 0)); }
NVN(nvnBufferGetMemoryPool) { RET(G(uint64_t, A(0), 8)); }
NVN(nvnBufferGetMemoryOffset) { RET(G(uint64_t, A(0), 0x10)); }
NVN(nvnBufferGetSize) { RET(G(uint64_t, A(0), 0x18)); }
NVN(nvnBufferGetDebugID) { RET(G(uint64_t, A(0), 0x20)); }
NVN(nvnBufferFlushMappedRange) {
    uint64_t base = G(uint64_t, A(0), 0);
    if (base && A(2) && A(1) <= UINT64_MAX - base)
        backend_pool_written(base + A(1), A(2));
}
NVN(nvnBufferInvalidateMappedRange) {
    uint64_t base = G(uint64_t, A(0), 0);
    if (base && A(2) && A(1) <= UINT64_MAX - base)
        backend_pool_invalidated(base + A(1), A(2));
}

// ================================================================== textures
// TextureBuilder: device@0 flags@8 target@0xC width@0x10 height@0x14 depth@0x18 levels@0x1C
//   format@0x20 samples@0x24 swizzle@0x28 dsmode@0x2C stride@0x30 pool@0x38 offset@0x40
//   packaged@0x48 layout@0x50 glname@0x58 layout-given@0x5C (ours)
#define TB(T, off) G(T, A(0), off)
NVN(nvnTextureBuilderSetDevice) { TB(uint64_t, 0) = A(1); }
NVN(nvnTextureBuilderSetDefaults) {
    memset(AP(0) + 8, 0, 0x58);
    TB(uint32_t, 0xC) = 1;  // 2D
    TB(uint32_t, 0x10) = TB(uint32_t, 0x14) = TB(uint32_t, 0x18) = 1;
    TB(uint32_t, 0x1C) = 1;
    TB(uint8_t, 0x28) = 2; TB(uint8_t, 0x29) = 3; TB(uint8_t, 0x2A) = 4; TB(uint8_t, 0x2B) = 5;
}
NVN(nvnTextureBuilderSetFlags) { TB(uint32_t, 8) = (uint32_t)A(1); }
NVN(nvnTextureBuilderSetTarget) { TB(uint32_t, 0xC) = (uint32_t)A(1); }
NVN(nvnTextureBuilderSetWidth) { TB(uint32_t, 0x10) = (uint32_t)A(1); }
NVN(nvnTextureBuilderSetHeight) { TB(uint32_t, 0x14) = (uint32_t)A(1); }
NVN(nvnTextureBuilderSetDepth) { TB(uint32_t, 0x18) = (uint32_t)A(1); }
NVN(nvnTextureBuilderSetSize1D) { TB(uint32_t, 0x10) = (uint32_t)A(1); TB(uint32_t, 0x14) = 1; TB(uint32_t, 0x18) = 1; }
NVN(nvnTextureBuilderSetSize2D) { TB(uint32_t, 0x10) = (uint32_t)A(1); TB(uint32_t, 0x14) = (uint32_t)A(2); TB(uint32_t, 0x18) = 1; }
NVN(nvnTextureBuilderSetSize3D) {
    TB(uint32_t, 0x10) = (uint32_t)A(1); TB(uint32_t, 0x14) = (uint32_t)A(2); TB(uint32_t, 0x18) = (uint32_t)A(3);
}
NVN(nvnTextureBuilderSetLevels) { TB(uint32_t, 0x1C) = (uint32_t)A(1); }
NVN(nvnTextureBuilderSetFormat) { TB(uint32_t, 0x20) = (uint32_t)A(1); }
NVN(nvnTextureBuilderSetSamples) { TB(uint32_t, 0x24) = (uint32_t)A(1); }
NVN(nvnTextureBuilderSetSwizzle) {
    TB(uint8_t, 0x28) = (uint8_t)A(1); TB(uint8_t, 0x29) = (uint8_t)A(2);
    TB(uint8_t, 0x2A) = (uint8_t)A(3); TB(uint8_t, 0x2B) = (uint8_t)A(4);
}
NVN(nvnTextureBuilderSetDepthStencilMode) { TB(uint32_t, 0x2C) = (uint32_t)A(1); }
NVN(nvnTextureBuilderSetStride) { TB(uint64_t, 0x30) = A(1); }
NVN(nvnTextureBuilderSetStorage) { TB(uint64_t, 0x38) = A(1); TB(uint64_t, 0x40) = A(2); }
NVN(nvnTextureBuilderSetPackagedTextureData) { TB(uint64_t, 0x48) = A(1); }
NVN(nvnTextureBuilderSetPackagedTextureLayout) {
    TB(uint64_t, 0x50) = A(1) ? *(uint64_t *)AP(1) : 0;
    TB(uint32_t, 0x5C) = A(1) != 0;  // (a layout given, even all zero: objects.c builder_layout)
}
NVN(nvnTextureBuilderSetGLTextureName) { TB(uint32_t, 0x58) = (uint32_t)A(1); }
NVN(nvnTextureBuilderGetDevice) { RET(TB(uint64_t, 0)); }
NVN(nvnTextureBuilderGetFlags) { RET(TB(uint32_t, 8)); }
NVN(nvnTextureBuilderGetTarget) { RET(TB(uint32_t, 0xC)); }
NVN(nvnTextureBuilderGetWidth) { RET(TB(uint32_t, 0x10)); }
NVN(nvnTextureBuilderGetHeight) { RET(TB(uint32_t, 0x14)); }
NVN(nvnTextureBuilderGetDepth) { RET(TB(uint32_t, 0x18)); }
NVN(nvnTextureBuilderGetLevels) { RET(TB(uint32_t, 0x1C)); }
NVN(nvnTextureBuilderGetFormat) { RET(TB(uint32_t, 0x20)); }
NVN(nvnTextureBuilderGetSamples) { RET(TB(uint32_t, 0x24)); }
NVN(nvnTextureBuilderGetSwizzle) {
    for (int i = 0; i < 4; i++) *(uint32_t *)AP(1 + i) = TB(uint8_t, 0x28 + i);
}
NVN(nvnTextureBuilderGetDepthStencilMode) { RET(TB(uint32_t, 0x2C)); }
NVN(nvnTextureBuilderGetStride) { RET(TB(uint64_t, 0x30)); }
NVN(nvnTextureBuilderGetMemoryPool) { RET(TB(uint64_t, 0x38)); }
NVN(nvnTextureBuilderGetMemoryOffset) { RET(TB(uint64_t, 0x40)); }
NVN(nvnTextureBuilderGetPackagedTextureData) { RET(TB(uint64_t, 0x48)); }
NVN(nvnTextureBuilderGetPackagedTextureLayout) { RET(0); }
NVN(nvnTextureBuilderGetGLTextureName) { RET(TB(uint32_t, 0x58)); }
NVN(nvnTextureBuilderGetSparseTileLayout) { RET(0); }
NVN(nvnTextureBuilderGetZCullStorageSize) { RET(0); }
NVN(nvnTextureBuilderGetStorageClass) { RET(0); }
NVN(nvnTextureBuilderGetRawStorageClass) { RET(0); }

static bool target_is_array(uint32_t t) { return t == 3 || t == 4 || t == 6 || t == 8 || t == 9; }

static void builder_layout(uint64_t b, TexLayout *t) {
    uint32_t target = G(uint32_t, b, 0xC);
    t->fmt = nvn_format_info(G(uint32_t, b, 0x20));
    t->width = G(uint32_t, b, 0x10);
    t->height = target == 0 || target == 3 ? 1 : G(uint32_t, b, 0x14);
    if (target == 3) {  // 1D array: height is the layer count
        t->layers = G(uint32_t, b, 0x14);
    }
    t->depth = target == 2 ? G(uint32_t, b, 0x18) : 1;
    if (target_is_array(target) && target != 3) t->layers = G(uint32_t, b, 0x18);
    if (target == 8) t->layers = 6;
    if (!t->layers) t->layers = 1;
    t->levels = G(uint32_t, b, 0x1C) ? G(uint32_t, b, 0x1C) : 1;
    tegra_layout_init(t);
    if (getenv("LARECOMP_LOG_BHDIFF") && t->depth <= 1) {  // (diagnosis) where the old block height rule differed
        uint32_t hb = (t->height + t->fmt->bh - 1) / t->fmt->bh, gobs = (hb + 7) / 8, o = 0;
        while ((1u << o) < gobs && o < 4) o++;
        if (o != t->block_height_log2) {
            static int n;
            if (n++ < 300) LOG("[nvn] bh differs: %ux%u layers %u fmt %#x levels %u: %u (old %u) packaged %llx\n", t->width,
                               t->height, t->layers, G(uint32_t, b, 0x20), t->levels, t->block_height_log2, o,
                               (unsigned long long)G(uint64_t, b, 0x50));
        }
    }
    // MINIMAL_LAYOUT (texture flag 0x200): the driver keeps the automatic block height and depth only when the layer
    // (every level) is no larger than with 1-GOB blocks, else it takes 1-GOB blocks (digitalhivehub's sweep of the
    // driver, nxnative PR #11 / issue #183; documented in Swap2-Native's docs/reference/nvn-objects.md, MIT; the code is
    // ours). TOTK's Depths terrain tiles keep two 320x320 RGB5A1 / RGB565 textures of 204,800 bytes each right before
    // their patch tables: with 16 GOBs (245,760 bytes) the second one's write-back overwrote every other 4 KiB page
    // of the tables and the patches came out as huge flat ceilings and walls (#37 #52). A packaged layout keeps its own.
    // LARECOMP_NO_MINIMAL_LAYOUT=1: the flag ignored, as before
    static int nominimal = -1;
    if (nominimal < 0) nominimal = getenv("LARECOMP_NO_MINIMAL_LAYOUT") != NULL;
    uint64_t pl = G(uint64_t, b, 0x50);
    bool has_pl = pl || G(uint32_t, b, 0x5C);  // (0x5C: SetPackagedTextureLayout was given a layout, even an all-zero one)
    if ((G(uint32_t, b, 8) & 0x200) && !has_pl && !nominimal && (t->block_height_log2 || t->block_depth_log2)) {
        TexLayout one = *t;
        one.block_height_log2 = one.block_depth_log2 = 0;
        if (tegra_layer_size(&one) != tegra_layer_size(t)) t->block_height_log2 = t->block_depth_log2 = 0;
    }
    // Packaged textures (BNTX) were swizzled offline with their own block dimensions, which can differ from the driver
    // default: NVNpackagedTextureLayout's byte 0 holds log2(GOBs per block) in height in its low nibble and in depth in
    // its high nibble (3D textures); a layout of zero is 1-GOB blocks, not "none" (digitalhivehub's driver probes,
    // nxnative PR #11, as documented in Swap2-Native's docs/reference/nvn-objects.md, MIT). Before, the whole low word
    // was taken as the height and only when <= 5: a 3D texture kept the automatic depth, and a layout with other bytes
    // set was ignored. LARECOMP_OLD_PACKAGED=1: that rule
    static int oldpkg = -1;
    if (oldpkg < 0) oldpkg = getenv("LARECOMP_OLD_PACKAGED") != NULL;
    if (oldpkg) {
        if (pl && (uint32_t)pl <= 5) t->block_height_log2 = (uint32_t)pl;
    } else if (has_pl) {
        uint32_t b0 = (uint32_t)(pl & 0xFF);
        t->block_height_log2 = (b0 & 0xF) <= 5 ? b0 & 0xF : 5;
        if (t->depth > 1) t->block_depth_log2 = (b0 >> 4) <= 5 ? b0 >> 4 : 5;
    }
    if (has_pl && getenv("LARECOMP_LOG_PACKAGED")) {
        static int n;
        if (n++ < 4000) LOG("[nvn] packaged layout %016llx fmt %#x %ux%u lv %u -> default bh %u\n", pl, G(uint32_t, b, 0x20), t->width, t->height, t->levels, t->block_height_log2);
    }
}

static bool is_linear(uint64_t b) { return (G(uint32_t, b, 8) & 0x10) || G(uint32_t, b, 0xC) == 10; }

static uint64_t builder_storage_size(uint64_t b) {
    if (G(uint32_t, b, 0xC) == 10) {  // buffer texture
        return (uint64_t)G(uint32_t, b, 0x10) * nvn_format_info(G(uint32_t, b, 0x20))->bpb;
    }
    if (is_linear(b)) return G(uint64_t, b, 0x30) * G(uint32_t, b, 0x14);
    TexLayout t = {0};
    builder_layout(b, &t);
    return tegra_total_size(&t);
}
NVN(nvnTextureBuilderGetStorageSize) { RET(builder_storage_size(A(0))); }
NVN(nvnTextureBuilderGetStorageAlignment) { RET(is_linear(A(0)) ? 32 : 512); }

static NvnTexture *texture_from_builder(uint64_t b) {
    NvnTexture *t = calloc(1, sizeof *t);
    t->target = G(uint32_t, b, 0xC);
    t->flags = G(uint32_t, b, 8);
    t->width = G(uint32_t, b, 0x10);
    t->height = G(uint32_t, b, 0x14);
    t->depth = G(uint32_t, b, 0x18);
    t->levels = G(uint32_t, b, 0x1C) ? G(uint32_t, b, 0x1C) : 1;
    t->format = G(uint32_t, b, 0x20);
    t->samples = G(uint32_t, b, 0x24);
    memcpy(t->swizzle, (void *)(uintptr_t)(b + 0x28), 4);
    t->ds_mode = G(uint32_t, b, 0x2C);
    t->stride = G(uint64_t, b, 0x30);
    // Pool pointer and storage address are resolved under g_live_lock in nvnTextureInitialize
    // so concurrent nvnMemoryPoolFinalize can never race or leave t->pool dangling.
    t->pool = NULL;
    t->pool_offset = G(uint64_t, b, 0x40);
    t->addr = 0;
    builder_layout(b, &t->layout);
    t->debug_id = next_debug_id++;
    return t;
}

// Texture objects and their owners. An NVN texture object is a description over pool memory, and BOTW treats it so:
// it copies objects (agl::TextureSampler keeps a shallow copy, registers it with a view and finalizes the copy on its
// own), initializes an object again without finalizing it, finalizes one twice, and creates thousands with the same
// description (each would be a VkImage and an upload of its own). Each nvnTextureInitialize makes the object's guest
// address an owner of a host texture - one with the same description is shared - and only that address's finalize (or
// its next initialize) drops the reference: a copy's finalize, or a second one, changes nothing.
// Under g_live_lock: the owner table (open addressing, a freed slot keeps a tombstone), the description hash (by
// storage address) and the list of all textures.
enum { OWNER_SLOTS = 1 << 18, DESC_BUCKETS = 1 << 16 };
#define OWNER_GONE 1ull
typedef struct { uint64_t guest; NvnTexture *t; } TexOwner;
static TexOwner g_owner[OWNER_SLOTS];
static int g_owner_used, g_owner_gone;
static NvnTexture *g_desc_hash[DESC_BUCKETS];
static pthread_mutex_t g_live_lock = PTHREAD_MUTEX_INITIALIZER;
static NvnTexture *g_all_tex;
uint64_t g_tex_stat_init, g_tex_stat_reinit, g_tex_stat_reused, g_tex_stat_fin_owner, g_tex_stat_fin_copy, g_tex_stat_reg;

static uint32_t owner_hash(uint64_t g) { return (uint32_t)((g >> 3) * 0x9E3779B97F4A7C15ull >> 46) & (OWNER_SLOTS - 1); }
static uint32_t desc_hash(uint64_t addr) { return (uint32_t)((addr >> 9) * 0x9E3779B97F4A7C15ull >> 48) & (DESC_BUCKETS - 1); }
static NvnTexture *owner_take(uint64_t g) {  // removes and returns the texture g owns (NULL: g owns none)
    uint32_t i = owner_hash(g);
    for (int n = 0; n < OWNER_SLOTS && g_owner[i].guest; n++, i = (i + 1) & (OWNER_SLOTS - 1))
        if (g_owner[i].guest == g) {
            NvnTexture *t = g_owner[i].t;
            g_owner[i].guest = OWNER_GONE;
            g_owner[i].t = NULL;
            g_owner_used--, g_owner_gone++;
            return t;
        }
    return NULL;
}
static void owner_put(uint64_t g, NvnTexture *t) {  // (g owns nothing: owner_take first)
    if ((g_owner_used + g_owner_gone + 1) * 4 > OWNER_SLOTS * 3) {  // tombstones: rebuild the table in place
        TexOwner *keep = malloc(sizeof(TexOwner) * (size_t)(g_owner_used ? g_owner_used : 1));
        if (!keep) FATAL("nvn: out of memory rebuilding the texture owners\n");
        int k = 0;
        for (int i = 0; i < OWNER_SLOTS; i++) if (g_owner[i].guest > OWNER_GONE) keep[k++] = g_owner[i];
        memset(g_owner, 0, sizeof g_owner);
        g_owner_gone = 0;
        for (int j = 0; j < k; j++) {
            uint32_t i = owner_hash(keep[j].guest);
            while (g_owner[i].guest) i = (i + 1) & (OWNER_SLOTS - 1);
            g_owner[i] = keep[j];
        }
        free(keep);
        if ((g_owner_used + 1) * 4 > OWNER_SLOTS * 3) FATAL("nvn: more than %d texture objects\n", OWNER_SLOTS * 3 / 4);
    }
    uint32_t i = owner_hash(g);
    while (g_owner[i].guest > OWNER_GONE) i = (i + 1) & (OWNER_SLOTS - 1);
    if (g_owner[i].guest == OWNER_GONE) g_owner_gone--;
    g_owner[i].guest = g;
    g_owner[i].t = t;
    g_owner_used++;
}

static bool texture_same_desc(const NvnTexture *a, const NvnTexture *b) {
    if (a == b) return true;
    if (!a || !b) return false;
    return !a->pool_finalized && !b->pool_finalized && a->pool == b->pool &&
           a->addr == b->addr && a->pool_offset == b->pool_offset && a->target == b->target && a->flags == b->flags &&
           a->width == b->width && a->height == b->height && a->depth == b->depth &&
           a->levels == b->levels && a->format == b->format && a->samples == b->samples &&
           a->ds_mode == b->ds_mode && a->stride == b->stride &&
           memcmp(a->swizzle, b->swizzle, 4) == 0 &&
           a->layout.block_height_log2 == b->layout.block_height_log2 &&
           a->layout.block_depth_log2 == b->layout.block_depth_log2;
}
// A guest texture object (192 opaque bytes): our texture @0, OBJ_TAG @8, the object's own swizzle @12, debug ID @16
#define OBJ_TAG 0x5a575331u
static const uint8_t *obj_swizzle(uint64_t g) {
    return G(uint32_t, g, 8) == OBJ_TAG ? (const uint8_t *)(uintptr_t)(g + 12) : NULL;
}
static uint64_t obj_debug_id(uint64_t g) { return G(uint32_t, g, 8) == OBJ_TAG ? G(uint64_t, g, 16) : HOST(NvnTexture, g)->debug_id; }
// The same image: the description but its swizzle, which only says how it is read. BOTW 1.8.2 draws its minimap
// into a 288x288 target and samples it through a second object over the same memory with alpha ONE: as two
// textures, the second was an image of its own, never drawn (the map layer of the minimap was missing). Each guest
// object keeps its own swizzle and debug ID in itself (obj_swizzle, obj_debug_id), copies of it too: register_texture
// gives an entry a view with that swizzle, and nvnTextureCompare tells such objects apart (the game's UI draws masks into
// an R8 target and samples them through a second object, white with the mask as alpha; it registers a texture only
// when no registered one compares equal: told they were the same, it sampled the mask through the first object,
// opaque - black boxes around the stamina wheel, the button prompts and the place names).
static bool texture_same_storage(const NvnTexture *a, const NvnTexture *b) {
    if (!a || !b) return false;
    NvnTexture x = *a;
    memcpy(x.swizzle, b->swizzle, 4);
    return texture_same_desc(&x, b);
}
static NvnTexture *texture_find_same(const NvnTexture *t) {
    if (!t->addr) return NULL;
    for (NvnTexture *e = g_desc_hash[desc_hash(t->addr)]; e; e = e->hnext)
        if (texture_same_storage(e, t)) return e;
    return NULL;
}
static void texture_track(NvnTexture *t) {  // a new host texture: no references yet
    t->refs = 0;
    t->prev = NULL;
    t->next = g_all_tex;
    if (g_all_tex) g_all_tex->prev = t;
    g_all_tex = t;
    if (t->addr) {
        NvnTexture **b = &g_desc_hash[desc_hash(t->addr)];
        t->hnext = *b;
        *b = t;
    }
}

// Descriptor registration copies a texture's description on NVN. Our descriptors reference the host object,
// so they must keep it alive after TextureFinalize. Every dropped reference also waits for pending command lists
// (render targets and copies name textures directly, and the render thread translates a frame behind the game).
enum { RETIRE_FRAMES = 4 };
typedef struct { NvnTexture *t; uint64_t frame; } RetiredTexture;
static RetiredTexture *g_retired;
static int g_nretired, g_cap_retired;
static void texreg_dead(NvnTexture *t);
static void texreg_reset(void);
static void texture_unlink_hash_locked(NvnTexture *t) {
    if (!t->addr) return;
    for (NvnTexture **p = &g_desc_hash[desc_hash(t->addr)]; *p; p = &(*p)->hnext) {
        if (*p == t) { *p = t->hnext; t->hnext = NULL; break; }
    }
}
static NvnTexture *texture_release_locked(NvnTexture *t) {  // g_live_lock held; returns t if doomed (destroy OUTSIDE lock!)
    if (--t->refs) return NULL;
    if (t->prev) t->prev->next = t->next;
    else g_all_tex = t->next;
    if (t->next) t->next->prev = t->prev;
    t->prev = t->next = NULL;
    texture_unlink_hash_locked(t);
    return t;
}
static void texture_destroy_batch(NvnTexture **doomed, int ndoomed) {  // MUST be called WITHOUT g_live_lock!
    if (ndoomed <= 0) return;
#ifdef __ANDROID__
    static int queued = -1;
    if (queued < 0) queued = vk_async_on() && (!getenv("LARECOMP_TEXREG_QUEUE") || atoi(getenv("LARECOMP_TEXREG_QUEUE")));
#endif
    for (int i = 0; i < ndoomed; i++) {
        NvnTexture *t = doomed[i];
#ifdef __ANDROID__
        if (queued) { texreg_dead(t); continue; }
#endif
        backend_texture_destroyed(t);
        free(t);
    }
}
static void texture_retire(NvnTexture *t) {
    extern uint64_t renderer_present_count(void);
    uint64_t now = renderer_present_count();
    NvnTexture *stack_doomed[64];
    NvnTexture **doomed = stack_doomed;
    int ndoomed = 0, cap_doomed = 64;
    pthread_mutex_lock(&g_live_lock);
    int k = 0;
    for (int i = 0; i < g_nretired; i++) {
        if (g_retired[i].frame + RETIRE_FRAMES <= now) {
            NvnTexture *d = texture_release_locked(g_retired[i].t);
            if (d) {
                if (ndoomed == cap_doomed) {
                    int nc = cap_doomed * 2;
                    NvnTexture **nb = (doomed == stack_doomed) ? malloc((size_t)nc * sizeof *nb) : realloc(doomed, (size_t)nc * sizeof *nb);
                    if (!nb) FATAL("nvn: out of memory retiring textures\n");
                    if (doomed == stack_doomed) memcpy(nb, stack_doomed, sizeof stack_doomed);
                    doomed = nb; cap_doomed = nc;
                }
                doomed[ndoomed++] = d;
            }
        } else {
            g_retired[k++] = g_retired[i];
        }
    }
    g_nretired = k;
    if (g_nretired == g_cap_retired) {
        g_cap_retired = g_cap_retired ? g_cap_retired * 2 : 256;
        g_retired = realloc(g_retired, g_cap_retired * sizeof *g_retired);
        if (!g_retired) FATAL("nvn: out of memory retiring textures\n");
    }
    g_retired[g_nretired].t = t, g_retired[g_nretired].frame = now;
    g_nretired++;
    pthread_mutex_unlock(&g_live_lock);
    // Destroy backends strictly OUTSIDE g_live_lock to prevent core-0 / g_live_lock AB-BA deadlock!
    texture_destroy_batch(doomed, ndoomed);
    if (doomed != stack_doomed) free(doomed);
}
static void texture_detach_pool_locked(NvnPool *p) {
    if (!p) return;
    bool phys = p->storage && p->size && !(p->flags & NVN_POOL_FLAG_VIRTUAL);
    uint64_t plo = p->storage, phi = phys && plo <= UINT64_MAX - p->size ? plo + p->size : 0;
    for (NvnTexture *e = g_all_tex; e; e = e->next) {
        bool in_pool = (e->pool == p) || (phys && e->addr && e->addr >= plo && e->addr < phi);
        if (in_pool) {
            e->pool_finalized = true;
            e->finalized = true;
            texture_unlink_hash_locked(e);
        }
    }
}
static void texture_purge_pool(NvnPool *p) {
    if (!p) return;
    bool phys = p->storage && p->size && !(p->flags & NVN_POOL_FLAG_VIRTUAL);
    uint64_t plo = p->storage, phi = phys && plo <= UINT64_MAX - p->size ? plo + p->size : 0;
    NvnTexture *stack_doomed[64];
    NvnTexture **doomed = stack_doomed;
    int ndoomed = 0, cap_doomed = 64;
    pthread_mutex_lock(&g_live_lock);
    int k = 0;
    for (int i = 0; i < g_nretired; i++) {
        NvnTexture *rt = g_retired[i].t;
        bool match = (rt->pool == p) || (phys && rt->addr && rt->addr >= plo && rt->addr < phi);
        if (match) {
            NvnTexture *d = texture_release_locked(rt);
            if (d) {
                if (ndoomed == cap_doomed) {
                    int nc = cap_doomed * 2;
                    NvnTexture **nb = (doomed == stack_doomed) ? malloc((size_t)nc * sizeof *nb) : realloc(doomed, (size_t)nc * sizeof *nb);
                    if (!nb) FATAL("nvn: out of memory purging pool textures\n");
                    if (doomed == stack_doomed) memcpy(nb, stack_doomed, sizeof stack_doomed);
                    doomed = nb; cap_doomed = nc;
                }
                doomed[ndoomed++] = d;
            }
        } else {
            g_retired[k++] = g_retired[i];
        }
    }
    g_nretired = k;
    for (NvnTexture *e = g_all_tex; e; e = e->next) {
        if (e->pool == p) {
            e->pool_finalized = true;
            e->finalized = true;
            e->pool = NULL;
            texture_unlink_hash_locked(e);
        }
    }
    pthread_mutex_unlock(&g_live_lock);
    texture_destroy_batch(doomed, ndoomed);
    if (doomed != stack_doomed) free(doomed);
}
bool nvn_texture_retain_live(NvnTexture *t) {
    if (!t) return false;
    bool ok = false;
    pthread_mutex_lock(&g_live_lock);
    for (NvnTexture *e = g_all_tex; e; e = e->next) {
        if (e == t && !e->finalized && !e->pool_finalized) { e->refs++; ok = true; break; }
    }
    pthread_mutex_unlock(&g_live_lock);
    return ok;
}
void nvn_texture_release_live(NvnTexture *t) {
    if (t) texture_retire(t);
}
static void texture_drop_owner(NvnTexture *t) {
    pthread_mutex_lock(&g_live_lock);
    if (!--t->owners) t->finalized = true;
    pthread_mutex_unlock(&g_live_lock);
    texture_retire(t);
}
RT_ON_RESET(textures_reset) {
    // main.c has already stopped guest threads and reset the renderer.
    texreg_reset();
    while (g_all_tex) {
        NvnTexture *next = g_all_tex->next;
        free(g_all_tex->early_rgba);
        free(g_all_tex);
        g_all_tex = next;
    }
    memset(g_owner, 0, sizeof g_owner);
    g_owner_used = g_owner_gone = 0;
    memset(g_desc_hash, 0, sizeof g_desc_hash);
    free(g_retired);
    g_retired = NULL;
    g_nretired = g_cap_retired = 0;
}

// (debugging, runtime/hle/movie.c) the live textures whose storage overlaps [lo, hi): how the game reads a buffer
void nvn_log_textures_over(uint64_t lo, uint64_t hi) {
    pthread_mutex_lock(&g_live_lock);
    int n = 0;
    for (NvnTexture *t = g_all_tex; t && n < 8; t = t->next)
        if (t->addr && t->addr < hi && t->addr + tegra_total_size(&t->layout) > lo) {
            n++;
            LOG("[nvn]   texture %ux%u fmt %#x flags %#x target %u at %llx (+%#llx) size %#llx stride %llu block %u\n",
                t->width, t->height, t->format, t->flags, t->target, (unsigned long long)t->addr,
                (unsigned long long)(t->addr - lo), (unsigned long long)tegra_total_size(&t->layout),
                (unsigned long long)t->stride, t->layout.block_height_log2);
        }
    if (!n) LOG("[nvn]   no texture over %llx-%llx\n", (unsigned long long)lo, (unsigned long long)hi);
    pthread_mutex_unlock(&g_live_lock);
}

// LARECOMP_WATCH_TEXADDR=<hex>: every texture created over that storage address, and its use as a render target or
// a copy's ends (vulkan/exec.c) - who writes memory that a texture object reads (aliasing between descriptions)
uint64_t nvn_watch_texaddr(void) {
    static uint64_t a = ~0ull;
    if (a == ~0ull) a = getenv("LARECOMP_WATCH_TEXADDR") ? strtoull(getenv("LARECOMP_WATCH_TEXADDR"), NULL, 16) : 0;
    return a;
}

NVN(nvnTextureInitialize) {
    // An object initialized again without nvnTextureFinalize (BOTW streams textures so): its previous texture goes,
    // as at a finalize - unless the description is the same.
    g_tex_stat_init++;
    NvnTexture *t = texture_from_builder(A(1));
    uint64_t guest_pool = G(uint64_t, A(1), 0x38);
    pthread_mutex_lock(&g_live_lock);
    NvnPool *pool_p = guest_pool ? HOST(NvnPool, guest_pool) : NULL;
    if (guest_pool && (!pool_p || pool_p->finalizing)) {
        pthread_mutex_unlock(&g_live_lock);
        free(t);
        SET_HOST(A(0), 0);
        RET(0);
        return;
    }
    if (pool_p) {
        t->pool = pool_p;
        t->addr = pool_p->storage + t->pool_offset;
    }
    NvnTexture *old = owner_take(A(0));
    NvnTexture *same = !t->pool_finalized && old && texture_same_storage(old, t) ? old : (!t->pool_finalized ? texture_find_same(t) : NULL);
    uint8_t swizzle[4];
    memcpy(swizzle, t->swizzle, 4);
    uint64_t debug_id = t->debug_id;
    if (same) {
        if (ENV("LARECOMP_LOG_TEXALIAS") && memcmp(same->swizzle, swizzle, 4)) {  // shared with an object of another swizzle
            static int n;
            if (n++ < 60)
                LOG("[alias] %llx shares %ux%u fmt %#x at %llx: swizzle %u%u%u%u, the image's %u%u%u%u (refs %u, lr %llx)\n",
                    (unsigned long long)A(0), t->width, t->height, t->format, (unsigned long long)t->addr, swizzle[0],
                    swizzle[1], swizzle[2], swizzle[3], same->swizzle[0], same->swizzle[1], same->swizzle[2],
                    same->swizzle[3], (unsigned)same->refs, (unsigned long long)c->x[30]);
        }
        free(t);
        t = same;
        g_tex_stat_reused++;
    } else {
        if (ENV("LARECOMP_LOG_TEXALIAS") && t->addr)  // the same memory and size as a live texture, yet another image: why
            for (NvnTexture *e = g_desc_hash[desc_hash(t->addr)]; e; e = e->hnext)
                if (e->addr == t->addr && e->width == t->width && e->height == t->height) {
                    static int n;
                    if (n++ < 40)
                        LOG("[alias] %ux%u at %llx: fmt %#x/%#x flags %#x/%#x target %u/%u levels %u/%u depth %u/%u "
                            "samples %u/%u ds %u/%u stride %llu/%llu pool off %llx/%llx block %u/%u (lr %llx)\n",
                            t->width, t->height, (unsigned long long)t->addr, e->format, t->format, e->flags, t->flags,
                            e->target, t->target, e->levels, t->levels, e->depth, t->depth, e->samples, t->samples,
                            e->ds_mode, t->ds_mode, (unsigned long long)e->stride, (unsigned long long)t->stride,
                            (unsigned long long)e->pool_offset, (unsigned long long)t->pool_offset,
                            e->layout.block_height_log2, t->layout.block_height_log2, (unsigned long long)c->x[30]);
                    break;
                }
        texture_track(t);
    }
    t->refs++;
    t->owners++;
    if (!t->pool_finalized) t->finalized = false;
    owner_put(A(0), t);
    uint64_t watch_addr = t->addr;
    uint64_t watch_size = tegra_total_size(&t->layout);
    uint64_t watch_pool_off = t->pool_offset;
    pthread_mutex_unlock(&g_live_lock);
    if (nvn_watch_texaddr() && watch_addr && watch_addr <= nvn_watch_texaddr() && nvn_watch_texaddr() < watch_addr + watch_size)
        LOG("[watch] init %llx: %ux%ux%u fmt %#x flags %#x target %u levels %u at %llx (pool offset %llx, samples %u, "
            "ds %u, stride %llu, swizzle %u %u %u %u, block %u/%u) (lr %llx)\n", (unsigned long long)A(0),
            t->width, t->height, t->depth, t->format, t->flags, t->target, t->levels, (unsigned long long)watch_addr,
            (unsigned long long)watch_pool_off, t->samples, t->ds_mode, (unsigned long long)t->stride, swizzle[0],
            swizzle[1], swizzle[2], swizzle[3], t->layout.block_height_log2, t->layout.block_depth_log2,
            (unsigned long long)c->x[30]);
    {  // LARECOMP_WATCH_READ_TEX=<w>x<h>x<d>: who reads the storage of the first texture of that shape (dispatch.c)
        static int ww = -1, wh, wd, wf = -1;
        if (ww < 0) {
            ww = 0;
            const char *e = getenv("LARECOMP_WATCH_READ_TEX");
            if (e) sscanf(e, "%dx%dx%d:%x", &ww, &wh, &wd, &wf);
        }
        if (watch_addr && ww >= 0 && (ww || wh || wd) && (!ww || (int)t->width == ww) && (!wh || (int)t->height == wh) &&
            (!wd || (int)t->depth == wd) && (wf < 0 || (int)t->format == wf) && watch_size >= 0x10000) {
            extern void rt_range_watch(uint64_t lo, uint64_t hi);
            LOG("[rwatch] texture %llx %ux%ux%u fmt %#x at %llx size %#llx\n", (unsigned long long)A(0), t->width,
                t->height, t->depth, t->format, (unsigned long long)watch_addr, (unsigned long long)watch_size);
            rt_range_watch(watch_addr, watch_addr + watch_size);
        }
    }
    if (old) {
        g_tex_stat_reinit++;
        static uint64_t n;
        if (ENV("LARECOMP_LOG_TEXINIT") && n++ < 20) LOG("[nvn] TextureInitialize %llx again: previous texture retired\n", (unsigned long long)A(0));
        texture_drop_owner(old);
    }
    if ((t->flags & 2) && !same)
        LOG("[nvn] video texture %p: %ux%u fmt %#x flags %#x target %u addr %llx stride %llu\n", t, t->width, t->height,
            t->format, t->flags, t->target, t->addr, t->stride);
    SET_HOST(A(0), t);
    G(uint32_t, A(0), 8) = OBJ_TAG;
    memcpy(AP(0) + 12, swizzle, 4);
    G(uint64_t, A(0), 16) = debug_id;
    RET(1);
}
NVN(nvnTextureFinalize) {
    pthread_mutex_lock(&g_live_lock);
    NvnTexture *t = owner_take(A(0));
    pthread_mutex_unlock(&g_live_lock);
    if (t) {
        g_tex_stat_fin_owner++;
        texture_drop_owner(t);
    } else if (HOST(NvnTexture, A(0))) {
        g_tex_stat_fin_copy++;  // a copy of an object, or an object finalized again
        static int n;
        if (ENV("LARECOMP_LOG_TEXINIT") && n++ < 20)
            LOG("[nvn] TextureFinalize %llx: not an initialized object (%p), ignored (lr %llx)\n", (unsigned long long)A(0),
                HOST(void, A(0)), (unsigned long long)c->x[30]);
    }
    SET_HOST(A(0), 0);
}
NVN(nvnTextureSetDebugLabel) {
    NvnTexture *t = HOST(NvnTexture, A(0));
    if (t && A(1)) strncpy(t->label, (const char *)AP(1), sizeof t->label - 1);
}
#define TEX HOST(NvnTexture, A(0))
NVN(nvnTextureGetFlags) { RET(TEX->flags); }
NVN(nvnTextureGetTarget) { RET(TEX->target); }
NVN(nvnTextureGetWidth) { RET(TEX->width); }
NVN(nvnTextureGetHeight) { RET(TEX->height); }
NVN(nvnTextureGetDepth) { RET(TEX->depth); }
NVN(nvnTextureGetLevels) { RET(TEX->levels); }
NVN(nvnTextureGetFormat) { RET(TEX->format); }
NVN(nvnTextureGetSamples) { RET(TEX->samples); }
NVN(nvnTextureGetSwizzle) {
    const uint8_t *sw = obj_swizzle(A(0));
    for (int i = 0; i < 4; i++) *(uint32_t *)AP(1 + i) = sw ? sw[i] : TEX->swizzle[i];
}
NVN(nvnTextureGetDepthStencilMode) { RET(TEX->ds_mode); }
NVN(nvnTextureGetStride) { RET(TEX->stride); }
NVN(nvnTextureGetTextureAddress) { RET(TEX->addr); }
NVN(nvnTextureGetMemoryPool) { RET(0); }
NVN(nvnTextureGetMemoryOffset) { RET(TEX->pool_offset); }
NVN(nvnTextureGetStorageSize) { RET(tegra_total_size(&TEX->layout)); }
NVN(nvnTextureGetDebugID) { RET(obj_debug_id(A(0))); }
// Where a view's first level and layer start in the texture's storage. TOTK's loader decompresses each mip of its
// TexToGo files there: with 0 for every view, level 0 was all a texture ever held, and its mips read as zeros - in ASTC
// an error block, magenta (the cave's rocks, and the cube map of the cave lighting everything magenta).
NVN(nvnTextureGetViewOffset) {
    const NvnTexture *t = TEX;
    const NvnTextureView *v = AP(1);
    uint32_t level = v && (v->setmask & 1) ? v->base_level : 0, layer = v && (v->setmask & 2) ? v->min_layer : 0;
    uint64_t off = level < t->layout.levels ? tegra_level(&t->layout, level).offset : 0;
    if (t->layout.depth <= 1) off += (uint64_t)layer * tegra_layer_size(&t->layout);  // (3D: slices are inside levels)
    RET(off);
}
NVN(nvnTextureGetStorageClass) { RET(0); }
NVN(nvnTextureGetRawStorageClass) { RET(0); }
NVN(nvnTextureGetSparseTileLayout) { RET(0); }
NVN(nvnTextureGetZCullStorageSize) { RET(0); }
NVN(nvnTextureCompare) {  // (each object's own description: two of another swizzle may share one texture)
    const uint8_t *s0 = obj_swizzle(A(0)), *s1 = obj_swizzle(A(1));
    NvnTexture *t0 = HOST(NvnTexture, A(0)), *t1 = HOST(NvnTexture, A(1));
    RET(s0 && s1 ? texture_same_storage(t0, t1) && !memcmp(s0, s1, 4) : texture_same_desc(t0, t1));
}
NVN(nvnTextureFlushTexels) { (void)c; }
NVN(nvnTextureInvalidateTexels) { (void)c; }

// Texture views: an NvnTextureView (nvn.h) packed into the guest's 16-byte NVNtextureView. Clearing NVN 53's 0x28
// bytes here zeroed the next sead heap block's list link in BOTW 1.8.2, and its free list then looped.
#define TV ((NvnTextureView *)AP(0))
NVN(nvnTextureViewSetDefaults) { memset(AP(0), 0, sizeof(NvnTextureView)); }
NVN(nvnTextureViewSetLevels) { TV->setmask |= 1; TV->base_level = (uint8_t)A(1); TV->num_levels = (uint8_t)A(2); }
NVN(nvnTextureViewSetLayers) { TV->setmask |= 2; TV->min_layer = (uint16_t)A(1); TV->num_layers = (uint16_t)A(2); }
NVN(nvnTextureViewSetFormat) { TV->setmask |= 4; TV->format = (uint16_t)A(1); }
NVN(nvnTextureViewSetSwizzle) {
    TV->setmask |= 8;
    for (int i = 0; i < 4; i++) TV->swizzle[i] = (uint8_t)A(1 + i);
}
NVN(nvnTextureViewSetDepthStencilMode) { TV->setmask |= 16; TV->ds_mode = (uint8_t)A(1); }
NVN(nvnTextureViewSetTarget) { TV->setmask |= 32; TV->target = (uint8_t)A(1); }
NVN(nvnTextureViewGetLevels) { *(int32_t *)AP(1) = TV->base_level; *(int32_t *)AP(2) = TV->num_levels; RET(TV->setmask & 1); }
NVN(nvnTextureViewGetLayers) { *(int32_t *)AP(1) = TV->min_layer; *(int32_t *)AP(2) = TV->num_layers; RET(!!(TV->setmask & 2)); }
NVN(nvnTextureViewGetFormat) { *(uint32_t *)AP(1) = TV->format; RET(!!(TV->setmask & 4)); }
NVN(nvnTextureViewGetSwizzle) { for (int i = 0; i < 4; i++) *(uint32_t *)AP(1 + i) = TV->swizzle[i]; RET(!!(TV->setmask & 8)); }
NVN(nvnTextureViewGetDepthStencilMode) { *(uint32_t *)AP(1) = TV->ds_mode; RET(!!(TV->setmask & 16)); }
NVN(nvnTextureViewGetTarget) { *(uint32_t *)AP(1) = TV->target; RET(!!(TV->setmask & 32)); }
NVN(nvnTextureViewCompare) { RET(memcmp(AP(0), AP(1), sizeof(NvnTextureView)) == 0); }
// (From SavageWindRecomp, MIT; a smaller layout fits the older NVN versions too.)

// WriteTexels / ReadTexels(texture, view, region, data[, row stride, image stride]): a region of one level between
// linear memory and the texture's block-linear storage, as NVN does on the CPU. The region {x, y, z, width, height,
// depth} is in texels of the view's level (its base level; level 0 without a view); z / depth are layers of an array
// or cube texture (from the view's first layer), slices of a 3D one. Unstrided data is packed rows and images.
// Only a whole level 0 was written before (partial writes and every read were logged and dropped): TOTK reads and
// writes parts of textures from its first frames.
bool renderer_is_gpu_owned(NvnTexture *t);
static void texels_region(Cpu *c, bool to_linear, bool strided) {
    NvnTexture *t = HOST(NvnTexture, A(0));
    const NvnTextureView *v = AP(1);
    const int32_t *r = AP(2);
    const FormatInfo *fi = t ? t->layout.fmt : NULL;
    if (!t || !r || !fi || !fi->bpb || !A(3) || r[3] <= 0 || r[4] <= 0) return;
    uint32_t level = v && (v->setmask & 1) ? v->base_level : 0, layer0 = v && (v->setmask & 2) ? v->min_layer : 0;
    if (level >= t->layout.levels) return;
    LevelLayout l = tegra_level(&t->layout, level);
    uint32_t x0 = (uint32_t)r[0] / fi->bw, y0 = (uint32_t)r[1] / fi->bh;
    uint32_t wb = ((uint32_t)r[3] + fi->bw - 1) / fi->bw, hb = ((uint32_t)r[4] + fi->bh - 1) / fi->bh;
    uint32_t d = r[5] > 0 ? (uint32_t)r[5] : 1;
    if (x0 + wb > l.wb || y0 + hb > l.hb) return;
    uint64_t row = strided && A(4) ? A(4) : (uint64_t)wb * fi->bpb, img = strided && A(5) ? A(5) : row * hb;
    uint8_t *lin = AP(3), *base = (uint8_t *)(uintptr_t)t->addr;
    bool layers = t->layout.depth <= 1;  // (array / cube: one level slice per layer)
    // A read of a texture the GPU drew in comes from its image (vulkan/textures.c; from totk-android's read_texels, MIT): the
    // memory holds only what the CPU wrote there. LARECOMP_READTEXELS_GPU=0: memory, as before.
    extern bool vk_texture_read_texels(NvnTexture *t, uint32_t level, uint32_t first_layer, uint32_t nlayers, uint32_t x0,
                                       uint32_t y0, uint32_t wb, uint32_t hb, uint8_t *dst, uint64_t row, uint64_t img);
    bool from_gpu = to_linear && layers && vk_texture_read_texels(t, level, layer0 + (uint32_t)r[2], d, x0, y0, wb, hb, lin, row, img);
    bool linear_tex = (t->flags & 0x50) != 0;
    uint64_t lin_dst_stride = 0;
    if (linear_tex) {
        extern uint64_t nvn_linear_rt_pitch(uint64_t row_bytes);
        lin_dst_stride = (t->flags & 0x10) ? t->stride : nvn_linear_rt_pitch((uint64_t)l.wb * fi->bpb);
        if (!lin_dst_stride) lin_dst_stride = (uint64_t)l.wb * fi->bpb;
    }
    for (uint32_t k = 0; k < (layers ? d : 1) && !from_gpu; k++) {
        uint64_t at = layers ? (uint64_t)(layer0 + (uint32_t)r[2] + k) * tegra_layer_size(&t->layout) : 0;
        if (layers && layer0 + (uint32_t)r[2] + k >= (t->layout.layers ? t->layout.layers : 1)) break;
        if (linear_tex) {
            uint8_t *surf = base + at + l.offset;
            uint8_t *lbuf = lin + k * img;
            uint64_t span = (uint64_t)wb * fi->bpb;
            for (uint32_t y = 0; y < hb; y++) {
                uint8_t *srow = surf + (uint64_t)(y0 + y) * lin_dst_stride + (uint64_t)x0 * fi->bpb;
                uint8_t *lrow = lbuf + (uint64_t)y * row;
                if (to_linear) memcpy(lrow, srow, span);
                else memcpy(srow, lrow, span);
            }
        } else {
            tegra_copy_region(base + at + l.offset, lin + k * img, row, img, &l, fi->bpb, x0, y0, layers ? 0 : (uint32_t)r[2],
                              wb, hb, layers ? 1 : d, to_linear);
        }
    }
    if (!to_linear) backend_pool_written(t->addr, tegra_total_size(&t->layout));
    if (!to_linear) {  // (into a texture the GPU drew in: its image gets the rectangle on its next use - vulkan/textures.c)
        extern void renderer_texels_written(NvnTexture *t, uint32_t level, uint32_t layer0, uint32_t nlayers, uint32_t xb,
                                            uint32_t yb, uint32_t wb, uint32_t hb, uint32_t z0, uint32_t nz);
        renderer_texels_written(t, level, layers ? layer0 + (uint32_t)r[2] : 0, layers ? d : 1, x0, y0, wb, hb,
                                layers ? 0 : (uint32_t)r[2], layers ? 1 : d);
    }
    if (nvn_watch_texaddr() && t->addr <= nvn_watch_texaddr() && nvn_watch_texaddr() < t->addr + tegra_total_size(&t->layout))
        LOG("[watch] %s %ux%u fmt %#x level %u region %d,%d,%d %dx%dx%d, first bytes %02x %02x %02x %02x\n",
            to_linear ? "ReadTexels" : "WriteTexels", t->width, t->height, t->format, level, r[0], r[1], r[2], r[3], r[4],
            r[5], lin[0], lin[1], lin[2], lin[3]);
    static int nlog, nlog_lv;  // (what the game does with these: CPU-written storage is all there is to read here - a
                               // texture the GPU drew lives in a Vulkan image) (and the first 40 into a level past 0)
    if (nlog++ < 8 || (level && nlog_lv++ < 40))
        LOG("[nvn] %s %ux%u fmt %#x level %u region %d,%d,%d %dx%dx%d, first bytes %02x %02x %02x %02x%s\n",
            to_linear ? "ReadTexels" : "WriteTexels", t->width, t->height, t->format, level, r[0], r[1], r[2], r[3], r[4],
            r[5], lin[0], lin[1], lin[2], lin[3], from_gpu ? " (read back from the GPU image)" : renderer_is_gpu_owned(t) ? " (drawn by the GPU, memory read)" : "");
}
NVN(nvnTextureWriteTexels) { texels_region(c, false, false); }
NVN(nvnTextureWriteTexelsStrided) { texels_region(c, false, true); }
NVN(nvnTextureReadTexels) { texels_region(c, true, false); }
NVN(nvnTextureReadTexelsStrided) { texels_region(c, true, true); }

// ================================================================== samplers
// SamplerBuilder: the game's NVNsamplerBuilder is only 64 bytes in NVN 55 (BOTW 1.8.2 builds one on the stack
// right below its saved frame pointer), so the builder state is packed to fit; an NvnSamplerDesc (72 bytes) after the
// device pointer overwrote the caller's frame. (SavageWindRecomp, MIT; it fits the older versions' larger builder.)
typedef struct {
    uint64_t device;
    uint8_t min_filter, mag_filter, wrap[3], compare_mode, compare_func, reduction;
    float lod_min, lod_max, lod_bias, max_aniso;
    float border[4];
} NvnSamplerBuilderState;
_Static_assert(sizeof(NvnSamplerBuilderState) <= 64, "NVNsamplerBuilder is 64 bytes");
#define SD ((NvnSamplerBuilderState *)AP(0))
NVN(nvnSamplerBuilderSetDevice) { G(uint64_t, A(0), 0) = A(1); }
NVN(nvnSamplerBuilderSetDefaults) {
    NvnSamplerBuilderState *d = SD;
    uint64_t device = d->device;
    memset(d, 0, sizeof *d);
    d->device = device;
    d->wrap[0] = d->wrap[1] = d->wrap[2] = 1;  // REPEAT
    d->lod_min = 0; d->lod_max = 1000.0f; d->max_aniso = 1.0f;
    d->compare_func = 4;
}
NVN(nvnSamplerBuilderSetMinMagFilter) { SD->min_filter = (uint32_t)A(1); SD->mag_filter = (uint32_t)A(2); }
NVN(nvnSamplerBuilderSetWrapMode) {
    SD->wrap[0] = (uint32_t)A(1); SD->wrap[1] = (uint32_t)A(2); SD->wrap[2] = (uint32_t)A(3);
    if (getenv("LARECOMP_LOG_WRAP")) {  // each distinct (modes, caller) once (diagnosis)
        static uint64_t seen[256]; static int ns;
        uint64_t k = (A(1) & 0xF) | (A(2) & 0xF) << 4 | (A(3) & 0xF) << 8 | (uint64_t)c->x[30] << 12;
        int i = 0;
        while (i < ns && seen[i] != k) i++;
        if (i == ns && ns < 256) {
            seen[ns++] = k;
            LOG("[nvn] SetWrapMode %llu %llu %llu (thread %d, lr %llx; callers", (unsigned long long)A(1), (unsigned long long)A(2), (unsigned long long)A(3), (int)gettid(), (unsigned long long)c->x[30]);
            uint64_t fp = c->x[29];  // frame records: [previous fp, return address]
            for (int d = 0; d < 8 && fp && (fp & 7) == 0; d++) {
                LOG(" %llx", (unsigned long long)((const uint64_t *)(uintptr_t)fp)[1]);
                fp = ((const uint64_t *)(uintptr_t)fp)[0];
            }
            LOG(")\n");
        }
    }
}
NVN(nvnSamplerBuilderSetLodClamp) { SD->lod_min = AF(0); SD->lod_max = AF(1); }
NVN(nvnSamplerBuilderSetLodBias) { SD->lod_bias = AF(0); }
NVN(nvnSamplerBuilderSetCompare) { SD->compare_mode = (uint32_t)A(1); SD->compare_func = (uint32_t)A(2); }
NVN(nvnSamplerBuilderSetBorderColor) { memcpy(SD->border, AP(1), 16); }
NVN(nvnSamplerBuilderSetBorderColori) { memcpy(SD->border, AP(1), 16); }
NVN(nvnSamplerBuilderSetBorderColorui) { memcpy(SD->border, AP(1), 16); }
NVN(nvnSamplerBuilderSetMaxAnisotropy) { SD->max_aniso = AF(0); }
NVN(nvnSamplerBuilderSetReductionFilter) { SD->reduction = (uint32_t)A(1); }
NVN(nvnSamplerBuilderSetLodSnap) { (void)c; }
NVN(nvnSamplerBuilderGetDevice) { RET(G(uint64_t, A(0), 0)); }
NVN(nvnSamplerBuilderGetMinMagFilter) { *(uint32_t *)AP(1) = SD->min_filter; *(uint32_t *)AP(2) = SD->mag_filter; }
NVN(nvnSamplerBuilderGetWrapMode) { for (int i = 0; i < 3; i++) *(uint32_t *)AP(1 + i) = SD->wrap[i]; }
NVN(nvnSamplerBuilderGetLodClamp) { *(float *)AP(1) = SD->lod_min; *(float *)AP(2) = SD->lod_max; }
NVN(nvnSamplerBuilderGetLodBias) { RETF(SD->lod_bias); }
NVN(nvnSamplerBuilderGetCompare) { *(uint32_t *)AP(1) = SD->compare_mode; *(uint32_t *)AP(2) = SD->compare_func; }
NVN(nvnSamplerBuilderGetBorderColor) { memcpy(AP(1), SD->border, 16); }
NVN(nvnSamplerBuilderGetBorderColori) { memcpy(AP(1), SD->border, 16); }
NVN(nvnSamplerBuilderGetBorderColorui) { memcpy(AP(1), SD->border, 16); }
NVN(nvnSamplerBuilderGetMaxAnisotropy) { RETF(SD->max_aniso); }
NVN(nvnSamplerBuilderGetReductionFilter) { RET(SD->reduction); }
NVN(nvnSamplerBuilderGetLodSnap) { RETF(0); }

static NvnSamplerDesc sampler_desc_from_builder(const NvnSamplerBuilderState *b) {
    NvnSamplerDesc d = {0};
    d.min_filter = b->min_filter; d.mag_filter = b->mag_filter;
    for (int i = 0; i < 3; i++) d.wrap[i] = b->wrap[i];
    d.compare_mode = b->compare_mode; d.compare_func = b->compare_func; d.reduction = b->reduction;
    d.lod_min = b->lod_min; d.lod_max = b->lod_max; d.lod_bias = b->lod_bias; d.max_aniso = b->max_aniso;
    memcpy(d.border, b->border, sizeof d.border);
    return d;
}

// An NVNsampler holds a pointer to its description, and the game copies sampler objects by value (registering the
// copy later): descriptions are shared per distinct setting and never freed, so a copy made before the original was
// finalized still names its own settings (a malloc'd description per object left the copy a dangling pointer: the
// Shrine of Resurrection's walkway was clamped instead of repeated in some runs - SavageWindRecomp, MIT).
static pthread_mutex_t sampler_lock = PTHREAD_MUTEX_INITIALIZER;
static NvnSamplerDesc *sampler_intern(const NvnSamplerDesc *want) {
    static NvnSamplerDesc **tab;
    static size_t n, cap;
    pthread_mutex_lock(&sampler_lock);
    NvnSamplerDesc *d = NULL;
    for (size_t i = 0; i < n && !d; i++)
        if (!memcmp(tab[i], want, offsetof(NvnSamplerDesc, backend))) d = tab[i];
    if (!d) {
        if (n == cap) { cap = cap ? cap * 2 : 64; tab = realloc(tab, cap * sizeof *tab); }
        d = malloc(sizeof *d);
        *d = *want;
        tab[n++] = d;
    }
    pthread_mutex_unlock(&sampler_lock);
    return d;
}

NVN(nvnSamplerInitialize) {
    NvnSamplerDesc want = sampler_desc_from_builder(AP(1));
    NvnSamplerDesc *d = sampler_intern(&want);
    if (getenv("LARECOMP_LOG_SMPREG"))
        LOG("[nvn] SamplerInitialize object %llx wrap %u %u %u min %u (old host %p, lr %llx, thread %d)\n", (unsigned long long)A(0), d->wrap[0], d->wrap[1],
            d->wrap[2], d->min_filter, (void *)HOST(NvnSamplerDesc, A(0)), (unsigned long long)c->x[30], (int)gettid());
    SET_HOST(A(0), d);
    // The guest object holds the settings too, after our pointer: games compare sampler objects - BOTW's agl reuses
    // the pool slot of an equal one it already registered; with only stale bytes there, the eft's mirrored lens-streak
    // sampler matched the clamped default and took its slot (the hard-edged streaks and haze). The packed builder state
    // (56 bytes after its device pointer): 64 in all, NVN 55's sampler object (96 in older NVN).
    memcpy(AP(0) + 8, (const uint8_t *)AP(1) + 8, sizeof(NvnSamplerBuilderState) - 8);
    RET(1);
}
NVN(nvnSamplerFinalize) { SET_HOST(A(0), 0); }  // (the description is shared: never freed)
NVN(nvnSamplerSetDebugLabel) { (void)c; }
#define SMP HOST(NvnSamplerDesc, A(0))
NVN(nvnSamplerGetMinMagFilter) { *(uint32_t *)AP(1) = SMP->min_filter; *(uint32_t *)AP(2) = SMP->mag_filter; }
NVN(nvnSamplerGetWrapMode) { for (int i = 0; i < 3; i++) *(uint32_t *)AP(1 + i) = SMP->wrap[i]; }
NVN(nvnSamplerGetLodClamp) { *(float *)AP(1) = SMP->lod_min; *(float *)AP(2) = SMP->lod_max; }
NVN(nvnSamplerGetLodBias) { RETF(SMP->lod_bias); }
NVN(nvnSamplerGetCompare) { *(uint32_t *)AP(1) = SMP->compare_mode; *(uint32_t *)AP(2) = SMP->compare_func; }
NVN(nvnSamplerGetBorderColor) { memcpy(AP(1), SMP->border, 16); }
NVN(nvnSamplerGetBorderColori) { memcpy(AP(1), SMP->border, 16); }
NVN(nvnSamplerGetBorderColorui) { memcpy(AP(1), SMP->border, 16); }
NVN(nvnSamplerGetMaxAnisotropy) { RETF(SMP->max_aniso); }
NVN(nvnSamplerGetReductionFilter) { RET(SMP->reduction); }
NVN(nvnSamplerCompare) {
    const NvnSamplerDesc *a = HOST(NvnSamplerDesc, A(0)), *b = HOST(NvnSamplerDesc, A(1));
    RET(a == b || (a && b && memcmp(a, b, offsetof(NvnSamplerDesc, backend)) == 0));
}
NVN(nvnSamplerGetDebugID) { RET(A(0)); }

// ================================================================== descriptor pools
NvnDescPool *g_texture_pools[64], *g_sampler_pools[64];
static NvnDescPool *g_all_desc_pools;
RT_ON_RESET(desc_pools_reset) {
    while (g_all_desc_pools) {
        NvnDescPool *next = g_all_desc_pools->next;
        free(g_all_desc_pools->entries);
        free(g_all_desc_pools->latest);
        free(g_all_desc_pools);
        g_all_desc_pools = next;
    }
    memset(g_texture_pools, 0, sizeof g_texture_pools);
    memset(g_sampler_pools, 0, sizeof g_sampler_pools);
}

static NvnDescPool *desc_pool_init(uint64_t guest, uint64_t pool, uint64_t off, int count, size_t entry, NvnDescPool **reg) {
    NvnDescPool *d = calloc(1, sizeof *d);
    d->addr = HOST(NvnPool, pool)->storage + off;
    d->count = count;
    d->entries = calloc(count, entry);
    pthread_mutex_lock(&g_live_lock);
    d->next = g_all_desc_pools;
    g_all_desc_pools = d;
    for (int i = 0; i < 64; i++) if (!reg[i]) { reg[i] = d; break; }
    pthread_mutex_unlock(&g_live_lock);
    LOG("[nvn] %s pool %p: memory %llx, %d entries of %zu bytes (lr %llx)\n", reg == g_sampler_pools ? "sampler" : "texture", (void *)d,
        (unsigned long long)d->addr, count, entry, 0ull);
    SET_HOST(guest, d);
    G(uint64_t, guest, 8) = pool;
    G(uint64_t, guest, 16) = off;
    G(uint32_t, guest, 24) = (uint32_t)count;
    return d;
}

NVN(nvnTexturePoolInitialize) {
    desc_pool_init(A(0), A(1), A(2), (int)A(3), sizeof(NvnTexEntry), g_texture_pools);
    RET(1);
}
NVN(nvnTexturePoolFinalize) {
    NvnDescPool *d = HOST(NvnDescPool, A(0));
    if (!d) return;
#ifdef __ANDROID__
    vk_async_drain();
#endif
    NvnTexEntry *entries = d->entries;
    for (int i = 0; i < d->count; i++) {
        NvnTexture *t = entries[i].tex;
        entries[i].tex = NULL;
        if (t) texture_retire(t);
    }
    pthread_mutex_lock(&g_live_lock);
    for (int i = 0; i < 64; i++) if (g_texture_pools[i] == d) g_texture_pools[i] = NULL;
    pthread_mutex_unlock(&g_live_lock);
    // Keep the empty descriptor array until reset: recorded state may still refer to the old pool object.
    SET_HOST(A(0), 0);
}
NVN(nvnTexturePoolSetDebugLabel) { (void)c; }
NVN(nvnTexturePoolGetMemoryPool) { RET(G(uint64_t, A(0), 8)); }
NVN(nvnTexturePoolGetMemoryOffset) { RET(G(uint64_t, A(0), 16)); }
NVN(nvnTexturePoolGetSize) { RET(G(uint32_t, A(0), 24)); }
// Texture pool slots registered while the render thread runs (vulkan/async.c): queued, as the GPU would see them - a
// list sent before the registration reads the slot as it was, one sent after reads the new texture. The game side
// compares against the slot as last registered (d->latest), the render thread reads d->entries.
typedef struct { NvnTexEntry *slot; NvnTexEntry v; } TexRegOp;
typedef struct { size_t n, ndead; NvnTexture **dead; TexRegOp op[]; } TexRegBatch;
static pthread_mutex_t g_texreg_lock = PTHREAD_MUTEX_INITIALIZER;
static TexRegBatch *g_texreg;
static size_t g_texreg_cap;
static NvnTexture **g_texreg_out;  // (g_texreg_lock) the textures the render thread took out of their slots
static size_t g_texreg_nout, g_texreg_capout;
// Textures released for good (texture_release): their backends are destroyed and the objects freed by the render
// thread, after the lists sent before - destroyed on the game's thread, each waited for the render thread's whole queue
// (a drain) and its Vulkan objects went while the render thread used the same caches.
static NvnTexture **g_texreg_dead;  // (g_texreg_lock)
static size_t g_texreg_ndead, g_texreg_capdead;
static void texreg_dead(NvnTexture *t) {
    pthread_mutex_lock(&g_texreg_lock);
    if (g_texreg_ndead == g_texreg_capdead) {
        g_texreg_capdead = g_texreg_capdead ? g_texreg_capdead * 2 : 64;
        g_texreg_dead = realloc(g_texreg_dead, g_texreg_capdead * sizeof *g_texreg_dead);
        if (!g_texreg_dead) FATAL("nvn: out of memory releasing textures\n");
    }
    g_texreg_dead[g_texreg_ndead++] = t;
    pthread_mutex_unlock(&g_texreg_lock);
}
static void texreg_reset(void) {
    pthread_mutex_lock(&g_texreg_lock);
    free(g_texreg_out);
    g_texreg_out = NULL;
    g_texreg_nout = g_texreg_capout = 0;
    free(g_texreg);
    g_texreg = NULL;
    g_texreg_cap = 0;
    for (size_t i = 0; i < g_texreg_ndead; i++) {
        free(g_texreg_dead[i]->early_rgba);
        free(g_texreg_dead[i]);
    }
    free(g_texreg_dead);
    g_texreg_dead = NULL;
    g_texreg_ndead = g_texreg_capdead = 0;
    pthread_mutex_unlock(&g_texreg_lock);
}
void *nvn_texreg_take(void) {
    pthread_mutex_lock(&g_texreg_lock);
    TexRegBatch *b = g_texreg;
    if (!b && g_texreg_ndead) b = calloc(1, sizeof *b);
    if (b) {
        b->dead = g_texreg_dead, b->ndead = g_texreg_ndead;
        g_texreg_dead = NULL, g_texreg_ndead = g_texreg_capdead = 0;
    }
    g_texreg = NULL, g_texreg_cap = 0;
    pthread_mutex_unlock(&g_texreg_lock);
    return b;
}
void nvn_texreg_apply(void *batch) {
    TexRegBatch *b = batch;
    pthread_mutex_lock(&g_texreg_lock);
    for (size_t i = 0; i < b->n; i++) {
        NvnTexture *prev = b->op[i].slot->tex;
        *b->op[i].slot = b->op[i].v;
        // (each slot's texture holds one reference, taken at its registration: dropped by texreg_retire_out on a game
        // thread - texture_retire may destroy a texture, which waits for this thread under g_live_lock)
        if (!prev) continue;
        if (g_texreg_nout == g_texreg_capout) {
            g_texreg_capout = g_texreg_capout ? g_texreg_capout * 2 : 256;
            g_texreg_out = realloc(g_texreg_out, g_texreg_capout * sizeof *g_texreg_out);
            if (!g_texreg_out) FATAL("nvn: out of memory retiring texture registrations\n");
        }
        g_texreg_out[g_texreg_nout++] = prev;
    }
    pthread_mutex_unlock(&g_texreg_lock);
    for (size_t i = 0; i < b->ndead; i++) {
        backend_texture_destroyed(b->dead[i]);
        free(b->dead[i]);
    }
    free(b->dead);
    free(b);
}
static void texreg_retire_out(void) {
    if (!__atomic_load_n(&g_texreg_nout, __ATOMIC_RELAXED)) return;
    NvnTexture *buf[256];
    for (;;) {
        pthread_mutex_lock(&g_texreg_lock);
        size_t k = g_texreg_nout < 256 ? g_texreg_nout : 256;
        g_texreg_nout -= k;
        memcpy(buf, g_texreg_out + g_texreg_nout, k * sizeof *buf);
        pthread_mutex_unlock(&g_texreg_lock);
        if (!k) return;
        for (size_t i = 0; i < k; i++) texture_retire(buf[i]);
    }
}
static void texreg_queue(NvnTexEntry *slot, const NvnTexEntry *v) {
    pthread_mutex_lock(&g_texreg_lock);
    if (!g_texreg || g_texreg->n == g_texreg_cap) {
        g_texreg_cap = g_texreg_cap ? g_texreg_cap * 2 : 64;
        g_texreg = realloc(g_texreg, sizeof *g_texreg + g_texreg_cap * sizeof(TexRegOp));
        if (!g_texreg) FATAL("nvn: out of memory queueing texture registrations\n");
        if (g_texreg_cap == 64) g_texreg->n = 0;
    }
    g_texreg->op[g_texreg->n++] = (TexRegOp){slot, *v};
    pthread_mutex_unlock(&g_texreg_lock);
}

static void register_texture(Cpu *c) {
    NvnDescPool *d = HOST(NvnDescPool, A(0));
    int id = (int)A(1);
    if (id < 0 || id >= d->count) return;
    g_tex_stat_reg++;
#ifdef __ANDROID__
    static int queued = -1;  // (LARECOMP_TEXREG_QUEUE=0: registrations applied at once, after a drain, as before)
    if (queued < 0) queued = vk_async_on() && (!getenv("LARECOMP_TEXREG_QUEUE") || atoi(getenv("LARECOMP_TEXREG_QUEUE")));
    if (queued && !d->latest) {
        pthread_mutex_lock(&g_texreg_lock);
        if (!d->latest) {
            NvnTexEntry *l = calloc(d->count, sizeof *l);
            if (!l) FATAL("nvn: out of memory for a texture pool's slots\n");
            memcpy(l, d->entries, d->count * sizeof *l);
            d->latest = l;
        }
        pthread_mutex_unlock(&g_texreg_lock);
    }
    if (queued) texreg_retire_out();
    NvnTexEntry *e = queued ? &((NvnTexEntry *)d->latest)[id] : &((NvnTexEntry *)d->entries)[id];
#else
    NvnTexEntry *e = &((NvnTexEntry *)d->entries)[id];
#endif
    NvnTexture *old = e->tex, *t = HOST(NvnTexture, A(2));
    NvnTexEntry n = {t, e->view, A(3) != 0};  // (the slot as this registration leaves it)
    if (n.has_view) memcpy(&n.view, AP(3), sizeof n.view);
    {   // the object's own swizzle, where it shares its texture with an object of another (texture_same_storage)
        const uint8_t *sw = t ? obj_swizzle(A(2)) : NULL;
        if (sw && memcmp(sw, t->swizzle, 4) && !(n.has_view && (n.view.setmask & 8))) {
            if (!n.has_view) memset(&n.view, 0, sizeof n.view);
            n.has_view = true;
            n.view.setmask |= 8;
            memcpy(n.view.swizzle, sw, 4);
        }
    }
#ifdef __ANDROID__
    // An asynchronous draw must read the descriptor the slot had when its list was sent. Draining the render thread's
    // queue before replacing one did that, but TOTK replaces ~2500 a second (~50 a frame: its main thread and its job
    // workers), and its main thread waited for the whole queue, present included - ~13 ms a frame of the Great Sky
    // Island's woods, on the frame's critical path (2026-10-31). Queued (texreg_queue), the render thread applies them
    // in order; a registration that leaves the slot as it was is dropped. Without the queue (LARECOMP_TEXREG_QUEUE=0):
    // the drain, skipped for those (LARECOMP_TEXREG_DRAIN_ALWAYS=1: not even).
    static int always = -1;
    if (always < 0) always = getenv("LARECOMP_TEXREG_DRAIN_ALWAYS") != NULL;
    bool same = old == t && n.has_view == e->has_view && (!n.has_view || !memcmp(&n.view, &e->view, sizeof n.view));
    {   // LARECOMP_LOG_TEXREG=1 (diagnosis): every 2 s, registrations over a slot by kind, and a few changed ones
        static int log = -1;
        static uint64_t n_same, n_tex, n_view, n_empty, last;
        if (log < 0) log = getenv("LARECOMP_LOG_TEXREG") != NULL;
        if (log) {
            if (!old) n_empty++; else if (same) n_same++; else if (old != t) n_tex++; else n_view++;
            static int shown;
            if (old && !same && shown < 40) {
                shown++;
                LOG("[texreg] slot %d: %p %ux%u f%#x view %d %02x -> %p %ux%u f%#x view %d %02x (lr %llx)\n", id, (void *)old,
                    old->width, old->height, old->format, e->has_view, e->view.setmask, (void *)t, t ? t->width : 0,
                    t ? t->height : 0, t ? t->format : 0, n.has_view, n.view.setmask, (unsigned long long)c->x[30]);
            }
            uint64_t now = plat_now_ns();
            if (now - last > 2000000000ull) {
                last = now;
                LOG("[texreg] 2 s: %llu into empty slots, %llu same, %llu another texture, %llu another view\n",
                    (unsigned long long)n_empty, (unsigned long long)n_same, (unsigned long long)n_tex, (unsigned long long)n_view);
                n_empty = n_same = n_tex = n_view = 0;
            }
        }
    }
    if (queued) {
        if (same) return;
        if (t) { pthread_mutex_lock(&g_live_lock); t->refs++; pthread_mutex_unlock(&g_live_lock); }
        *e = n;
        texreg_queue(&((NvnTexEntry *)d->entries)[id], &n);
        return;
    }
    if (old && (always || !same)) vk_async_drain();
#endif
    if (old != t) {
        pthread_mutex_lock(&g_live_lock);
        if (t) t->refs++;
        e->tex = t;
        pthread_mutex_unlock(&g_live_lock);
        if (old) texture_retire(old);
    }
    e->has_view = n.has_view;
    e->view = n.view;
    static int watch_id = -2;  // LARECOMP_WATCH_TEXID=<hex id>: its registrations (texture, view)
    if (watch_id == -2) watch_id = getenv("LARECOMP_WATCH_TEXID") ? (int)strtol(getenv("LARECOMP_WATCH_TEXID"), NULL, 16) : -1;
    if (id == watch_id || (watch_id == 0x7fffffff && t && t->width == 320 && t->height == 180 && t->levels == 5))  // (7fffffff: the bloom chain)
        LOG("[watch] texture id %#x <- %p %ux%u levels %u view %d setmask %#x levels %u+%u (lr %llx)\n", id, (void *)t,
            t ? t->width : 0, t ? t->height : 0, t ? t->levels : 0, e->has_view, e->has_view ? e->view.setmask : 0,
            e->view.base_level, e->view.num_levels, (unsigned long long)c->x[30]);
}
NVN(nvnTexturePoolRegisterTexture) { register_texture(c); }
NVN(nvnTexturePoolRegisterImage) { register_texture(c); }

NVN(nvnSamplerPoolInitialize) {
    desc_pool_init(A(0), A(1), A(2), (int)A(3), sizeof(NvnSamplerDesc), g_sampler_pools);
    RET(1);
}
NVN(nvnSamplerPoolFinalize) { (void)c; }
NVN(nvnSamplerPoolSetDebugLabel) { (void)c; }
NVN(nvnSamplerPoolGetMemoryPool) { RET(G(uint64_t, A(0), 8)); }
NVN(nvnSamplerPoolGetMemoryOffset) { RET(G(uint64_t, A(0), 16)); }
NVN(nvnSamplerPoolGetSize) { RET(G(uint32_t, A(0), 24)); }
// A sampler slot rewritten: the render thread may still have draws queued that read the old one (vulkan/async.c) -
// BOTW recycles slots without a fence wait between (its bloom's mip chain then read a recycled 0..0 LOD clamp: only
// level 0, a blocky glow around the Sheikah lights). Like a texture slot replaced (register_texture): drain first.
static void register_sampler(NvnSamplerDesc *e, const NvnSamplerDesc *n) {
    NvnSamplerDesc v = *n;
    v.backend = NULL;  // (the VkSampler is made per slot, from its fields)
    NvnSamplerDesc o = *e;
    o.backend = NULL;
    if (!memcmp(&o, &v, sizeof v)) return;
#ifdef __ANDROID__
    static int off = -1;
    if (off < 0) off = getenv("LARECOMP_NO_SMP_DRAIN") != NULL;
    if (!off) vk_async_drain();
#endif
    *e = v;
}
NVN(nvnSamplerPoolRegisterSampler) {
    NvnDescPool *d = HOST(NvnDescPool, A(0));
    int id = (int)A(1);
    if (id >= 0 && id < d->count) register_sampler(&((NvnSamplerDesc *)d->entries)[id], HOST(NvnSamplerDesc, A(2)));
    if (getenv("LARECOMP_LOG_SMPREG") && id >= 0 && id < d->count) {  // every registration (diagnosis)
        const NvnSamplerDesc *sd = &((NvnSamplerDesc *)d->entries)[id];
        LOG("[nvn] RegisterSampler %d <- object %llx wrap %u %u %u min %u lod %.1f..%.1f (lr %llx, thread %d)\n", id, (unsigned long long)A(2), sd->wrap[0], sd->wrap[1],
            sd->wrap[2], sd->min_filter, sd->lod_min, sd->lod_max, (unsigned long long)c->x[30], (int)gettid());
    }
    static int watch_id = -2;  // LARECOMP_WATCH_SMPID=<dec id>
    if (watch_id == -2) watch_id = getenv("LARECOMP_WATCH_SMPID") ? atoi(getenv("LARECOMP_WATCH_SMPID")) : -1;
    if (id == watch_id && id < d->count) {
        const NvnSamplerDesc *sd = &((NvnSamplerDesc *)d->entries)[id];
        LOG("[watch] sampler %d <- lod %.2f..%.2f min %u (lr %llx)\n", id, sd->lod_min, sd->lod_max, sd->min_filter, (unsigned long long)c->x[30]);
    }
}
NVN(nvnSamplerPoolRegisterSamplerBuilder) {
    NvnDescPool *d = HOST(NvnDescPool, A(0));
    int id = (int)A(1);
    if (id >= 0 && id < d->count) {
        NvnSamplerDesc from = sampler_desc_from_builder(AP(2));  // (the packed builder state)
        register_sampler(&((NvnSamplerDesc *)d->entries)[id], &from);
    }
    if (getenv("LARECOMP_LOG_SMPREG") && id >= 0 && id < d->count)
        LOG("[nvn] RegisterSamplerBuilder %d (lr %llx)\n", id, (unsigned long long)c->x[30]);
}

NvnDescPool *nvn_find_pool(NvnDescPool **reg, uint64_t guest_pool) {
    return guest_pool ? HOST(NvnDescPool, guest_pool) : NULL;
}

// ================================================================== programs
NVN(nvnProgramInitialize) { SET_HOST(A(0), calloc(1, sizeof(NvnProgram))); RET(1); }
NVN(nvnProgramFinalize) { free(HOST(NvnProgram, A(0))); SET_HOST(A(0), 0); }
NVN(nvnProgramSetDebugLabel) { (void)c; }
NVN(nvnProgramSetSampleShading) { (void)c; }
NVN(nvnProgramSetSubroutineLinkage) { RET(1); }
static void set_shaders(Cpu *c, int stride) {
    NvnProgram *p = HOST(NvnProgram, A(0));
    int n = (int)A(1);
    const uint8_t *data = AP(2);  // NVNshaderData[n] = {u64 data (GPU addr), const void* control}
    memset(p->stages, 0, sizeof p->stages);
    p->stage_mask = 0;
    p->backend = NULL;
    for (int i = 0; i < n; i++) {
        uint64_t code = *(uint64_t *)(data + i * stride);
        const uint8_t *control = (const uint8_t *)(uintptr_t) * (uint64_t *)(data + i * stride + 8);
        // stage from the Maxwell shader program header (after the 0x30-byte NVN header)
        uint32_t sph0 = *(uint32_t *)(uintptr_t)(code + 0x30);
        uint32_t stage;
        switch ((sph0 >> 10) & 0xF) {
        case 1: stage = 0; break;  // vertex
        case 5: stage = 1; break;  // fragment
        case 4: stage = 2; break;  // geometry
        case 2: stage = 3; break;  // tess control
        case 3: stage = 4; break;  // tess eval
        default: stage = 5; break; // compute (no SPH)
        }
        // The NVN header's magic: 0x12345678 before a graphics stage's SPH (0x30) and code (0x80); 0x12345679 before a
        // compute program, whose code starts at 0x100 (TOTK's - its translation read the header as code, "unknown
        // instruction 0 at 0x8"). LAS's and BOTW's compute programs had no header: code from the start.
        uint32_t magic = *(uint32_t *)(uintptr_t)code;
        if (magic != 0x12345678) stage = 5;
        p->stages[stage].stage = stage;
        p->stages[stage].code_addr = code;
        p->stages[stage].code_skip = magic == 0x12345679 ? 0x100 : 0;
        p->stages[stage].control = control;
        p->stages[stage].const_offset = *(const uint32_t *)(control + 0x700);
        p->stages[stage].const_size = *(const uint32_t *)(control + 0x6FC);
        p->stage_mask |= 1u << stage;
    }
    RET(1);
}

NVN(nvnProgramSetShaders) { set_shaders(c, 16); }    // NVNshaderData {data, control}
NVN(nvnProgramSetShadersExt) { set_shaders(c, 24); } // NVNshaderDataExt {data, control, debug hash}

// ================================================================== window
// WindowBuilder: device@0 native@8 num@0x10 textures@0x18 interval@0x20 active@0x24
NVN(nvnWindowBuilderSetDevice) { G(uint64_t, A(0), 0) = A(1); }
NVN(nvnWindowBuilderSetDefaults) { memset(AP(0) + 8, 0, 0x20); G(uint32_t, A(0), 0x20) = 1; }
NVN(nvnWindowBuilderSetNativeWindow) { G(uint64_t, A(0), 8) = A(1); }
NVN(nvnWindowBuilderSetTextures) { G(uint32_t, A(0), 0x10) = (uint32_t)A(1); G(uint64_t, A(0), 0x18) = A(2); }
NVN(nvnWindowBuilderSetPresentInterval) { G(uint32_t, A(0), 0x20) = (uint32_t)A(1); }
NVN(nvnWindowBuilderSetNumActiveTextures) { G(uint32_t, A(0), 0x24) = (uint32_t)A(1); }
NVN(nvnWindowBuilderGetDevice) { RET(G(uint64_t, A(0), 0)); }
NVN(nvnWindowBuilderGetNativeWindow) { RET(G(uint64_t, A(0), 8)); }
NVN(nvnWindowBuilderGetNumTextures) { RET(G(uint32_t, A(0), 0x10)); }
NVN(nvnWindowBuilderGetTexture) {
    int i = (int)A(1);
    RET(i < (int)G(uint32_t, A(0), 0x10) ? ((uint64_t *)(uintptr_t)G(uint64_t, A(0), 0x18))[i] : 0);
}
NVN(nvnWindowBuilderGetPresentInterval) { RET(G(uint32_t, A(0), 0x20)); }
NVN(nvnWindowBuilderGetNumActiveTextures) { RET(G(uint32_t, A(0), 0x24)); }

NVN(nvnWindowInitialize) {
    NvnWindow *w = calloc(1, sizeof *w);
    w->num = (int)G(uint32_t, A(1), 0x10);
    if (w->num > 8) w->num = 8;
    memcpy(w->textures, (void *)(uintptr_t)G(uint64_t, A(1), 0x18), w->num * 8);
    w->interval = (int)G(uint32_t, A(1), 0x20);
    w->active = G(uint32_t, A(1), 0x24) ? (int)G(uint32_t, A(1), 0x24) : w->num;
    SET_HOST(A(0), w);
    LOG("[nvn] window with %d textures\n", w->num);
    RET(1);
}
NVN(nvnWindowFinalize) { (void)c; }
NVN(nvnWindowSetDebugLabel) { (void)c; }
#define WIN HOST(NvnWindow, A(0))
NVN(nvnWindowGetNativeWindow) { RET(0); }
NVN(nvnWindowGetNumTextures) { RET(WIN->num); }
NVN(nvnWindowGetNumActiveTextures) { RET(WIN->active); }
NVN(nvnWindowSetNumActiveTextures) { WIN->active = (int)A(1); }
NVN(nvnWindowGetPresentInterval) { RET(WIN->interval); }
// The last frame's duration as sead's frame loop reads it to pick the present interval (tools/patches.py,
// 0x7000c4f4d4: Switch ticks, 19.2 MHz). A fixed frame rate in the menu caps it under 1.9 vsyncs, so the game keeps its
// 30 fps mode (interval 2; BOTW never goes under 2) instead of dropping to 20 - where our GPU's clocks settle low and
// it stayed. Auto (0): the game's own measurement.
// TOTK 1.4.3's frame controller may go down to interval 1 - 60 fps - where a frame fits (tools/patches.py, after
// MacNativeGames; the world, cloth and fades step by the measured time): with Video > Frame rate Auto or 60. 30, or
// LARECOMP_FPS60=0, keeps the game's lowest (2); LARECOMP_FPS60=1 takes 1 at 30 too (the presents still wait for 2).
bool rt_fps60(void) {
    static int env = -2;
    if (env == -2) env = getenv("LARECOMP_FPS60") ? atoi(getenv("LARECOMP_FPS60")) : -1;
    if (env >= 0) return env != 0;
    if (g_game_version != GAME_V_143 || g_settings.fps_mode == 1 || g_settings.fps_mode == 3) return false;
#ifdef __ANDROID__
    if (g_settings.fps_mode == 4) {
        extern int vk_between_fps(void);
        return vk_between_fps() > 30;
    }
#endif
    return true;
}

// TOTK cutscenes: some of their timing counts frames, so above 30 fps they played fast. tools/patches.py marks the
// entries of four functions that run once a frame while one plays; the presents wait for 30 fps while one ran in the
// last 200 ms. Only a mark called once or twice between two presents counts: mark 2 also runs ~12 times a frame in
// plain play (the user's cave save, 2026-10-31), which had held a Frame rate 60 game at 30 there for good.
// LARECOMP_CUTSCENE_FPS30=0: off (cutscenes at the chosen rate). LARECOMP_LOG_CUTSCENE=1: each mark's calls every 2 s.
static _Atomic uint64_t cutscene_ns;
static _Atomic uint32_t cutscene_hits[4], cutscene_frame_hits[4], cutscene_streak, cutscene_last_mask;
void rt_cutscene_tick(int which) {
    static _Atomic uint8_t seen[4];
    if (which < 0 || which >= 4) return;
    if (!atomic_exchange(&seen[which], 1)) LOG("[totk] cutscene mark %d first seen\n", which);
    atomic_fetch_add_explicit(&cutscene_hits[which], 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&cutscene_frame_hits[which], 1, memory_order_relaxed);
}
// A movie's video frame handed to the game (hle/movie.c): pre-rendered scenes (TOTK's DmT_OP_GanonWakeUp_PreRender)
// call none of the marks, and at 60 fps the picture ran ahead of the sound.
static _Atomic uint64_t movie_ns;  // (the last video frame handed to the game: rt_movie_playing)
void rt_movie_frame(void) {
    uint64_t now = plat_now_ns();
    atomic_store_explicit(&cutscene_ns, now, memory_order_relaxed);
    atomic_store_explicit(&movie_ns, now, memory_order_relaxed);
}
// A pre-rendered movie is on screen (a video frame within 300 ms): its picture is a layout-wide pane, which the wide
// screen must not stretch (vulkan/exec.c cbuf_info) - a 16:9 film on a 20:9 phone came out squashed sideways
bool rt_movie_playing(void) {
    uint64_t t = atomic_load_explicit(&movie_ns, memory_order_relaxed);
    return t && plat_now_ns() - t < 300000000ull;
}
// The scripted camera animation finished (native.c fix_camera_done): no 200 ms tail. Another mark still running
// once or twice a frame sets the hold again at the next present.
void rt_cutscene_done(void) {
    atomic_store_explicit(&cutscene_frame_hits[3], 0, memory_order_relaxed);
    atomic_store_explicit(&cutscene_streak, 0, memory_order_relaxed);
    atomic_store_explicit(&cutscene_last_mask, 0, memory_order_relaxed);
    atomic_store_explicit(&cutscene_ns, 0, memory_order_relaxed);
    static _Atomic uint32_t n;
    uint32_t k = atomic_fetch_add_explicit(&n, 1, memory_order_relaxed);
    if (k < 8 || getenv("LARECOMP_LOG_CUTSCENE")) LOG("[totk] cutscene: camera animation done\n");
}
static void rt_cutscene_present(void) {  // (each present: the marks of the frame it ends)
    uint32_t mask = 0, c[4];
    for (int i = 0; i < 4; i++) {
        c[i] = atomic_exchange_explicit(&cutscene_frame_hits[i], 0, memory_order_relaxed);
        if (i != 2 && c[i] >= 1 && c[i] <= 2) mask |= (1u << i);
    }
    static int log = -1;
    if (log < 0) log = getenv("LARECOMP_LOG_CUTSCENE") != NULL;
    if (mask) {
        uint32_t s = atomic_fetch_add_explicit(&cutscene_streak, 1, memory_order_relaxed) + 1;
        atomic_store_explicit(&cutscene_last_mask, mask, memory_order_relaxed);
        if (s >= 8) atomic_store_explicit(&cutscene_ns, plat_now_ns(), memory_order_relaxed);
        if (log && s == 8)
            LOG("[totk] cutscene active: mask=%#x marks=[%u %u %u %u]\n", mask, c[0], c[1], c[2], c[3]);
    } else {
        atomic_store_explicit(&cutscene_streak, 0, memory_order_relaxed);
    }
    if (log) {
        static uint64_t last_log;
        uint64_t now = plat_now_ns();
        if (now - last_log > 2000000000ull) {
            last_log = now;
            LOG("[totk] cutscene marks in 2 s: %u %u %u %u\n", atomic_exchange(&cutscene_hits[0], 0), atomic_exchange(&cutscene_hits[1], 0),
                atomic_exchange(&cutscene_hits[2], 0), atomic_exchange(&cutscene_hits[3], 0));
        }
    }
}
static bool rt_cutscene(void) {
    static int on = -1;
    if (on < 0) on = !getenv("LARECOMP_CUTSCENE_FPS30") || atoi(getenv("LARECOMP_CUTSCENE_FPS30"));
    extern bool widescreen_world_play(void);
    uint64_t t = atomic_load_explicit(&cutscene_ns, memory_order_relaxed);
    bool world_hud = widescreen_world_play() && !rt_movie_playing();
    bool now = on && t && !world_hud && plat_now_ns() - t < 200000000ull;
    static bool last;
    if (now != last) {
        if ((last = now))
            LOG("[totk] cutscene: presents held at 30 fps (mask %#x, streak %u)\n",
                atomic_load_explicit(&cutscene_last_mask, memory_order_relaxed),
                atomic_load_explicit(&cutscene_streak, memory_order_relaxed));
        else
            LOG("[totk] cutscene over\n");
    }
    return now;
}
bool rt_in_cutscene(void) {
    extern bool widescreen_world_play(void);
    uint64_t t = atomic_load_explicit(&cutscene_ns, memory_order_relaxed);
    return t && !(widescreen_world_play() && !rt_movie_playing()) && plat_now_ns() - t < 200000000ull;
}
// ... and the frame controller's own pick is 2 then (tools/patches.py, main+0x2db238): some of a cutscene's animation
// steps by the interval the game believes in, not by the measured time - held at 30 while it believed 1 (a light
// cutscene frame fits 60) they played in slow motion, and at 60 while it believed 2, fast (2026-10-29).
uint32_t rt_interval_pick(uint32_t game) { return game < 2 && rt_cutscene() ? 2 : game; }

// TOTK at Frame rate Auto: 60 while the phone holds it, 30 when it doesn't - decided here, not by the game. Its own
// controller judges by the GPU's time per frame, and at 30 fps the GPU idles half the time and its clock drops: the
// same cave frame took 21.8 ms of GPU at 30 and 12.3 ms at 60 (2026-10-31), so it kept 30 where 60 ran at 55-60 fps.
// Here: 60 from the start; the mean period of 3 s windows (cutscenes and loads left out) over 25 ms twice in a row
// (under 40 fps, where steady 30 looks better) brings 30, and 60 is tried again after 20 s (doubling to 160 s each
// failed trial). A trial's first 4 s don't count (the clocks rise); a 3 s window at 22 ms or less after them holds it.
// The world steps by the measured time either way (tools/patches.py). LARECOMP_AUTO60=0: the game's own choice.
static bool totk_auto60 = true;
bool rt_totk_auto(void) {
    static int on = -1;
    if (on < 0) on = !getenv("LARECOMP_AUTO60") || atoi(getenv("LARECOMP_AUTO60")) != 0;
    return on && g_game_version == GAME_V_143 && !g_settings.fps_mode && rt_fps60();
}
bool rt_totk_auto60(void) { return rt_totk_auto() && totk_auto60; }
// ... and a hot phone holds 30 (the idea of totk-android's TOTK_THERMAL_STEP): Android's thermal status SEVERE (3) or
// more, or its 10 s headroom forecast at 1.0 (throttling begins), brings 30 before the clocks fall; 60 is tried again
// only after 30 s in a row under MODERATE (2) with the headroom under 0.8 (or none reported). Read once a second
// from what the activity reports (platform/android.c). LARECOMP_THERMAL_HOLD=0: off. (In the log: "[pace] Auto: the phone is
// hot" and "cooled down".)
static bool totk_thermal_hold(uint64_t now) {
    static int on = -1;
    if (on < 0) on = !getenv("LARECOMP_THERMAL_HOLD") || atoi(getenv("LARECOMP_THERMAL_HOLD")) != 0;
    static uint64_t checked, cool_since;
    static bool held;
    if (!on || now - checked < 1000000000ull) return held;
    checked = now;
    PlatDeviceStats s = {.thermal = -1, .headroom = -1};
#ifdef __ANDROID__
    plat_device_stats(&s);
#endif
    // (LARECOMP_THERMAL_TEST=<status>[,<headroom>][@<seconds>]: that reading instead, for the first <seconds> - tests)
    static const char *test = (const char *)1;
    if (test == (const char *)1) test = getenv("LARECOMP_THERMAL_TEST");
    if (test) {
        static uint64_t t0;
        if (!t0) t0 = now;
        const char *at = strchr(test, '@');
        if (!at || now - t0 < (uint64_t)(atof(at + 1) * 1e9)) {
            s.thermal = atoi(test);
            const char *c = strchr(test, ',');
            s.headroom = c && (!at || c < at) ? (float)atof(c + 1) : -1;
        }
    }
    bool hot = s.thermal >= 3 || s.headroom >= 1.0f, cool = s.thermal >= 0 && s.thermal < 2 && s.headroom < 0.8f;
    if (hot) cool_since = 0;
    if (!held && hot) {
        held = true;
        LOG("[pace] Auto: the phone is hot (thermal status %d, headroom %.2f): 30 fps until it cools\n", s.thermal, s.headroom);
    } else if (held) {
        if (!cool) cool_since = 0;
        else if (!cool_since) cool_since = now;
        else if (now - cool_since >= 30000000000ull) {
            held = false, cool_since = 0;
            LOG("[pace] Auto: cooled down (thermal status %d, headroom %.2f)\n", s.thermal, s.headroom);
        }
    }
    return held;
}
static void totk_auto_present(uint64_t now) {
    static uint64_t last, win_start, retry_at, trial_at, backoff = 20000000000ull;
    static uint64_t sum;
    static int n, bad;
    uint64_t p = last ? now - last : 0;
    last = now;
    if (!rt_totk_auto()) return;
    if (totk_thermal_hold(now)) {
        if (totk_auto60) totk_auto60 = false, trial_at = 0, bad = 0, sum = n = 0, win_start = 0;
        retry_at = now;  // (60 tried as soon as it has cooled)
        return;
    }
    if (!p || p > 100000000ull || rt_cutscene()) return;
    if (!totk_auto60 && now >= retry_at) {
        totk_auto60 = true, trial_at = now, bad = 0;
        sum = n = 0, win_start = now;
        LOG("[pace] Auto: trying 60 fps again\n");
        return;
    }
    if (!win_start) win_start = now;
    sum += p, n++;
    if (now - win_start < 3000000000ull) return;
    double avg = (double)sum / n / 1e6;
    sum = n = 0, win_start = now;
    if (!totk_auto60) return;
    bool trial = trial_at && now - trial_at < 10000000000ull;
    if (trial && now - trial_at < 4000000000ull) return;
    if (avg > 25.0 && (++bad >= 2 || trial)) {
        totk_auto60 = false, retry_at = now + backoff, bad = 0, trial_at = 0;
        LOG("[pace] Auto: 30 fps (frames at %.1f ms on average at 60); 60 again in %llu s\n", avg,
            (unsigned long long)(backoff / 1000000000ull));
        if (backoff < 160000000000ull) backoff *= 2;
    } else if (avg <= 25.0) {
        bad = 0;
        if (trial && avg <= 22.0) {
            trial_at = 0, backoff = 20000000000ull;
            LOG("[pace] Auto: 60 fps holds (%.1f ms on average)\n", avg);
        }
    }
}

int64_t rt_frame_ticks(int64_t ticks) {
    if (!g_settings.fps_mode) return ticks;
    if (g_settings.fps_mode == 4 || g_settings.fps_mode == 5) {
#ifdef __ANDROID__
        extern int vk_between_fps(void);
        if (g_settings.fps_mode == 4 && vk_between_fps() <= 30) {
            const int64_t cap = 19200000ll * 185 / 100 / 60;
            return ticks > cap ? cap : ticks;
        }
#endif
        const int64_t cap = 19200000ll * 90 / 100 / 60;
        return ticks > cap ? cap : ticks;
    }
    const int64_t cap = 19200000ll * 185 / 100 / 60;  // (1.85 vsyncs)
    return ticks > cap ? cap : ticks;
}

// TOTK 1.4.3 (tools/patches.py, after MacNativeGames' real-time frame step): the world's step is the measured time
// between the game's presents - the mean of the last 5, kept within 1/120..1/15 s - instead of the nominal 1/30 s a
// frame: a phone that renders 22 fps plays at full speed, not in slow motion. LARECOMP_REALTIME=0: the nominal values,
// as the original computes them.
static _Atomic uint32_t frame_step_bits;  // (seconds, as a float; 0: none measured yet)
static int realtime_on(void) {
    static int on = -1;
    if (on < 0) on = !getenv("LARECOMP_REALTIME") || atoi(getenv("LARECOMP_REALTIME"));
    return on;
}
bool rt_realtime(void) { return realtime_on(); }  // (tools/patches.py: the equipment-switch cooldown)
float rt_world_step_for_trace(void) {
    uint32_t bits = atomic_load_explicit(&frame_step_bits, memory_order_relaxed);
    float step;
    memcpy(&step, &bits, sizeof step);
    return realtime_on() ? step : 0;
}

// The optional rendering reductions (native.c fix_shadow_size / fix_game_fxaa / fix_far_clamp): shadow map size 0 (the
// game's) or 288 / 256; the game's own FXAA on / off; the render far plane capped at that many metres (0: not). The
// Video tab's choices (g_settings, read each time: they apply at once), or LARECOMP_SHADOW_RES=<0|288|256>,
// LARECOMP_GAME_FXAA=<0|1>, LARECOMP_FAR_CLAMP=<metres> over them.
void rt_render_opts(int *shadow, int *fxaa, float *far_cap) {
    static int es = -2, ef = -2;
    static float efc = -2;
    if (es == -2) {
        const char *e = getenv("LARECOMP_SHADOW_RES");
        es = e ? (atoi(e) == 288 || atoi(e) == 256 ? atoi(e) : 0) : -1;
        e = getenv("LARECOMP_GAME_FXAA");
        ef = e ? atoi(e) != 0 : -1;
        e = getenv("LARECOMP_FAR_CLAMP");
        efc = e ? (float)atof(e) : -1;
    }
    int s = es >= 0 ? es : g_settings.shadow_res;
    // With SGSR1 / MediaTek NPU SR edge-directed upscaling, TOTK's internal full-screen FXAA softens fine edges and costs ~1.2 ms GPU;
    // disable it by default when SGSR1 or NPU SR is active unless explicitly overridden via LARECOMP_GAME_FXAA=0/1.
    int f = ef >= 0 ? ef : ((g_settings.upscaler == UPSCALE_SGSR1 || g_settings.upscaler == UPSCALE_NPU_SR) ? 0 : g_settings.game_fxaa);
    float fc = efc >= 0 ? efc : (float)g_settings.far_clip;
    if (s != 288 && s != 256) s = 0;
    static int ls = -1, lf = -1;
    static float lfc = -1;
    if (s != ls || f != lf || fc != lfc) {  // (each change, once)
        ls = s, lf = f, lfc = fc;
        char far[32] = "the game's", shadows[16] = "the game's";
        if (fc > 0) snprintf(far, sizeof far, "at most %.0f m", fc);
        if (s) snprintf(shadows, sizeof shadows, "%d", s);
        LOG("[totk] rendering: shadow maps %s, the game's FXAA %s, far plane %s\n", shadows, f ? "on" : "off", far);
    }
    *shadow = s, *fxaa = f, *far_cap = fc;
}
static void frame_step_update(uint64_t now_ns) {
    static uint64_t last;
    static double samples[5];
    static unsigned n, next;
    double dt = last ? (double)(now_ns - last) * 1e-9 : 0;
    last = now_ns;
    // Input is latched by backend_present immediately after this update, on the next present index.
    extern uint64_t renderer_present_count(void);
    float replay_step = input_replay_world_step(renderer_present_count() + 1);
    float f = replay_step;
    if (dt > 0.25 || dt < 0.001) {
        n = next = 0;  // A load or pause invalidates the measured history.
        if (f == 0) return;
    } else {
        if (dt < 1.0 / 120) dt = 1.0 / 120;
        if (dt > 1.0 / 15) dt = 1.0 / 15;
        samples[next++ % 5] = dt;
        if (n < 5) n++;
        if (f == 0) {
            double sum = 0;
            for (unsigned i = 0; i < n; i++) sum += samples[i];
            f = (float)(sum / n);
        }
    }
    uint32_t b;
    memcpy(&b, &f, 4);
    atomic_store_explicit(&frame_step_bits, b, memory_order_relaxed);
}
static float frame_step(float nominal_s) {
    uint32_t b = atomic_load_explicit(&frame_step_bits, memory_order_relaxed);
    float f;
    memcpy(&f, &b, 4);
    return realtime_on() && b ? f : nominal_s;
}
float rt_frame_ratio30(float nominal) { return frame_step(nominal / 30.0f) * 30.0f; }       // the step / (1/30 s)
float rt_frame_interval60(float nominal) { return frame_step(nominal / 60.0f) * 60.0f; }    // the step in 60 Hz vsyncs
// The cloth and hair clock (the actor update's second one): the same step. LARECOMP_CLOTH_REALTIME=0: nominal
static int cloth_on(void) {
    static int on = -1;
    if (on < 0) on = !getenv("LARECOMP_CLOTH_REALTIME") || atoi(getenv("LARECOMP_CLOTH_REALTIME"));
    return on;
}
float rt_cloth_step(float nominal_s) { return cloth_on() ? frame_step(nominal_s) : nominal_s; }       // seconds
float rt_cloth_ratio(void) { return cloth_on() ? frame_step(1.0f / 30.0f) * 30.0f : 1.0f; }            // vs 30 fps
// The scene's render size (axis 0 width, 1 height; tools/patches.py): LARECOMP_RENDER_RES=<w>x<h>, else the game's own
// (handheld 1280x720, docked 1600x900). The game scales it by output width / 1920 past 1920: divided out here.
float rt_render_size(int axis, int32_t game, int32_t output_w) {
    static int w = -1, h;
    if (w < 0) {
        w = h = 0;
        const char *e = getenv("LARECOMP_RENDER_RES");
        if (e && (sscanf(e, "%dx%d", &w, &h) != 2 || w < 64 || h < 64 || w > 4096 || h > 4096)) w = h = 0;
        if (w) LOG("[totk] scene render size %dx%d (LARECOMP_RENDER_RES; the game's own: %d on this axis)\n", w, h, game);
    }
    float k = output_w > 1920 ? output_w / 1920.0f : 1.0f;
    return w ? (axis ? h : w) / k : (float)game;
}
// The dynamic resolution controller's scale (a float's bits, its tier): held at 100 % - each step of its tiers gave a
// frame without the world (tools/patches.py). LARECOMP_DYNRES=1: the game's own.
uint32_t rt_dynres_scale(uint32_t game) {
    static int dyn = -1;
    if (dyn < 0) dyn = getenv("LARECOMP_DYNRES") && atoi(getenv("LARECOMP_DYNRES"));
    static uint32_t last = 0x3f800000u;
    static int changes;
    if (game != last) {  // (the tier the game wanted: the first 40 changes)
        extern uint64_t renderer_present_count(void);
        float was, now;
        memcpy(&was, &last, 4), memcpy(&now, &game, 4);
        if (changes++ < 40)
            LOG("[totk] frame %llu: the game's dynamic resolution %.2f -> %.2f (%s)\n",
                (unsigned long long)renderer_present_count(), was, now, dyn ? "taken" : "held at 1.00");
        last = game;
    }
    return dyn ? game : 0x3f800000u;
}
// The controller's tier as it stores it (tools/patches.py): a step is taken only toward a higher scale, so the tier
// stays where it starts (-1, 100 %) or climbs there and stays. Its tiers are a list from [ctl + 0x158] to ctl + 0x150:
// each node's tier id at node - 8, its scale at node - 0x14 (main+0x584748's walk); -1, or an id not in the list,
// scales 100 %.
static float dynres_tier_scale(uint64_t ctl, uint32_t tier) {
    if (tier == 0xffffffffu) return 1.0f;
    uint64_t end = ctl + 0x150, node = *(const uint64_t *)(uintptr_t)(ctl + 0x158);
    for (int i = 0; i < 64 && node != end && rt_in_guest(node - 0x18, 0x28); i++) {
        if (*(const uint32_t *)(uintptr_t)(node - 8) == tier) {
            float f;
            memcpy(&f, (const void *)(uintptr_t)(node - 0x14), 4);
            return f;
        }
        node = *(const uint64_t *)(uintptr_t)(node + 8);
    }
    return 1.0f;
}
uint32_t rt_dynres_tier(uint64_t ctl, uint32_t cur, uint32_t want) {
    static int dyn = -1;
    if (dyn < 0) dyn = getenv("LARECOMP_DYNRES") && atoi(getenv("LARECOMP_DYNRES"));
    if (dyn || want == cur) return want;
    float now = dynres_tier_scale(ctl, cur), next = dynres_tier_scale(ctl, want);
    // (only to a higher scale: between -1, no tier, and tier 0, both 100 %, it went back and forth every few seconds -
    // each a change for the caller)
    static int n;
    if (n++ < 20)
        LOG("[totk] dynamic resolution tier %d (%.2f) -> %d (%.2f): %s\n", (int)cur, now, (int)want, next,
            next > now ? "taken" : "kept");
    return next > now ? want : cur;
}

#ifdef __ANDROID__
int g_present_interval = 1;  // the game's latest (1: 60 fps, 2: 30 fps): the frame pacer (vulkan/exec.c)
NVN(nvnWindowSetPresentInterval) {
    static int force = -1;  // (LARECOMP_FORCE_INTERVAL=<n>, diagnosis: the game's choice replaced - slow motion if it doesn't fit)
    if (force < 0) force = getenv("LARECOMP_FORCE_INTERVAL") ? atoi(getenv("LARECOMP_FORCE_INTERVAL")) : 0;
    if (force > 0) c->x[1] = (uint64_t)force;
    // BOTW 1.8.2's frame loop (lr 0x7001012a34, x19 = the framework; [fw+0x234] the highest interval it may pick):
    // never 3 while the runtime sets the game's clock (runtime/hle/framepace.c), as SavageWindRecomp does
    if (framepace_on() && c->x[30] == GUEST_LO + 0x1012a34ull) {
        uint32_t *max_iv = (uint32_t *)(uintptr_t)(c->x[19] + 0x234);
        if (*max_iv > 2) *max_iv = 2;
    }
    // TOTK 1.4.3's controller (lr main+0x2db2ec) takes 3 - 20 fps - when its main thread's measured frame work passes a
    // 30 fps frame (MacNativeGames' notes); here that work holds the waits for the render thread and the GPU, and it
    // swung between 2 and 3 every second or two with ~23 ms of render and ~25 ms of GPU a frame (POCO F7 Ultra, Turnip,
    // the cave, 2026-10-26). The world's step is the measured time (tools/patches.py), so the interval only paces the
    // presents here: at most 2. LARECOMP_MAX_INTERVAL=<n> (0: the game's own).
    static int max_interval = -1;
    if (max_interval < 0)
        max_interval = getenv("LARECOMP_MAX_INTERVAL") ? atoi(getenv("LARECOMP_MAX_INTERVAL")) : g_game_version == GAME_V_143 ? 2 : 0;
    if (max_interval > 0 && (int)A(1) > max_interval) c->x[1] = (uint64_t)max_interval;
    // TOTK at Frame rate 60: always 1. Its controller (rt_fps60) went back to 2 within a second each time it tried 1
    // in the cave (2026-10-29: 6 tries in 200 s, 30.8 fps on average); held at 1 the same walk ran 35 fps there (GPU
    // and the ~18 ms render thread: 42 at a 960x540 scene) - Auto leaves the choice to the game.
    if (g_game_version == GAME_V_143 && (g_settings.fps_mode == 2 || g_settings.fps_mode == 4 || g_settings.fps_mode == 5 || rt_totk_auto60()) && rt_fps60() && force <= 0 &&
        !rt_cutscene())
        c->x[1] = 1;
    if (g_game_version == GAME_V_143 && g_settings.fps_mode == 3 && force <= 0) c->x[1] = 3;
    if ((int)A(1) != g_present_interval)
        LOG("[pace] the game sets its present interval to %d (lr %llx, x19 %llx [+0x240] %lld)\n", (int)A(1),
            (unsigned long long)c->x[30], (unsigned long long)c->x[19],
            c->x[19] > 0x100000000ull ? (long long)*(const int64_t *)(uintptr_t)(c->x[19] + 0x240) : 0ll);
    WIN->interval = (int)A(1);
    __atomic_store_n(&g_present_interval, (int)A(1), __ATOMIC_RELAXED);
}
#else
NVN(nvnWindowSetPresentInterval) { WIN->interval = (int)A(1); }
#endif
NVN(nvnWindowSetCrop) { int *cr = WIN->crop; cr[0] = (int)A(1); cr[1] = (int)A(2); cr[2] = (int)A(3); cr[3] = (int)A(4); }
NVN(nvnWindowGetCrop) { memcpy(AP(1), WIN->crop, 16); }
NVN(nvnWindowAcquireTexture) {
    NvnWindow *w = WIN;
    if (A(1)) sync_of(A(1))->signaled = 1;
    *(int32_t *)AP(2) = w->next;
    w->next = (w->next + 1) % (w->active ? w->active : 1);
    RET(0);  // NVN_WINDOW_ACQUIRE_TEXTURE_RESULT_SUCCESS
}
NVN(nvnQueueAcquireTexture) {
    NvnWindow *w = HOST(NvnWindow, A(1));
    *(int32_t *)AP(2) = w->next;
    w->next = (w->next + 1) % (w->active ? w->active : 1);
    RET(0);
}
uint64_t g_present_vsync_wait_ns;  // (the last present's wait for the vsync grid: the ADPF report, vulkan/exec.c)
#ifdef __ANDROID__
// The app in the background (Home, the recent apps, another app on top: vulkan/device.c gets SDL's background and
// foreground events): the game stops at its next present until it is back. Before, it kept running unseen, without
// its pace (nothing presented): 55-60 fps on a POCO F7 Ultra, 232% of a core against 178% in play, the world going on.
// A save being written goes on first (services/fs.c fs_save_pending: until its Commit), so Android killing the app in
// the background doesn't cut it in half. The presenting thread gives core 0 back while it waits (kernel.c), as for
// the renderer. LARECOMP_BG_PAUSE=0: off.
bool fs_save_pending(void);
static pthread_mutex_t bg_m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t bg_cv = PTHREAD_COND_INITIALIZER;
static bool bg_paused;  // (bg_m)
// (vulkan/watchdog.c: a game stopped in the background is not a freeze; no lock, the waiting thread holds bg_m)
bool nvn_background_paused(void) { return __atomic_load_n(&bg_paused, __ATOMIC_RELAXED); }
void nvn_background(bool on) {
    static int enabled = -1;
    if (enabled < 0) enabled = !getenv("LARECOMP_BG_PAUSE") || atoi(getenv("LARECOMP_BG_PAUSE"));
    if (!enabled) return;
    pthread_mutex_lock(&bg_m);
    bg_paused = on;
    pthread_cond_broadcast(&bg_cv);
    pthread_mutex_unlock(&bg_m);
}
static void bg_wait(void) {
    if (!__atomic_load_n(&bg_paused, __ATOMIC_RELAXED)) return;
    uint64_t t0 = plat_now_ns();
    bool waited = false;
    pthread_mutex_lock(&bg_m);
    // (a save written meanwhile - the save's own thread, which may need the game's frames to finish it: let them go
    // on until its Commit, checked every 100 ms)
    while (bg_paused && !fs_save_pending()) {
        if (!waited) {
            waited = true;
            pthread_mutex_unlock(&bg_m);
            LOG("[pace] in the background: the game stopped at its present\n");
            kernel_blocking_begin();
            pthread_mutex_lock(&bg_m);
            continue;
        }
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_nsec += 100000000;
        if (until.tv_nsec >= 1000000000) until.tv_sec++, until.tv_nsec -= 1000000000;
        pthread_cond_timedwait(&bg_cv, &bg_m, &until);
    }
    bool still = bg_paused;
    pthread_mutex_unlock(&bg_m);
    if (still) {  // (a save being written)
        static int logged;
        if (logged++ < 5) LOG("[pace] in the background, a save being written: the game goes on until it is committed\n");
    }
    if (waited) {
        kernel_blocking_end();
        LOG("[pace] %s after %.1f s\n", still ? "the game goes on for a save" : "back in the foreground: the game goes on",
            (plat_now_ns() - t0) / 1e9);
    }
}
#endif

// The 40/45 fps cap's grid: when the present going out now is due, and its period (vulkan/device.c shows it then)
_Atomic uint64_t g_present_grid_ns, g_present_grid_period;

// The 30 / 40 fps cap on a grid of whole display refreshes (TOTK 1.4.3, modes 1 and 4). LARECOMP_PACE_GRID=0: off.
static bool pace_grid_on(void) {
    static int on = -1;
    if (on < 0) on = env_flag("LARECOMP_PACE_GRID", true);
    return on;
}

NVN(nvnQueuePresentTexture) {
    NvnWindow *w = HOST(NvnWindow, A(1));
    int i = (int)A(2);
#ifdef __ANDROID__
    bg_wait();
#endif
    {   // (which guest thread presents: LARECOMP_PROF_SVC_TID, kernel.c)
        static uint64_t last_id = ~0ull;
        KThread *kt = kernel_current_thread();
        if (kt && kt->id != last_id) LOG("[pace] presenting thread t%llu\n", (unsigned long long)(last_id = kt->id));
        extern uint64_t g_present_tid;  // (kernel.c: that thread's blocking SVCs go into LARECOMP_FRAME_TIMELINE)
        if (kt) g_present_tid = kt->id;
    }
    bool pace_grid_handled = false;
    {   // Frame limiter: a present waits until N vsyncs have gone by since the previous one, as NVN does on the Switch -
        // N is the larger of the window's interval (BOTW asks for 2: its world steps 1/30 s a frame) and the Video
        // tab's cap (Frame rate 30: 2, 60: 1; Auto: 2 for now, TOTK's 1 - its controller picks 1 or 2, rt_fps60).
        // Without it the menus ran at ~200 fps and the world ran fast whenever a frame came in under 33 ms.
        // LARECOMP_PRESENT_WAIT=0: off.
        static int on = -1;
        static uint64_t last_vs;
        if (on < 0) on = !getenv("LARECOMP_PRESENT_WAIT") || atoi(getenv("LARECOMP_PRESENT_WAIT"));
        bool grid = pace_grid_on();
        extern volatile uint64_t g_vsync_count;
        extern __thread uint64_t g_blocked_ns;  // (kernel.c: the pacer counts this as idle, not frame work)
        int cap = g_settings.fps_mode == 2 || g_settings.fps_mode == 5 || (!g_settings.fps_mode && rt_fps60()) ? 1 : 2;
        int n = w->interval > cap ? w->interval : cap;
        // (TOTK at Frame rate 60: 1 whatever the window kept - the controller calls it only on a change, and a
        // cutscene's 2 stayed there after it; a cutscene at 30, as on the Switch)
        if (g_game_version == GAME_V_143 && (g_settings.fps_mode == 2 || g_settings.fps_mode == 4 || g_settings.fps_mode == 5) && rt_fps60()) n = 1;
        if (g_game_version == GAME_V_143 && g_settings.fps_mode == 3) n = 3;
        if (rt_totk_auto()) {  // (Auto: rt_totk_auto60's pick)
            totk_auto_present(plat_now_ns());
            n = totk_auto60 ? 1 : 2;
        }
        if (g_game_version == GAME_V_143) rt_cutscene_present();
        bool in_cut = rt_cutscene();
        if (n < 2 && in_cut) n = 2;
#ifdef __ANDROID__
        // Keep internal g_present_interval synced with the effective forced interval in TOTK 1.4.3 so
        // leaving a cutscene immediately resumes smart-60 load sampling and drops the 31ms cutscene
        // ADPF hint back to the gameplay target, WITHOUT mutating guest-visible w->interval.
        if (g_game_version == GAME_V_143 &&
            (rt_totk_auto() || ((g_settings.fps_mode == 2 || g_settings.fps_mode == 4 || g_settings.fps_mode == 5) && rt_fps60()))) {
            __atomic_store_n(&g_present_interval, n, __ATOMIC_RELAXED);
        }
#endif
        {   extern int g_present_vsyncs;  // (output_scale.c: dynamic resolution's frame time target)
            g_present_vsyncs = n;
        }
        // TOTK 1.4.3 at 30 fps (mode 1) or 40/45 fps (mode 4): use one display-locked steady grid directly instead of
        // fighting vi.c's emulated 60 Hz (16.667 ms) vsync timer. On panels whose true refresh is e.g. 8.22 ms
        // (~121.65 Hz), locking to an integer multiple of refresh (3x = 24.66 ms for 40, 4x = 32.88 ms for 30)
        // eliminates periodic vsync boundary drift and pairs cleanly with VK_GOOGLE_display_timing.
        if (on && grid && g_game_version == GAME_V_143 && (g_settings.fps_mode == 1 || g_settings.fps_mode == 4)) {
            pace_grid_handled = true;
            last_vs = __atomic_load_n(&g_vsync_count, __ATOMIC_RELAXED);
        } else if (on && framepace_on()) {
            // BOTW 1.8.2 (runtime/hle/framepace.c): a steady grid at the chosen frame rate, whatever the interval;
            // after a long frame the grid starts again. framepace.c sets the game's clock from when it went out.
            static uint64_t last;
            uint64_t period = framepace_period_ns(), target = last + period, t0 = plat_now_ns();
            if (last && t0 < target) plat_sleep_until_ns(target);
            uint64_t t1 = plat_now_ns();
            g_blocked_ns += t1 - t0;
            last = last && t1 < target + period ? target : t1;
            framepace_presented(last, last == target);
        } else if (on && !(g_game_version == GAME_V_143 && g_settings.fps_mode == 5 && n == 1)) {  // (Unlocked: below)
            uint64_t want = last_vs + (uint64_t)n, t0 = plat_now_ns();
#ifdef __ANDROID__
            extern void vk_tl(const char *what, uint64_t a, uint64_t b);
            vk_tl("game: vsync wait (count, want)", g_vsync_count, want);
#endif
            while (__atomic_load_n(&g_vsync_count, __ATOMIC_RELAXED) < want) usleep(500);
#ifdef __ANDROID__
            vk_tl("game: vsync wait end", g_vsync_count, 0);
#endif
            g_present_vsync_wait_ns = plat_now_ns() - t0;
            g_blocked_ns += plat_now_ns() - t0;
            last_vs = __atomic_load_n(&g_vsync_count, __ATOMIC_RELAXED);
        }
    }
    if (g_game_version == GAME_V_143) {
        // Intermediate cap (mode 4: 40/45 fps) and display-locked 30 fps (mode 1) share one steady grid.
        static uint64_t previous, last_period;
        static int mode = -1;
        if (mode != g_settings.fps_mode) previous = 0, last_period = 0, mode = g_settings.fps_mode;
        if (pace_grid_handled || mode == 4 || (mode == 5 && !rt_cutscene())) {
            extern int vk_between_fps(void), vk_unlocked_fps(void);
            extern __thread uint64_t g_blocked_ns;
            bool grid = mode != 5 && pace_grid_on();
            int want_fps = (mode == 1 || rt_cutscene()) ? 30 : mode == 5 ? vk_unlocked_fps() : vk_between_fps();
            if (want_fps < 15) want_fps = 30;
            uint64_t period = 1000000000ull / (uint64_t)want_fps;
#ifdef __ANDROID__
            if (grid) {
                extern uint64_t vk_display_refresh_ns(void);
                uint64_t refr = vk_display_refresh_ns();
                if (refr >= 4000000ull && refr <= 26500000ull) {
                    uint64_t denom = (uint64_t)want_fps * refr;
                    uint64_t mult = (1000000000ull + denom / 2) / denom;
                    if (mult < 1) mult = 1;
                    extern int vk_fg_active_mult(void);
                    int fgm = vk_fg_active_mult();
                    if (fgm == 2 && (mult & 1ull) && mult >= 3ull) mult++;  // v94: snap 3-refresh (40.59fps) -> 4-refresh (30.43->60.87fps 2:2)
                    period = mult * refr;
                }
            }
#endif
            if (period != last_period) {
                previous = 0;
                last_period = period;
                static int nlog;
                if (nlog++ < 32)
                    LOG("[pace] grid: mode %d target %d fps -> period %.2f ms (%.2f fps)\n",
                        mode, want_fps, period / 1e6, 1e9 / (double)period);
            }
            uint64_t now = plat_now_ns(), slept = 0;
            if (previous && now < previous + period) {
                plat_sleep_until_ns(previous + period);
                slept = plat_now_ns() - now;
                g_blocked_ns += slept;
            }
            if (pace_grid_handled) g_present_vsync_wait_ns = slept;
            uint64_t t1 = plat_now_ns();
            previous = grid && previous && t1 < previous + 2 * period ? previous + period : t1;
            g_present_grid_ns = previous;  // (vulkan/device.c: the time this frame is shown, VK_GOOGLE_display_timing)
            g_present_grid_period = period;
        } else {
            g_present_grid_ns = 0;
            g_present_grid_period = 0;
        }
    }
    frame_step_update(plat_now_ns());  // (TOTK 1.4.3's world step: the time between presents)
    if (i >= 0 && i < w->num) backend_present(HOST(NvnTexture, w->textures[i]));
}

// ================================================================== small state objects
// BlendState (8): target, srcC, dstC, srcA, dstA, eqC, eqA, advanced
NVN(nvnBlendStateSetDefaults) {
    uint8_t *b = AP(0);
    b[0] = 0; b[1] = 2; b[2] = 1; b[3] = 2; b[4] = 1; b[5] = 1; b[6] = 1; b[7] = 0;
}
NVN(nvnBlendStateSetBlendTarget) { G(uint8_t, A(0), 0) = (uint8_t)A(1); }
NVN(nvnBlendStateSetBlendFunc) {
    uint8_t *b = AP(0);
    b[1] = (uint8_t)A(1); b[2] = (uint8_t)A(2); b[3] = (uint8_t)A(3); b[4] = (uint8_t)A(4);
}
NVN(nvnBlendStateSetBlendEquation) { G(uint8_t, A(0), 5) = (uint8_t)A(1); G(uint8_t, A(0), 6) = (uint8_t)A(2); }
NVN(nvnBlendStateSetAdvancedMode) { G(uint8_t, A(0), 7) = (uint8_t)A(1); }
NVN(nvnBlendStateSetAdvancedOverlap) { (void)c; }
NVN(nvnBlendStateSetAdvancedPremultipliedSrc) { (void)c; }
NVN(nvnBlendStateSetAdvancedNormalizedDst) { (void)c; }
NVN(nvnBlendStateGetBlendTarget) { RET(G(uint8_t, A(0), 0)); }
NVN(nvnBlendStateGetBlendFunc) {
    uint8_t *b = AP(0);
    for (int i = 0; i < 4; i++) *(uint32_t *)AP(1 + i) = b[1 + i];
}
NVN(nvnBlendStateGetBlendEquation) { *(uint32_t *)AP(1) = G(uint8_t, A(0), 5); *(uint32_t *)AP(2) = G(uint8_t, A(0), 6); }
NVN(nvnBlendStateGetAdvancedMode) { RET(G(uint8_t, A(0), 7)); }
NVN(nvnBlendStateGetAdvancedOverlap) { RET(0); }
NVN(nvnBlendStateGetAdvancedPremultipliedSrc) { RET(1); }
NVN(nvnBlendStateGetAdvancedNormalizedDst) { RET(1); }

// ChannelMaskState (4): 4 bits per target
NVN(nvnChannelMaskStateSetDefaults) { G(uint32_t, A(0), 0) = 0xFFFFFFFF; }
NVN(nvnChannelMaskStateSetChannelMask) {
    int t = (int)A(1);
    uint32_t m = (A(2) ? 1 : 0) | (A(3) ? 2 : 0) | (A(4) ? 4 : 0) | (A(5) ? 8 : 0);
    G(uint32_t, A(0), 0) = (G(uint32_t, A(0), 0) & ~(0xFu << (t * 4))) | (m << (t * 4));
}
NVN(nvnChannelMaskStateGetChannelMask) {
    uint32_t m = G(uint32_t, A(0), 0) >> ((int)A(1) * 4);
    for (int i = 0; i < 4; i++) *(uint8_t *)AP(2 + i) = (m >> i) & 1;
}

// ColorState (4): blend enable mask, logic op, alpha test
NVN(nvnColorStateSetDefaults) { G(uint8_t, A(0), 0) = 0; G(uint8_t, A(0), 1) = 3; G(uint8_t, A(0), 2) = 8; }
NVN(nvnColorStateSetBlendEnable) {
    uint8_t m = G(uint8_t, A(0), 0), bit = (uint8_t)(1u << A(1));
    G(uint8_t, A(0), 0) = A(2) ? (m | bit) : (m & ~bit);
}
NVN(nvnColorStateSetLogicOp) { G(uint8_t, A(0), 1) = (uint8_t)A(1); }
NVN(nvnColorStateSetAlphaTest) { G(uint8_t, A(0), 2) = (uint8_t)A(1); }
NVN(nvnColorStateGetBlendEnable) { RET((G(uint8_t, A(0), 0) >> A(1)) & 1); }
NVN(nvnColorStateGetLogicOp) { RET(G(uint8_t, A(0), 1)); }
NVN(nvnColorStateGetAlphaTest) { RET(G(uint8_t, A(0), 2)); }

// DepthStencilState (8): [0]=depthTest [1]=depthWrite [2]=depthFunc [3]=stencilTest
//   [4]=front func|back func<<4 [5..7]=ops (front fail,zfail,zpass / back) in 4-bit fields
NVN(nvnDepthStencilStateSetDefaults) {
    uint8_t *d = AP(0);
    d[0] = 0; d[1] = 1; d[2] = 2; d[3] = 0; d[4] = 0x88;
    d[5] = 0x11; d[6] = 0x11; d[7] = 0x11;
}
NVN(nvnDepthStencilStateSetDepthTestEnable) { G(uint8_t, A(0), 0) = (uint8_t)A(1); }
NVN(nvnDepthStencilStateSetDepthWriteEnable) { G(uint8_t, A(0), 1) = (uint8_t)A(1); }
NVN(nvnDepthStencilStateSetDepthFunc) { G(uint8_t, A(0), 2) = (uint8_t)A(1); }
NVN(nvnDepthStencilStateSetStencilTestEnable) { G(uint8_t, A(0), 3) = (uint8_t)A(1); }
NVN(nvnDepthStencilStateSetStencilFunc) {
    uint8_t *d = AP(0);
    int face = (int)A(1);  // 1 front, 2 back, 3 both
    if (face & 1) d[4] = (d[4] & 0xF0) | (A(2) & 0xF);
    if (face & 2) d[4] = (d[4] & 0x0F) | (uint8_t)((A(2) & 0xF) << 4);
}
NVN(nvnDepthStencilStateSetStencilOp) {
    uint8_t *d = AP(0);
    int face = (int)A(1);
    uint32_t ops = (uint32_t)((A(2) & 0xF) | (A(3) & 0xF) << 4 | (A(4) & 0xF) << 8);
    uint32_t packed = d[5] | d[6] << 8 | d[7] << 16;
    if (face & 1) packed = (packed & ~0xFFFu) | ops;
    if (face & 2) packed = (packed & 0xFFF) | ops << 12;
    d[5] = (uint8_t)packed; d[6] = (uint8_t)(packed >> 8); d[7] = (uint8_t)(packed >> 16);
}
NVN(nvnDepthStencilStateGetDepthTestEnable) { RET(G(uint8_t, A(0), 0)); }
NVN(nvnDepthStencilStateGetDepthWriteEnable) { RET(G(uint8_t, A(0), 1)); }
NVN(nvnDepthStencilStateGetDepthFunc) { RET(G(uint8_t, A(0), 2)); }
NVN(nvnDepthStencilStateGetStencilTestEnable) { RET(G(uint8_t, A(0), 3)); }
NVN(nvnDepthStencilStateGetStencilFunc) { RET((A(1) & 2) ? G(uint8_t, A(0), 4) >> 4 : G(uint8_t, A(0), 4) & 0xF); }
NVN(nvnDepthStencilStateGetStencilOp) {
    uint8_t *d = AP(0);
    uint32_t packed = d[5] | d[6] << 8 | d[7] << 16;
    if (A(1) & 2) packed >>= 12;
    for (int i = 0; i < 3; i++) *(uint32_t *)AP(2 + i) = (packed >> (4 * i)) & 0xF;
}

// MultisampleState (0x18): enable@0 samples@4 raster@8 a2c@0xC a2cdither@0xD cov2color@0xE output@0xF
NVN(nvnMultisampleStateSetDefaults) { memset(AP(0), 0, 0x18); G(uint8_t, A(0), 0) = 1; G(uint8_t, A(0), 0xD) = 1; }
NVN(nvnMultisampleStateSetMultisampleEnable) { G(uint8_t, A(0), 0) = (uint8_t)A(1); }
NVN(nvnMultisampleStateSetSamples) { G(uint32_t, A(0), 4) = (uint32_t)A(1); }
NVN(nvnMultisampleStateSetRasterSamples) { G(uint32_t, A(0), 8) = (uint32_t)A(1); }
NVN(nvnMultisampleStateSetAlphaToCoverageEnable) { G(uint8_t, A(0), 0xC) = (uint8_t)A(1); }
NVN(nvnMultisampleStateSetAlphaToCoverageDither) { G(uint8_t, A(0), 0xD) = (uint8_t)A(1); }
NVN(nvnMultisampleStateSetCoverageToColorEnable) { G(uint8_t, A(0), 0xE) = (uint8_t)A(1); }
NVN(nvnMultisampleStateSetCoverageToColorOutput) { G(uint8_t, A(0), 0xF) = (uint8_t)A(1); }
NVN(nvnMultisampleStateSetCoverageModulationMode) { G(uint8_t, A(0), 0x10) = (uint8_t)A(1); }
NVN(nvnMultisampleStateSetSampleLocations) { (void)c; }
NVN(nvnMultisampleStateSetSampleLocationsEnable) { (void)c; }
NVN(nvnMultisampleStateSetSampleLocationsGridEnable) { (void)c; }
NVN(nvnMultisampleStateGetMultisampleEnable) { RET(G(uint8_t, A(0), 0)); }
NVN(nvnMultisampleStateGetSamples) { RET(G(uint32_t, A(0), 4)); }
NVN(nvnMultisampleStateGetRasterSamples) { RET(G(uint32_t, A(0), 8)); }
NVN(nvnMultisampleStateGetAlphaToCoverageEnable) { RET(G(uint8_t, A(0), 0xC)); }
NVN(nvnMultisampleStateGetAlphaToCoverageDither) { RET(G(uint8_t, A(0), 0xD)); }
NVN(nvnMultisampleStateGetCoverageToColorEnable) { RET(G(uint8_t, A(0), 0xE)); }
NVN(nvnMultisampleStateGetCoverageToColorOutput) { RET(G(uint8_t, A(0), 0xF)); }
NVN(nvnMultisampleStateGetCoverageModulationMode) { RET(G(uint8_t, A(0), 0x10)); }
NVN(nvnMultisampleStateGetSampleLocationsEnable) { RET(0); }
NVN(nvnMultisampleStateGetSampleLocationsGrid) { (void)c; }
NVN(nvnMultisampleStateGetSampleLocationsGridEnable) { RET(0); }

// PolygonState (4): cull, front face, polygon mode, offset enables
NVN(nvnPolygonStateSetDefaults) { uint8_t *p = AP(0); p[0] = 0; p[1] = 1; p[2] = 2; p[3] = 0; }
NVN(nvnPolygonStateSetCullFace) { G(uint8_t, A(0), 0) = (uint8_t)A(1); }
NVN(nvnPolygonStateSetFrontFace) { G(uint8_t, A(0), 1) = (uint8_t)A(1); }
NVN(nvnPolygonStateSetPolygonMode) { G(uint8_t, A(0), 2) = (uint8_t)A(1); }
NVN(nvnPolygonStateSetPolygonOffsetEnables) { G(uint8_t, A(0), 3) = (uint8_t)A(1); }
NVN(nvnPolygonStateGetCullFace) { RET(G(uint8_t, A(0), 0)); }
NVN(nvnPolygonStateGetFrontFace) { RET(G(uint8_t, A(0), 1)); }
NVN(nvnPolygonStateGetPolygonMode) { RET(G(uint8_t, A(0), 2)); }
NVN(nvnPolygonStateGetPolygonOffsetEnables) { RET(G(uint8_t, A(0), 3)); }

// VertexAttribState (4): format bits 0-7, stream bits 8-12, relative offset bits 13-31
NVN(nvnVertexAttribStateSetDefaults) { G(uint32_t, A(0), 0) = 0; }
NVN(nvnVertexAttribStateSetFormat) {
    uint32_t v = G(uint32_t, A(0), 0);
    G(uint32_t, A(0), 0) = (v & 0x1F00) | (uint32_t)(A(1) & 0xFF) | (uint32_t)(A(2) << 13);
}
NVN(nvnVertexAttribStateSetStreamIndex) {
    G(uint32_t, A(0), 0) = (G(uint32_t, A(0), 0) & ~0x1F00u) | (uint32_t)((A(1) & 0x1F) << 8);
}
NVN(nvnVertexAttribStateGetFormat) {
    uint32_t v = G(uint32_t, A(0), 0);
    *(uint32_t *)AP(1) = v & 0xFF;
    *(int64_t *)AP(2) = v >> 13;
}
NVN(nvnVertexAttribStateGetStreamIndex) { RET((G(uint32_t, A(0), 0) >> 8) & 0x1F); }

// VertexStreamState (8): stride u32, divisor u32
NVN(nvnVertexStreamStateSetDefaults) { G(uint64_t, A(0), 0) = 0; }
NVN(nvnVertexStreamStateSetStride) { G(uint32_t, A(0), 0) = (uint32_t)A(1); }
NVN(nvnVertexStreamStateSetDivisor) { G(uint32_t, A(0), 4) = (uint32_t)A(1); }
NVN(nvnVertexStreamStateGetStride) { RET(G(uint32_t, A(0), 0)); }
NVN(nvnVertexStreamStateGetDivisor) { RET(G(uint32_t, A(0), 4)); }
