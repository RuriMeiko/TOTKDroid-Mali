// Android: the game's command lists translated on a render thread of their own (LARECOMP_VK_ASYNC=0: off).
//
// The game's thread records its commands into its own command memory (cmdbuf.c) and, at submit, used to translate
// them to Vulkan right there: 3.5-5.5 ms of each frame, a third of a 60 fps frame on top of the game's own work. Here
// the game's thread only queues the request and goes on; the render thread runs the same translation in the same order.
// That is the contract a real GPU has too: the game reuses command memory, and rewrites what the GPU reads, only after
// waiting on a fence - so the fences cover the translation: a fence gets a logical number when it is queued (or when
// its command list is), and a wait first waits for the render thread to reach it, then for the GPU as before.
//
// Requests: EXEC (a command list), PRESENT (the window's half of backend_present: the game's half - pacing, input,
// tests - stays on the game's thread), FENCE (nvnQueueFenceSync), TEXREG (texture pool
// slots registered, in order: objects.c). Everything else that reaches into the renderer from
// the game's thread (a texture destroyed, a movie frame, the heap, a reset) first waits for the queue to empty
// (vk_async_drain): those are rare, and so they run as before, with the render thread idle.
#ifdef __ANDROID__
#include <dlfcn.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../nvn.h"
#include "../nvn_pool_table.h"
#include "../../platform.h"
#include "../../rt.h"
#include "../../kernel.h"
#include "vk_fpenv.h"
#include "watchdog.h"

enum { REQ_EXEC, REQ_PRESENT, REQ_FENCE, REQ_TEXREG };
static void snap_buf_put(uint8_t *b);  // (below: a list copy's buffer back to the pool)
typedef struct { int type; uint64_t a; void *p; uint64_t id; } Req;

#define QN 4096  // requests in flight (a frame has a few dozen)
static Req q[QN];
static uint64_t q_head, q_tail;   // q_tail: next id to queue (ids start at 1), q_head: next to run
static uint64_t q_done;           // the last id the render thread finished
static int q_presents;            // PRESENT requests queued and not finished (the game's lead)
static pthread_mutex_t q_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t q_more = PTHREAD_COND_INITIALIZER, q_less = PTHREAD_COND_INITIALIZER;
static pthread_mutex_t p_lock = PTHREAD_MUTEX_INITIALIZER;  // producers: an id, its list's fences and its push together
static pthread_t render_thread;
static bool started;
static int on = -1;

// The game's thread may run this many frames ahead of the render thread (the translation of one frame overlaps the
// game's work on the next; more only adds latency). LARECOMP_VK_ASYNC_AHEAD=n.
static int ahead = 1;

// The render thread's work for its last frame (requests run between two presents, ns): the frame pacer's other half
static uint64_t frame_work, last_frame_work, frame_cpu, last_frame_cpu;
uint64_t vk_async_frame_work_ns(void) { return __atomic_load_n(&last_frame_work, __ATOMIC_RELAXED); }
uint64_t vk_async_frame_cpu_ns(void) { return __atomic_load_n(&last_frame_cpu, __ATOMIC_RELAXED); }

void kernel_blocking_begin(void);        // kernel.c: core 0 to the game's other threads while a guest thread waits here
void kernel_blocking_end(void);
void vk_execute_now(uint64_t handle);    // exec.c: translate and submit a command list
void vk_present_now(NvnTexture *t);      // device.c: the window's half of backend_present
void nvn_sync_set_seq(uint64_t guest, uint64_t seq);
uint64_t renderer_fence_seq(void);

bool vk_async_on(void) {
    if (on < 0) {
        const char *e = getenv("LARECOMP_VK_ASYNC");  // (on by default: =0 turns it off)
        on = !e || atoi(e) != 0;
        const char *a = getenv("LARECOMP_VK_ASYNC_AHEAD");
        if (a && atoi(a) > 0) ahead = atoi(a);
        if (on) LOG("[vk] async: command lists translated on a render thread (%d frame%s ahead)\n", ahead, ahead > 1 ? "s" : "");
    }
    return on;
}

