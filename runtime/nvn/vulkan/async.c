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
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../nvn.h"
#include "../nvn_pool_table.h"
#include "../../platform.h"
#include "../../rt.h"
#include "../../settings.h"
#include "../../kernel.h"
#include "vk_fpenv.h"
#include "watchdog.h"

#define NVN_MODEL_DEDUP_TAG 0x4D4F44454C444544ull
static void snap_buf_put(uint8_t *b);

enum { REQ_EXEC, REQ_PRESENT, REQ_FENCE, REQ_TEXREG, REQ_POOL_FINALIZE, REQ_CALL };
typedef struct { uint64_t addr, size; } PoolFinalizeArgs;
typedef struct { void (*fn)(void *); void *arg; } CallArgs;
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
static int on;
static pthread_once_t async_init_once = PTHREAD_ONCE_INIT;

// The game's thread may run this many frames ahead of the render thread (the translation of one frame overlaps the
// game's work on the next; more only adds latency). LARECOMP_VK_ASYNC_AHEAD=n.
static int ahead = 1;

// The render thread's work for its last frame (requests run between two presents, ns): the frame pacer's other half
static uint64_t frame_work, last_frame_work, frame_cpu, last_frame_cpu, frame_active_cpu;
static uint64_t total_active_cpu;
static uint64_t g_hitch_epoch;  // bumped on >100ms hitch so an in-flight render request doesn't bias the next normal frame
void vk_async_note_hitch(void) { __atomic_fetch_add(&g_hitch_epoch, 1, __ATOMIC_RELEASE); }
uint64_t vk_async_frame_work_ns(void) { return __atomic_load_n(&last_frame_work, __ATOMIC_RELAXED); }
uint64_t vk_async_frame_cpu_ns(void) { return __atomic_load_n(&last_frame_cpu, __ATOMIC_RELAXED); }
// Monotonic cumulative render-thread active CPU ns (read via delta in exec.c so lagging frames never double-count/drop).
uint64_t vk_async_active_cpu_total_ns(void) { return __atomic_load_n(&total_active_cpu, __ATOMIC_RELAXED); }

void kernel_blocking_begin(void);        // kernel.c: core 0 to the game's other threads while a guest thread waits here
void kernel_blocking_end(void);
void vk_execute_now(uint64_t handle);    // exec.c: translate and submit a command list
void vk_present_now(NvnTexture *t);      // device.c: the window's half of backend_present
void vk_pool_finalize_now(uint64_t addr, uint64_t size);  // exec.c: serialized physical-pool finalization
void nvn_sync_set_seq(uint64_t guest, uint64_t seq);
uint64_t renderer_fence_seq(void);

static void *render_main(void *arg);

// Eager, once-only async initialization: creates the render thread once inside pthread_once so `on` and
// `started` are immutable thereafter. Eliminates all post-entry async->sync fallbacks, texreg drift,
// mixed plain/atomic `started` reads, and double-present races.
static int async_ready;
static void init_async_once(void) {
    const char *e = getenv("LARECOMP_VK_ASYNC");  // (on by default: =0 turns it off)
    bool want = !e || atoi(e) != 0;
    const char *a = getenv("LARECOMP_VK_ASYNC_AHEAD");
    if (a && atoi(a) > 0) ahead = atoi(a);
    if (!want) {
        on = 0;
        started = false;
        __atomic_store_n(&async_ready, 1, __ATOMIC_RELEASE);
        return;
    }
    if (pthread_create(&render_thread, NULL, render_main, NULL) != 0) {
        LOG("[vk] async: pthread_create failed, falling back to synchronous execution\n");
        on = 0;
        started = false;
        __atomic_store_n(&async_ready, 1, __ATOMIC_RELEASE);
        return;
    }
    started = true;
    on = 1;
    __atomic_store_n(&async_ready, 1, __ATOMIC_RELEASE);
    LOG("[vk] async: command lists translated on a render thread (%d frame%s ahead)\n", ahead, ahead > 1 ? "s" : "");
}

