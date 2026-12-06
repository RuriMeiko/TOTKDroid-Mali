// A small Horizon kernel: handles, threads, synchronization, memory, and the SVC dispatcher.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "hle.h"
#include "kernel.h"

// ------------------------------------------------------------------ results
#undef R_OK
#define R_OK 0
#define R_TIMEOUT 0xEA01
#define R_CANCELLED 0xEC01
#define R_INVALID_HANDLE 0xE401
#define R_INVALID_STATE 0xFA01
#define R_INVALID_ADDRESS 0xCC01
#define R_NOT_FOUND 0xF201
#define R_INVALID_ENUM 0xF001
#define R_OUT_OF_RESOURCE 0xD001
#define R_INVALID_CORE 0xE801
#define R_INVALID_COMBINATION 0xF001

#define PSEUDO_THREAD 0xFFFF8000u
#define PSEUDO_PROCESS 0xFFFF8001u
#define WAITERS_BIT 0x40000000u

pthread_mutex_t g_klock = PTHREAD_MUTEX_INITIALIZER;
static __thread KThread *t_cur;

// ------------------------------------------------------------------ handle table
#define MAX_HANDLES 4096
static KObject *handles[MAX_HANDLES];

static uint32_t handle_alloc(KObject *o) {
    for (int i = 1; i < MAX_HANDLES; i++) {
        if (!handles[i]) {
            handles[i] = o;
            o->refs++;
            return 0x100 + i;
        }
    }
    FATAL("out of handles\n");
}

KObject *handle_get(uint32_t h) {
    if (h == PSEUDO_THREAD) return &t_cur->obj;
    if (h < 0x101 || h >= 0x100 + MAX_HANDLES) return NULL;
    return handles[h - 0x100];
}

uint32_t kernel_new_handle(KObject *o) {
    pthread_mutex_lock(&g_klock);
    uint32_t h = handle_alloc(o);
    pthread_mutex_unlock(&g_klock);
    return h;
}

static void handle_close(uint32_t h) {
    KObject *o = handle_get(h);
    if (!o || h == PSEUDO_THREAD) return;
    handles[h - 0x100] = NULL;
    o->refs--;
}

// Threads blocked in WaitSynchronization; object signals wake only these (caller holds g_klock).
static KThread *g_syncwaiters;

static void wake(KThread *t) {
    __atomic_add_fetch(&t->wake_gen, 1, __ATOMIC_RELEASE);
    pthread_cond_signal(&t->cond);
}

void kernel_signal(KObject *o) {
    // caller holds g_klock
    o->signaled = true;
    for (KThread *t = g_syncwaiters; t; t = t->snext) wake(t);
}

// ------------------------------------------------------------------ time

uint64_t rt_ticks(void) {
    // 19.2 MHz system tick (running the game's own code: the counter its rewritten reads see, native.c)
    if (native_on()) return native_ticks();
    uint64_t ns = plat_now_ns();
    static double scale = -1;
    if (scale < 0) scale = getenv("LARECOMP_TICK_SCALE") ? atof(getenv("LARECOMP_TICK_SCALE")) : 1.0;
    if (scale != 1.0) ns = (uint64_t)(ns * scale);
    return (uint64_t)((__uint128_t)ns * 192 / 10000);
}

// The kernel's timed waits (sleeps, timed waits on objects, condvars, arbiters) run on CLOCK_MONOTONIC: a deadline on the
// wall clock (CLOCK_REALTIME, the default of pthread_cond_timedwait) moves when Android sets the time, and a 100 ms sleep
// then lasted until the clock caught up (from BOTWRecomp 1a6b7f5; peanuts-native wait_cv_init, MIT). Every condition
// the kernel waits on with a deadline is made by kcond_init, so the clock it reads and the one it waits on agree.
#if defined(__linux__) || defined(__ANDROID__)
#define KCLOCK CLOCK_MONOTONIC
static void kcond_init(pthread_cond_t *c) {
    pthread_condattr_t a;
    pthread_condattr_init(&a);
    pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
    pthread_cond_init(c, &a);
    pthread_condattr_destroy(&a);
}
#else
#define KCLOCK CLOCK_REALTIME  // (macOS: no pthread_condattr_setclock)
static void kcond_init(pthread_cond_t *c) { pthread_cond_init(c, NULL); }
#endif

static void deadline(struct timespec *ts, int64_t timeout_ns) {
    clock_gettime(KCLOCK, ts);
    ts->tv_sec += timeout_ns / 1000000000;
    ts->tv_nsec += timeout_ns % 1000000000;
    if (ts->tv_nsec >= 1000000000) { ts->tv_sec++; ts->tv_nsec -= 1000000000; }
}

// Sleep on the current thread's condition. Returns false on timeout. Caller holds g_klock.
static pthread_cond_t g_nothread_cond;  // (kcond_init, once: nothread_cond_init)
static pthread_once_t g_nothread_once = PTHREAD_ONCE_INIT;
static void nothread_cond_init(void) { kcond_init(&g_nothread_cond); }
// Time this thread spent blocked in the kernel (waits, sleeps): idle, not work. Frame pacing (exec.c vk_pace_frame)
// takes the presenting thread's: a frame's busy time is its period minus this.
__thread uint64_t g_blocked_ns;

#ifdef __ANDROID__
#include "settings.h"
#endif

// A wait first spins a few microseconds (g_klock released, as the condition wait does) for a wake: the game's job
// workers hand work to each other hundreds of times a frame, and each wake through the futex waited for the host's
// scheduler (TOTK at 60 fps: the presenting thread waits 13-28 ms a frame on its workers, whose own work is ~8 ms a
// core). In-run A/B at Frame rate 60 in the user's cave save (2026-10-31): 20 us +1.1%, 150 us +3.6%, 400 us +4.3%.
// v99: On 30fps (including 2x FG) or warm/hot thermals, trim busy-spin (4 us cool, 0 us hot) to cut Cortex-X4 idle
// spin watts, and use ARM64 hardware cntvct_el0 instead of vDSO clock_gettime (4.63% of Thread-3 in simpleperf).
// LARECOMP_KSPIN_US=<us> (overrides adaptive spin; 0: none); LARECOMP_AB=<n>:kspin (1: the spin, 0: none).
#if defined(__aarch64__)
static inline uint64_t kwait_cntvct(void) {
    uint64_t v;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(v));
    return v;
}
static inline uint64_t kwait_cntfrq(void) {
    static uint64_t frq;
    if (__builtin_expect(!frq, 0)) __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frq));
    return frq;
}
#endif
static int kspin_ns(void) {
    static int env_set = -1, env_ns = 0;
#ifdef __ANDROID__
    enum { KSPIN_DEFAULT_US = 25 };
#else
    enum { KSPIN_DEFAULT_US = 0 };  // (measured on the phone only)
#endif
    if (__builtin_expect(env_set < 0, 0)) {
        const char *e = getenv("LARECOMP_KSPIN_US");
        if (e && *e) { env_set = 1; env_ns = atoi(e) * 1000; }
        else { env_set = 0; env_ns = KSPIN_DEFAULT_US * 1000; }
    }
    int ns = env_ns;
#ifdef __ANDROID__
    if (!env_set) {
        extern int framepace_thermal_level(void);
        int fm = __atomic_load_n(&g_settings.fps_mode, __ATOMIC_RELAXED);
        int tl = framepace_thermal_level();
        if (fm == 1) ns = tl >= 2 ? 0 : 4000;
        else if (tl >= 2) ns = 8000;
    }
    static int ab = -1;
    if (__builtin_expect(ab < 0, 0)) ab = getenv("LARECOMP_AB") != NULL;
    if (ab) {
        extern int vk_ab(const char *what);
        int v = vk_ab("kspin");
        if (v >= 0) return v == 1 ? ns : 0;
    }
#endif
    return ns;
}
static bool kwait(int64_t timeout_ns, const struct timespec *ts) {
    if (!t_cur) pthread_once(&g_nothread_once, nothread_cond_init);
    pthread_cond_t *cv = t_cur ? &t_cur->cond : &g_nothread_cond;
#if defined(__aarch64__)
    uint64_t frq = kwait_cntfrq();
    uint64_t c0 = kwait_cntvct();
#else
    uint64_t t0 = plat_now_ns();
#endif
    bool r = true;
    int spin = t_cur ? kspin_ns() : 0;
    if (spin && (timeout_ns < 0 || timeout_ns > spin)) {
        uint32_t gen = __atomic_load_n(&t_cur->wake_gen, __ATOMIC_ACQUIRE);
        pthread_mutex_unlock(&g_klock);
        bool woke = false;
#if defined(__aarch64__)
        uint64_t spin_ticks = frq ? (uint64_t)(((__uint128_t)(uint64_t)spin * frq) / 1000000000ull) : 0;
        while (!woke && kwait_cntvct() - c0 < spin_ticks)
            for (int i = 0; i < 64 && !woke; i++) {
                woke = __atomic_load_n(&t_cur->wake_gen, __ATOMIC_ACQUIRE) != gen;
                __asm__ volatile("yield");
            }
#else
        while (!woke && plat_now_ns() - t0 < (uint64_t)spin)
            for (int i = 0; i < 32 && !woke; i++) {
                woke = __atomic_load_n(&t_cur->wake_gen, __ATOMIC_ACQUIRE) != gen;
            }
#endif
        pthread_mutex_lock(&g_klock);
        if (woke || __atomic_load_n(&t_cur->wake_gen, __ATOMIC_ACQUIRE) != gen) {
#if defined(__aarch64__)
            uint64_t dc = kwait_cntvct() - c0;
            g_blocked_ns += frq ? (uint64_t)(((__uint128_t)dc * 1000000000ull) / frq) : 0;
#else
            g_blocked_ns += plat_now_ns() - t0;
#endif
            return true;
        }
    }
    if (timeout_ns < 0) pthread_cond_wait(cv, &g_klock);
    else r = pthread_cond_timedwait(cv, &g_klock, ts) == 0;
#if defined(__aarch64__)
    uint64_t dc = kwait_cntvct() - c0;
    g_blocked_ns += frq ? (uint64_t)(((__uint128_t)dc * 1000000000ull) / frq) : 0;
#else
    g_blocked_ns += plat_now_ns() - t0;
#endif
    return r;
}

// ------------------------------------------------------------------ memory map
typedef struct { uint64_t addr, size; uint32_t type, perm; } Region;
// Sorted by address, and growing as needed: TOTK's virtual address memory (MapPhysicalMemory, 128 KiB at a time) went
// past the 1024 a fixed table had. Its own lock, as the memory svcs run on any thread outside g_klock.
static Region *regions;
static int nregions, regions_cap;
static pthread_mutex_t g_rlock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_alias_map_lock = PTHREAD_MUTEX_INITIALIZER;
bool kernel_range_unmapped(uint64_t addr, uint64_t size) {
    if (!size || addr > UINT64_MAX - size) return false;
    bool free_range = true;
    pthread_mutex_lock(&g_rlock);
    for (int i = 0; i < nregions; i++)
        if (addr < regions[i].addr + regions[i].size && regions[i].addr < addr + size) { free_range = false; break; }
    pthread_mutex_unlock(&g_rlock);
    return free_range;
}
#define PHYSICAL 0x7  // MapPhysicalMemory's regions' type: merged with their neighbours, unmapped by range
static uint64_t heap_size;
#ifdef __ANDROID__
static uint64_t tls_next;  // (TLS_BASE moves with the window: kernel_init sets it)
#else
static uint64_t tls_next = TLS_BASE;
#endif
uint64_t kernel_heap_size(void) { return heap_size; }  // bytes from HEAP_BASE set by SetHeapSize
// Writable guest data regions (heap, mapped/physical memory, module .data): for debug/runtime memory scans.
int kernel_data_regions(uint64_t *addr, uint64_t *size, int max) {
    int n = 0;
    pthread_mutex_lock(&g_rlock);
    for (int i = 0; i < nregions && n < max; i++)
        if ((regions[i].perm & 2) && regions[i].type != 0xB && regions[i].type != 0xC) {
            addr[n] = regions[i].addr; size[n] = regions[i].size; n++;
        }
    pthread_mutex_unlock(&g_rlock);
    return n;
}