bool vk_async_is_render_thread(void) { return started && pthread_equal(pthread_self(), render_thread); }

// Thread CPU time excludes GPU fences, swapchain acquisition and time descheduled by Android.
static uint64_t render_cpu_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void *render_main(void *arg) {
    (void)arg;
    vk_fp_thread("vk-render");  // (made from a game thread: its FPCR - vk_fpenv.h)
    extern void plat_thread_unpin(void);
    plat_thread_unpin();
#ifdef __ANDROID__
    extern void plat_render_thread_pin(void);
    plat_render_thread_pin();
#endif
    // Keep the established ADPF signal by default. CPU-only timing is an explicit experiment:
    // excluding descheduling/waits can understate the work seen by Android's frequency governor.
    const char *timing = getenv("LARECOMP_ADPF_CPU_TIME");
    bool cpu_timing = timing && atoi(timing) != 0;
    pthread_mutex_lock(&q_lock);
    for (;;) {
        if (q_head == q_tail) vk_wd_set(WD_R_WAIT_GAME, 0);  // (freeze watchdog: where this thread is; from BOTWRecomp 3f9d546)
        while (q_head == q_tail) pthread_cond_wait(&q_more, &q_lock);
        Req r = q[q_head % QN];
        pthread_mutex_unlock(&q_lock);
        vk_wd_set(r.type == REQ_EXEC ? WD_R_TRANSLATE : r.type == REQ_PRESENT ? WD_R_PRESENT_REQ : r.type == REQ_FENCE ? WD_R_FENCE_REQ
                  : WD_R_CALL_REQ, r.id);  // (REQ_TEXREG: the texture batch, shown as a call)
        uint64_t t0 = plat_now_ns(), cpu0 = cpu_timing ? render_cpu_ns() : 0;
        extern void vk_tl(const char *what, uint64_t a, uint64_t b);  // (exec.c: LARECOMP_FRAME_TIMELINE)
        extern void nvn_texreg_apply(void *batch);  // (objects.c)
        if (r.type == REQ_TEXREG) nvn_texreg_apply(r.p);
        else {
            vk_tl(r.type == REQ_EXEC ? "render: list start" : r.type == REQ_PRESENT ? "render: present start" : "render: fence", r.id, 0);
            if (r.type == REQ_EXEC) { vk_execute_now(r.a); snap_buf_put(r.p); }  // (r.p: the list copy, vk_async_execute)
            else if (r.type == REQ_PRESENT) vk_present_now((NvnTexture *)r.p);
            if (r.type != REQ_FENCE) vk_tl(r.type == REQ_EXEC ? "render: list end" : "render: present end", r.id, 0);
            else if (r.type == REQ_FENCE) nvn_sync_set_seq(r.a, renderer_fence_seq());
        }
        uint64_t elapsed = plat_now_ns() - t0;
        frame_cpu += cpu_timing ? render_cpu_ns() - cpu0 : elapsed;
        frame_work += elapsed;
        if (r.type == REQ_PRESENT) {
            __atomic_store_n(&last_frame_work, frame_work, __ATOMIC_RELAXED);
            extern void plat_render_work(uint64_t work_ns, uint64_t target_ns);
            __atomic_store_n(&last_frame_cpu, frame_cpu, __ATOMIC_RELAXED);
            plat_render_work(frame_cpu, 16666667ull);  // (ADPF: clocks for 60 fps on this thread too)
            extern void plat_render_follow_clock(void);
            plat_render_follow_clock();  // (on the cores clocked higher now: platform/android.c)
            frame_work = frame_cpu = 0;
        }
        pthread_mutex_lock(&q_lock);
        q_head++;
        q_done = r.id;
        if (r.type == REQ_PRESENT) q_presents--;
        pthread_cond_broadcast(&q_less);
    }
    return NULL;
}