bool vk_async_on(void) {
    if (__builtin_expect(__atomic_load_n(&async_ready, __ATOMIC_ACQUIRE), 1)) return on != 0;
    pthread_once(&async_init_once, init_async_once);
    return on != 0;
}

bool vk_async_is_render_thread(void) {
    return vk_async_on() && pthread_equal(pthread_self(), render_thread);
}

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
        while (q_head == q_tail) {
            extern uint64_t vk_present_deferred_due_ns(void);
            uint64_t due = vk_present_deferred_due_ns();
            if (due) {
                uint64_t now = plat_now_ns();
                if (now >= due) {
                    pthread_mutex_unlock(&q_lock);
                    extern void vk_present_deferred_poll(void);
                    vk_present_deferred_poll();
                    pthread_mutex_lock(&q_lock);
                    continue;
                }
                struct timespec ts;
                clock_gettime(CLOCK_REALTIME, &ts);
                uint64_t rem = due - now;
                uint64_t nsec = (uint64_t)ts.tv_nsec + rem;
                ts.tv_sec += (time_t)(nsec / 1000000000ull);
                ts.tv_nsec = (long)(nsec % 1000000000ull);
                pthread_cond_timedwait(&q_more, &q_lock, &ts);
            } else {
                pthread_cond_wait(&q_more, &q_lock);
            }
        }
        Req r = q[q_head % QN];
        pthread_mutex_unlock(&q_lock);
        vk_wd_set(r.type == REQ_EXEC ? WD_R_TRANSLATE : r.type == REQ_PRESENT ? WD_R_PRESENT_REQ : r.type == REQ_FENCE ? WD_R_FENCE_REQ
                  : WD_R_CALL_REQ, r.id);  // (REQ_TEXREG: the texture batch, shown as a call)
        uint64_t t0 = plat_now_ns(), cpu0 = render_cpu_ns();
        uint64_t he0 = __atomic_load_n(&g_hitch_epoch, __ATOMIC_ACQUIRE);
        extern void vk_tl(const char *what, uint64_t a, uint64_t b);  // (exec.c: LARECOMP_FRAME_TIMELINE)
        extern void nvn_texreg_apply(void *batch);  // (objects.c)
        if (r.type == REQ_TEXREG) nvn_texreg_apply(r.p);
        else if (r.type == REQ_POOL_FINALIZE) {
            extern void vk_rp_drain_at(void *ra);
            vk_rp_drain_at(__builtin_return_address(0));
            const PoolFinalizeArgs *fa = (const PoolFinalizeArgs *)r.p;
            vk_pool_finalize_now(fa->addr, fa->size);
        } else if (r.type == REQ_CALL) {
            extern void vk_rp_drain_at(void *ra);
            vk_rp_drain_at(__builtin_return_address(0));
            const CallArgs *ca = (const CallArgs *)r.p;
            ca->fn(ca->arg);
        } else {
            vk_tl(r.type == REQ_EXEC ? "render: list start" : r.type == REQ_PRESENT ? "render: present start" : "render: fence", r.id, 0);
            if (r.type == REQ_EXEC) { vk_execute_now(r.a); snap_buf_put(r.p); }  // (r.p: the list copy, vk_async_execute)
            else if (r.type == REQ_PRESENT) {
                extern uint64_t g_frame_grid_ns;  // (device.c: VK_GOOGLE_display_timing)
                g_frame_grid_ns = r.a;
                vk_present_now((NvnTexture *)r.p);
            }
            if (r.type != REQ_FENCE) vk_tl(r.type == REQ_EXEC ? "render: list end" : "render: present end", r.id, 0);
            else if (r.type == REQ_FENCE) nvn_sync_set_seq(r.a, renderer_fence_seq());
        }
        uint64_t elapsed = plat_now_ns() - t0;
        uint64_t active_cpu = render_cpu_ns() - cpu0;
        frame_active_cpu += active_cpu;
        if (__atomic_load_n(&g_hitch_epoch, __ATOMIC_ACQUIRE) == he0)
            __atomic_fetch_add(&total_active_cpu, active_cpu, __ATOMIC_RELAXED);
        frame_cpu += cpu_timing ? active_cpu : elapsed;
        frame_work += elapsed;
        if (r.type == REQ_PRESENT) {
            __atomic_store_n(&last_frame_work, frame_work, __ATOMIC_RELAXED);
            extern void plat_render_work(uint64_t work_ns, uint64_t target_ns);
            extern bool rt_in_cutscene(void);
            extern int g_present_interval;
            extern bool vk_fg_wants_headroom(void);
            int fm = __atomic_load_n(&g_settings.fps_mode, __ATOMIC_RELAXED);
            bool game_30 = rt_in_cutscene() || __atomic_load_n(&g_present_interval, __ATOMIC_RELAXED) >= 2;
            bool fg_hr = vk_fg_wants_headroom() && !rt_in_cutscene();
            uint64_t rtarget = fg_hr ? 23000000ull :
                               fm == 1 ? 26500000ull :
                               game_30 ? 31000000ull : fm == 3 ? 50000000ull : 16666667ull;
            __atomic_store_n(&last_frame_cpu, frame_cpu, __ATOMIC_RELAXED);
            plat_render_work(frame_cpu, rtarget);  // (ADPF: clocks for the active pace on this thread too)
            extern void plat_render_follow_clock(void);
            plat_render_follow_clock();  // (on the cores clocked higher now: platform/android.c)
            frame_work = frame_cpu = frame_active_cpu = 0;
        }
        pthread_mutex_lock(&q_lock);
        q_head++;
        q_done = r.id;
        if (r.type == REQ_PRESENT) q_presents--;
        pthread_cond_broadcast(&q_less);
    }
    return NULL;
}