static void region_insert(int i, Region r) {  // (caller holds g_rlock)
    if (nregions == regions_cap) {
        regions_cap = regions_cap ? regions_cap * 2 : 1024;
        regions = realloc(regions, sizeof *regions * regions_cap);
        if (!regions) FATAL("out of memory for the memory map\n");
    }
    memmove(&regions[i + 1], &regions[i], (nregions - i) * sizeof *regions);
    regions[i] = r;
    nregions++;
}

// [addr, addr+size) inside the guest's window (or relocated unified GPU heap)
static bool guest_range_ok(uint64_t addr, uint64_t size) {
    return rt_in_guest(addr, size);
}

static void region_add(uint64_t addr, uint64_t size, uint32_t type, uint32_t perm) {
    plat_commit(addr, size);  // back it before the OS writes there (Windows: file reads into the heap)
    pthread_mutex_lock(&g_rlock);
    int i = nregions;
    while (i > 0 && regions[i - 1].addr > addr) i--;
    Region *p = i > 0 ? &regions[i - 1] : NULL, *n = i < nregions ? &regions[i] : NULL;
    if (type == PHYSICAL && p && p->type == type && p->perm == perm && p->addr + p->size == addr) {
        p->size += size;  // (VammManager maps an address region's pages one after another: one entry for them all)
        if (n && n->type == type && n->perm == perm && addr + size == n->addr) {
            p->size += n->size;
            memmove(n, n + 1, (nregions - i - 1) * sizeof *regions);
            nregions--;
        }
    } else if (type == PHYSICAL && n && n->type == type && n->perm == perm && addr + size == n->addr) {
        n->addr = addr;
        n->size += size;
    } else {
        region_insert(i, (Region){addr, size, type, perm});
    }
    pthread_mutex_unlock(&g_rlock);
}

static void region_remove(uint64_t addr) {
    pthread_mutex_lock(&g_rlock);
    for (int i = 0; i < nregions; i++) {
        if (regions[i].addr == addr) {
            memmove(&regions[i], &regions[i + 1], (nregions - i - 1) * sizeof(Region));
            nregions--;
            break;
        }
    }
    pthread_mutex_unlock(&g_rlock);
}

// [addr, addr+size) out of the PHYSICAL regions it overlaps: they shrink, or split around it (VammManager frees pages
// from the middle of what it mapped, and in pieces other than the ones it mapped them in)
static void region_remove_physical(uint64_t addr, uint64_t size) {
    uint64_t end = addr + size;
    pthread_mutex_lock(&g_rlock);
    for (int i = 0; i < nregions; i++) {
        Region *r = &regions[i];
        uint64_t r_end = r->addr + r->size;
        if (r->type != PHYSICAL || r_end <= addr || r->addr >= end) continue;
        if (r->addr < addr && r_end > end) {  // a hole in the middle
            r->size = addr - r->addr;
            region_insert(i + 1, (Region){end, r_end - end, PHYSICAL, regions[i].perm});
            break;
        }
        if (r->addr < addr) {
            r->size = addr - r->addr;
        } else if (r_end > end) {
            r->addr = end;
            r->size = r_end - end;
        } else {
            memmove(r, r + 1, (nregions - i - 1) * sizeof *regions);
            nregions--;
            i--;
        }
    }
    pthread_mutex_unlock(&g_rlock);
}

static void query_memory(uint64_t addr, uint64_t out) {
    uint64_t prev_end = 0;
    uint64_t info[5] = {0};  // addr, size, type|attr<<32, perm|ipc<<32, device|pad<<32
    bool found = false;
    pthread_mutex_lock(&g_rlock);
    for (int i = 0; i < nregions && !found; i++) {
        Region *r = &regions[i];
        if (addr >= r->addr && addr < r->addr + r->size) {
            info[0] = r->addr;
            info[1] = r->size;
            info[2] = r->type;
            info[3] = r->perm;
            found = true;
        } else if (addr < r->addr) {
            info[0] = prev_end;
            info[1] = r->addr - prev_end;
            found = true;
        } else {
            prev_end = r->addr + r->size;
        }
    }
    pthread_mutex_unlock(&g_rlock);
    if (!found) {
        info[0] = prev_end;
        info[1] = (1ull << 39) - prev_end;
    }
    if (!info[2]) {
        uint64_t g0 = info[0], g1 = g0 + info[1];
        if (addr < GUEST_HI && g1 > GUEST_HI) {
            info[1] = GUEST_HI - g0;
        } else if (addr >= GUEST_HI) {
            if (g0 < GUEST_HI) g0 = GUEST_HI;
#ifdef __ANDROID__
            if (g_heap_relocated && HEAP_BASE >= GUEST_HI && addr < HEAP_BASE && g1 > HEAP_BASE)
                g1 = HEAP_BASE;
            else if (g_heap_relocated && HEAP_BASE && addr >= HEAP_BASE + HEAP_MAX && g0 < HEAP_BASE + HEAP_MAX)
                g0 = HEAP_BASE + HEAP_MAX;
#endif
            info[0] = g0;
            info[1] = g1 > g0 ? g1 - g0 : 0;
            info[2] = 0x10;  // Inaccessible outside [GUEST_LO, GUEST_HI)
        }
    }
    memcpy((void *)out, info, 0x28);
}

// ------------------------------------------------------------------ threads
static uint64_t next_thread_id = 0x50;

// ------------------------------------------------------------------ in-place reboot
// Recompiled guest code can't be killed from outside, so a reboot (runtime/main.c) sets g_rt_unwind, wakes every
// waiting thread, and each guest thread longjmps back to thread_main at its next safe point: rt_svc (entry and
// exit), an HLE call (runtime/dispatch.c), or a kernel wait (which returns early while g_rt_unwind is set). The
// frames dropped are recompiled code (its state lives in guest memory, which is wiped next) and HLE functions;
// none of those hold a host lock across a call into the guest, so nothing stays locked. svcExitThread ends a
// thread the same way.
volatile int g_rt_unwind;
static KThread *g_threads;  // every thread of this boot (g_klock)

void rt_unwind_point(void) {
    if (__builtin_expect(g_rt_unwind, 0) && t_cur) longjmp(t_cur->unwind, 1);
}

#ifdef __ANDROID__
// ---- core 0, one thread at a time (LARECOMP_NO_CORE0=1: off)
// On the Switch the threads of one core take turns: one runs until it blocks in the kernel (a wait, a sleep, a yield,
// an IPC request), and only then does another of that core run. The game relies on it. Its job workers are created
// for the main thread's core (core -2: the process's, 0) at the main thread's priority, so to the main thread a
// worker's "run the job, then tell its owner" is one step - here, with every thread truly parallel, the main thread
// sometimes moved on between the two and the worker told an owner that was gone (2026-10-16: crashes, and a hang
// when the notification was skipped instead: hle/job_race.c). So the threads of core 0 take turns here too: a runnable
// queue, held while the thread runs and handed on at its blocking SVCs (and around the host's long waits for the
// renderer: kernel_blocking_begin / _end). Cores 1-3 stay parallel, as on the Switch.
static pthread_mutex_t c0_m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t c0_cv = PTHREAD_COND_INITIALIZER;
static KThread *c0_head, *c0_tail;
static int c0_on = -1;
static KThread *c0_holder;  // (c0_m) the thread that has core 0, since c0_since
static uint64_t c0_since;

// Telemetry (c0_m; issue #41: how much of a frame goes to waiting for core 0, against a slow clock): every 30 s one log
// line - how often core 0 changed hands, the waits for it (total, longest) and how much of the time it was held.
static struct { uint64_t start, takes, waited, longest, held; } c0_stat;
static void c0_held_until(uint64_t now) {
    if (c0_holder) c0_stat.held += now - c0_since;
}
static void c0_stat_log(uint64_t now) {
    if (!c0_stat.start) { c0_stat.start = now; return; }
    uint64_t span = now - c0_stat.start;
    if (span < 30000000000ull) return;
    LOG("[kernel] core 0, last %.0f s: %llu takes, waited %.0f ms in all (longest %.1f ms), held %.0f%% of the time\n",
        span / 1e9, (unsigned long long)c0_stat.takes, c0_stat.waited / 1e6, c0_stat.longest / 1e6,
        100.0 * (double)c0_stat.held / (double)span);
    memset(&c0_stat, 0, sizeof c0_stat);
    c0_stat.start = now;
}

// Optional cooperative slices: request a handoff at the next function entry/SVC, never run two owners at once.
// BOTW's busy waits depend on workers on other cores, handled by SetThreadCoreMask, not by forcing a handoff.
// (LARECOMP_C0_SLICE_MS: the slice; default 0)
extern volatile int g_fnprof;  // runtime/fnprof.c
static int c0_nevicted;  // (c0_m)
static uint64_t c0_slice_ns;  // affinity handles BOTW's cross-core waits; slicing is diagnostic only
static void *core0_slicer(void *arg) {
    (void)arg;
#ifdef __ANDROID__
    plat_thread_unpin();
#endif
    for (;;) {
        struct timespec ts = {0, 2000000};
        nanosleep(&ts, NULL);
        pthread_mutex_lock(&c0_m);
        if (c0_holder && c0_head && !c0_holder->core0_evicted && plat_now_ns() - c0_since > c0_slice_ns) {
            static uint64_t n;
            if (n++ < 10 || ENV("LARECOMP_LOG_C0"))
                LOG("[kernel] core 0: t%llu ran %llums without blocking, handoff requested\n", (unsigned long long)c0_holder->id,
                    (unsigned long long)((plat_now_ns() - c0_since) / 1000000));
            __atomic_store_n(&c0_holder->core0_evicted, true, __ATOMIC_RELEASE);
            if (c0_nevicted++ == 0) __atomic_fetch_or(&g_fnprof, 2, __ATOMIC_SEQ_CST);
            // The old owner must reach a safe point before another thread can run. Merely clearing the owner
            // here lets both execute guest code at once, corrupting the game's supposedly serial work queues.
        }
        pthread_mutex_unlock(&c0_m);
    }
    return NULL;
}