static uint64_t push(int type, uint64_t a, void *p) {
    pthread_mutex_lock(&q_lock);
    if (!started) {
        started = true;
        pthread_create(&render_thread, NULL, render_main, NULL);
    }
    if (q_tail - q_head >= QN || (type == REQ_PRESENT && q_presents >= ahead)) {
        pthread_mutex_unlock(&q_lock);
        WdMark wm = vk_wd_enter(WD_G_QUEUE_FULL, q_tail - q_head);  // (freeze watchdog)
        kernel_blocking_begin();
        pthread_mutex_lock(&q_lock);
        while (q_tail - q_head >= QN || (type == REQ_PRESENT && q_presents >= ahead)) pthread_cond_wait(&q_less, &q_lock);
        pthread_mutex_unlock(&q_lock);
        kernel_blocking_end();
        vk_wd_leave(wm);
        pthread_mutex_lock(&q_lock);
    }
    uint64_t id = ++q_tail;  // (ids 1, 2, ...: the request at index id - 1)
    {
        extern void vk_tl(const char *what, uint64_t a, uint64_t b);
        if (type != REQ_TEXREG)
            vk_tl(type == REQ_EXEC ? "game: list sent" : type == REQ_PRESENT ? "game: present sent" : "game: fence sent", id, 0);
    }
    q[(id - 1) % QN] = (Req){type, a, p, id};
    if (type == REQ_PRESENT) q_presents++;
    pthread_cond_signal(&q_more);
    pthread_mutex_unlock(&q_lock);
    return id;
}

// The texture pool slots the game registered since the last request (objects.c register_texture): applied by the
// render thread in their place in the queue - after the lists sent before them, before the ones sent after - instead of
// the game waiting for the whole queue to drain at each one (p_lock held).
static void push_texregs(void) {
    extern void *nvn_texreg_take(void);
    void *b = nvn_texreg_take();
    if (b) push(REQ_TEXREG, 0, b);
}

// Until the render thread has finished request `id` (0: nothing to wait for).
// Both waits hand core 0 to the game's other threads while they wait (kernel_blocking_begin, as push's queue-full wait
// does), only when there is something to wait for: a core-0 thread whose sleep ended waited behind the render thread's
// whole backlog (from BOTWRecomp 1a6b7f5, #497: a 100 ms sleep 10 s long).
void vk_async_wait_id(uint64_t id) {
    if (!id || !started || vk_async_is_render_thread()) return;
    pthread_mutex_lock(&q_lock);
    bool waits = q_done < id;
    if (!waits) {
        pthread_mutex_unlock(&q_lock);
        return;
    }
    pthread_mutex_unlock(&q_lock);
    extern void vk_tl(const char *what, uint64_t a, uint64_t b);
    vk_tl("host: wait for request (id, guest thread)", id, kernel_current_thread() ? kernel_current_thread()->id : 0);
    WdMark wm = vk_wd_enter(WD_G_WAIT_ID, id);  // (freeze watchdog)
    kernel_blocking_begin();
    pthread_mutex_lock(&q_lock);
    while (q_done < id) pthread_cond_wait(&q_less, &q_lock);
    pthread_mutex_unlock(&q_lock);
    kernel_blocking_end();
    vk_wd_leave(wm);
    vk_tl("host: wait for request end", id, 0);
}

// The freeze watchdog's look at the queue: no lock (the render thread may be stuck holding it), plain reads - a stale
// number is fine there. queued: requests ever queued, done: the last the render thread finished (from BOTWRecomp 3f9d546).
void vk_async_wd_info(uint64_t *queued, uint64_t *done, int *presents) {
    *queued = __atomic_load_n(&q_tail, __ATOMIC_RELAXED);
    *done = __atomic_load_n(&q_done, __ATOMIC_RELAXED);
    *presents = __atomic_load_n(&q_presents, __ATOMIC_RELAXED);
}