// Acquires p_lock ONLY when the queue has >=2 free slots (1 for an optional REQ_TEXREG plus 1 for the
// caller's request) and present lead allows `type`. Never holds p_lock across kernel_blocking_begin()/end(),
// eliminating AB-BA deadlock between p_lock and emulated core 0 when the ring is full.
static bool lock_producer_with_space(int type) {
    if (!vk_async_on()) return false;
    for (;;) {
        pthread_mutex_lock(&p_lock);
        pthread_mutex_lock(&q_lock);
        bool full = (q_tail - q_head + 2 >= QN) || (type == REQ_PRESENT && q_presents >= ahead);
        if (!full) {
            pthread_mutex_unlock(&q_lock);
            return true;  // returns with p_lock held and >=2 free slots guaranteed
        }
        uint64_t depth = q_tail - q_head;
        pthread_mutex_unlock(&q_lock);
        pthread_mutex_unlock(&p_lock);
        WdMark wm = vk_wd_enter(WD_G_QUEUE_FULL, depth);  // (freeze watchdog)
        kernel_blocking_begin();
        pthread_mutex_lock(&q_lock);
        while ((q_tail - q_head + 2 >= QN) || (type == REQ_PRESENT && q_presents >= ahead))
            pthread_cond_wait(&q_less, &q_lock);
        pthread_mutex_unlock(&q_lock);
        kernel_blocking_end();
        vk_wd_leave(wm);
    }
}