static int c0_prio = -1, c0_yield_fast = -1, c0_host_yield = -1;
static uint64_t c0_log_long_ns;
static pthread_once_t c0_once = PTHREAD_ONCE_INIT;
static void core0_init(void) {
#ifdef __ANDROID__
    enum { C0_PRIO_DEF = 1, C0_YIELD_DEF = 1 };
#else
    enum { C0_PRIO_DEF = 0, C0_YIELD_DEF = 0 };
#endif
    c0_on = !getenv("LARECOMP_NO_CORE0");
    const char *cp = getenv("LARECOMP_C0_PRIO");
    const char *cy = getenv("LARECOMP_C0_YIELD_FAST");
    c0_prio = cp && *cp ? atoi(cp) != 0 : C0_PRIO_DEF;
    c0_yield_fast = cy && *cy ? atoi(cy) != 0 : C0_YIELD_DEF;
    c0_host_yield = getenv("LARECOMP_HOST_YIELD") ? atoi(getenv("LARECOMP_HOST_YIELD")) : 0;
    const char *ll = getenv("LARECOMP_LOG_C0_LONG");
    if (ll && atoi(ll) > 0) c0_log_long_ns = (uint64_t)atoi(ll) * 1000000ull;
    const char *e = getenv("LARECOMP_C0_SLICE_MS");
    if (e && atoi(e) > 0) c0_slice_ns = (uint64_t)atoi(e) * 1000000;
    if (c0_on && c0_slice_ns) {
        pthread_t th;
        pthread_create(&th, NULL, core0_slicer, NULL);
        pthread_detach(th);
    }
}
static void core0_acquire(KThread *t) {
    pthread_once(&c0_once, core0_init);
    if (!t || !c0_on) return;
    pthread_mutex_lock(&c0_m);
    if (t->core0_evicted) {
        __atomic_store_n(&t->core0_evicted, false, __ATOMIC_RELEASE);
        if (--c0_nevicted == 0) __atomic_fetch_and(&g_fnprof, ~2, __ATOMIC_SEQ_CST);
        if (t->core0_held) {
            t->core0_held = false;
            c0_held_until(plat_now_ns()), c0_holder = NULL;
            pthread_cond_broadcast(&c0_cv);
        }
    }
    if (__atomic_load_n(&t->core, __ATOMIC_ACQUIRE) != 0) {
        if (t->core0_held) {
            t->core0_held = false;
            c0_held_until(plat_now_ns()), c0_holder = NULL;
            pthread_cond_broadcast(&c0_cv);
        }
        pthread_mutex_unlock(&c0_m);
        return;
    }
    if (t->core0_held) { pthread_mutex_unlock(&c0_m); return; }
    // A removable queue lets SetThreadCoreMask move a waiter to another core without waiting for the current
    // owner to yield (that owner may itself be spinning for this worker).
    // LARECOMP_C0_PRIO=1: order waiters by Horizon priority (lower prio value = higher priority; FIFO on ties).
    t->core0_next = NULL;
    if (c0_prio) {
        int my_prio = __atomic_load_n(&t->prio, __ATOMIC_RELAXED);
        KThread **q = &c0_head;
        while (*q && __atomic_load_n(&(*q)->prio, __ATOMIC_RELAXED) <= my_prio) q = &(*q)->core0_next;
        t->core0_next = *q;
        *q = t;
        if (!t->core0_next) c0_tail = t;
    } else {
        if (c0_tail) c0_tail->core0_next = t;
        else c0_head = t;
        c0_tail = t;
    }
    uint64_t t0 = plat_now_ns();
    while ((c0_holder || c0_head != t) && __atomic_load_n(&t->core, __ATOMIC_ACQUIRE) == 0 && !g_rt_unwind)
        pthread_cond_wait(&c0_cv, &c0_m);
    uint64_t now = plat_now_ns(), w = now - t0;
    g_blocked_ns += w;
    c0_stat.takes++, c0_stat.waited += w;
    if (w > c0_stat.longest) c0_stat.longest = w;
    c0_stat_log(now);
    KThread **p = &c0_head, *prev = NULL;
    while (*p != t) { prev = *p; p = &(*p)->core0_next; }
    *p = t->core0_next;
    if (c0_tail == t) c0_tail = prev;
    t->core0_next = NULL;
    if (__atomic_load_n(&t->core, __ATOMIC_ACQUIRE) != 0 || g_rt_unwind) {
        pthread_cond_broadcast(&c0_cv);
        pthread_mutex_unlock(&c0_m);
        return;
    }
    t->core0_held = true;
    c0_holder = t;
    c0_since = now;
    pthread_mutex_unlock(&c0_m);
}

// Apply a pending migration or cooperative handoff at a guest safe point.
void kernel_preempt_point(void) {
    KThread *t = t_cur;
    if (t && __atomic_load_n(&t->core0_evicted, __ATOMIC_ACQUIRE)) core0_acquire(t);
}

static void core0_release(KThread *t) {
    if (!t) return;
    uint64_t long_ms = 0, long_id = 0, long_lr = 0;
    int long_prio = 0, long_svc = -1;
    pthread_mutex_lock(&c0_m);
    if (t->core0_evicted) {
        __atomic_store_n(&t->core0_evicted, false, __ATOMIC_RELEASE);
        if (--c0_nevicted == 0) __atomic_fetch_and(&g_fnprof, ~2, __ATOMIC_SEQ_CST);
    }
    if (t->core0_held) {
        t->core0_held = false;
        if (c0_holder == t) {
            uint64_t now = plat_now_ns();
            if (c0_log_long_ns && now - c0_since >= c0_log_long_ns) {
                long_ms = (now - c0_since) / 1000000;
                long_id = t->id;
                long_prio = t->prio;
                long_svc = t->svc_now ? (int)t->svc_now - 1 : -1;
                long_lr = t->svc_now ? t->svc_lr : t->cpu.x[30];
            }
            c0_held_until(now), c0_holder = NULL;
        }
        pthread_cond_broadcast(&c0_cv);
    }
    pthread_mutex_unlock(&c0_m);
    if (long_ms)
        LOG("[kernel] core 0 held %llums by t%llu (prio %d, svc %02x, lr %llx)\n", (unsigned long long)long_ms,
            (unsigned long long)long_id, long_prio, long_svc, (unsigned long long)long_lr);
}

// Skip releasing and re-acquiring core 0 on SleepThread(<=0) when no eligible waiter is queued.
static bool c0_yield_noop(KThread *t, int64_t ns) {
    pthread_once(&c0_once, core0_init);
    if (!c0_yield_fast || !t || !c0_on || c0_host_yield != 0) return false;
    pthread_mutex_lock(&c0_m);
    bool skip = t->core0_held && !t->core0_evicted && __atomic_load_n(&t->core, __ATOMIC_ACQUIRE) == 0 &&
                (!c0_head || (c0_prio && ns == 0 &&
                              __atomic_load_n(&c0_head->prio, __ATOMIC_RELAXED) >
                                  __atomic_load_n(&t->prio, __ATOMIC_RELAXED)));
    pthread_mutex_unlock(&c0_m);
    return skip;
}

// The SVCs a thread blocks in on the Switch (the core goes to another of its threads meanwhile)
static bool svc_blocks(uint32_t imm) {
    switch (imm) {
    case 0x0A: case 0x0B: case 0x18: case 0x1A: case 0x1C: case 0x21: case 0x22: case 0x34: case 0x43: return true;
    default: return false;
    }
}

// The host's own long waits on a guest thread (the GPU, the render thread): core 0 goes to its other threads meanwhile
// (the wait counts as blocked, as a kernel wait: the frame pacer measures the presenting thread's own work)
// Nested pairs count: only the outermost hands core 0 on and takes it back (vulkan/async.c's waits run inside
// objects.c's GPU waits; an inner end must not take core 0 back mid-wait) (from BOTWRecomp 1a6b7f5).
static __thread uint64_t blocking_t0;
static __thread int blocking_depth;
void kernel_blocking_begin(void) {
    if (blocking_depth++) return;
    blocking_t0 = plat_now_ns();
    core0_release(t_cur);
}
void kernel_blocking_end(void) {
    if (blocking_depth <= 0 || --blocking_depth) return;
    core0_acquire(t_cur);
    if (blocking_t0) g_blocked_ns += plat_now_ns() - blocking_t0;
    blocking_t0 = 0;
}

// ---- for the freeze watchdog (vulkan/watchdog.c): who has core 0, and where it is (from BOTWRecomp 1a6b7f5).
// A thread holding core 0 in no SVC and no marked host wait may spin in the game's code or sit in an unmarked host call,
// so the watchdog asks: SIGUSR2 to the holder, whose handler keeps where it was (pc, lr, frame-pointer chain), read
// back by the watchdog. Async-signal-safe: plain stores into a static record. No lock on the watchdog's side (racy
// reads: a stale value is only a worse diagnostic).
#include <signal.h>
#include <ucontext.h>
#define C0_FRAMES 16
static struct { volatile uint64_t seq; uint64_t pc, lr, sp, fp, frames[C0_FRAMES]; int nframes; } c0_where;
static void c0_where_handler(int sig, siginfo_t *si, void *ctx) {
    (void)sig, (void)si;
    ucontext_t *uc = ctx;
    uint64_t sp = uc->uc_mcontext.sp, fp = uc->uc_mcontext.regs[29];
    c0_where.pc = uc->uc_mcontext.pc, c0_where.lr = uc->uc_mcontext.regs[30], c0_where.sp = sp, c0_where.fp = fp;
    int n = 0;
    // (the frame-pointer chain: [fp] = caller's fp, [fp+8] = return address; only inside this stack, upwards)
    for (uint64_t f = fp; n < C0_FRAMES && f >= sp && f < sp + (8u << 20) && !(f & 7); n++) {
        uint64_t next = ((const uint64_t *)(uintptr_t)f)[0], ret = ((const uint64_t *)(uintptr_t)f)[1];
        c0_where.frames[n] = ret;
        if (next <= f) { n++; break; }
        f = next;
    }
    c0_where.nframes = n;
    __atomic_add_fetch(&c0_where.seq, 1, __ATOMIC_RELEASE);
}

// Core 0's holder (id, for how long) and the threads queued for it; false when nobody holds it.
bool kernel_core0_info(uint64_t *id, uint64_t *held_ns, uint64_t *waiters, int max, int *nwaiters) {
    KThread *h = c0_holder;
    *nwaiters = 0;
    for (KThread *w = c0_head; w && *nwaiters < max; w = w->core0_next) waiters[(*nwaiters)++] = w->id;
    if (!h) return false;
    *id = h->id;
    uint64_t since = c0_since, now = plat_now_ns();
    *held_ns = now > since ? now - since : 0;
    return true;
}

// Where core 0's holder is right now (its host registers and frames); false if there is none or it didn't answer
// within ~200 ms (a thread stuck in the kernel with signals blocked).
bool kernel_core0_where(uint64_t *pc, uint64_t *lr, uint64_t *frames, int max, int *nframes) {
    static bool installed;
    if (!installed) {
        struct sigaction sa;
        memset(&sa, 0, sizeof sa);
        sa.sa_sigaction = c0_where_handler;
        sa.sa_flags = SA_SIGINFO | SA_RESTART;
        sigemptyset(&sa.sa_mask);
        if (sigaction(SIGUSR2, &sa, NULL)) return false;
        installed = true;
    }
    KThread *h = c0_holder;
    if (!h) return false;
    uint64_t before = __atomic_load_n(&c0_where.seq, __ATOMIC_ACQUIRE);
    if (pthread_kill(h->host, SIGUSR2)) return false;
    for (int i = 0; i < 40 && __atomic_load_n(&c0_where.seq, __ATOMIC_ACQUIRE) == before; i++) {
        struct timespec ts = {0, 5000000};
        nanosleep(&ts, NULL);
    }
    if (__atomic_load_n(&c0_where.seq, __ATOMIC_ACQUIRE) == before) return false;
    *pc = c0_where.pc, *lr = c0_where.lr;
    int n = c0_where.nframes < max ? c0_where.nframes : max;
    for (int i = 0; i < n; i++) frames[i] = c0_where.frames[i];
    *nframes = n;
    return true;
}
#endif