// Until every request queued so far has run (the render thread is idle after it).
void vk_async_drain(void) {
    if (!started || vk_async_is_render_thread()) return;
    pthread_mutex_lock(&p_lock);
    push_texregs();
    pthread_mutex_unlock(&p_lock);
    pthread_mutex_lock(&q_lock);
    uint64_t id = q_tail;
    bool waits = q_done < id;
    pthread_mutex_unlock(&q_lock);
    extern void vk_tl(const char *what, uint64_t a, uint64_t b);  // (LARECOMP_FRAME_TIMELINE: who waits, from where)
    if (waits) {
        Dl_info di = {0};
        void *ra = __builtin_return_address(0);
        dladdr(ra, &di);  // (the caller as an offset in libmain.so, for llvm-symbolizer)
        vk_tl("host: drain wait (caller offset, guest thread)", (uint64_t)((uintptr_t)ra - (uintptr_t)di.dli_fbase),
              kernel_current_thread() ? kernel_current_thread()->id : 0);
        kernel_blocking_begin();
    }
    WdMark wm = vk_wd_enter(WD_G_DRAIN, id);  // (freeze watchdog)
    pthread_mutex_lock(&q_lock);
    while (q_done < id) pthread_cond_wait(&q_less, &q_lock);
    pthread_mutex_unlock(&q_lock);
    vk_wd_leave(wm);
    if (waits) kernel_blocking_end();
    // and the replay thread done with the draws' packets (replay.h): what runs next here may destroy what they bind
    extern void vk_rp_drain_at(void *ra);
    vk_rp_drain_at(__builtin_return_address(0));
    if (waits) vk_tl("host: drain wait end", id, 0);
}

// The fences a command list signals (CMD_FENCE_SYNC, in it or in the lists it calls) get the list's request: a wait
// on one first waits for the render thread to have translated it (its GPU submission is only known then).
static void mark_fences(uint64_t p, uint64_t id, int depth) {
    for (int guard = 0; guard < 10000000; guard++) {
        const CmdRec *r = (const CmdRec *)(uintptr_t)p;
        if (r->op == CMD_END) return;
        if (r->op == CMD_JUMP) { p = r->x[0]; continue; }
        if (r->op == CMD_CALL && depth < 8) {
            const uint64_t *h = (const uint64_t *)r->extra;
            for (uint64_t i = 0; i < r->x[0]; i++) mark_fences(h[i], id, depth + 1);
        } else if (r->op == CMD_FENCE_SYNC && r->x[1]) {
            NvnSync *s = HOST(NvnSync, r->x[1]);
            if (!s) { s = calloc(1, sizeof *s); SET_HOST(r->x[1], s); }
            s->signaled = 1;
            s->lseq = id;
        }
        if (!r->size) return;
        p += r->size;
    }
}

// A copy of a submitted list, the lists it calls inlined: NVN reads the lists (in control memory) when they are
// submitted, so a game may record over them right after (BOTW does), while the render thread runs them later.
// The list's fences are noted on the way (one walk instead of a second one, mark_fences, on the game's submitting
// thread: ~0.15 ms a frame of TOTK's).
// (deep: a call deeper than 8 was copied as a record, its lists' fences not noted - the copy is walked for them, as
// mark_fences does; from BOTWRecomp b6c0499)
typedef struct { uint8_t *b; size_t n, cap; uint64_t *f; size_t nf, capf; bool deep, hist; } Snap;