// Caller MUST hold p_lock obtained via lock_producer_with_space() so >=1 slot is guaranteed without blocking.
static uint64_t push_reserved(int type, uint64_t a, void *p) {
    pthread_mutex_lock(&q_lock);
    uint64_t id = ++q_tail;  // (ids 1, 2, ...: the request at index id - 1)
    {
        extern void vk_tl(const char *what, uint64_t a, uint64_t b);
        if (type != REQ_TEXREG && type != REQ_POOL_FINALIZE)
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
// the game waiting for the whole queue to drain at each one (p_lock held, reserved via lock_producer_with_space).
static void push_texregs(void) {
    extern void *nvn_texreg_take(void);
    void *b = nvn_texreg_take();
    if (b) push_reserved(REQ_TEXREG, 0, b);
}

// Until the render thread has finished request `id` (0: nothing to wait for).
// Both waits hand core 0 to the game's other threads while they wait (kernel_blocking_begin, as push's queue-full wait
// does), only when there is something to wait for: a core-0 thread whose sleep ended waited behind the render thread's
// whole backlog (from BOTWRecomp 1a6b7f5, #497: a 100 ms sleep 10 s long).
void vk_async_wait_id(uint64_t id) {
    if (!id || !vk_async_on() || vk_async_is_render_thread()) return;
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

// Runs `fn(arg)` with exclusive ownership of the Vulkan renderer:
//   - Async mode (off render thread): executes in-order on the render thread via REQ_CALL (after draining replay).
//   - Async mode (already on render thread): executes directly.
//   - Sync mode: executes under recursive vk_sync_lock().
void vk_run_serialized(void (*fn)(void *), void *arg) {
    if (!fn) return;
    if (!vk_async_on()) {
        extern void vk_sync_lock(void);
        extern void vk_sync_unlock(void);
        vk_sync_lock();
        fn(arg);
        vk_sync_unlock();
        return;
    }
    if (vk_async_is_render_thread()) {
        fn(arg);
        return;
    }
    lock_producer_with_space(REQ_CALL);
    CallArgs ca = {fn, arg};
    push_texregs();
    uint64_t id = push_reserved(REQ_CALL, 0, &ca);
    pthread_mutex_unlock(&p_lock);
    vk_async_wait_id(id);
}

// Serializes physical-pool finalization through the render queue so no concurrent guest submission or
// simultaneous pool finalization can race on render-thread-owned vertex-cache / pending / deferred-free state.
// Returns true if executed on the render thread; false if async is disabled or caller is already the render thread.
bool vk_async_pool_finalize(uint64_t addr, uint64_t size) {
    if (!vk_async_on() || vk_async_is_render_thread()) return false;
    if (!lock_producer_with_space(REQ_POOL_FINALIZE)) return false;
    PoolFinalizeArgs fa = {addr, size};
    push_texregs();
    uint64_t id = push_reserved(REQ_POOL_FINALIZE, 0, &fa);
    pthread_mutex_unlock(&p_lock);
    vk_async_wait_id(id);
    return true;
}

// Until every request queued so far has run (the render thread is idle after it).
void vk_async_drain(void) {
    if (!vk_async_on() || vk_async_is_render_thread()) return;
    if (!lock_producer_with_space(REQ_TEXREG)) return;
    push_texregs();
    pthread_mutex_lock(&q_lock);
    uint64_t id = q_tail;
    bool waits = q_done < id;
    pthread_mutex_unlock(&q_lock);
    pthread_mutex_unlock(&p_lock);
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
typedef struct { uint64_t base; uint32_t gen, flags; } SubmitPoolMemo;
typedef struct { uint64_t lo, hi; uint32_t gen, flags; } SubmitSpanMemo;
typedef struct {
    SubmitSpanMemo spans[8];
    SubmitPoolMemo pages[512];
    uint8_t span_rr;
} SubmitPoolCache;

typedef struct {
    uint8_t *b; size_t n, cap;
    uint64_t *f; size_t nf, capf;
    bool deep;
    bool has_last_model;
    uint64_t last_model_addr;
    uint8_t last_model_data[NVN_MODEL_BLOCK_BYTES];
    SubmitPoolCache *pc;
} Snap;

// Reuse idle list allocations after the render thread consumes their contents (upstream ffac1d3).
// Enabled by default (LARECOMP_LIST_COPY_POOL=0 to opt out); up to 8 buffers <= 2 MiB (<= 16 MiB total).
#define SNAP_HDR 16  // (the buffer's capacity, before its data)
static pthread_mutex_t snap_pool_lock = PTHREAD_MUTEX_INITIALIZER;
static uint8_t *snap_pool[8];
static int snap_npool;
static _Thread_local size_t snap_hint = 0x10000;
static _Thread_local SubmitPoolCache g_submit_pool_cache;
static size_t snap_cap(const uint8_t *b) { return *(const size_t *)(b - SNAP_HDR); }
static bool snap_pool_on(void) {
    static int enabled = -1;
    int v = __atomic_load_n(&enabled, __ATOMIC_RELAXED);
    if (__builtin_expect(v < 0, 0)) {
        v = env_flag("LARECOMP_LIST_COPY_POOL", true) ? 1 : 0;
        __atomic_store_n(&enabled, v, __ATOMIC_RELAXED);
    }
    return v != 0;
}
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
        int best = -1;
        size_t best_cap = SIZE_MAX;
        for (int i = 0; i < snap_npool; i++) {
            size_t c = snap_cap(snap_pool[i]);
            if (c >= want && c < best_cap) { best = i; best_cap = c; }
        }
        if (best >= 0) {
            b = snap_pool[best];
            snap_pool[best] = snap_pool[--snap_npool];
        }
        pthread_mutex_unlock(&snap_pool_lock);
    }
    return b ? b : snap_buf_grow(NULL, want);
}
static void snap_buf_put(uint8_t *b) {  // (the render thread, a list run)
    if (!b) return;
    if (snap_pool_on()) {
        pthread_mutex_lock(&snap_pool_lock);
        if (snap_npool < 8 && snap_cap(b) <= 2u * 1024u * 1024u) { snap_pool[snap_npool++] = b; b = NULL; }
        pthread_mutex_unlock(&snap_pool_lock);
    }
    if (b) free(b - SNAP_HDR);
}
// The submitting thread owns the last stable CPU version of TOTK's per-object transform.
static const void *model_block_at_submit_pc(const CmdRec *r, SubmitPoolCache *pc) {
    if (r->op != CMD_BIND_UNIFORM_BUFFERS || r->x[0] != 0 || r->x[1] > NVN_MODEL_SLOT ||
        r->x[2] <= NVN_MODEL_SLOT - r->x[1]) return NULL;
    if (r->x[2] > 18 - r->x[1] || r->size != sizeof *r + r->x[2] * 16 || g_game_version != 143)
        return NULL;
    static int enabled = -1;
    int en = __atomic_load_n(&enabled, __ATOMIC_RELAXED);
    if (__builtin_expect(en < 0, 0)) {
        en = env_flag("LARECOMP_MODEL_SNAPSHOT", true) ? 1 : 0;
        __atomic_store_n(&enabled, en, __ATOMIC_RELAXED);
    }
    if (!en) return NULL;
    uint64_t range[2];
    memcpy(range, r->extra + (NVN_MODEL_SLOT - r->x[1]) * sizeof range, sizeof range);
    if (range[1] != NVN_MODEL_BLOCK_BYTES || range[0] < HEAP_BASE ||
        (range[0] & (NVN_MODEL_BLOCK_BYTES - 1)) || range[0] - HEAP_BASE > UINT32_MAX) return NULL;
    uint64_t heap = kernel_heap_size();
    if (range[0] - HEAP_BASE + NVN_MODEL_BLOCK_BYTES > heap) return NULL;
    // v98/v99: 8-slot MRU exact pool-span cache fetched once per snap_list() (zero per-draw Android TLS calls).
    uint64_t page = range[0] & ~4095ull;
    static int use_regions_a = -1;
    int use_regions = __atomic_load_n(&use_regions_a, __ATOMIC_RELAXED);
    if (__builtin_expect(use_regions < 0, 0)) {
        use_regions = env_flag("LARECOMP_MODEL_POOL_REGION", true) ? 1 : 0;
        __atomic_store_n(&use_regions_a, use_regions, __ATOMIC_RELAXED);
    }
    uint32_t gen = nvn_pool_table_generation();
    uint32_t flags = 0;
    if (use_regions) {
        bool hit = false;
        for (int i = 0; i < 8; i++) {
            if (pc->spans[i].gen == gen && page >= pc->spans[i].lo && page + 4096ull <= pc->spans[i].hi) {
                flags = pc->spans[i].flags;
                if (i > 0) {
                    SubmitSpanMemo tmp = pc->spans[i];
                    pc->spans[i] = pc->spans[0];
                    pc->spans[0] = tmp;
                }
                hit = true;
                break;
            }
        }
        if (!hit) {
            SubmitPoolMemo *pentry = &pc->pages[(page >> 12) & 511];
            if (pentry->base == page && pentry->gen == gen) {
                flags = pentry->flags;
            } else {
                uint64_t slo = 0, shi = 0;
                uint32_t sgen = gen;
                flags = nvn_pool_flags_at_span(page, 4096, &sgen, &slo, &shi);
                if (flags && shi > slo) {
                    uint8_t ev = (uint8_t)(1u + (pc->span_rr++ % 7u));
                    pc->spans[ev] = pc->spans[0];
                    pc->spans[0] = (SubmitSpanMemo){slo, shi, sgen, flags};
                } else {
                    *pentry = (SubmitPoolMemo){page, sgen, flags};
                }
            }
        }
    } else {
        SubmitPoolMemo *entry = &pc->pages[(page >> 12) & 511];
        if (entry->base != page || entry->gen != gen) {
            flags = nvn_pool_flags_at_gen(page, 4096, &gen);
            *entry = (SubmitPoolMemo){page, gen, flags};
        } else flags = entry->flags;
    }
    unsigned access = flags & NVN_POOL_FLAG_CPU_MASK;
    if (access != NVN_POOL_FLAG_CPU_CACHED && access != NVN_POOL_FLAG_CPU_UNCACHED) return NULL;
    return (const void *)(uintptr_t)range[0];
}
static const void *model_block_at_submit(const CmdRec *r) {
    return model_block_at_submit_pc(r, &g_submit_pool_cache);
}
static void snap_add(Snap *s, uint64_t p, int depth) {
    static int dedup_on_a = -1;
    int dedup_on = __atomic_load_n(&dedup_on_a, __ATOMIC_RELAXED);
    if (__builtin_expect(dedup_on < 0, 0)) {
        dedup_on = env_flag("LARECOMP_MODEL_SNAPSHOT_DEDUP", true) ? 1 : 0;
        __atomic_store_n(&dedup_on_a, dedup_on, __ATOMIC_RELAXED);
    }
    for (int guard = 0; guard < 10000000; guard++) {
        const CmdRec *r = (const CmdRec *)(uintptr_t)p;
        if (r->op == CMD_END) return;
        if (r->op == CMD_JUMP) { p = r->x[0]; continue; }
        if (!r->size) return;
        if (r->op == CMD_CALL && depth < 8) {
            const uint64_t *h = (const uint64_t *)r->extra;
            for (uint64_t i = 0; i < r->x[0]; i++) snap_add(s, h[i], depth + 1);
        } else {
            if (r->op == CMD_CALL) { s->deep = true; s->has_last_model = false; }
            if (r->op == CMD_FENCE_SYNC && r->x[1]) {
                if (s->nf == s->capf) {
                    s->capf = s->capf ? s->capf * 2 : 16;
                    s->f = realloc(s->f, s->capf * sizeof *s->f);
                    if (!s->f) FATAL("vk: out of memory for a command list copy\n");
                }
                s->f[s->nf++] = r->x[1];
            }
            if (s->has_last_model) {
                if (r->op == CMD_UPDATE_UNIFORM_BUFFER && r->x[3]) {
                    uint64_t dst = r->x[0] + r->x[2], sz = r->x[3];
                    if (dst < s->last_model_addr + NVN_MODEL_BLOCK_BYTES && s->last_model_addr < dst + sz)
                        s->has_last_model = false;
                } else if (r->op == CMD_COPY_BUFFER_TO_BUFFER && r->x[2]) {
                    uint64_t dst = r->x[1], sz = r->x[2];
                    if (dst < s->last_model_addr + NVN_MODEL_BLOCK_BYTES && s->last_model_addr < dst + sz)
                        s->has_last_model = false;
                } else if (r->op == CMD_DISPATCH || r->op == CMD_DISPATCH_INDIRECT ||
                           r->op == CMD_CLEAR_BUFFER || r->op == CMD_COPY_TEXTURE_TO_BUFFER) {
                    s->has_last_model = false;
                }
            }
            bool touches_model = (r->op == CMD_BIND_UNIFORM_BUFFERS && r->x[0] == 0 &&
                                  r->x[1] <= NVN_MODEL_SLOT && r->x[2] > NVN_MODEL_SLOT - r->x[1]);
            const void *model = touches_model ? model_block_at_submit_pc(r, s->pc) : NULL;
            bool dedup = false;
            if (model) {
                uint64_t model_addr = (uint64_t)(uintptr_t)model;
                if (dedup_on && s->has_last_model && s->last_model_addr == model_addr &&
                    memcmp(model, s->last_model_data, NVN_MODEL_BLOCK_BYTES) == 0) {
                    dedup = true;
                } else {
                    s->has_last_model = true;
                    s->last_model_addr = model_addr;
                    memcpy(s->last_model_data, model, NVN_MODEL_BLOCK_BYTES);
                }
            } else if (touches_model) {
                s->has_last_model = false;
            }
            bool attach_model = model && !dedup;
            size_t size = r->size + (attach_model ? NVN_MODEL_BLOCK_BYTES : 0);
            if (s->n + size > s->cap) {
                s->cap = (s->n + size) * 2 > 0x10000 ? (s->n + size) * 2 : 0x10000;
                s->b = snap_buf_grow(s->b, s->cap);
            }
            memcpy(s->b + s->n, r, r->size);
            CmdRec *copy_rec = (CmdRec *)(s->b + s->n);
            if (attach_model) {
                memcpy(s->b + s->n + r->size, model, NVN_MODEL_BLOCK_BYTES);
                copy_rec->size = (uint32_t)size;
                copy_rec->x[6] = 0;
            } else if (dedup) {
                copy_rec->x[6] = NVN_MODEL_DEDUP_TAG;
            } else if (touches_model) {
                copy_rec->x[6] = 0;
            }
            s->n += size;
        }
        p += r->size;
    }
}
static uint8_t *snap_list(uint64_t handle, Snap *fences) {
    Snap s = {0};
    s.pc = &g_submit_pool_cache;
    bool pooled = snap_pool_on();
    if (pooled) {
        s.b = snap_buf_get(snap_hint);
        s.cap = snap_cap(s.b);
    }
    snap_add(&s, handle, 0);
    fences->f = s.f, fences->nf = s.nf, fences->deep = s.deep;
    size_t used = s.n + sizeof(CmdRec);
    if (!pooled || used > s.cap) s.b = snap_buf_grow(s.b, used);
    if (pooled) {
        size_t next_hint = used + used / 4;
        if (next_hint < 0x10000) next_hint = 0x10000;
        if (next_hint > 2u * 1024u * 1024u) next_hint = 2u * 1024u * 1024u;
        snap_hint = next_hint;
    }
    memset(s.b + s.n, 0, sizeof(CmdRec));  // CMD_END
    ((CmdRec *)(s.b + s.n))->size = sizeof(CmdRec);
    return s.b;
}

void vk_async_execute(uint64_t handle) {
    Snap fences = {0};
    static int no_copy = -1;  // (LARECOMP_NO_LIST_COPY, read once: this runs for every list)
    if (no_copy < 0) no_copy = getenv("LARECOMP_NO_LIST_COPY") != NULL;
    uint8_t *copy = no_copy ? NULL : snap_list(handle, &fences);
    if (copy) handle = (uint64_t)(uintptr_t)copy;
    lock_producer_with_space(REQ_EXEC);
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
    push_reserved(REQ_EXEC, handle, copy);  // (the render thread frees the copy once run)
    pthread_mutex_unlock(&p_lock);
}

void vk_async_present(NvnTexture *t) {
    lock_producer_with_space(REQ_PRESENT);
    push_texregs();
    extern _Atomic uint64_t g_present_grid_ns;  // (nvn/objects.c: this present's slot on the frame cap's grid)
    push_reserved(REQ_PRESENT, g_present_grid_ns, t);
    pthread_mutex_unlock(&p_lock);
}

uint64_t vk_async_fence(uint64_t guest_sync) {
    lock_producer_with_space(REQ_FENCE);
    push_texregs();
    uint64_t id = push_reserved(REQ_FENCE, guest_sync, NULL);
    pthread_mutex_unlock(&p_lock);
    return id;
}
#else
typedef int vk_async_unused;  // (Android only)
#endif