#ifdef __ANDROID__
// The game's busiest threads since the last call (user + system time from /proc), at most `max`, for the performance
// hint session (platform/android.c): the frame waits on the game's job workers, whose clocks no hint raised.
int kernel_hot_tids(int32_t *out, int max) {
    typedef struct { int32_t tid; uint64_t d; } Hot;
    Hot hot[16];
    int n = 0;
    if (max > 16) max = 16;
    static KThread *list[512];  // (taken under g_klock, read without it: a KThread is never freed)
    int nl = 0;
    pthread_mutex_lock(&g_klock);
    for (KThread *t = g_threads; t && nl < 512; t = t->anext)
        if (t->started && !t->finished && t->tid > 0) list[nl++] = t;
    pthread_mutex_unlock(&g_klock);
    for (int li = 0; li < nl; li++) {
        KThread *t = list[li];
        char path[64], buf[512];
        snprintf(path, sizeof path, "/proc/self/task/%d/stat", (int)t->tid);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        size_t len = fread(buf, 1, sizeof buf - 1, f);
        fclose(f);
        buf[len] = 0;
        const char *q = strrchr(buf, ')');  // (fields after the name: state is 3rd, utime 14th, stime 15th)
        unsigned long long ut = 0, st = 0;
        if (!q || sscanf(q + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %llu %llu", &ut, &st) != 2) continue;
        uint64_t ticks = ut + st, d = t->cpu_ticks ? ticks - t->cpu_ticks : 0;
        t->cpu_ticks = ticks;
        int k = n < max ? n++ : max;  // (insertion by d, the smallest dropped)
        while (k > 0 && hot[k - 1].d < d) { if (k < max) hot[k] = hot[k - 1]; k--; }
        if (k < max) hot[k] = (Hot){t->tid, d};
        static int log = -1;  // (LARECOMP_LOG_HOT_THREADS=1: each look's busy threads, with their virtual core)
        if (log < 0) log = getenv("LARECOMP_LOG_HOT_THREADS") != NULL;
        if (log && d > 20)
            LOG("[kernel] busy thread t%llu (tid %d): core %d prio %d, %llu ticks\n", (unsigned long long)t->id, (int)t->tid,
                __atomic_load_n(&t->core, __ATOMIC_ACQUIRE), t->prio, (unsigned long long)d);
    }
    int m = 0;
    for (int i = 0; i < n; i++)
        if (hot[i].d) out[m++] = hot[i].tid;
    return m;
}
#endif

static void *thread_main(void *arg) {
    KThread *t = arg;
    t_cur = t;
#ifdef __ANDROID__
    plat_thread_unpin();  // (not the presenting thread's fast cores: platform.h)
    {
        extern void plat_guest_thread_init(int prio, int core);
        plat_guest_thread_init(t->prio, __atomic_load_n(&t->core, __ATOMIC_ACQUIRE));
    }
    t->tid = (int32_t)gettid();
#endif
    crash_handler_install();
    rt_set_fpcr(0);
#ifdef __ANDROID__
    if (!setjmp(t->unwind)) {
        core0_acquire(t);
        rt_unwind_point();
        guest_call(&t->cpu, t->entry);
    }
    core0_release(t);
    native_thread_end();
#else
    if (!setjmp(t->unwind)) guest_call(&t->cpu, t->entry);
#endif
    pthread_mutex_lock(&g_klock);
    t->finished = true;
    kernel_signal(&t->obj);
    pthread_mutex_unlock(&g_klock);
    t_cur = NULL;
    return NULL;
}

static KThread *thread_new(uint64_t entry, uint64_t arg, uint64_t stack_top, int prio, int core) {
    KThread *t = calloc(1, sizeof *t);
    kcond_init(&t->cond);
    t->obj.type = KOBJ_THREAD;
    t->entry = entry;
    t->prio = prio;
    t->core = core < 0 ? 0 : core;
    t->ideal_core = t->core;
    t->core_mask = 1ull << t->core;
    t->id = next_thread_id++;
    t->cpu.x[0] = arg;
    t->cpu.sp = stack_top & ~15ull;
    t->cpu.excl_addr = ~0ull;
    t->tlr = tls_next;
    tls_next += 0x200;
    t->cpu.tpidrro = t->tlr;
    t->cpu.thread = t;
    pthread_mutex_lock(&g_klock);
    t->anext = g_threads;
    g_threads = t;
    pthread_mutex_unlock(&g_klock);
    return t;
}

// Caller holds g_klock. Core ownership changes only at a guest safe point.
static uint32_t thread_set_core_mask(KThread *t, int ideal, uint64_t mask) {
    uint32_t result = R_OK;
    if (ideal == -2) { ideal = 0; mask = 1; }  // process default (GetInfo 20)
    if (ideal == -3) ideal = t->ideal_core;     // preserve preference
    if (ideal < -1 || ideal > 3 || (mask & ~0xFull)) result = R_INVALID_CORE;
    else if (!mask || (ideal >= 0 && !(mask & (1ull << ideal)))) result = R_INVALID_COMBINATION;
    int old_core = __atomic_load_n(&t->core, __ATOMIC_ACQUIRE), core = old_core;
    if (!result) {
        if (!(mask & (1ull << core))) core = ideal >= 0 ? ideal : __builtin_ctzll(mask);
        t->ideal_core = ideal;
        t->core_mask = mask;
#ifdef __ANDROID__
        pthread_mutex_lock(&c0_m);
#endif
        __atomic_store_n(&t->core, core, __ATOMIC_RELEASE);
#ifdef __ANDROID__
        // (a safe-point handover only for a thread holding core 0, or one moved onto it - which may be running on
        // another core right now. One moved off core 0 while not holding it - waiting, woken below, or blocked
        // elsewhere - sees its new core at its next acquire. Marking those too kept g_fnprof's bit 2 set while they
        // stayed blocked: every function entry of the game went through fnprof_hit and kernel_preempt_point, ~8% of
        // the game threads' time with their TLS lookups, TOTK walking 2026-10-30. LARECOMP_C0_EVICT_ALL=1: as before)
        static int evict_all = -1;
        if (evict_all < 0) evict_all = getenv("LARECOMP_C0_EVICT_ALL") != NULL;
        if (core != old_core && t->started && c0_on && !t->core0_evicted && (t->core0_held || core == 0 || evict_all)) {
            __atomic_store_n(&t->core0_evicted, true, __ATOMIC_RELEASE);
            if (c0_nevicted++ == 0) __atomic_fetch_or(&g_fnprof, 2, __ATOMIC_SEQ_CST);
        }
        pthread_cond_broadcast(&c0_cv);
        pthread_mutex_unlock(&c0_m);
#endif
    }
    return result;
}

static void thread_start(KThread *t) {
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 256ull << 20);  // guest recursion runs on the host stack
    t->started = true;
    pthread_create(&t->host, &attr, thread_main, t);
    pthread_attr_destroy(&attr);
}

KThread *kernel_create_main_thread(uint64_t entry, uint64_t stack_size, int prio) {
    uint64_t stack = STACK_BASE + STACK_SIZE - ((stack_size + 0xFFFF) & ~0xFFFFull);
    region_add(stack, stack_size, 0xB, 3);
    KThread *t = thread_new(entry, 0, stack + stack_size, prio, 0);
    t->handle = kernel_new_handle(&t->obj);
    return t;
}

void kernel_run_main(KThread *t, uint64_t x0, uint64_t x1, uint64_t x2, uint64_t x3, uint64_t x4) {
    t->cpu.x[0] = x0; t->cpu.x[1] = x1; t->cpu.x[2] = x2; t->cpu.x[3] = x3; t->cpu.x[4] = x4;
    thread_start(t);  // the host main thread goes on to run the window event loop
}

uint32_t kernel_current_thread_handle(void) { return t_cur ? t_cur->handle : 0; }
Cpu *kernel_current_cpu(void) { return t_cur ? &t_cur->cpu : NULL; }
KThread *kernel_current_thread(void) { return t_cur; }

// ------------------------------------------------------------------ mutex / condvar (Horizon semantics)
// Mutex word: owner handle | WAITERS_BIT. Waiting threads sleep on the global cond and are handed ownership.

static uint32_t *u32p(uint64_t a) { return (uint32_t *)(uintptr_t)a; }

// Try to take mutex `m` for `tag`, or mark it contended. Returns true if acquired. Uses CAS so a
// concurrent user-space unlock (owner storing 0) is never overwritten.
static bool mutex_acquire_or_mark(uint64_t m, uint32_t tag) {
    for (;;) {
        uint32_t v = __atomic_load_n(u32p(m), __ATOMIC_SEQ_CST);
        if (v == 0) {
            if (__atomic_compare_exchange_n(u32p(m), &v, tag, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) return true;
        } else {
            if ((v & WAITERS_BIT) ||
                __atomic_compare_exchange_n(u32p(m), &v, v | WAITERS_BIT, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
                return false;
        }
    }
}

// Pick a thread waiting on mutex `addr` and give it ownership. Caller holds g_klock.
static void mutex_release(uint64_t addr) {
    KThread *next = NULL;
    int count = 0;
    for (KThread *t = g_waitlist; t; t = t->wnext) {
        if (t->wait_kind == WAIT_MUTEX && t->wait_addr == addr) {
            if (!next || t->prio < next->prio) next = t;
            count++;
        }
    }
    if (!next) {
        __atomic_store_n(u32p(addr), 0, __ATOMIC_SEQ_CST);
        return;
    }
    __atomic_store_n(u32p(addr), next->handle | (count > 1 ? WAITERS_BIT : 0), __ATOMIC_SEQ_CST);
    next->wait_kind = WAIT_NONE;
    next->wait_result = R_OK;
    wake(next);
}

KThread *g_waitlist;

// The waiters in arrival order (FIFO, with LARECOMP_WAIT_FIFO=1), as Horizon keeps them: mutex_release and svc_signal_process_wide_key pick by
// priority and, on a tie, the first one met - the oldest; arbiter_wake picks the same way. Until 2026-11-23 the list was
// newest first and the arbiter ignored priority, so threads of one priority woke in the reverse order (peanuts-native
// #3): suspected in TOTK's menus opening over a black background now and then (#76), but on the POCO with a player
// opening the weapon wheel 11 times a round it made no clear difference (FIFO 1 and 2 black, LIFO 6, 3, 3 and 1;
// 2026-11-23). So it stays opt-in: LARECOMP_WAIT_FIFO=1. (LARECOMP_WAIT_LIFO=1: the old order, whatever the other says.)
static int wait_lifo(void) {
    static int v = -1;
    if (v < 0) {
        const char *lifo = getenv("LARECOMP_WAIT_LIFO"), *fifo = getenv("LARECOMP_WAIT_FIFO");
        v = (lifo && atoi(lifo) != 0) || !(fifo && atoi(fifo) != 0);
    }
    return v;
}
static void waitlist_add(KThread *t) {
    t->wnext = NULL;
    if (wait_lifo() || !g_waitlist) { t->wnext = g_waitlist; g_waitlist = t; return; }
    KThread *e = g_waitlist;
    while (e->wnext) e = e->wnext;
    e->wnext = t;
}
static void waitlist_remove(KThread *t) {
    for (KThread **p = &g_waitlist; *p; p = &(*p)->wnext)
        if (*p == t) { *p = t->wnext; return; }
}

// Block until wait_kind is cleared by a waker, timeout, or cancel. Caller holds g_klock.
static uint32_t block_current(int64_t timeout_ns) {
    KThread *t = t_cur;
    struct timespec ts;
    if (timeout_ns >= 0) deadline(&ts, timeout_ns);
    waitlist_add(t);
#ifdef __ANDROID__
    int kind0 = t->wait_kind;
#endif
    while (t->wait_kind != WAIT_NONE) {
        if (g_rt_unwind) {  // reboot: give up the wait (the thread unwinds when its svc returns)
            t->wait_kind = WAIT_NONE;
            t->wait_result = R_CANCELLED;
            break;
        }
        // (no CancelSynchronization here: on Horizon it ends only a WaitSynchronization - svc_wait_synchronization's own
        // loop - and otherwise stays pending for the next one. Taken here it ended mutex, condvar and arbiter waits
        // too, and ArbitrateLock's caller went on as if it held the lock (from BOTWRecomp 1a6b7f5))
        if (!kwait(timeout_ns, &ts)) {
#ifdef __ANDROID__
            // the wait ended while the timeout fired: a waker got there first (woken: wait_kind is NONE and the
            // loop ends with its result - a condition variable's thread may own the mutex by now) or moved it on
            // (a condition variable's thread signalled, now waiting for its mutex: no timeout for that part)
            if (t->wait_kind != kind0) {
                timeout_ns = -1;
                continue;
            }
#endif
            t->wait_kind = WAIT_NONE;
            t->wait_result = R_TIMEOUT;
            break;
        }
    }
    waitlist_remove(t);
    return t->wait_result;
}

static uint32_t svc_arbitrate_lock(uint32_t owner, uint64_t addr, uint32_t tag) {
    pthread_mutex_lock(&g_klock);
    uint32_t v = __atomic_load_n(u32p(addr), __ATOMIC_SEQ_CST);
    if (v != (owner | WAITERS_BIT)) {
        pthread_mutex_unlock(&g_klock);
        return R_OK;
    }
    KThread *t = t_cur;
    t->wait_kind = WAIT_MUTEX;
    t->wait_addr = addr;
    t->wait_tag = tag;
    uint32_t r = block_current(-1);
    pthread_mutex_unlock(&g_klock);
    return r == R_CANCELLED ? R_OK : r;
}

static uint32_t svc_arbitrate_unlock(uint64_t addr) {
    pthread_mutex_lock(&g_klock);
    mutex_release(addr);
    pthread_mutex_unlock(&g_klock);
    return R_OK;
}

static uint32_t svc_wait_process_wide_key(uint64_t mutex, uint64_t key, uint32_t tag, int64_t timeout) {
    pthread_mutex_lock(&g_klock);
    KThread *t = t_cur;
#ifdef __ANDROID__
    // the key says "waiters" before the mutex goes: once it's released, a thread that takes it, changes the state
    // and checks the key must see this waiter (else it skips the signal and the wakeup is lost)
    __atomic_store_n(u32p(key), 1, __ATOMIC_SEQ_CST);
#endif
    mutex_release(mutex);
    t->wait_kind = WAIT_CONDVAR;
    t->wait_addr = key;
    t->wait_mutex = mutex;
    t->wait_tag = tag;
    __atomic_store_n(u32p(key), 1, __ATOMIC_SEQ_CST);
    uint32_t r = block_current(timeout);
    // A wait that timed out returns without the mutex in BOTW 1.8.2's SDK (TOTK's SDK 20.5 too), as on the
    // console: user mode takes it again (InternalConditionVariableImplByHorizon::TimedWait calls Enter on 0xea01). Taken
    // here too, the thread then waited for the mutex it held, and every thread after it
    // (SavageWindRecomp). The older SDKs run as before.
    if (r != R_OK && !(r == R_TIMEOUT && game_new_sdk())) {
        // timed out / cancelled: still must reacquire the mutex
        if (!mutex_acquire_or_mark(mutex, tag)) {
            t->wait_kind = WAIT_MUTEX;
            t->wait_addr = mutex;
            block_current(-1);
        }
    }
    pthread_mutex_unlock(&g_klock);
    return r;
}

static void svc_signal_process_wide_key(uint64_t key, int32_t count) {
    pthread_mutex_lock(&g_klock);
    int woken = 0;
    bool any_left = false;
    for (;;) {
        if (count > 0 && woken >= count) break;
        KThread *best = NULL;
        for (KThread *t = g_waitlist; t; t = t->wnext)
            if (t->wait_kind == WAIT_CONDVAR && t->wait_addr == key && (!best || t->prio < best->prio)) best = t;
        if (!best) break;
        woken++;
        // the woken thread must reacquire its mutex
        uint64_t m = best->wait_mutex;
        best->wait_result = R_OK;
        if (mutex_acquire_or_mark(m, best->wait_tag)) {
            best->wait_kind = WAIT_NONE;
            wake(best);
        } else {
            best->wait_kind = WAIT_MUTEX;
            best->wait_addr = m;
        }
    }
    for (KThread *t = g_waitlist; t; t = t->wnext)
        if (t->wait_kind == WAIT_CONDVAR && t->wait_addr == key) any_left = true;
    if (!any_left) __atomic_store_n(u32p(key), 0, __ATOMIC_SEQ_CST);
    pthread_mutex_unlock(&g_klock);
}

// ------------------------------------------------------------------ address arbiter
enum { ARB_WAIT_LESS = 0, ARB_DEC_WAIT_LESS = 1, ARB_WAIT_EQ = 2 };
enum { ARB_SIGNAL = 0, ARB_SIGNAL_INC_EQ = 1, ARB_SIGNAL_MOD_EQ = 2 };

static uint32_t svc_wait_for_address(uint64_t addr, uint32_t type, int32_t value, int64_t timeout) {
    pthread_mutex_lock(&g_klock);
    int32_t cur = (int32_t)__atomic_load_n(u32p(addr), __ATOMIC_SEQ_CST);
    bool wait;
    if (type == ARB_WAIT_LESS) wait = cur < value;
    else if (type == ARB_DEC_WAIT_LESS) {
        wait = cur < value;
#ifdef __ANDROID__
        while (wait && !__atomic_compare_exchange_n(u32p(addr), (uint32_t *)&cur, (uint32_t)(cur - 1), false,
                                                    __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
            wait = cur < value;  // (cur reloaded by the failed exchange)
#else
        if (wait) __atomic_store_n(u32p(addr), (uint32_t)(cur - 1), __ATOMIC_SEQ_CST);
#endif
    } else if (type == ARB_WAIT_EQ) wait = cur == value;
    else { pthread_mutex_unlock(&g_klock); return R_INVALID_ENUM; }
    if (!wait) { pthread_mutex_unlock(&g_klock); return R_INVALID_STATE; }
    if (timeout == 0) { pthread_mutex_unlock(&g_klock); return R_TIMEOUT; }
    t_cur->wait_kind = WAIT_ARBITER;
    t_cur->wait_addr = addr;
    uint32_t r = block_current(timeout);
    pthread_mutex_unlock(&g_klock);
    return r;
}

static int arbiter_wake(uint64_t addr, int32_t count) {
    int woken = 0;
    if (wait_lifo() || count <= 0) {  // (all of them: the order matters less; LARECOMP_WAIT_LIFO: as before)
        for (KThread *t = g_waitlist; t; t = t->wnext) {
            if (count > 0 && woken >= count) break;
            if (t->wait_kind == WAIT_ARBITER && t->wait_addr == addr) {
                t->wait_kind = WAIT_NONE;
                t->wait_result = R_OK;
                wake(t);
                woken++;
            }
        }
        return woken;
    }
    while (woken < count) {  // (Horizon: the highest priority first, the oldest of a priority first)
        KThread *best = NULL;
        for (KThread *t = g_waitlist; t; t = t->wnext)
            if (t->wait_kind == WAIT_ARBITER && t->wait_addr == addr && (!best || t->prio < best->prio)) best = t;
        if (!best) break;
        best->wait_kind = WAIT_NONE;
        best->wait_result = R_OK;
        wake(best);
        woken++;
    }
    return woken;
}

static uint32_t svc_signal_to_address(uint64_t addr, uint32_t type, int32_t value, int32_t count) {
    pthread_mutex_lock(&g_klock);
    uint32_t r = R_OK;
    int32_t cur = (int32_t)__atomic_load_n(u32p(addr), __ATOMIC_SEQ_CST);
    if (type == ARB_SIGNAL) {
        arbiter_wake(addr, count);
    } else if (type == ARB_SIGNAL_INC_EQ) {
#ifdef __ANDROID__
        uint32_t expect = (uint32_t)value;
        if (!__atomic_compare_exchange_n(u32p(addr), &expect, (uint32_t)value + 1, false, __ATOMIC_SEQ_CST,
                                         __ATOMIC_SEQ_CST)) r = R_INVALID_STATE;
        else arbiter_wake(addr, count);
#else
        if (cur != value) r = R_INVALID_STATE;
        else { __atomic_store_n(u32p(addr), (uint32_t)(cur + 1), __ATOMIC_SEQ_CST); arbiter_wake(addr, count); }
#endif
    } else if (type == ARB_SIGNAL_MOD_EQ) {
        int waiting = 0;
        for (KThread *t = g_waitlist; t; t = t->wnext)
            if (t->wait_kind == WAIT_ARBITER && t->wait_addr == addr) waiting++;
        int32_t nv;
        if (count <= 0) nv = waiting > 0 ? value - 2 : value + 1;
        else nv = waiting == 0 ? value + 1 : (waiting <= count ? value - 1 : value);
#ifdef __ANDROID__
        uint32_t expect = (uint32_t)value;
        if (!__atomic_compare_exchange_n(u32p(addr), &expect, (uint32_t)nv, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
            r = R_INVALID_STATE;
        else arbiter_wake(addr, count);
#else
        if (cur != value) r = R_INVALID_STATE;
        else { __atomic_store_n(u32p(addr), (uint32_t)nv, __ATOMIC_SEQ_CST); arbiter_wake(addr, count); }
#endif
    } else {
        r = R_INVALID_ENUM;
    }
    pthread_mutex_unlock(&g_klock);
    return r;
}

// ------------------------------------------------------------------ wait synchronization

static uint32_t svc_wait_synchronization(uint64_t handles_ptr, int32_t count, int64_t timeout, int32_t *index) {
    pthread_mutex_lock(&g_klock);
    struct timespec ts;
    if (timeout > 0) deadline(&ts, timeout);
    KThread *t = t_cur;
    uint32_t *hs = (uint32_t *)(uintptr_t)handles_ptr;
    uint32_t r;
    if (ENV("LARECOMP_VSYNC_BT")) {  // (debug) who waits for the display's vsync event: the game's frame loop
        extern uint32_t vi_vsync_handle(void);
        static int shown;
        for (int i = 0; i < count && shown < 2; i++)
            if (hs[i] && hs[i] == vi_vsync_handle()) {
                shown++;
                LOG("[vsync-bt] wait on vsync (%d handles, timeout %lld) lr %llx:\n", count, (long long)timeout,
                    (unsigned long long)(t ? t->cpu.x[30] : 0));
                plat_print_backtrace();
            }
    }
    for (;;) {
        for (int i = 0; i < count; i++) {
            KObject *o = handle_get(hs[i]);
            if (!o) { r = R_INVALID_HANDLE; goto out; }
            if (o->signaled) { *index = i; r = R_OK; goto out; }
        }
        if (t->cancel) { t->cancel = false; r = R_CANCELLED; goto out; }
        if (g_rt_unwind) { r = R_CANCELLED; goto out; }
        if (timeout == 0) { r = R_TIMEOUT; goto out; }
        t->in_sync_wait = true;
        t->snext = g_syncwaiters;
        g_syncwaiters = t;
        bool ok = kwait(timeout < 0 ? -1 : timeout, &ts);
        for (KThread **p = &g_syncwaiters; *p; p = &(*p)->snext)
            if (*p == t) { *p = t->snext; break; }
        t->in_sync_wait = false;
        if (!ok) { r = R_TIMEOUT; goto out; }
    }
out:
    pthread_mutex_unlock(&g_klock);
    return r;
}

// ------------------------------------------------------------------ debug output
static void debug_string(uint64_t p, uint64_t len) {
    fprintf(stderr, "[guest] %.*s", (int)len, (const char *)(uintptr_t)p);
    if (len && ((const char *)(uintptr_t)p)[len - 1] != '\n') fputc('\n', stderr);
}

// ------------------------------------------------------------------ SVC dispatch
static int trace_svc = -1;

static void svc_impl(Cpu *c, uint32_t imm, uint64_t pc);

static _Atomic uint64_t svc_wait_ns[32][0x80], svc_calls[32][0x80];
static int prof_svc = -1;

static void svc_entry(Cpu *c, uint32_t imm, uint64_t pc);

// The game's threads: those in one svc for longer than svc_ns, with its arguments, caller and what they wait on, and
// where each of the others is (its guest lr; core 0's holder on Android). No lock (a stuck thread may hold g_klock):
// the list only grows during a boot. Also from the freeze watchdog (vulkan/watchdog.c), once no frame finishes
// (from BOTWRecomp f5d7acf).
void kernel_log_threads(uint64_t svc_ns) {
    uint64_t now = plat_now_ns();
    LOG("[watchdog] threads:\n");
    for (KThread *t = g_threads; t; t = t->anext) {
        if (t->finished) continue;
        uint32_t n = t->svc_now;
#ifdef __ANDROID__
        const char *c0 = t->core0_held ? ", holds core 0" : "";
#else
        const char *c0 = "";
#endif
        if (n && now - t->svc_since > svc_ns)
            LOG("[watchdog]  t%llu prio %d core %d: svc %02x for %.1f s (%llx, %llx, %llx, %llx) from %llx; wait kind %d addr %llx%s\n",
                (unsigned long long)t->id, t->prio, __atomic_load_n(&t->core, __ATOMIC_RELAXED), n - 1,
                (now - t->svc_since) / 1e9, (unsigned long long)t->svc_args[0], (unsigned long long)t->svc_args[1],
                (unsigned long long)t->svc_args[2], (unsigned long long)t->svc_args[3],
                (unsigned long long)t->svc_lr, (int)t->wait_kind, (unsigned long long)t->wait_addr, c0);
        else
            LOG("[watchdog]  t%llu prio %d core %d: running%s, pc %llx lr %llx%s\n", (unsigned long long)t->id, t->prio,
                __atomic_load_n(&t->core, __ATOMIC_RELAXED), n ? " (short svc)" : "", (unsigned long long)t->cpu.pc,
                (unsigned long long)t->cpu.x[30], c0);
    }
}

// LARECOMP_WATCHDOG=<seconds>: every that many seconds, kernel_log_threads - for hangs.
static void *watchdog_main(void *arg) {
    uint64_t every = (uint64_t)(uintptr_t)arg;
    for (;;) {
        sleep((unsigned)every);
        kernel_log_threads(every * 1000000000ull);
    }
    return NULL;
}

static void watchdog_start(void) {
    static int started;
    const char *e = getenv("LARECOMP_WATCHDOG");
    if (started || !e || atoi(e) <= 0) return;
    started = 1;
    pthread_t th;
    pthread_create(&th, NULL, watchdog_main, (void *)(uintptr_t)atoi(e));
    pthread_detach(th);
}

// LARECOMP_TEST_CRASH=<seconds> (a test of the crash report, dispatch.c rt_fatal_trace): that long after start, the
// next two of the game's threads to make an SVC write to address 0 - a fault with a guest context, as a crash in the
// game's code would be, and two at once as in issue #24 (the report gate).
static void test_crash(void) {
    static int64_t at = -1;
    static int n;
    if (at < 0) {
        const char *e = getenv("LARECOMP_TEST_CRASH");
        at = e && atoi(e) > 0 ? (int64_t)(plat_now_ns() + (uint64_t)atoi(e) * 1000000000ull) : 0;
    }
    if (!at || plat_now_ns() < (uint64_t)at || __atomic_fetch_add(&n, 1, __ATOMIC_SEQ_CST) >= 2) return;
    LOG("[kernel] LARECOMP_TEST_CRASH: a write to address 0 on t%llu\n", (unsigned long long)(t_cur ? t_cur->id : 0));
    *(volatile uint32_t *)(uintptr_t)0 = 0;
}

uint64_t g_present_tid;  // (nvn/objects.c: the guest thread that presents)
uint64_t g_sync_tid;     // (nvn/objects.c: the guest thread that last waited on a fence)
void rt_svc(Cpu *c, uint32_t imm, uint64_t pc) {
    rt_unwind_point();
    test_crash();
    KThread *me = c->thread ? (KThread *)c->thread : t_cur;
#ifdef __ANDROID__
    kernel_preempt_point();
    bool blocks = svc_blocks(imm);
    if (blocks && imm == 0x0B && (int64_t)c->x[0] <= 0 && c0_yield_noop(me, (int64_t)c->x[0])) blocks = false;
    if (me && blocks) {
        me->svc_since = plat_now_ns();
        for (int i = 0; i < 4; i++) me->svc_args[i] = c->x[i];
        me->svc_lr = c->x[30];
        me->svc_now = imm + 1;
    }
    bool traced = blocks && me && me->id == g_present_tid;  // (LARECOMP_FRAME_TIMELINE: the presenting thread's waits)
    extern void vk_tl(const char *what, uint64_t a, uint64_t b);
    bool traced_sync = blocks && me && !traced && me->id == g_sync_tid;  // (and the fence-waiting thread's)
    if (traced_sync) {  // (its yields: the first of a run only - it spins on them)
        static bool yielding;
        bool y = imm == 0xb;
        if (y && !yielding) vk_tl("sync thread: yielding (lr, core)", c->x[30], (uint64_t)__atomic_load_n(&me->core, __ATOMIC_ACQUIRE));
        if (y) traced_sync = false;
        yielding = y;
    }
    if (traced) vk_tl("game: blocking svc (number, lr)", imm, c->x[30]);
    if (traced_sync) vk_tl("sync thread: blocking svc (number, lr)", imm, c->x[30]);
    if (blocks) core0_release(me);
    svc_entry(c, imm, pc);
    if (blocks) core0_acquire(me);
    if (traced) vk_tl("game: blocking svc end (number)", imm, 0);
    if (traced_sync) vk_tl("sync thread: blocking svc end (number)", imm, 0);
    kernel_preempt_point();
    if (me && blocks) me->svc_now = 0;
#else
    if (me) {
        me->svc_since = plat_now_ns();
        for (int i = 0; i < 4; i++) me->svc_args[i] = c->x[i];
        me->svc_lr = c->x[30];
        me->svc_now = imm + 1;
    }
    svc_entry(c, imm, pc);
    if (me) me->svc_now = 0;
#endif
    rt_unwind_point();
}

static void svc_entry(Cpu *c, uint32_t imm, uint64_t pc) {
    if (prof_svc < 0) prof_svc = ENV("LARECOMP_PROF_SVC") != NULL;
    if (prof_svc && imm < 0x80) {
        uint64_t a0 = c->x[0], a1 = c->x[1], a2 = c->x[2], a3 = c->x[3], lr = c->x[30];
        uint32_t h0 = imm == 0x18 && a2 ? *(uint32_t *)(uintptr_t)a1 : 0;
        uint64_t t0 = plat_now_ns();
        svc_impl(c, imm, pc);
        uint64_t dt = plat_now_ns() - t0;
        static _Atomic int nslow;
        static long watch_tid = -2, watch_tid2 = -1;  // LARECOMP_PROF_SVC_TID=<id>[+<id>]: those threads' every SVC
        if (watch_tid == -2) {
            const char *e = ENV("LARECOMP_PROF_SVC_TID");
            watch_tid = e ? strtol(e, (char **)&e, 10) : -1;
            if (e && *e == '+') watch_tid2 = atol(e + 1);
        }
        static uint64_t from = ~0ull;  // LARECOMP_PROF_SVC_FROM=<s>: the watched threads from that many seconds in
        if (from == ~0ull) from = t0 + (ENV("LARECOMP_PROF_SVC_FROM") ? (uint64_t)atol(ENV("LARECOMP_PROF_SVC_FROM")) * 1000000000ull : 0);
        bool watched = t_cur && ((long)t_cur->id == watch_tid || (long)t_cur->id == watch_tid2) && t0 >= from;
        static uint64_t watch_key = ~0ull;  // LARECOMP_PROF_SVC_KEY=<hex>: who signals that condition variable key
        if (watch_key == ~0ull) watch_key = ENV("LARECOMP_PROF_SVC_KEY") ? strtoull(ENV("LARECOMP_PROF_SVC_KEY"), NULL, 16) : 0;
        bool sig = watch_key && imm == 0x1d && a0 == watch_key;
        if ((watched || sig || (watch_tid < 0 && !watch_key && dt > 10000000 && imm != 0x0b && imm != 0x1c)) && nslow < 20000) {
            nslow++;
            uint64_t st[4] = {0}, fp = c->x[29];  // (callers: the frame pointer chain, 4 deep)
            for (int k = 0; k < 4 && rt_in_guest(fp, 16) && !(fp & 7); k++) {
                st[k] = *(const uint64_t *)(uintptr_t)(fp + 8);
                fp = *(const uint64_t *)(uintptr_t)fp;
            }
            LOG("[slow] t%llu/%x svc%02x %.3fms at %.3f a=%llx,%llx,%llx,%llx h0=%x lr=%llx up=%llx,%llx,%llx,%llx\n",
                (unsigned long long)(t_cur ? t_cur->id : 0), t_cur ? t_cur->handle : 0, imm, dt / 1e6, t0 / 1e6, (unsigned long long)a0, (unsigned long long)a1,
                (unsigned long long)a2, (unsigned long long)a3, h0, (unsigned long long)lr, (unsigned long long)st[0],
                (unsigned long long)st[1], (unsigned long long)st[2], (unsigned long long)st[3]);
        }
        unsigned tid = t_cur ? (unsigned)(t_cur->id & 31) : 31;
        svc_wait_ns[tid][imm] += dt;
        svc_calls[tid][imm]++;
        static _Atomic uint64_t last;
        uint64_t now = plat_now_ns();
        if (now - last > 2000000000ull) {
            last = now;
            for (int t = 0; t < 32; t++) {
                int any = 0;
                for (int i = 0; i < 0x80; i++)
                    if (svc_calls[t][i]) {
                        if (!any) { LOG("[svcprof] t%d", t); any = 1; }
                        LOG(" %02x:%llu/%llums", i, (unsigned long long)svc_calls[t][i], (unsigned long long)(svc_wait_ns[t][i] / 1000000));
                        svc_calls[t][i] = 0; svc_wait_ns[t][i] = 0;
                    }
                if (any) LOG("\n");
            }
        }
        return;
    }
    if (trace_svc < 0) trace_svc = getenv("LARECOMP_TRACE_SVC") != NULL;
    if (!trace_svc) return svc_impl(c, imm, pc);
    uint64_t in[4] = {c->x[0], c->x[1], c->x[2], c->x[3]};
    svc_impl(c, imm, pc);
    LOG("[svc] %02x(%llx, %llx, %llx, %llx) -> %llx %llx %llx  @%llx\n", imm, in[0], in[1], in[2], in[3], c->x[0],
        c->x[1], c->x[2], pc);
}

static void svc_impl(Cpu *c, uint32_t imm, uint64_t pc) {
    uint64_t *x = c->x;
    switch (imm) {
    case 0x01: {  // SetHeapSize
        uint64_t size = x[1];
        if (size > HEAP_MAX) { x[0] = R_OUT_OF_RESOURCE; break; }
        heap_size = size;
        region_remove(HEAP_BASE);
        if (size) region_add(HEAP_BASE, size, 5, 3);
#ifdef __ANDROID__
        {   // the heap as GPU memory where the driver allows it (nvn/vulkan/exec.c vk_heap_place), before the game writes it
            extern bool vk_heap_place(uint64_t size);
            LOG("[kernel] SetHeapSize %llu MB\n", (unsigned long long)(size >> 20));
            vk_heap_place(size);
        }
#endif
        x[0] = R_OK;
        x[1] = HEAP_BASE;
        break;
    }
    case 0x02: case 0x03: x[0] = R_OK; break;  // SetMemoryPermission / SetMemoryAttribute
    case 0x04:  // MapMemory(dst, src, size): src is inaccessible while mapped, so copying is equivalent
        // (an address outside the guest window, as a null stack from an allocation the game didn't check (issue #31),
        // is the kernel's InvalidAddress, not a copy from it)
        if (!guest_range_ok(x[0], x[2]) || !guest_range_ok(x[1], x[2])) {
            LOG("[kernel] MapMemory dst=%llx src=%llx size=%llx: outside the guest's memory\n",
                (unsigned long long)x[0], (unsigned long long)x[1], (unsigned long long)x[2]);
            x[0] = R_INVALID_ADDRESS;
            break;
        }
        pthread_mutex_lock(&g_alias_map_lock);
        memcpy((void *)x[0], (void *)x[1], x[2]);
        region_add(x[0], x[2], 0xB, 3);
        pthread_mutex_unlock(&g_alias_map_lock);
        x[0] = R_OK;
        break;
    case 0x05:  // UnmapMemory(dst, src, size): copy back
        if (!guest_range_ok(x[0], x[2]) || !guest_range_ok(x[1], x[2])) {
            LOG("[kernel] UnmapMemory dst=%llx src=%llx size=%llx: outside the guest's memory\n",
                (unsigned long long)x[0], (unsigned long long)x[1], (unsigned long long)x[2]);
            x[0] = R_INVALID_ADDRESS;
            break;
        }
        memcpy((void *)x[1], (void *)x[0], x[2]);
        region_remove(x[0]);
        x[0] = R_OK;
        break;
    case 0x06:  // QueryMemory(out_info, _, addr)
        query_memory(x[2], x[0]);
        x[0] = R_OK;
        x[1] = 0;
        break;
    case 0x07: LOG("ExitProcess\n"); exit(0);
    case 0x08: {  // CreateThread(_, entry, arg, stack_top, prio, core)
        int core = (int32_t)x[5];
        if (core != -2 && (core < 0 || core > 3)) { x[0] = R_INVALID_CORE; break; }
        KThread *t = thread_new(x[1], x[2], x[3], (int)x[4], (int)(int32_t)x[5]);
        t->handle = kernel_new_handle(&t->obj);
#ifdef __ANDROID__
        LOG("[kernel] CreateThread entry=%llx arg=%llx stack=%llx prio=%d core=%d -> %x (by %x)\n", x[1], x[2], x[3],
            (int)x[4], (int)(int32_t)x[5], t->handle, t_cur ? t_cur->handle : 0);
#else
        LOG("[kernel] CreateThread entry=%llx stack=%llx prio=%d -> %x\n", x[1], x[3], (int)x[4], t->handle);
#endif
        x[0] = R_OK;
        x[1] = t->handle;
        break;
    }
    case 0x09: {  // StartThread
        KObject *o = handle_get((uint32_t)x[0]);
        if (!o || o->type != KOBJ_THREAD) { x[0] = R_INVALID_HANDLE; break; }
        thread_start((KThread *)o);
        x[0] = R_OK;
        break;
    }
    case 0x0A: longjmp(t_cur->unwind, 1);  // ExitThread: back to thread_main, which signals the thread object
    case 0x0B: {  // SleepThread (in slices of at most 50 ms: a reboot doesn't wait out a long sleep)
        int64_t ns = (int64_t)x[0];
        if (ns <= 0) {
            // A yield returns at once, without the host's: TOTK's job workers spin on yields, ~13000 every 2 s each, and a
            // host sched_yield took ~30 us on average - each look at the job queue came that much later (A/B: +6.2% fps
            // in the Great Sky Island's woods, 2026-10-31). On core 0 the yield still hands the core on (its queue,
            // svc_blocks). LARECOMP_HOST_YIELD=1: the host's yield as before; =2: off core 0 only skipped.
#ifdef __ANDROID__
            static int host_yield = -1;
            if (host_yield < 0) host_yield = getenv("LARECOMP_HOST_YIELD") ? atoi(getenv("LARECOMP_HOST_YIELD")) : 0;
            extern int vk_ab(const char *what);
            int ab = vk_ab("yieldall");
            bool c0 = t_cur && __atomic_load_n(&t_cur->core, __ATOMIC_ACQUIRE) == 0;
            if (host_yield != 1 && (!c0 || (ab < 0 ? host_yield == 0 : ab == 1))) break;
#endif
            sched_yield();
            break;
        }
        for (uint64_t end = plat_now_ns() + (uint64_t)ns, now; !g_rt_unwind && (now = plat_now_ns()) < end;) {
            uint64_t d = end - now < 50000000 ? end - now : 50000000;
            struct timespec ts = {(time_t)(d / 1000000000), (long)(d % 1000000000)};
            nanosleep(&ts, NULL);
            g_blocked_ns += plat_now_ns() - now;
        }
        break;
    }
    case 0x0C: {  // GetThreadPriority(_, handle)
        KObject *o = handle_get((uint32_t)x[1]);
        x[0] = o ? R_OK : R_INVALID_HANDLE;
        x[1] = o ? (uint64_t)((KThread *)o)->prio : 0;
        break;
    }
    case 0x0D: {  // SetThreadPriority
        KObject *o = handle_get((uint32_t)x[0]);
        if (o) __atomic_store_n(&((KThread *)o)->prio, (int)x[1], __ATOMIC_RELAXED);
        x[0] = o ? R_OK : R_INVALID_HANDLE;
        break;
    }
    case 0x0E: {  // GetThreadCoreMask(_, _, handle)
        pthread_mutex_lock(&g_klock);
        KObject *o = handle_get((uint32_t)x[2]);
        bool valid = o && o->type == KOBJ_THREAD;
        x[0] = valid ? R_OK : R_INVALID_HANDLE;
        x[1] = valid ? (uint64_t)(int64_t)((KThread *)o)->ideal_core : 0;
        x[2] = valid ? ((KThread *)o)->core_mask : 0;
        pthread_mutex_unlock(&g_klock);
        break;
    }
    case 0x0F: {  // SetThreadCoreMask(handle, ideal_core, affinity_mask)
        pthread_mutex_lock(&g_klock);
        KObject *o = handle_get((uint32_t)x[0]);
        if (!o || o->type != KOBJ_THREAD) {
            pthread_mutex_unlock(&g_klock);
            x[0] = R_INVALID_HANDLE;
            break;
        }
        KThread *t = (KThread *)o;
        int old_core = __atomic_load_n(&t->core, __ATOMIC_ACQUIRE);
        uint32_t result = thread_set_core_mask(t, (int32_t)x[1], x[2]);
        if (ENV("LARECOMP_LOG_AFFINITY"))
            LOG("[kernel] SetThreadCoreMask handle=%x core=%d mask=%llx by t%llu lr=%llx -> t%llu core %d->%d result=%x\n",
                (unsigned)x[0], (int)(int32_t)x[1], (unsigned long long)x[2],
                (unsigned long long)t_cur->id, (unsigned long long)c->x[30], (unsigned long long)t->id,
                old_core, __atomic_load_n(&t->core, __ATOMIC_ACQUIRE), result);
        pthread_mutex_unlock(&g_klock);
        x[0] = result;
        break;
    }
    case 0x10: x[0] = __atomic_load_n(&t_cur->core, __ATOMIC_ACQUIRE); break;  // GetCurrentProcessorNumber
    case 0x11: case 0x12: case 0x17: {  // SignalEvent / ClearEvent / ResetSignal
        pthread_mutex_lock(&g_klock);
        KObject *o = handle_get((uint32_t)x[0]);
        if (!o) x[0] = R_INVALID_HANDLE;
        else {
            KObject *ev = o->type == KOBJ_EVENT ? o : NULL;
            if (!ev) x[0] = R_INVALID_HANDLE;
            else {
                if (imm == 0x11) kernel_signal(ev);
                else if (imm == 0x17 && !ev->signaled) { x[0] = R_INVALID_STATE; pthread_mutex_unlock(&g_klock); break; }
                else ev->signaled = false;
                x[0] = R_OK;
            }
        }
        pthread_mutex_unlock(&g_klock);
        break;
    }
    case 0x13: {  // MapSharedMemory(handle, addr, size, perm)
        KObject *o = handle_get((uint32_t)x[0]);
        if (!o || o->type != KOBJ_SHMEM) { x[0] = R_INVALID_HANDLE; break; }
        KSharedMem *s = (KSharedMem *)o;
        pthread_mutex_lock(&g_alias_map_lock);
        memset((void *)x[1], 0, x[2]);
        s->guest_addr = x[1];  // HLE services write straight into the guest's mapping
        region_add(x[1], x[2], 6, 3);
        pthread_mutex_unlock(&g_alias_map_lock);
        if (s->on_map) s->on_map(s);
        x[0] = R_OK;
        break;
    }
    case 0x14: region_remove(x[1]); x[0] = R_OK; break;  // UnmapSharedMemory
    case 0x15: {  // CreateTransferMemory(_, addr, size, perm)
        KTransferMem *t = calloc(1, sizeof *t);
        t->obj.type = KOBJ_TMEM;
        t->addr = x[1];
        t->size = x[2];
        x[0] = R_OK;
        x[1] = kernel_new_handle(&t->obj);
        break;
    }
    case 0x16:  // CloseHandle
        pthread_mutex_lock(&g_klock);
        handle_close((uint32_t)x[0]);
        pthread_mutex_unlock(&g_klock);
        x[0] = R_OK;
        break;
    case 0x18: {  // WaitSynchronization(_, handles, count, timeout)
        int32_t idx = -1;
        x[0] = svc_wait_synchronization(x[1], (int32_t)x[2], (int64_t)x[3], &idx);
        x[1] = (uint32_t)idx;
        break;
    }
    case 0x19: {  // CancelSynchronization
        pthread_mutex_lock(&g_klock);
        KObject *o = handle_get((uint32_t)x[0]);
        if (o && o->type == KOBJ_THREAD) {
            ((KThread *)o)->cancel = true;
            wake((KThread *)o);
            x[0] = R_OK;
        } else x[0] = R_INVALID_HANDLE;
        pthread_mutex_unlock(&g_klock);
        break;
    }
    case 0x1A: x[0] = svc_arbitrate_lock((uint32_t)x[0], x[1], (uint32_t)x[2]); break;
    case 0x1B: x[0] = svc_arbitrate_unlock(x[0]); break;
    case 0x1C: x[0] = svc_wait_process_wide_key(x[0], x[1], (uint32_t)x[2], (int64_t)x[3]); break;
    case 0x1D: svc_signal_process_wide_key(x[0], (int32_t)x[1]); x[0] = R_OK; break;
    case 0x1E: x[0] = rt_ticks(); break;
    case 0x1F: {  // ConnectToNamedPort(_, name)
        uint32_t h = ipc_connect_named_port((const char *)(uintptr_t)x[1]);
        x[0] = h ? R_OK : R_NOT_FOUND;
        x[1] = h;
        break;
    }
    case 0x21: x[0] = ipc_handle_request(c, (uint32_t)x[0]); break;  // SendSyncRequest
    case 0x22: {  // SendSyncRequestWithUserBuffer(buf, size, handle)
        uint64_t saved = c->tpidrro;
        c->tpidrro = x[0];
        x[0] = ipc_handle_request(c, (uint32_t)x[2]);
        c->tpidrro = saved;
        break;
    }
    case 0x24: x[0] = R_OK; x[1] = 0x81; break;  // GetProcessId
    case 0x25: {  // GetThreadId(_, handle)
        KObject *o = handle_get((uint32_t)x[1]);
        x[0] = o ? R_OK : R_INVALID_HANDLE;
        x[1] = o ? ((KThread *)o)->id : 0;
        break;
    }
    case 0x26:  // Break
        if (x[0] & 0x80000000u) { LOG("[kernel] Break notification %llx\n", x[0]); x[0] = R_OK; break; }
        {   // what failed: the 4-byte info is the Result an abort carries; the callers by the frame pointers
            if (x[2] == 4 && rt_in_guest(x[1], 4))
                LOG("[kernel] svcBreak: result %#x (module %u, description %u)\n", *u32p(x[1]), *u32p(x[1]) & 0x1FF,
                    (*u32p(x[1]) >> 9) & 0x1FFF);
            LOG("[kernel] svcBreak: lr %llx, callers", (unsigned long long)x[30]);
            uint64_t fp = x[29];
            for (int i = 0; i < 12 && rt_in_guest(fp, 16) && !(fp & 7); i++, fp = *(uint64_t *)(uintptr_t)fp)
                LOG(" %llx", (unsigned long long)*(uint64_t *)(uintptr_t)(fp + 8));
            LOG("\n");
        }
        FATAL("svcBreak(reason=%llx, info=%llx, size=%llx) at %llx\n", x[0], x[1], x[2], pc);
    case 0x27: debug_string(x[0], x[1]); x[0] = R_OK; break;
    case 0x29: {  // GetInfo(_, id0, handle, id1)
        uint32_t id0 = (uint32_t)x[1];
        uint64_t v = 0;
        uint32_t r = R_OK;
        switch (id0) {
        case 0: {  // core mask (the NPDM says cores 0-2, 0x7; 0x7 changed none of BOTW's heap budgets).
                   // LARECOMP_CORE_MASK=<hex> (test)
            static uint64_t m;
            if (!m) m = getenv("LARECOMP_CORE_MASK") ? strtoull(getenv("LARECOMP_CORE_MASK"), NULL, 16) : 0xF;
            v = m;
            break;
        }
        case 1: v = 0xFFFFFFFFFFFFFFFFull; break;
        case 2: v = ALIAS_BASE; break;
        case 3: v = ALIAS_SIZE; break;
        case 4: v = HEAP_BASE; break;
        case 5: v = HEAP_MAX; break;
        case 6: case 21: {  // application memory (3.2 GB, as on hardware); LARECOMP_TOTAL_MEM=<hex bytes> (test)
            static uint64_t tot = 0;
            if (!tot) tot = getenv("LARECOMP_TOTAL_MEM") ? strtoull(getenv("LARECOMP_TOTAL_MEM"), NULL, 16) : 0xCD500000ull;
            v = tot;
            static int nlog;
            if (nlog++ < 8) LOG("[kernel] GetInfo total memory -> %#llx\n", (unsigned long long)v);
            break;
        }
        case 7: case 22: {  // used: the heap + the rest (code, data, stacks); LARECOMP_USED_EXTRA=<hex bytes> (test)
            static uint64_t extra = ~0ull;
            if (extra == ~0ull) extra = getenv("LARECOMP_USED_EXTRA") ? strtoull(getenv("LARECOMP_USED_EXTRA"), NULL, 16) : 0x4000000;
            v = heap_size + extra;
            static int nlog;
            if (nlog++ < 8) LOG("[kernel] GetInfo used memory -> %#llx (heap %#llx)\n", (unsigned long long)v, (unsigned long long)heap_size);
            break;
        }
        case 8: v = 0; break;
        case 9: v = 0; break;
        case 11: v = ((uint64_t)arc4random() << 32) | arc4random(); break;
        case 12: v = GUEST_LO; break;
        case 13: v = GUEST_HI - GUEST_LO; break;
        case 14: v = STACK_BASE; break;
        case 15: v = STACK_SIZE; break;
        // SystemResourceSizeTotal / Used: the NPDM's. TOTK's SDK checks the total before setting up VammManager (its
        // virtual address memory, over the alias region: MapPhysicalMemory below), and its game allocates address
        // regions without asking - with 0 here, VammManager::AllocateAddressRegion ran on a manager never made
        case 16: v = g_system_resource_size; break;
        case 17: v = 0; break;
        case 18: v = g_program_id; break;  // program id (main.npdm)
        // UserExceptionContextAddress: a zeroed page at the top of the TLS region (BOTW 1.8.2's SDK passes it to
        // SetDyingMessageRegion, which needs it non-null - SavageWindRecomp); AliasRegionExtraSize (HOS 18+): none
        case 20: v = TLS_BASE + TLS_SIZE - 0x1000; break;
        case 28: v = 0; break;
        default: r = R_INVALID_ENUM; LOG("[kernel] GetInfo unknown id %u/%llu\n", id0, x[3]);
        }
        x[0] = r;
        x[1] = v;
        break;
    }
    case 0x2C:  // MapPhysicalMemory(addr, size): Horizon maps only the unmapped pages and preserves already-mapped pages
                // (credit: valentderah/totk-pc-recomp runtime/memory.c - TotK's heaps grow by re-mapping ranges they partly
                // own; UnmapPhysicalMemory already discards unmapped pages).
        pthread_mutex_lock(&g_alias_map_lock);
#ifdef __ANDROID__
        { extern void vk_vamm_before_map(uint64_t addr, uint64_t size); vk_vamm_before_map(x[0], x[1]); }
#endif
        region_add(x[0], x[1], PHYSICAL, 3);
        pthread_mutex_unlock(&g_alias_map_lock);
        x[0] = R_OK;
        break;
    case 0x2D:  // UnmapPhysicalMemory(addr, size): any range of what was mapped, its memory given back
        pthread_mutex_lock(&g_alias_map_lock);
        region_remove_physical(x[0], x[1]);
        plat_discard(x[0], x[1]);
        pthread_mutex_unlock(&g_alias_map_lock);
        x[0] = R_OK;
        break;
    case 0x34: x[0] = svc_wait_for_address(x[0], (uint32_t)x[1], (int32_t)x[2], (int64_t)x[3]); break;
    case 0x35: x[0] = svc_signal_to_address(x[0], (uint32_t)x[1], (int32_t)x[2], (int32_t)x[3]); break;
    case 0x45: {  // CreateEvent -> w1 writable, w2 readable
        KObject *ev = calloc(1, sizeof *ev);
        ev->type = KOBJ_EVENT;
        x[0] = R_OK;
        x[1] = kernel_new_handle(ev);
        x[2] = kernel_new_handle(ev);
        if (ENV("LARECOMP_PROF_SVC")) LOG("[evt] guest w=%llx r=%llx lr=%llx\n", (unsigned long long)x[1], (unsigned long long)x[2], (unsigned long long)x[30]);
        break;
    }
    default:
        FATAL("unimplemented svc 0x%x at %llx (x0=%llx x1=%llx x2=%llx)\n", imm, pc, x[0], x[1], x[2]);
    }
}

// Reboot, step 1: stop every guest thread (see rt_unwind_point) and join it. `idle` keeps the window responsive.
void kernel_stop_threads(void (*idle)(void)) {
    g_rt_unwind = 1;
    uint64_t t0 = plat_now_ns(), logged = t0;
    for (;;) {
        int live = 0;
        pthread_mutex_lock(&g_klock);
        for (KThread *t = g_threads; t; t = t->anext)
            if (t->started && !t->finished) { live++; wake(t); }
        pthread_once(&g_nothread_once, nothread_cond_init);
        pthread_cond_broadcast(&g_nothread_cond);
        pthread_mutex_unlock(&g_klock);
#ifdef __ANDROID__
        pthread_mutex_lock(&c0_m);
        pthread_cond_broadcast(&c0_cv);
        pthread_mutex_unlock(&c0_m);
#endif
        if (!live) break;
        uint64_t now = plat_now_ns();
        if (now - logged > 3000000000ull) {  // (a thread that never reaches a safe point: who and where)
            logged = now;
            LOG("[reboot] still waiting for %d guest threads after %llums:\n", live, (unsigned long long)((now - t0) / 1000000));
            for (KThread *t = g_threads; t; t = t->anext)
                if (t->started && !t->finished)
                    LOG("[reboot]   thread %llu (entry %llx) pc %llx lr %llx wait %d sync %d\n", (unsigned long long)t->id,
                        (unsigned long long)t->entry, (unsigned long long)t->cpu.pc, (unsigned long long)t->cpu.x[30],
                        t->wait_kind, t->in_sync_wait);
        }
        if (idle) idle();
        usleep(2000);
    }
    int n = 0;
    for (KThread *t = g_threads; t; t = t->anext)
        if (t->started) { pthread_join(t->host, NULL); n++; }
    LOG("[reboot] %d guest threads stopped in %llums\n", n, (unsigned long long)((plat_now_ns() - t0) / 1000000));
}

// Reboot, step 2 (threads stopped): a fresh kernel. Kernel objects are leaked rather than freed: host statics
// can still point at some (vi.c's vsync event, signalled by its host timer thread).
void kernel_reset(void) {
    pthread_mutex_lock(&g_klock);
#ifdef __ANDROID__
    pthread_mutex_lock(&c0_m);
    c0_head = c0_tail = c0_holder = NULL;
    c0_nevicted = 0;
    __atomic_fetch_and(&g_fnprof, ~2, __ATOMIC_SEQ_CST);
    pthread_mutex_unlock(&c0_m);
#endif
    for (KThread *t = g_threads, *next; t; t = next) {
        next = t->anext;
        pthread_cond_destroy(&t->cond);
#ifdef __ANDROID__
        free(t->dcache);
#endif
        free(t);
    }
    g_threads = NULL;
    g_waitlist = NULL;
    g_syncwaiters = NULL;
    memset(handles, 0, sizeof handles);
    nregions = 0;
    heap_size = 0;
    tls_next = TLS_BASE;
    next_thread_id = 0x50;
    g_rt_unwind = 0;
    pthread_mutex_unlock(&g_klock);
}

void kernel_init(void) {
    watchdog_start();
#ifdef __ANDROID__
    tls_next = TLS_BASE;
#endif
    // Reserve the heap, alias, stack, and TLS regions.
    region_add(TLS_BASE, TLS_SIZE, 0xC, 3);
    for (int i = 0; i < g_nmodules; i++) {
        Module *m = &g_modules[i];
        region_add(m->base + m->text_off, m->ro_off - m->text_off, 3, 5);
        region_add(m->base + m->ro_off, m->data_off - m->ro_off, 3, 1);
        region_add(m->base + m->data_off, m->size - m->data_off, 4, 3);
    }
}

KEvent *kernel_create_event_pair(uint32_t *w, uint32_t *r) {
    KObject *ev = calloc(1, sizeof *ev);
    ev->type = KOBJ_EVENT;
    *w = kernel_new_handle(ev);
    *r = kernel_new_handle(ev);
    if (ENV("LARECOMP_PROF_SVC")) { const char *s = plat_symbol((uint64_t)(uintptr_t)__builtin_return_address(0), NULL); LOG("[evt] hle w=%x r=%x from %s\n", *w, *r, s ? s : "?"); }
    return ev;
}

KSharedMem *kernel_create_shared_memory(uint64_t size, void (*on_map)(KSharedMem *), uint32_t *handle) {
    KSharedMem *s = calloc(1, sizeof *s);
    s->obj.type = KOBJ_SHMEM;
    s->size = size;
    s->on_map = on_map;
    *handle = kernel_new_handle(&s->obj);
    return s;
}