// LARECOMP_CMD_HIST=1 (G06, docs/TODO-GERAL-CLAUDE.md): the records copied per opcode - how many, their bytes, the
// bytes past the fixed header (copied data) and the largest - logged every 3000 lists with the frames in between.
// Atomic counters: several of the game's threads submit lists. Off: one test per list.
static _Atomic uint64_t hist_n[CMD_COUNT + 1], hist_bytes[CMD_COUNT + 1], hist_extra[CMD_COUNT + 1];
static _Atomic uint32_t hist_max[CMD_COUNT + 1];
static void hist_note(uint32_t op, uint32_t size) {
    uint32_t k = op < CMD_COUNT ? op : CMD_COUNT;
    atomic_fetch_add_explicit(&hist_n[k], 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&hist_bytes[k], size, memory_order_relaxed);
    atomic_fetch_add_explicit(&hist_extra[k], size > sizeof(CmdRec) ? size - sizeof(CmdRec) : 0, memory_order_relaxed);
    uint32_t m = atomic_load_explicit(&hist_max[k], memory_order_relaxed);
    while (size > m && !atomic_compare_exchange_weak_explicit(&hist_max[k], &m, size, memory_order_relaxed, memory_order_relaxed)) {}
}
static void hist_report(uint64_t lists) {
    static const char *names[CMD_COUNT + 1] = {"END", "JUMP", "CALL", "BIND_PROGRAM", "BIND_BLEND", "BIND_CHANNEL_MASK", "BIND_COLOR", "BIND_DEPTH_STENCIL", "BIND_MULTISAMPLE", "BIND_POLYGON", "BIND_VERTEX_ATTRIB", "BIND_VERTEX_STREAM", "BIND_VERTEX_BUFFERS", "BIND_UNIFORM_BUFFERS", "BIND_STORAGE_BUFFERS", "BIND_TEXTURES", "BIND_IMAGES", "SET_TEXTURE_POOL", "SET_SAMPLER_POOL", "SET_RENDER_TARGETS", "SET_VIEWPORTS", "SET_SCISSORS", "SET_DEPTH_RANGES", "SET_BLEND_COLOR", "SET_STENCIL", "SET_PRIMITIVE_RESTART", "SET_ALPHA_REF", "SET_DEPTH_BOUNDS", "SET_POLYGON_OFFSET", "SET_LINE_WIDTH", "SET_POINT_SIZE", "SET_SAMPLE_MASK", "SET_RENDER_ENABLE", "CLEAR_COLOR", "CLEAR_DEPTH_STENCIL", "CLEAR_TEXTURE", "CLEAR_BUFFER", "DRAW_ARRAYS", "DRAW_ELEMENTS", "DRAW_ARRAYS_INDIRECT", "DRAW_ELEMENTS_INDIRECT", "DISPATCH", "DISPATCH_INDIRECT", "COPY_BUFFER_TO_BUFFER", "COPY_BUFFER_TO_TEXTURE", "COPY_TEXTURE_TO_BUFFER", "COPY_TEXTURE_TO_TEXTURE", "DOWNSAMPLE", "UPDATE_UNIFORM_BUFFER", "FENCE_SYNC", "WAIT_SYNC", "BARRIER", "SIGNAL_EVENT", "WAIT_EVENT", "REPORT_COUNTER", "DISCARD_COLOR", "DISCARD_DEPTH_STENCIL", "SET_COPY_STRIDES", "DRAW_TEXTURE", "RESOLVE_DEPTH", "SET_DEPTH_CLAMP", "BIND_TEXTURES_DEFERRED", "SET_RENDER_ENABLE_COND", "?"};
    extern uint64_t renderer_present_count(void);
    static uint64_t last_frame;
    uint64_t frame = renderer_present_count(), frames = frame - last_frame;
    last_frame = frame;
    uint64_t n[CMD_COUNT + 1], b[CMD_COUNT + 1], x[CMD_COUNT + 1], tn = 0, tb = 0, tx = 0;
    uint32_t mx[CMD_COUNT + 1];
    for (int i = 0; i <= CMD_COUNT; i++) {
        n[i] = atomic_exchange_explicit(&hist_n[i], 0, memory_order_relaxed);
        b[i] = atomic_exchange_explicit(&hist_bytes[i], 0, memory_order_relaxed);
        x[i] = atomic_exchange_explicit(&hist_extra[i], 0, memory_order_relaxed);
        mx[i] = atomic_exchange_explicit(&hist_max[i], 0, memory_order_relaxed);
        tn += n[i], tb += b[i], tx += x[i];
    }
    if (!frames) frames = 1;
    LOG("[cmdhist] %llu lists, %llu frames: %llu records %.1f KB a frame (%.1f KB of it copied data, header %u bytes)\n",
        (unsigned long long)lists, (unsigned long long)frames, (unsigned long long)(tn / frames), tb / 1024.0 / frames,
        tx / 1024.0 / frames, (unsigned)sizeof(CmdRec));
    for (int shown = 0; shown < 16; shown++) {  // (the largest by bytes first)
        int best = -1;
        for (int i = 0; i <= CMD_COUNT; i++)
            if (b[i] && (best < 0 || b[i] > b[best])) best = i;
        if (best < 0) break;
        LOG("[cmdhist]   %-24s %7llu a frame, %7.1f KB a frame (data %6.1f KB), largest %u bytes\n", names[best],
            (unsigned long long)(n[best] / frames), b[best] / 1024.0 / frames, x[best] / 1024.0 / frames, mx[best]);
        b[best] = 0;
    }
}

// The copies' buffers come from a small pool, the render thread giving each back once its list has run: a fresh buffer
// per list - TOTK's are megabytes - grew by doubling reallocs and was shrunk by another, each copying the list so
// far, and freed by munmap; a simpleperf of Lookout Landing had the submitting thread spend 2/3 of its time in those
// copies (2026-11-28). A buffer starts at the last list's size. LARECOMP_AB=<n>:snappool, side 0: a buffer per list.
#define SNAP_HDR 16  // (the buffer's capacity, before its data)
static pthread_mutex_t snap_pool_lock = PTHREAD_MUTEX_INITIALIZER;
static uint8_t *snap_pool[8];
static int snap_npool;
static size_t snap_hint = 0x10000;
static size_t snap_cap(const uint8_t *b) { return *(const size_t *)(b - SNAP_HDR); }
static bool snap_pool_on(void) { extern int vk_ab(const char *what); return vk_ab("snappool") != 0; }
static uint8_t *snap_buf_grow(uint8_t *b, size_t want) {
    uint8_t *h = realloc(b ? b - SNAP_HDR : NULL, SNAP_HDR + want);
    if (!h) FATAL("vk: out of memory for a command list copy\n");
    *(size_t *)h = want;
    return h + SNAP_HDR;
}
static uint8_t *snap_buf_get(size_t want) {
    uint8_t *b = NULL;
    if (snap_pool_on()) {
        pthread_mutex_lock(&snap_pool_lock);
        for (int i = 0; i < snap_npool; i++)
            if (snap_cap(snap_pool[i]) >= want) { b = snap_pool[i]; snap_pool[i] = snap_pool[--snap_npool]; break; }
        pthread_mutex_unlock(&snap_pool_lock);
    }
    return b ? b : snap_buf_grow(NULL, want);
}
static void snap_buf_put(uint8_t *b) {  // (the render thread, a list run)
    if (!b) return;
    if (snap_pool_on()) {
        pthread_mutex_lock(&snap_pool_lock);
        if (snap_npool < 8) { snap_pool[snap_npool++] = b; b = NULL; }
        pthread_mutex_unlock(&snap_pool_lock);
    }
    if (b) free(b - SNAP_HDR);
}

// The submitting thread owns the last stable CPU version of TOTK's per-object transform.
static const void *model_block_at_submit(const CmdRec *r) {
    if (r->op != CMD_BIND_UNIFORM_BUFFERS || r->x[0] != 0 || r->x[1] > NVN_MODEL_SLOT ||
        r->x[2] <= NVN_MODEL_SLOT - r->x[1]) return NULL;
    if (r->x[2] > 18 - r->x[1] || r->size != sizeof *r + r->x[2] * 16 || g_game_version != 143)
        return NULL;
    static _Thread_local int enabled = -1;
    if (enabled < 0) enabled = (getenv("LARECOMP_MODEL_SNAPSHOT") && atoi(getenv("LARECOMP_MODEL_SNAPSHOT")) != 0);
    if (!enabled) return NULL;
    uint64_t range[2];
    memcpy(range, r->extra + (NVN_MODEL_SLOT - r->x[1]) * sizeof range, sizeof range);
    if (range[1] != NVN_MODEL_BLOCK_BYTES || range[0] < HEAP_BASE ||
        (range[0] & (NVN_MODEL_BLOCK_BYTES - 1)) || range[0] - HEAP_BASE > UINT32_MAX) return NULL;
    uint64_t heap = kernel_heap_size();
    if (range[0] - HEAP_BASE + NVN_MODEL_BLOCK_BYTES > heap) return NULL;
    // A whole page in one registered CPU-visible pool covers every aligned model block on that page.
    uint64_t page = range[0] & ~4095ull;
    static _Thread_local struct { uint64_t page; uint32_t gen, flags; } pools[64];
    unsigned slot = (unsigned)(page >> 12) & 63;
    uint32_t gen = nvn_pool_table_generation();
    if (pools[slot].page != page || pools[slot].gen != gen) {
        pools[slot].flags = nvn_pool_flags_at_gen(page, 4096, &gen);
        pools[slot].gen = gen;
        pools[slot].page = page;
    }
    unsigned access = pools[slot].flags & NVN_POOL_FLAG_CPU_MASK;
    if (access != NVN_POOL_FLAG_CPU_CACHED && access != NVN_POOL_FLAG_CPU_UNCACHED) return NULL;
    return (const void *)(uintptr_t)range[0];
}
static void snap_add(Snap *s, uint64_t p, int depth) {
    for (int guard = 0; guard < 10000000; guard++) {
        const CmdRec *r = (const CmdRec *)(uintptr_t)p;
        if (r->op == CMD_END) return;
        if (r->op == CMD_JUMP) { p = r->x[0]; continue; }
        if (!r->size) return;
        if (r->op == CMD_CALL && depth < 8) {
            const uint64_t *h = (const uint64_t *)r->extra;
            for (uint64_t i = 0; i < r->x[0]; i++) snap_add(s, h[i], depth + 1);
        } else {
            if (r->op == CMD_CALL) s->deep = true;
            if (r->op == CMD_FENCE_SYNC && r->x[1]) {
                if (s->nf == s->capf) {
                    s->capf = s->capf ? s->capf * 2 : 16;
                    s->f = realloc(s->f, s->capf * sizeof *s->f);
                    if (!s->f) FATAL("vk: out of memory for a command list copy\n");
                }
                s->f[s->nf++] = r->x[1];
            }
            const void *model = model_block_at_submit(r);
            size_t size = r->size + (model ? NVN_MODEL_BLOCK_BYTES : 0);
            if (s->n + size > s->cap) {
                s->cap = (s->n + size) * 2 > 0x10000 ? (s->n + size) * 2 : 0x10000;
                s->b = snap_buf_grow(s->b, s->cap);
            }
            memcpy(s->b + s->n, r, r->size);
            if (model) {
                memcpy(s->b + s->n + r->size, model, NVN_MODEL_BLOCK_BYTES);
                ((CmdRec *)(s->b + s->n))->size = (uint32_t)size;
            }
            s->n += size;
            if (s->hist) hist_note(r->op, r->size);
        }
        p += r->size;
    }
}
static uint8_t *snap_list(uint64_t handle, Snap *fences) {
    static int hist = -1;
    if (hist < 0) hist = getenv("LARECOMP_CMD_HIST") && atoi(getenv("LARECOMP_CMD_HIST")) != 0;
    Snap s = {0};
    s.hist = hist;
    bool pool = snap_pool_on();
    s.b = snap_buf_get(pool ? snap_hint : 0x10000);
    s.cap = snap_cap(s.b);
    snap_add(&s, handle, 0);
    fences->f = s.f, fences->nf = s.nf, fences->deep = s.deep;
    if (s.n + sizeof(CmdRec) > s.cap) s.b = snap_buf_grow(s.b, s.cap = s.n + sizeof(CmdRec));
    if (pool) snap_hint = (s.n + sizeof(CmdRec)) + (s.n + sizeof(CmdRec)) / 4;  // (the next list: about this one's size)
    memset(s.b + s.n, 0, sizeof(CmdRec));  // CMD_END
    ((CmdRec *)(s.b + s.n))->size = sizeof(CmdRec);
    return s.b;
}

void vk_async_execute(uint64_t handle) {
    Snap fences = {0};
    static int no_copy = -1;  // (LARECOMP_NO_LIST_COPY, read once: this runs for every list)
    if (no_copy < 0) no_copy = getenv("LARECOMP_NO_LIST_COPY") != NULL;
    uint64_t snap_t0 = plat_now_ns();
    uint8_t *copy = no_copy ? NULL : snap_list(handle, &fences);
    {   // (the copies' time on this thread, per LARECOMP_AB side, logged every 300 lists)
        extern int vk_ab(const char *what);
        static uint64_t ns[3], nl[3], total;
        int side = vk_ab(NULL) + 1;
        ns[side] += plat_now_ns() - snap_t0, nl[side]++;
        if (!(++total % 300)) {
            LOG("[vk] list copies: off %llu lists %.1f ms | ab0 %llu lists %.1f ms | ab1 %llu lists %.1f ms\n",
                (unsigned long long)nl[0], ns[0] / 1e6, (unsigned long long)nl[1], ns[1] / 1e6, (unsigned long long)nl[2], ns[2] / 1e6);
            memset(ns, 0, sizeof ns), memset(nl, 0, sizeof nl);
        }
    }
    if (copy) handle = (uint64_t)(uintptr_t)copy;
    {
        static int hist = -1;
        static _Atomic uint64_t lists;
        if (hist < 0) hist = getenv("LARECOMP_CMD_HIST") && atoi(getenv("LARECOMP_CMD_HIST")) != 0;
        if (hist && copy) {
            uint64_t k = atomic_fetch_add_explicit(&lists, 1, memory_order_relaxed) + 1;
            if (!(k % 3000)) hist_report(3000);
        }
    }
    pthread_mutex_lock(&p_lock);
    push_texregs();
    pthread_mutex_lock(&q_lock);
    uint64_t next = q_tail + 1;  // (the id the push gets: the list's fences carry it before the render thread sees them)
    pthread_mutex_unlock(&q_lock);
    if (!copy || fences.deep) mark_fences(handle, next, 0);  // (deep: the copy holds a call as a record, walk it)
    for (size_t i = 0; i < fences.nf; i++) {  // (as mark_fences)
        NvnSync *sy = HOST(NvnSync, fences.f[i]);
        if (!sy) { sy = calloc(1, sizeof *sy); SET_HOST(fences.f[i], sy); }
        sy->signaled = 1;
        sy->lseq = next;
    }
    free(fences.f);
    push(REQ_EXEC, handle, copy);  // (the render thread frees the copy once run)
    pthread_mutex_unlock(&p_lock);
}

void vk_async_present(NvnTexture *t) {
    pthread_mutex_lock(&p_lock);
    push_texregs();
    push(REQ_PRESENT, 0, t);
    pthread_mutex_unlock(&p_lock);
}

uint64_t vk_async_fence(uint64_t guest_sync) {
    pthread_mutex_lock(&p_lock);
    push_texregs();
    uint64_t id = push(REQ_FENCE, guest_sync, NULL);
    pthread_mutex_unlock(&p_lock);
    return id;
}
#else
typedef int vk_async_unused;  // (Android only)
#endif
