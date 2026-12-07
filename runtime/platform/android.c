// Android host layer (runtime/platform.h), arm64. Based on linux.c; what differs:
// - the guest window goes wherever the app process has room (android/common/guest_window.h) instead of a fixed
//   address: an app process is forked from the zygote, with its libraries already mapped, and can't re-exec itself;
// - stdout / stderr go to logcat (tag TOTKRecompAndroid);
// - no execinfo: backtraces through the unwinder; no re-exec.
#define _GNU_SOURCE
#include <SDL3/SDL.h>
#include <android/log.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <jni.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdarg.h>
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/ucontext.h>
#include <time.h>
#include <unistd.h>
#include <unwind.h>

#include "../paths.h"
#include "adpf_policy.h"
#include "../platform.h"
#include "../rt.h"
#include "../settings.h"
#include "../../android/common/guest_window.h"

uint64_t g_guest_lo;  // the window's start (rt.h GUEST_LO), set by plat_reserve_guest before main()
uint64_t g_heap_base, g_heap_max = HEAP_MAX_DEFAULT;
bool g_heap_relocated;

// ---- the log in a file as well (Settings > Prelaunch > Driver compatibility, to send with a report; from
// LASRecompAndroid): totkrecomp-log.txt in the folder the player picked (TOTKRecompAndroidActivity.openLog, the run
// before's kept beside it), else <data root>/totkrecomp.log (Android lets only adb read there). The first lines (before
// the setting is read, or a later switch on) wait in a buffer, so the file starts with the driver's and the GPU's lines.
static pthread_mutex_t g_logf_lock = PTHREAD_MUTEX_INITIALIZER;
static FILE *g_logf;
static bool g_logf_in_folder;               // g_logf is in the picked folder (else the data root)
static bool g_folder_started, g_root_started;  // this run's file was made there (a later switch on appends)
static char g_early[64 << 10];
static size_t g_early_n;

static void log_file_line(const char *line) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    struct tm tm;
    localtime_r(&ts.tv_sec, &tm);
    char stamp[24];
    int sn = snprintf(stamp, sizeof stamp, "%02d:%02d:%02d.%03ld ", tm.tm_hour, tm.tm_min, tm.tm_sec, ts.tv_nsec / 1000000);
    size_t ln = strlen(line);
    pthread_mutex_lock(&g_logf_lock);
    if (g_logf) {
        fprintf(g_logf, "%s%s\n", stamp, line);
        fflush(g_logf);
    } else if (!g_folder_started && !g_root_started && g_early_n + (size_t)sn + ln + 1 <= sizeof g_early) {
        memcpy(g_early + g_early_n, stamp, (size_t)sn);
        memcpy(g_early + g_early_n + sn, line, ln);
        g_early_n += (size_t)sn + ln;
        g_early[g_early_n++] = '\n';
    }
    pthread_mutex_unlock(&g_logf_lock);
}

// The fastest refresh rate the screen offers at its current resolution (TOTKRecompAndroidActivity.maxRefreshRate;
// SDL registers only the current mode): 0 unknown. (from BOTWRecomp 8964997)
float plat_max_refresh_hz(void) {
    JNIEnv *env = (JNIEnv *)SDL_GetAndroidJNIEnv();
    jobject act = (jobject)SDL_GetAndroidActivity();
    if (!env || !act) return 0;
    float hz = 0;
    jclass c = (*env)->GetObjectClass(env, act);
    jmethodID m = (*env)->GetStaticMethodID(env, c, "maxRefreshRate", "()F");
    if (m) hz = (*env)->CallStaticFloatMethod(env, c, m);
    if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); hz = 0; }
    (*env)->DeleteLocalRef(env, c);
    (*env)->DeleteLocalRef(env, act);
    return hz;
}

static int picked_folder_log(bool first) {  // TOTKRecompAndroidActivity.openLog: a descriptor, -1 without a usable folder
    JNIEnv *env = (JNIEnv *)SDL_GetAndroidJNIEnv();
    jobject act = (jobject)SDL_GetAndroidActivity();
    if (!env || !act) return -1;
    int fd = -1;
    jclass c = (*env)->GetObjectClass(env, act);
    jmethodID m = (*env)->GetStaticMethodID(env, c, "openLog", "(Z)I");
    if (m) fd = (*env)->CallStaticIntMethod(env, c, m, (jboolean)first);
    if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); fd = -1; }
    (*env)->DeleteLocalRef(env, c);
    (*env)->DeleteLocalRef(env, act);
    return fd;
}

// This run's log so far into a new file: the data root's file when there is one (the folder was picked later), else
// the lines kept from the start
static void log_file_begin(FILE *f, const char *root_file) {
    FILE *src = g_root_started ? fopen(root_file, "r") : NULL;
    if (src) {
        char b[16384];
        for (size_t n; (n = fread(b, 1, sizeof b, src)) > 0;) fwrite(b, 1, n, f);
        fclose(src);
    } else {
        fwrite(g_early, 1, g_early_n, f);
    }
    fflush(f);
}

void android_log_file(bool on) {
    char root[1100], root_prev[1100];
    snprintf(root, sizeof root, "%s/totkrecomp.log", rt_data_root());
    snprintf(root_prev, sizeof root_prev, "%s/totkrecomp-previous.log", rt_data_root());
    pthread_mutex_lock(&g_logf_lock);
    if (!on) {
        if (g_logf) fclose(g_logf);
        g_logf = NULL;
    } else if (!g_logf || !g_logf_in_folder) {  // (a folder picked while the data root's file is open: it moves)
        if (g_logf) fflush(g_logf);
        int fd = picked_folder_log(!g_folder_started);
        FILE *f = fd >= 0 ? fdopen(fd, "a") : NULL;
        if (fd >= 0 && !f) close(fd);
        if (f) {
            if (!g_folder_started) log_file_begin(f, root);
            if (g_logf) fclose(g_logf);
            g_logf = f;
            g_logf_in_folder = g_folder_started = true;
        } else if (!g_logf) {
            if (!g_root_started) rename(root, root_prev);  // (a crash's log survives the next start)
            g_logf = fopen(root, g_root_started ? "a" : "w");
            if (g_logf && !g_root_started) log_file_begin(g_logf, root);
            g_root_started |= g_logf != NULL;
            g_logf_in_folder = false;
        }
    }
    pthread_mutex_unlock(&g_logf_lock);
}

static void log_line(const char *line) {
    __android_log_write(ANDROID_LOG_INFO, "TOTKRecompAndroid", line);
    log_file_line(line);
}

// ---- logcat: the runtime logs with fprintf(stderr), as on the desktop; a thread forwards the lines
// LARECOMP_LOG_FILE=<absolute path>: every line also goes there (logcat drops lines when a debug frame logs thousands)
static void *log_pump(void *arg) {
    int fd = (int)(intptr_t)arg;
    char buf[4096];
    size_t n = 0;
    const char *path = getenv("LARECOMP_LOG_FILE");
    int out = path ? open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644) : -1;
    for (;;) {
        ssize_t r = read(fd, buf + n, sizeof buf - 1 - n);
        if (r <= 0) break;
        if (out >= 0 && write(out, buf + n, (size_t)r) < 0) { close(out); out = -1; }
        n += (size_t)r;
        char *start = buf, *nl;
        while ((nl = memchr(start, '\n', (size_t)(buf + n - start)))) {
            *nl = 0;
            log_line(start);
            start = nl + 1;
        }
        n = (size_t)(buf + n - start);
        memmove(buf, start, n);
        if (n == sizeof buf - 1) {  // (a line longer than the buffer: in pieces)
            buf[n] = 0;
            log_line(buf);
            n = 0;
        }
    }
    return NULL;
}

static void log_to_logcat(void) {
    static bool done;
    if (done) return;
    done = true;
    int p[2];
    if (pipe(p) != 0) return;
    setvbuf(stdout, NULL, _IOLBF, 0);
    setvbuf(stderr, NULL, _IOLBF, 0);
    dup2(p[1], STDOUT_FILENO);
    dup2(p[1], STDERR_FILENO);
    close(p[1]);
    pthread_t t;
    if (pthread_create(&t, NULL, log_pump, (void *)(intptr_t)p[0]) == 0) pthread_detach(t);
}

// ---- guest address space
// Called by runtime/main.c before main() with GUEST_LO / GUEST_HI, while the window has no place yet (GUEST_LO = 0):
// picks one (the lowest 4 GB-aligned free hole above 4 GB and below 2^39) and sets g_guest_lo. Called with a set
// window (it never moves while the process lives), it claims exactly that range, as on Linux.
bool plat_reserve_guest(uint64_t lo, uint64_t hi) {
    log_to_logcat();
    if (!g_guest_lo) {
        uint64_t base = gw_reserve(hi - lo, GW_ALIGN, GW_FLOOR, GW_VA_LIMIT);
        if (!base) {
            fprintf(stderr, "FATAL: no room for the guest window (%#llx bytes below 2^39)\n", (unsigned long long)(hi - lo));
            return false;
        }
        g_guest_lo = base;
        const char *app = getenv("LARECOMP_APP");  // (the activity: version, versionCode, phone, Android)
        if (app && *app) fprintf(stderr, "TOTKDroid %s\n", app);
        fprintf(stderr, "[android] guest window %#llx-%#llx\n", (unsigned long long)base, (unsigned long long)(base + hi - lo));
        const char *last = getenv("LARECOMP_LAST_EXIT");  // (the activity: ApplicationExitInfo)
        if (last && *last) fprintf(stderr, "[android] the last run ended: %s\n", last);
        // The crash report from here on, not only once the game's threads run (BOTWRecomp ed930d4): a custom driver
        // (RADV on an Xclipse, BOTW #234 #345 #383) crashed in the first frames, before the game loaded, and the log just
        // stopped. (The handler is process-wide; the game's threads install it again for their own signal stacks.)
        plat_crash_handler_install();
        plat_thread_unpin();  // keep process root & all inherited threads (Vulkan driver, workers, loaders) off prime core 7
        return true;
    }
    void *p = mmap((void *)(uintptr_t)lo, hi - lo, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
    if (p == MAP_FAILED) return false;
    if (p != (void *)(uintptr_t)lo) { munmap(p, hi - lo); return false; }
    return true;
}

static void twp_touch(uint64_t lo, uint64_t hi);  // (texture write protection, below)

typedef struct {
    uint64_t lo, hi;
    uint8_t *state;  // per block (1 << shift bytes): 0 not tracked (dirty), 1 read-only since asked, 2 written since
    uint8_t shift;   // 12 (4 KB) for alias / non-BDA; 19 (512 KB) for relocated Mali BDA heap
    bool broken;
} WtRegion;
#define MAX_WT_REGIONS 2
static WtRegion wt_regs[MAX_WT_REGIONS];
static atomic_int wt_nregs;
static void wt_lock(void);
static void wt_unlock(void);

static uint64_t wt_nblks(const WtRegion *r) {
    uint64_t blk = 1ull << r->shift;
    return ((r->hi - r->lo) + blk - 1) >> r->shift;
}

// Fresh zero pages over the static guest window (the old ones are released at once).
bool plat_reset_guest(uint64_t lo, uint64_t hi) {
    twp_touch(lo, hi);
    int nr = atomic_load_explicit(&wt_nregs, memory_order_acquire);
    if (nr > 0) {  // (fresh pages are writable: nothing tracked there any more)
        wt_lock();
        for (int i = 0; i < nr; i++) {
            WtRegion *r = &wt_regs[i];
            if (!r->state || lo >= r->hi || hi <= r->lo) continue;
            uint64_t a = lo < r->lo ? r->lo : lo, e = hi > r->hi ? r->hi : hi;
            uint64_t blk = 1ull << r->shift, p0 = (a - r->lo) >> r->shift;
            uint64_t p1 = ((e - r->lo) + blk - 1) >> r->shift, nb = wt_nblks(r);
            if (p1 > nb) p1 = nb;
            if (p1 > p0) memset(r->state + p0, 0, (size_t)(p1 - p0));
        }
        wt_unlock();
    }
    return mmap((void *)(uintptr_t)lo, hi - lo, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED,
                -1, 0) == (void *)(uintptr_t)lo;
}

void plat_commit(uint64_t addr, uint64_t size) { (void)addr; (void)size; }

// (madvise, not a fresh mmap as plat_reset_guest: TOTK maps and unmaps 128 KiB at a time, and each mmap inside the
// window would split it into more of the process's limited mappings; the window is private and anonymous, so the
// dropped pages read as zero. A range's partial pages at its ends are cleared by hand.)
void plat_discard(uint64_t addr, uint64_t size) {
    if (size) twp_touch(addr & ~0xFFFull, addr + size);
    extern bool vk_vamm_clear(uint64_t addr, uint64_t size);
    if (vk_vamm_clear(addr, size)) return;
    int nr = atomic_load_explicit(&wt_nregs, memory_order_acquire);
    if (nr > 0 && size) {
        wt_lock();
        for (int i = 0; i < nr; i++) {
            WtRegion *r = &wt_regs[i];
            if (!r->state || addr >= r->hi || addr + size <= r->lo) continue;
            uint64_t blk = 1ull << r->shift, nb = wt_nblks(r);
            uint64_t a = (addr < r->lo ? r->lo : addr) & ~0xFFFull, e = addr + size > r->hi ? r->hi : addr + size;
            uint64_t p1 = ((e - r->lo) + blk - 1) >> r->shift;
            if (p1 > nb) p1 = nb;
            for (uint64_t p = (a - r->lo) >> r->shift; p < p1; p++)
                if (r->state[p] == 1) r->state[p] = 0;
        }
        wt_unlock();
    }
    uint64_t pg = (uint64_t)sysconf(_SC_PAGESIZE), lo = (addr + pg - 1) & ~(pg - 1), hi = (addr + size) & ~(pg - 1);
    if (lo >= hi) {
        memset((void *)(uintptr_t)addr, 0, size);
        return;
    }
    memset((void *)(uintptr_t)addr, 0, lo - addr);
    memset((void *)(uintptr_t)hi, 0, addr + size - hi);
    if (madvise((void *)(uintptr_t)lo, hi - lo, MADV_DONTNEED) != 0) memset((void *)(uintptr_t)lo, 0, hi - lo);
}

// ---- page write tracking (plat_written_pages), for the copy mode of Qualcomm's driver: there the heap isn't GPU
// memory, so the vertex cache and the texture checks need to know what the CPU wrote (else every vertex and index
// buffer was copied each frame: ~90 MB, ~7 ms of the render thread). Linux has no GetWriteWatch: a page asked about
// is made read-only; the first write to it faults (crash_handler -> wt_fault), marks it written and makes it
// writable again. A page not asked about before counts as written. The OS's own writes into guest memory (pread)
// can't fault - they fail with EFAULT - so those make their pages writable first (plat_write_prepare).
// LARECOMP_NO_WRITE_TRACKING=1: off.
static uint64_t wt_lo, wt_hi;
static uint8_t *wt_state;  // per 4 KB page: 0 not tracked (counts as written), 1 read-only since asked, 2 written since
                           // (all three: tentative definitions, declared above plat_reset_guest)
// A write fault reopens the run of still-read-only pages around the faulting one, up to wt_frun pages each way
// (LARECOMP_WT_FAULT_RUN_KB, default 1024), in one mprotect instead of a page (and the next) per fault: fewer SIGSEGV round
// trips, and fewer splits of the driver's mapping of the memory (each page made writable alone in a read-only stretch
// leaves two more maps, which never merge again). From Swap2-Native's fault_run (Banana Native 6624426f, MIT). The pages
// of the run count as written (state 2), as the faulting one: the textures over them upload again at their next use.
static uint64_t wt_frun = 256;  // (pages)
// ---- page write tracking (plat_written_pages), supporting up to 2 disjoint regions (e.g. ALIAS + relocated Mali heap).
static atomic_flag wt_spin = ATOMIC_FLAG_INIT;  // (taken in the signal handler too: no mutex)
// Reopen contiguous runs of read-only write-tracked blocks around a faulting address (up to wt_frun_bytes each way,
// default 1024 KB; LARECOMP_WT_FAULT_RUN_KB) in one mprotect (from upstream 4fd9095 / Swap2-Native fault_run).
static uint64_t wt_frun_bytes = 1024ull * 1024ull;
static void wt_lock(void) { while (atomic_flag_test_and_set_explicit(&wt_spin, memory_order_acquire)) {} }
static void wt_unlock(void) { atomic_flag_clear_explicit(&wt_spin, memory_order_release); }

static WtRegion *wt_find_region(uint64_t a) {
    int nr = atomic_load_explicit(&wt_nregs, memory_order_acquire);
    for (int i = 0; i < nr; i++)
        if (wt_regs[i].state && a >= wt_regs[i].lo && a < wt_regs[i].hi) return &wt_regs[i];
    return NULL;
}

static WtRegion *wt_find_range(uint64_t addr, uint64_t size) {
    if (!size) return NULL;
    int nr = atomic_load_explicit(&wt_nregs, memory_order_acquire);
    for (int i = 0; i < nr; i++)
        if (wt_regs[i].state && addr >= wt_regs[i].lo && addr < wt_regs[i].hi && size <= wt_regs[i].hi - addr)
            return &wt_regs[i];
    return NULL;
}

void plat_write_tracking_enable(uint64_t lo, uint64_t hi) {
    if (getenv("LARECOMP_NO_WRITE_TRACKING")) return;
    lo &= ~0xFFFull;
    hi = (hi + 0xFFF) & ~0xFFFull;
    if (lo >= hi) return;
    if (wt_find_range(lo, hi - lo)) return;
    int cur = atomic_load_explicit(&wt_nregs, memory_order_acquire);
    if (cur >= MAX_WT_REGIONS) return;
    // Probe 1 page first so an un-protectable VMA (e.g. /dev/mali0 VM_PFNMAP) fails cleanly before registering.
    if (mprotect((void *)(uintptr_t)lo, 4096, PROT_READ) != 0) {
        fprintf(stderr, "[android] page write tracking: mprotect probe failed on %#llx-%#llx (errno %d)\n",
                (unsigned long long)lo, (unsigned long long)hi, errno);
        return;
    }
    mprotect((void *)(uintptr_t)lo, 4096, PROT_READ | PROT_WRITE);
    uint8_t shift = 12;
    if (lo != (ALIAS_BASE & ~0xFFFull) && (hi - lo) >= 0x80000000ull &&
        (g_heap_relocated || lo < GUEST_LO || lo >= GUEST_HI)) {
        const char *se = getenv("LARECOMP_WT_HEAP_SHIFT");
        int s = se && *se ? atoi(se) : 19;  // 512 KB blocks -> <= 2,176 VMAs over 2176 MB heap
        if (s < 12) s = 12;
        if (s > 22) s = 22;
        shift = (uint8_t)s;
    }
    uint64_t blk = 1ull << shift;
    uint64_t nblks = ((hi - lo) + blk - 1) >> shift;
    uint8_t *s = calloc((size_t)nblks, 1);
    if (!s) return;
    wt_lock();
    {
        const char *fe = getenv("LARECOMP_WT_FAULT_RUN_KB");
        long kb = fe ? atol(fe) : 1024;
        wt_frun_bytes = kb < 4 ? 4096ull : (uint64_t)kb << 10;
    }
    int idx = atomic_load_explicit(&wt_nregs, memory_order_relaxed);
    if (idx < MAX_WT_REGIONS && !wt_find_range(lo, hi - lo)) {
        wt_regs[idx] = (WtRegion){lo, hi, s, shift, false};
        atomic_store_explicit(&wt_nregs, idx + 1, memory_order_release);
        s = NULL;
        fprintf(stderr, "[android] page write tracking[%d] on %#llx-%#llx (blk %llu KB)\n", idx,
                (unsigned long long)lo, (unsigned long long)hi, (unsigned long long)(blk >> 10));
    }
    wt_unlock();
    free(s);
}

static uint64_t wt_odd, wt_odd_addr;
static int wt_odd_repeats;
static uint64_t wt_stat_faults, wt_stat_fault_pages, wt_stat_protects, wt_stat_prot_pages;
static int wt_log_on = -1;

static volatile int wt_reopened;  // (times it happened: plat_written_pages logs it)
static bool wt_reopen_all(void) {
    int nr = atomic_load_explicit(&wt_nregs, memory_order_relaxed);
    for (int i = 0; i < nr; i++) {
        WtRegion *r = &wt_regs[i];
        if (!r->state) continue;
        if (mprotect((void *)(uintptr_t)r->lo, r->hi - r->lo, PROT_READ | PROT_WRITE)) return false;
        memset(r->state, 0, (size_t)wt_nblks(r));
    }
    wt_reopened++;
    return true;
}

// (counted for the log: plat_written_pages says them every 10 s - faults taken, pages made read-only, by region)
static uint64_t wt_n_faults, wt_n_faults_alias, wt_n_protected, wt_n_protected_alias;
static uint64_t wt_n_runs, wt_n_run_pages;
#define WT_HEAP_LO HEAP_BASE  // (below it: the physical memory region, tracked since 0.3.1 - exec.c VC_BASE)
static bool wt_fault(uint64_t a) {
    WtRegion *r = wt_find_region(a);
    if (!r) return false;
    uint64_t blk = 1ull << r->shift, np = wt_nblks(r);
    uint64_t p = (a - r->lo) >> r->shift;
    bool ours = false;
    wt_lock();
    if (r->state[p] == 1) wt_odd_repeats = 0;
    else if (wt_odd_addr == a && ++wt_odd_repeats > 16) { wt_unlock(); return false; }  // (a real fault)
    else if (wt_odd_addr != a) wt_odd_addr = a, wt_odd_repeats = 0;
    if (r->state[p] != 1) wt_odd++;
    if (r->state[p] == 1) {  // coalesce contiguous read-only run around p into one mprotect (fault_run)
        uint64_t frun_blks = wt_frun_bytes >> r->shift;
        if (frun_blks < 1) frun_blks = 1;
        uint64_t s = p, e = p + 1;
        while (s > 0 && p - s < frun_blks && r->state[s - 1] == 1) s--;
        while (e < np && e - p <= frun_blks && r->state[e] == 1) e++;
        for (uint64_t k = s; k < e; k++) r->state[k] = 2;
        uint64_t mlo = r->lo + (s << r->shift);
        uint64_t mhi = r->lo + (e << r->shift);
        if (mhi > r->hi) mhi = r->hi;
        if (mprotect((void *)(uintptr_t)mlo, mhi - mlo, PROT_READ | PROT_WRITE))
            ours = wt_reopen_all();
        else {
            wt_stat_fault_pages += (mhi - mlo) >> 12;
            ours = true;
        }
        if (ours) wt_stat_faults++;
        wt_unlock();
        return ours;
    }
    for (uint64_t k = p; k < p + 2 && k < np; k++) {
        if (k != p && r->state[k] != 1) continue;
        uint64_t mlo = r->lo + (k << r->shift);
        uint64_t mhi = mlo + blk;
        if (mhi > r->hi) mhi = r->hi;
        if (k == p && r->state[k] == 0) {  // (untracked: writable unless mprotect can't make it so - a real fault)
            if (mprotect((void *)(uintptr_t)mlo, mhi - mlo, PROT_READ | PROT_WRITE)) {
                if (errno == ENOMEM && wt_reopen_all()) ours = true;
                break;
            }
            ours = true;
            continue;
        }
        r->state[k] = 2;
        if (mprotect((void *)(uintptr_t)mlo, mhi - mlo, PROT_READ | PROT_WRITE)) {
            ours = wt_reopen_all();
            break;
        }
        wt_stat_fault_pages += (mhi - mlo) >> 12;
        ours = true;
    }
    if (ours) wt_stat_faults++;
    wt_unlock();
    return ours;
}

// (the crash report) the tracking state of a guest page: -1 not tracked by this, else 0-2, and the odd faults
static int plat_write_tracking_state(uint64_t a, uint64_t *odd) {
    *odd = wt_odd;
    WtRegion *r = wt_find_region(a);
    if (!r) return -1;
    return r->state[(a - r->lo) >> r->shift];
}

void plat_write_prepare(uint64_t addr, uint64_t size) {
    if (size) twp_touch(addr & ~0xFFFull, addr + size);
    int nr = atomic_load_explicit(&wt_nregs, memory_order_acquire);
    if (!nr || !size) return;
    wt_lock();
    for (int i = 0; i < nr; i++) {
        WtRegion *r = &wt_regs[i];
        if (!r->state || addr >= r->hi || addr + size <= r->lo) continue;
        uint64_t blk = 1ull << r->shift, nb = wt_nblks(r);
        uint64_t a = addr < r->lo ? r->lo : addr, e = addr + size > r->hi ? r->hi : addr + size;
        uint64_t p0 = (a - r->lo) >> r->shift, p1 = ((e - r->lo) + blk - 1) >> r->shift;
        if (p1 > nb) p1 = nb;
        for (uint64_t p = p0; p < p1;) {
            if (r->state[p] != 1) { p++; continue; }
            uint64_t q = p;
            while (q < p1 && r->state[q] == 1) r->state[q++] = 2;
            uint64_t mlo = r->lo + (p << r->shift), mhi = r->lo + (q << r->shift);
            if (mhi > r->hi) mhi = r->hi;
            mprotect((void *)(uintptr_t)mlo, mhi - mlo, PROT_READ | PROT_WRITE);
            p = q;
        }
    }
    wt_unlock();
}

// ---- texture write protection (plat_tex_wp_check): exact change tracking for a few large dynamic textures where the
// heap's page tracking is off. On the Find X8 the guest heap is Mali GPU memory (the BDA heap: no host import, no placed
// maps on r49p1) and tracking all of it cost half the frame rate (each first write to a 512 KB block a fault; 10 fps,
// FINDX8.md w7/w9), so those textures were only sampled between full hashes - a terrain page the sample missed showed
// for up to 8 frames: thin brick-pattern seams over the ground while walking (2026-11-19). Here only each tracked
// texture's own pages are read-only: the game's first write since the last check faults once, the whole range turns
// writable again and the texture is marked written; one unwritten since is skipped without hashing. Read-only is set
// before the caller reads the memory, so a write racing the hash marks it again. LARECOMP_TEX_WP=0: off.
typedef struct { uint64_t lo, hi, used, fault_win; uint16_t faults; int state; } TwpSlot;  // state 0 free, 1 read-only, 2 writable (written)
typedef struct { uint64_t lo, hi; } TwpRecent;
// v100b: Unified 1024-slot write-protection pool (v99d saturated 512/512 with ~470 dynamic textures + VBs,
// causing 305-1,031 MB/2s spillover hashes at only ~10 faults/s; 1024 eliminates spillover with zero fault storm).
#define TWP_N 1024
#define TWP_RECENT_N 512
static TwpSlot twp[TWP_N];
static TwpRecent twp_recent[TWP_RECENT_N];
static uint32_t twp_recent_pos;
static bool twp_ever_armed;
static atomic_flag twp_spin = ATOMIC_FLAG_INIT;
static int twp_on = -1;
static uint64_t twp_faults, twp_clean, twp_written, twp_demoted;
static void twp_lock(void) { while (atomic_flag_test_and_set_explicit(&twp_spin, memory_order_acquire)) {} }
static void twp_unlock(void) { atomic_flag_clear_explicit(&twp_spin, memory_order_release); }
// (locked) a slot made writable: every read-only slot sharing its pages too, as those pages turn writable with it.
// Iterative (O(1) stack) because twp_open() runs inside the SIGSEGV signal handler.
static void twp_open(int seed) {
    if (seed < 0 || seed >= TWP_N || twp[seed].state != 1) return;
    uint64_t rlo = twp[seed].lo, rhi = twp[seed].hi;
    twp_recent[twp_recent_pos++ & (TWP_RECENT_N - 1u)] = (TwpRecent){rlo, rhi};
    mprotect((void *)(uintptr_t)rlo, rhi - rlo, PROT_READ | PROT_WRITE);
    twp[seed].state = 2;
    bool expanded = true;
    while (expanded) {
        expanded = false;
        for (int k = 0; k < TWP_N; k++) {
            if (twp[k].state == 1 && twp[k].lo < rhi && twp[k].hi > rlo) {
                twp_recent[twp_recent_pos++ & (TWP_RECENT_N - 1u)] = (TwpRecent){twp[k].lo, twp[k].hi};
                mprotect((void *)(uintptr_t)twp[k].lo, twp[k].hi - twp[k].lo, PROT_READ | PROT_WRITE);
                twp[k].state = 2;
                if (twp[k].lo < rlo) rlo = twp[k].lo;
                if (twp[k].hi > rhi) rhi = twp[k].hi;
                expanded = true;
            }
        }
    }
}
static bool twp_fault(uint64_t a, int si_code, int wnr) {
    if (si_code != SEGV_ACCERR || wnr == 0) return false;
    if (twp_on <= 0 && !twp_ever_armed) return false;
    bool ours = false;
    twp_lock();
    for (int i = 0; i < TWP_N; i++)
        if (twp[i].state == 1 && a >= twp[i].lo && a < twp[i].hi) {
            if (twp[i].faults < 65535u) twp[i].faults++;
            twp_open(i);
            ours = true;
        }
    if (!ours) {
        // Race #1: sibling thread faulted on the same range and just opened it (state 1 -> 2) before we took twp_lock.
        for (int i = 0; i < TWP_N; i++)
            if (twp[i].state == 2 && a >= twp[i].lo && a < twp[i].hi) { ours = true; break; }
    }
    if (!ours) {
        // Race #2: render thread released/invalidated/evicted the slot while this thread was in kernel SIGSEGV delivery.
        for (int i = 0; i < TWP_RECENT_N; i++)
            if (twp_recent[i].hi > twp_recent[i].lo && a >= twp_recent[i].lo && a < twp_recent[i].hi) {
                mprotect((void *)(uintptr_t)(a & ~0xFFFull), 4096u, PROT_READ | PROT_WRITE);
                ours = true;
                break;
            }
    }
    if (ours) twp_faults++;
    twp_unlock();
    return ours;
}
// (plat_write_prepare / plat_discard / plat_reset_guest) the kernel or a zeroing about to change [lo, hi): written
static void twp_touch(uint64_t lo, uint64_t hi) {
    if (twp_on <= 0) return;
    twp_lock();
    for (int i = 0; i < TWP_N; i++)
        if (twp[i].state && twp[i].lo < hi && twp[i].hi > lo) { if (twp[i].state == 1) twp_open(i); }
    twp_unlock();
}
// Release a WP slot when its owner texture or vertex buffer is destroyed/evicted.
void plat_tex_wp_release(int *slot, uint64_t addr, uint64_t size) {
    if (!slot || *slot <= 0) {
        if (slot && *slot > 0) *slot = 0;
        return;
    }
    int i = *slot - 1;
    *slot = 0;
    if (twp_on <= 0 || i < 0 || i >= TWP_N || !size) return;
    uint64_t lo = addr & ~0xFFFull, hi = (addr + size + 0xFFF) & ~0xFFFull;
    twp_lock();
    if (twp[i].state && twp[i].lo == lo && twp[i].hi == hi) {
        if (twp[i].state == 1) twp_open(i);
        twp[i].state = 0;
        twp[i].faults = 0;
    }
    twp_unlock();
}
// Open and free every WP slot overlapping [lo, hi) when a memory pool is finalized so reused memory starts clean.
void plat_tex_wp_invalidate_range(uint64_t lo, uint64_t hi) {
    if (twp_on <= 0 || hi <= lo) return;
    twp_lock();
    for (int i = 0; i < TWP_N; i++) {
        if (twp[i].state && twp[i].lo < hi && twp[i].hi > lo) {
            if (twp[i].state == 1) twp_open(i);
            twp[i].state = 0;
            twp[i].faults = 0;
        }
    }
    twp_unlock();
}
// *slot: the caller's (0 none, <0 auto-demoted hot-faulting range, else index + 1).
// Returns: -1 not tracked (off, demoted, full, or mprotect refused); 0 not written since last call;
// 1 written (or first seen) - read-only again from now, read/hash memory after this returns.
int plat_tex_wp_check(int *slot, uint64_t addr, uint64_t size, uint64_t frame) {
    if (twp_on < 0) twp_on = !getenv("LARECOMP_TEX_WP") || atoi(getenv("LARECOMP_TEX_WP")) != 0;
    if (twp_on <= 0 || !size || *slot < 0) return -1;
    uint64_t lo = addr & ~0xFFFull, hi = (addr + size + 0xFFF) & ~0xFFFull;
    int i = *slot - 1;
    twp_lock();
    if (i < 0 || i >= TWP_N || !twp[i].state || twp[i].lo != lo || twp[i].hi != hi) {
        int pick = -1;
        uint64_t oldest = ~0ull;
        for (int k = 0; k < TWP_N; k++) {
            if (!twp[k].state) { pick = k; break; }
            if (twp[k].used + 240 < frame && twp[k].used < oldest) oldest = twp[k].used, pick = k;  // (unused 8 s: reused)
        }
        if (pick < 0) { twp_unlock(); *slot = 0; return -1; }
        if (twp[pick].state == 1) twp_open(pick);
        twp[pick] = (TwpSlot){lo, hi, frame, frame, 0, 2};
        i = pick;
        *slot = i + 1;
    }
    twp[i].used = frame;
    if (twp[i].state == 1) { twp_clean++; twp_unlock(); return 0; }
    // Auto-demote ranges sharing a 4 KB page with hot CPU writes (>12 faults in 60 frames) so we never fault-storm.
    if (frame > twp[i].fault_win + 60) {
        twp[i].fault_win = frame;
        twp[i].faults = 0;
    } else if (twp[i].faults > 12) {
        twp[i].state = 0;
        twp[i].faults = 0;
        *slot = -1;
        twp_demoted++;
        twp_unlock();
        return -1;
    }
    twp_ever_armed = true;
    if (mprotect((void *)(uintptr_t)lo, hi - lo, PROT_READ) != 0) {
        int err = errno;
        twp_recent[twp_recent_pos++ & (TWP_RECENT_N - 1u)] = (TwpRecent){lo, hi};
        mprotect((void *)(uintptr_t)lo, hi - lo, PROT_READ | PROT_WRITE);
        twp[i].state = 0;
        *slot = 0;
        static int warned;
        if (!warned++) fprintf(stderr, "[texwp] mprotect refused on %#llx+%#llx (errno %d): texture write protection off\n",
                               (unsigned long long)lo, (unsigned long long)(hi - lo), err);
        twp_on = 0;
        for (int k = 0; k < TWP_N; k++) if (twp[k].state == 1) twp_open(k);
        twp_unlock();
        return -1;
    }
    twp[i].state = 1;
    twp_written++;
    {   static uint64_t next;  // (every ~20 s: how often the protected ranges were skipped / written / faulted)
        if (frame >= next) {
            next = frame + 800;
            int n = 0;
            for (int k = 0; k < TWP_N; k++) n += twp[k].state != 0;
            fprintf(stderr, "[texwp] %d ranges tracked; since last: %llu checks clean, %llu written, %llu faults, %llu demoted\n", n,
                    (unsigned long long)twp_clean, (unsigned long long)twp_written, (unsigned long long)twp_faults,
                    (unsigned long long)twp_demoted);
            twp_clean = twp_written = twp_faults = twp_demoted = 0;
        }
    }
    twp_unlock();
    return 1;
}

int plat_written_pages(uint64_t addr, uint64_t size, uint64_t *pages, int max, uint64_t *page) {
    WtRegion *r = wt_find_range(addr, size);
    if (!r) return -1;
    uint64_t blk = 1ull << r->shift, npages = wt_nblks(r);
    uint64_t end = addr + size;
    if (end > r->hi) end = r->hi;
    *page = blk;
    {   // (the process's mappings, every 5 minutes - how near the limit the tracked pages bring it; and wt_reopen_all)
        static int logged;
        static uint64_t next;
        uint64_t now = plat_now_ns();
        if (wt_reopened != logged) {
            logged = wt_reopened;
            fprintf(stderr, "[android] page write tracking: out of memory mappings, the window reopened whole (%d)\n", logged);
        }
        if (now >= next) {
            static long every = -1;  // (LARECOMP_LOG_MAPS_S=<s>: another interval, a test)
            if (every < 0) every = getenv("LARECOMP_LOG_MAPS_S") && atol(getenv("LARECOMP_LOG_MAPS_S")) > 0 ? atol(getenv("LARECOMP_LOG_MAPS_S")) : 300;
            next = now + (uint64_t)every * 1000000000ull;
            FILE *f = fopen("/proc/self/maps", "r");
            int n = 0, in_window = 0, gpu = 0;
            char line[512];
            struct { char name[40]; int n; } top[24];
            int ntop = 0;
            while (f && fgets(line, sizeof line, f)) {
                n++;
                unsigned long long lo = strtoull(line, NULL, 16);
                if (wt_find_region((uint64_t)lo)) { in_window++; continue; }
                if (strstr(line, "/dev/mali") || strstr(line, "/dev/kgsl") || strstr(line, "dmabuf") || strstr(line, "/dev/dri"))
                    gpu++;
                char *nm = line;
                for (int k = 0; k < 5 && nm; k++) { nm = strchr(nm, ' '); while (nm && *nm == ' ') nm++; }
                char key[40];
                snprintf(key, sizeof key, "%s", nm && *nm && *nm != '\n' ? nm : "(no name)");
                key[strcspn(key, "\n")] = 0;
                if (key[0] == '[') key[strcspn(key, ":]") + 1 < sizeof key ? strcspn(key, "]") + 1 : sizeof key - 1] = 0;
                int t = 0;
                while (t < ntop && strcmp(top[t].name, key)) t++;
                if (t == ntop && ntop < 24) snprintf(top[ntop].name, sizeof top[ntop].name, "%s", key), top[ntop++].n = 0;
                if (t < ntop) top[t].n++;
            }
            if (f) fclose(f);
            char most[160] = "";
            for (int r_i = 0, len = 0; r_i < 3; r_i++) {
                int best = -1;
                for (int t = 0; t < ntop; t++) if (top[t].n > 0 && (best < 0 || top[t].n > top[best].n)) best = t;
                if (best < 0) break;
                len += snprintf(most + len, sizeof most - len, "%s%s %d", r_i ? ", " : "", top[best].name, top[best].n);
                top[best].n = -top[best].n;
            }
            fprintf(stderr, "[android] memory mappings: %d (the game's memory %d, the GPU driver's %d, other %d; most: %s)\n", n,
                    in_window, gpu, n - in_window - gpu, most);
            {
                extern int g_cmd_shadow_pages, g_cmd_host_chunks, vk_live_counts(char *out, int cap);
                struct mallinfo mi = mallinfo();
                char vk[256] = "";
                vk_live_counts(vk, sizeof vk);
                fprintf(stderr, "[android] malloc %u MB in use (%u MB mapped by large blocks); command shadow pages %d, host "
                        "command chunks %d; %s\n", (unsigned)mi.uordblks >> 20, (unsigned)mi.hblkhd >> 20, g_cmd_shadow_pages,
                        g_cmd_host_chunks, vk);
            }
        }
    }
    uint64_t p0 = (addr - r->lo) >> r->shift, p1 = ((end - r->lo) + blk - 1) >> r->shift;
    if (p1 > npages) p1 = npages;
    int n = 0;
    wt_lock();
    {   // LARECOMP_WT_REOPEN_TEST=<s> (test): the out-of-mappings path (wt_reopen_all) taken every that many seconds
        static int every = -1;
        static uint64_t next;
        if (every < 0) every = getenv("LARECOMP_WT_REOPEN_TEST") ? atoi(getenv("LARECOMP_WT_REOPEN_TEST")) : 0;
        uint64_t now = plat_now_ns();
        if (every > 0 && now >= next) {
            bool first = !next;
            next = now + (uint64_t)every * 1000000000ull;
            if (!first && wt_reopen_all()) { wt_unlock(); return -1; }
        }
    }
    for (uint64_t p = p0; p < p1;) {
        if (r->state[p] == 1) { p++; continue; }
        uint64_t q = p;
        for (; q < p1 && r->state[q] != 1; q++) {
            if (n < max) pages[n] = r->lo + (q << r->shift);
            n++;
        }
        if (!r->broken) {
            for (uint64_t k = p; k < q; k++) r->state[k] = 1;
            uint64_t mlo = r->lo + (p << r->shift), mhi = r->lo + (q << r->shift);
            if (mhi > r->hi) mhi = r->hi;
            if (mprotect((void *)(uintptr_t)mlo, mhi - mlo, PROT_READ)) {
                if (errno == ENOMEM && wt_reopen_all()) { wt_unlock(); return -1; }
                for (uint64_t k = p; k < q; k++) r->state[k] = 0;
                mprotect((void *)(uintptr_t)mlo, mhi - mlo, PROT_READ | PROT_WRITE);
                r->broken = true;
                fprintf(stderr, "[android] page write tracking: mprotect failed (%d), no new pages tracked\n", errno);
            } else {
                wt_stat_protects++;
                wt_stat_prot_pages += (mhi - mlo) >> 12;
            }
        }
        p = q;
    }
    if (wt_log_on < 0) wt_log_on = getenv("LARECOMP_LOG_WT") != NULL;
    uint64_t log_f = 0, log_fp = 0, log_p = 0, log_pp = 0;
    if (wt_log_on) {
        static uint64_t next_wt_log;
        uint64_t now = plat_now_ns();
        if (!next_wt_log) next_wt_log = now + 10000000000ull;
        else if (now >= next_wt_log) {
            next_wt_log = now + 10000000000ull;
            log_f = wt_stat_faults; log_fp = wt_stat_fault_pages;
            log_p = wt_stat_protects; log_pp = wt_stat_prot_pages;
            wt_stat_faults = wt_stat_fault_pages = wt_stat_protects = wt_stat_prot_pages = 0;
        }
    }
    wt_unlock();
    if (log_f || log_p)
        fprintf(stderr, "[android] wt last 10s: %llu faults (%llu pages), %llu mprotect-ro (%llu pages)\n",
                (unsigned long long)log_f, (unsigned long long)log_fp, (unsigned long long)log_p,
                (unsigned long long)log_pp);
    return n > max ? max : n;
}


int plat_protect(uint64_t addr, uint64_t size, int prot) {
    int p = prot == PLAT_PROT_NONE ? PROT_NONE : prot == PLAT_PROT_READ ? PROT_READ : PROT_READ | PROT_WRITE;
    return mprotect((void *)(uintptr_t)addr, size, p);
}

// ---- time
uint64_t plat_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

void plat_sleep_until_ns(uint64_t t) {
    struct timespec ts = {.tv_sec = (time_t)(t / 1000000000u), .tv_nsec = (long)(t % 1000000000u)};
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR) {}
}

// Apps can't have real-time scheduling: the display priority Android gives its own frame threads instead.
void plat_thread_realtime(uint64_t period_ns) {
    (void)period_ns;
    setpriority(PRIO_PROCESS, (id_t)gettid(), -8);  // (THREAD_PRIORITY_DISPLAY; fails quietly if not allowed)
}

// ---- process
void plat_init(void) { log_to_logcat(); }

// "The executable": a file in the folder the app copies its shipped resources to (internal storage, files/res: the
// Baloo font, the icon, ...), so runtime/paths.c finds them next to it as on the desktop. Native libraries stay in
// nativeLibraryDir (LARECOMP_NATIVE_LIB_DIR, set by the activity).
bool plat_exe_path(char *buf, size_t size) {
    const char *files = SDL_GetAndroidInternalStoragePath();
    if (!files) return false;
    return (size_t)snprintf(buf, size, "%s/res/totkrecompandroid", files) < size;
}

void plat_exec(char *const argv[]) { (void)argv; }  // (an app process can't replace itself: the caller reports it)

// ---- diagnostics
// The fatal path stays on the calling thread. Keep its reason through the backtrace so an Android tester can
// capture the actual error without needing adb; raw signal faults still use the generic notice below.
static __thread char fatal_message[1024];
void rt_fatal_message(const char *format, ...) {
    va_list args;
    va_start(args, format);
    vsnprintf(fatal_message, sizeof fatal_message, format, args);
    va_end(args);
    fprintf(stderr, "FATAL: %s", fatal_message);
    rt_fatal_trace();
}

const char *plat_symbol(uint64_t pc, uint64_t *offset) {
    Dl_info di = {0};
    if (!dladdr((void *)(uintptr_t)pc, &di) || !di.dli_sname) return NULL;
    if (offset) *offset = pc - (uint64_t)(uintptr_t)di.dli_saddr;
    return di.dli_sname;
}

// A graphics driver the game can't run on: TOTKRecompAndroidActivity.driverErrorDialog offers to install another one
// (or go back to the system's) and starts the app again - the Settings rows that choose the driver are out of reach
// when it fails before the start screen (LAS Recomp for Android 1c05238, from LASRecomp-Android-Plus, MIT). False: no
// dialog shown.
static bool driver_error_dialog(const char *text) {
    JNIEnv *env = (JNIEnv *)SDL_GetAndroidJNIEnv();
    jobject act = (jobject)SDL_GetAndroidActivity();
    if (!env || !act) return false;
    bool shown = false;
    jclass c = (*env)->GetObjectClass(env, act);
    jmethodID m = (*env)->GetStaticMethodID(env, c, "driverErrorDialog", "(Ljava/lang/String;)Z");
    jstring s = (*env)->NewStringUTF(env, text);
    if (m && s) shown = (*env)->CallStaticBooleanMethod(env, c, m, s);
    if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); shown = false; }
    if (s) (*env)->DeleteLocalRef(env, s);
    (*env)->DeleteLocalRef(env, c);
    (*env)->DeleteLocalRef(env, act);
    return shown;
}

void plat_fatal_notice(void) {
    fflush(stderr);
    char message[1400];
    snprintf(message, sizeof message, "TOTKDroid stopped because of an error.\n\n%s\n\n"
             "Please include a screenshot of this message and your app/driver version in your bug report.\n"
             "More details: logcat, tag TOTKRecompAndroid.", fatal_message[0] ? fatal_message : "The runtime encountered a fatal error.");
    if (strcasestr(fatal_message, "vulkan") && driver_error_dialog(message)) return;  // (the driver's own errors)
    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "TOTKDroid", message, NULL);
}

const char *rt_host_fn_name(uint64_t pc, uint64_t *offset);  // runtime/dispatch.c

typedef struct { void **pcs; int n, max; } Trace;
static _Unwind_Reason_Code trace_step(struct _Unwind_Context *ctx, void *arg) {
    Trace *t = arg;
    uintptr_t pc = _Unwind_GetIP(ctx);
    if (pc && t->n < t->max) t->pcs[t->n++] = (void *)pc;
    return t->n < t->max ? _URC_NO_REASON : _URC_END_OF_STACK;
}

void plat_print_backtrace(void) {
    void *bt[64];
    Trace t = {bt, 0, 64};
    _Unwind_Backtrace(trace_step, &t);
    Dl_info self = {0};
    dladdr((void *)plat_print_backtrace, &self);
    for (int i = 0; i < t.n; i++) {
        uint64_t pc = (uint64_t)(uintptr_t)bt[i], off = 0;
        Dl_info di = {0};
        if (!dladdr(bt[i], &di)) di.dli_fname = NULL;
        bool ours = di.dli_fbase && di.dli_fbase == self.dli_fbase;
        const char *s = plat_symbol(pc, &off);
        if (!s && ours) s = rt_host_fn_name(pc, &off);
        const char *mod = di.dli_fname ? (strrchr(di.dli_fname, '/') ? strrchr(di.dli_fname, '/') + 1 : di.dli_fname) : "?";
        uint64_t moff = pc - (uint64_t)(uintptr_t)di.dli_fbase;
        if (s) fprintf(stderr, "  #%-2d %016llx %s+%llx (%s+%llx)\n", i, (unsigned long long)pc, s, (unsigned long long)off,
                       mod, (unsigned long long)moff);
        else fprintf(stderr, "  #%-2d %016llx %s+%llx\n", i, (unsigned long long)pc, mod, (unsigned long long)moff);
    }
}

// The game's code reading the null page (an address under 64 KB): the load answers zero and the code goes on. The game
// checks some pointers that are still being set up only by what they point to - a rune's or the Slate camera's target
// tag (0x88 off a null or -1 pointer, #235 #241 #247) - and both modes crashed there. Only plain loads into general
// registers (LDR / LDRB / LDRH / LDRS*, LDP) without a base write-back; in the game's code only (recompiled:
// totkgame.so; Native: the guest window). Each place logged once. LARECOMP_NO_NULL_READS=1: off.
static bool null_read(ucontext_t *uc, uint64_t fa, uint64_t pc) {
    static int off = -1;
    if (off < 0) off = getenv("LARECOMP_NO_NULL_READS") != NULL;
    if (off || fa >= 0x10000 || (pc & 3)) return false;
    bool game = pc >= GUEST_LO && pc < GUEST_HI;
    if (!game) {
        Dl_info di = {0};
        game = dladdr((void *)(uintptr_t)pc, &di) && di.dli_fname && strstr(di.dli_fname, "totkgame");
    }
    if (!game) return false;
    uint32_t in = *(const uint32_t *)(uintptr_t)pc;
    if (in & (1u << 26)) return false;  // SIMD/FP loads need vector registers, not uc_mcontext.regs.
    int rt = in & 31, rt2 = -1;
    if ((in & 0x3B000000u) == 0x39000000u) {  // (LDR* unsigned offset: opc 01, or 10 / 11 sign-extending but PRFM)
        int opc = (in >> 22) & 3, size = in >> 30;
        if (opc == 0 || (opc == 2 && size == 3)) return false;
    } else if ((in & 0x3B200C00u) == 0x38000000u || (in & 0x3B200C00u) == 0x38200800u) {  // (unscaled; register offset)
        int opc = (in >> 22) & 3, size = in >> 30;
        if (opc == 0 || (opc == 2 && size == 3)) return false;
    } else if ((in & 0x3BC00000u) == 0x29400000u) {  // (LDP / LDPSW, signed offset: no write-back)
        rt2 = (in >> 10) & 31;
    } else return false;
    if (rt < 31) uc->uc_mcontext.regs[rt] = 0;
    if (rt2 >= 0 && rt2 < 31) uc->uc_mcontext.regs[rt2] = 0;
    uc->uc_mcontext.pc = pc + 4;
    static uint64_t seen[32];
    static int nseen;
    bool known = false;
    for (int i = 0; i < nseen && !known; i++) known = seen[i] == pc;
    if (!known && nseen < 32) {
        seen[nseen++] = pc;
        Dl_info di = {0};
        uint64_t mo = dladdr((void *)(uintptr_t)pc, &di) ? pc - (uint64_t)(uintptr_t)di.dli_fbase : pc;
        fprintf(stderr, "[android] the game's code read address %#llx: zero, and on (%s+%llx, lr %llx)\n",
                (unsigned long long)fa, game && pc >= GUEST_LO && pc < GUEST_HI ? "guest" : "totkgame.so",
                (unsigned long long)mo, (unsigned long long)uc->uc_mcontext.regs[30]);
    }
    return true;
}

// Native mode: the game's code calling a null function pointer (often one null_read just gave as zero) - the CPU jumps
// to an address under 64 KB and faults there. Back to the caller with 0, as Recompiled mode does (dispatch.c
// null_call): a Mali-G720 on 1.0.0 crashed so at "Open your eyes" (#305, after a read at 0x20). Only when the return
// address is the game's code. LARECOMP_NO_NULL_CALLS=1: off.
static bool null_call_native(ucontext_t *uc, uint64_t pc) {
    static int off = -1;
    if (off < 0) off = getenv("LARECOMP_NO_NULL_CALLS") != NULL;
    uint64_t lr = uc->uc_mcontext.regs[30];
    if (off || pc >= 0x10000 || lr < GUEST_LO || lr >= GUEST_HI || (lr & 3)) return false;
    uc->uc_mcontext.regs[0] = 0;
    uc->uc_mcontext.pc = lr;
    static int n;
    if (n++ < 10) fprintf(stderr, "[android] the game's code called address %#llx: returned 0 (lr %llx)\n",
                          (unsigned long long)pc, (unsigned long long)lr);
    return true;
}

// (installed through ART's signal chain: ART still handles its own faults first)
static void crash_handler(int sig, siginfo_t *si, void *ctx) {
    ucontext_t *uc = ctx;
    static volatile int depth;
    if (sig == SIGABRT && depth++ > 0) { signal(SIGABRT, SIG_DFL); abort(); }  // (nested: just die)
    uint64_t fa = (uint64_t)(uintptr_t)si->si_addr;
    uint64_t pc = uc->uc_mcontext.pc, lr = uc->uc_mcontext.regs[30];
    int local_wnr = -1;
    {  // (the fault's ESR, when the kernel gives it: WnR, bit 6; stack-local so concurrent threads never clobber it)
        extern int g_fault_wnr;
        struct _aarch64_ctx *h = (struct _aarch64_ctx *)(void *)uc->uc_mcontext.__reserved;
        for (int i = 0; i < 64 && h->magic && h->size; i++, h = (struct _aarch64_ctx *)((char *)h + h->size))
            if (h->magic == ESR_MAGIC) { local_wnr = (int)((((struct esr_context *)h)->esr >> 6) & 1); break; }
        g_fault_wnr = local_wnr;
    }
    if (rt_fault_watch(fa, pc)) return;  // (debugging watches first: a watched page may be write-tracked too)
    {   // (the null page read: zero, above)
        if (sig == SIGSEGV && pc < 0x10000 && null_call_native(uc, pc)) return;
        if (sig == SIGSEGV && local_wnr != 1 && null_read(uc, fa, pc)) return;
    }
    if (sig == SIGSEGV && twp_fault(fa, si->si_code, local_wnr)) return;  // (texture write protection: plat_tex_wp_check)
    if (sig == SIGSEGV && wt_fault(fa)) return;  // (write tracking - whatever the code: mprotect decides, #70)
    if (sig == SIGSEGV) {  // (what the next report needs: the kernel's code, and the page's tracking state)
        uint64_t odd;
        int st = plat_write_tracking_state(fa, &odd);
        fprintf(stderr, "*** SIGSEGV code %d (%s), write %d, page tracking %d, odd write faults %llu\n", si->si_code,
                si->si_code == SEGV_ACCERR ? "no access" : si->si_code == SEGV_MAPERR ? "not mapped" : "other", local_wnr,
                st, (unsigned long long)odd);
    }
    char what[32];
    snprintf(what, sizeof what, "signal %d", sig);
    if (pc >= GUEST_LO && pc < GUEST_HI) {  // (the game's own code on the CPU: its registers are the signal's, not the Cpu's)
        extern Cpu *kernel_current_cpu(void);  // (kernel.c)
        Cpu *c = kernel_current_cpu();
        if (c) {
            memcpy(c->x, uc->uc_mcontext.regs, 31 * sizeof c->x[0]);
            c->sp = uc->uc_mcontext.sp;
            c->pc = pc;
        }
    }
    rt_fault_report(what, fa, pc, lr);
}

void plat_crash_handler_install(void) {
    stack_t ss = {.ss_sp = malloc(1 << 20), .ss_size = 1 << 20};
    sigaltstack(&ss, NULL);
    struct sigaction sa = {0};
    sa.sa_sigaction = crash_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
    sigaction(SIGFPE, &sa, NULL);
    sigaction(SIGABRT, &sa, NULL);
}

// ---- child processes (none of the desktop's helpers exist on Android yet: docs/las/ANDROID-PORT.md, Fases 6-7)
#include <ftw.h>
#include <spawn.h>
#include <sys/wait.h>
extern char **environ;

PlatProc plat_spawn(const char *const argv[], const char *log_path, bool append_log) {
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 1, log_path ? log_path : "/dev/null",
                                     O_WRONLY | O_CREAT | (append_log ? O_APPEND : O_TRUNC), 0644);
    posix_spawn_file_actions_adddup2(&fa, 1, 2);
    posix_spawnattr_t at;
    posix_spawnattr_init(&at);
    posix_spawnattr_setflags(&at, POSIX_SPAWN_SETPGROUP);
    posix_spawnattr_setpgroup(&at, 0);
    pid_t pid;
    int rc = posix_spawn(&pid, argv[0], &fa, &at, (char *const *)argv, environ);
    posix_spawnattr_destroy(&at);
    posix_spawn_file_actions_destroy(&fa);
    return rc ? 0 : (PlatProc)pid;
}

void plat_proc_kill(PlatProc p) {
    kill(-(pid_t)p, SIGKILL);
    waitpid((pid_t)p, NULL, 0);
}

int plat_proc_wait(PlatProc p, bool block) {
    int st = 0;
    pid_t r = waitpid((pid_t)p, &st, block ? 0 : WNOHANG);
    if (r == 0) return -1;
    if (r < 0) return 255;
    return WIFEXITED(st) ? WEXITSTATUS(st) : WIFSIGNALED(st) ? 128 + WTERMSIG(st) : 255;  // (128+n: stopped by signal n)
}

static int rm_entry(const char *path, const struct stat *sb, int flag, struct FTW *ftw) {
    (void)sb, (void)flag, (void)ftw;
    return remove(path);
}
bool plat_remove_tree(const char *dir) { return nftw(dir, rm_entry, 16, FTW_DEPTH | FTW_PHYS) == 0; }

void plat_terminate(void) { _exit(0); }

// ---- device state for the performance overlay (runtime/ui/perf_overlay.mm)
#include <dirent.h>
#include <jni.h>
#include <stdatomic.h>

// What the activity reports once a second (TOTKRecompAndroidActivity.reportDeviceStats: public Android APIs; apps can't read
// the battery or most thermal sensors in /sys).
static pthread_mutex_t g_ds_lock = PTHREAD_MUTEX_INITIALIZER;
static PlatDeviceStats g_ds = {.batt_temp_c = -1, .batt_pct = -1, .thermal = -1, .headroom = -1};
static atomic_int g_headroom_milli;
static atomic_int g_batt_deci_c;

JNIEXPORT void JNICALL Java_com_totkrecompandroid_TOTKRecompAndroidActivity_nativeDeviceStats(JNIEnv *env, jclass cls, jfloat batt_temp_c,
                                                                            jfloat batt_pct, jfloat watts, jint thermal,
                                                                            jfloat headroom) {
    (void)env, (void)cls;
    pthread_mutex_lock(&g_ds_lock);
    g_ds.batt_temp_c = batt_temp_c;
    g_ds.batt_pct = batt_pct;
    g_ds.watts = watts;
    g_ds.thermal = thermal;
    g_ds.headroom = headroom;
    pthread_mutex_unlock(&g_ds_lock);
    atomic_store_explicit(&g_headroom_milli, headroom >= 0.0f ? (int)(headroom * 1000.0f) : 0, memory_order_relaxed);
    atomic_store_explicit(&g_batt_deci_c, batt_temp_c > 0.0f ? (int)(batt_temp_c * 10.0f + 0.5f) : 0, memory_order_relaxed);
    extern void framepace_thermal_sample(int thermal, float headroom);  // (hle/framepace.c: 30 fps while hot)
    framepace_thermal_sample(thermal, headroom);
}

// Battery temp in tenths of deg C (prefers Java BatteryManager telemetry; rate-limited /sys fallback if needed).
// Caller holds adpf_lock.
static int read_batt_deci_c(void) {
    int bt = atomic_load_explicit(&g_batt_deci_c, memory_order_relaxed);
    if (bt > 0) return bt;
    static int sys_probe;  // 0 untried, 1 ok, -1 denied
    static uint64_t next_sys_ns;
    static int cached_sys;
    if (sys_probe < 0) return 0;
    uint64_t now = plat_now_ns();
    if (now >= next_sys_ns) {
        next_sys_ns = now + 2000000000ull;
        FILE *f = fopen("/sys/class/power_supply/battery/temp", "re");
        if (!f) {
            if (errno == EACCES || errno == ENOENT || errno == EPERM) sys_probe = -1;
            return cached_sys;
        }
        long v = 0;
        if (fscanf(f, "%ld", &v) == 1 && v > 0) {
            if (v > 1000) v /= 100;  // normalize millidegrees if ever reported
            if (v > 0 && v < 1000) {
                cached_sys = (int)v;
                sys_probe = 1;
            }
        }
        fclose(f);
    }
    return cached_sys;
}

static uint64_t read_u64(const char *path) {
    char buf[64] = {0};
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    ssize_t n = read(fd, buf, sizeof buf - 1);
    close(fd);
    return n > 0 ? strtoull(buf, NULL, 10) : 0;
}

// The CPU clusters (cpufreq policies) and the thermal zones an app may read, found once.
static char g_policy[8][96];
static int g_npolicy = -1;
static char g_tzone[96];  // a readable SoC / CPU temperature (most aren't readable by apps)

static void find_sources(void) {
    if (g_npolicy >= 0) return;
    g_npolicy = 0;
    DIR *d = opendir("/sys/devices/system/cpu/cpufreq");
    if (d) {
        char names[8][32];
        int n = 0;
        for (struct dirent *e; (e = readdir(d)) && n < 8;)
            if (!strncmp(e->d_name, "policy", 6)) snprintf(names[n++], sizeof names[0], "%s", e->d_name);
        closedir(d);
        for (int i = 0; i < n; i++)  // (in core order: policy0, policy2, policy6 ...)
            for (int j = i + 1; j < n; j++)
                if (atoi(names[j] + 6) < atoi(names[i] + 6)) { char t[32]; memcpy(t, names[i], 32); memcpy(names[i], names[j], 32); memcpy(names[j], t, 32); }
        for (int i = 0; i < n; i++)
            snprintf(g_policy[g_npolicy++], sizeof g_policy[0], "/sys/devices/system/cpu/cpufreq/%s/scaling_cur_freq", names[i]);
    }
    int best = -1;  // (prefer CPU / SoC zones; any readable one beats none)
    for (int z = 0; z < 128; z++) {
        char tp[96], type[64] = {0}, path[96];
        snprintf(tp, sizeof tp, "/sys/class/thermal/thermal_zone%d/type", z);
        int fd = open(tp, O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        ssize_t n = read(fd, type, sizeof type - 1);
        close(fd);
        if (n <= 0) continue;
        snprintf(path, sizeof path, "/sys/class/thermal/thermal_zone%d/temp", z);
        uint64_t v = read_u64(path);
        if (!v || v > 200000) continue;
        int score = strstr(type, "cpu") ? 3 : strstr(type, "soc") || strstr(type, "aoss") ? 2 : 1;
        if (score > best) { best = score; snprintf(g_tzone, sizeof g_tzone, "%s", path); }
    }
    fprintf(stderr, "[perf] %d CPU clusters, temperature from %s\n", g_npolicy, g_tzone[0] ? g_tzone : "(none readable)");
}

void plat_device_stats(PlatDeviceStats *out) {
    find_sources();
    pthread_mutex_lock(&g_ds_lock);
    *out = g_ds;
    pthread_mutex_unlock(&g_ds_lock);
    out->ncluster = g_npolicy;
    for (int i = 0; i < g_npolicy; i++) out->cluster_mhz[i] = (uint32_t)(read_u64(g_policy[i]) / 1000);
    out->soc_temp_c = g_tzone[0] ? (float)read_u64(g_tzone) / 1000.0f : -1;
    // this process's CPU time since the last call, as a share of every core
    static uint64_t last_ticks, last_ns;
    char buf[1024] = {0};
    int fd = open("/proc/self/stat", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        ssize_t n = read(fd, buf, sizeof buf - 1);
        close(fd);
        const char *p = n > 0 ? strrchr(buf, ')') : NULL;  // (fields after the command name: utime = 14th, stime = 15th)
        unsigned long long ut = 0, st = 0;
        if (p && sscanf(p + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %llu %llu", &ut, &st) == 2) {
            uint64_t ticks = ut + st, ns = plat_now_ns();
            long hz = sysconf(_SC_CLK_TCK), cores = sysconf(_SC_NPROCESSORS_ONLN);
            if (last_ns && ns > last_ns && hz > 0 && cores > 0)
                out->cpu_pct = (float)((double)(ticks - last_ticks) / hz / ((ns - last_ns) / 1e9) / cores * 100.0);
            last_ticks = ticks, last_ns = ns;
        }
    }
    // memory: this process's resident set, and what the system has available
    out->rss_mb = out->avail_mb = 0;
    FILE *f = fopen("/proc/self/status", "re");
    if (f) {
        char line[256];
        while (fgets(line, sizeof line, f)) if (!strncmp(line, "VmRSS:", 6)) out->rss_mb = (uint32_t)(atoll(line + 6) / 1024);
        fclose(f);
    }
    if ((f = fopen("/proc/meminfo", "re"))) {
        char line[256];
        while (fgets(line, sizeof line, f)) if (!strncmp(line, "MemAvailable:", 13)) out->avail_mb = (uint32_t)(atoll(line + 13) / 1024);
        fclose(f);
    }
}

// ---- ADPF (Android Dynamic Performance Framework, API 33+): the presenting thread's work per frame against its
// target. Android's governor otherwise keeps a thread that works ~65% of each 60 fps frame on a middling clock (or
// core), and a frame with more of the game's work than usual (2-3x in places) overran: the overworld fell back to its
// 30 fps mode. Loaded at run time (minSdk 30). LARECOMP_NO_ADPF=1: off.
typedef struct APerformanceHintManager APerformanceHintManager;
typedef struct APerformanceHintSession APerformanceHintSession;

// LARECOMP_PIN=1 (experiment, off by default): the presenting thread (the game's main thread, which also records the
// frame) on the cores with the highest clock. Left to the scheduler it stays on the middle cluster (cores 0-5 at
// ~2.4 GHz on a Snapdragon 8 Elite) while the two prime cores idle at 1 GHz. But pinned, it crashed the game within a
// minute or two every time (2026-10-16, four runs): a job worker called into a job the main thread had already moved
// on from - a race in the game's job system that a main thread much faster than its workers wins (on the Switch every
// core runs at the same clock).
static cpu_set_t g_all_cores;
static bool g_pinned;

// LARECOMP_UCLAMP_MIN=<1-1024> (a test, issue #41): a utilization floor for every thread that starts here (the game's,
// the render thread, audio), so the governor runs their cores at least at that share of their top clock, however
// briefly each thread works. On a Snapdragon 8 Gen 3 (MagicOS) the game's busiest core stayed at ~600 MHz in the open
// world - ~12 fps - with the ADPF session on, the app in the game list and performance mode. Per thread, so the
// threads' relative speeds stay as they were (LARECOMP_PIN's fast main thread crashed the game's job system).
// sched_setattr with SCHED_FLAG_UTIL_CLAMP_MIN keeps the policy and priority; whether Android allows it (seccomp,
// SELinux, the cgroup's uclamp.max) goes to the log once.
static void apply_uclamp(int want, const char *role, atomic_int *logged) {
    if (want <= 0) return;
    if (want > 1024) want = 1024;
    struct {
        uint32_t size, policy;
        uint64_t flags;
        int32_t nice;
        uint32_t priority;
        uint64_t runtime, deadline, period;
        uint32_t util_min, util_max;
    } attr = {.size = 56, .flags = 0x08 | 0x10 | 0x20, .util_min = (uint32_t)want};  // (KEEP_POLICY | KEEP_PARAMS |
                                                                                    //  UTIL_CLAMP_MIN; struct ver. 1)
    long r = syscall(__NR_sched_setattr, 0, &attr, 0);
    if (!atomic_exchange(logged, 1))
        LOG("[android] uclamp.min %d for %s: %s\n", want, role, r ? strerror(errno) : "ok");
}

static _Atomic bool g_uclamp_max_denied;
static void apply_uclamp_max(pid_t tid, int umax, const char *role, atomic_int *logged) {
    if (tid <= 0 || atomic_load_explicit(&g_uclamp_max_denied, memory_order_acquire)) return;
    if (umax < 128) umax = 128;
    if (umax > 1024) umax = 1024;
    struct {
        uint32_t size, policy;
        uint64_t flags;
        int32_t nice;
        uint32_t priority;
        uint64_t runtime, deadline, period;
        uint32_t util_min, util_max;
    } attr = {.size = 56, .flags = 0x08 | 0x10 | 0x40, .util_max = (uint32_t)umax};  // (KEEP_POLICY | KEEP_PARAMS | UTIL_CLAMP_MAX)
    long r = syscall(__NR_sched_setattr, tid, &attr, 0);
    if (r != 0) atomic_store_explicit(&g_uclamp_max_denied, true, memory_order_release);
    if (!atomic_exchange(logged, 1))
        LOG("[android] uclamp.max %d for %s: %s\n", umax, role, r ? strerror(errno) : "ok");
}

static void uclamp_min_thread(void) {
    static int want = -1;
    if (want < 0) {
        const char *e = getenv("LARECOMP_UCLAMP_MIN");
        want = e && atoi(e) > 0 ? (atoi(e) > 1024 ? 1024 : atoi(e)) : 0;
    }
    static atomic_int logged;
    apply_uclamp(want, "threads", &logged);
}

// CPU cluster topology from cpufreq (Dimensity 9400: 4x A720 @ 2.40G, 3x X4 @ 3.30G, 1x X925 @ 3.62G).
static struct {
    int n;
    long max_khz[64];
    long best, low;
    cpu_set_t all, big, x4, prime, eff, no_prime;
    int n_all, n_big, n_x4, n_prime, n_eff, n_no_prime;
    bool hetero, has_mid_tier;
} g_topo;
static pthread_once_t g_topo_once = PTHREAD_ONCE_INIT;

static void topo_init(void) {
    CPU_ZERO(&g_topo.all);
    CPU_ZERO(&g_topo.big);
    CPU_ZERO(&g_topo.x4);
    CPU_ZERO(&g_topo.prime);
    CPU_ZERO(&g_topo.eff);
    CPU_ZERO(&g_topo.no_prime);
    for (int c = 0; c < CPU_SETSIZE && c < 64; c++) {
        char path[96];
        snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", c);
        FILE *f = fopen(path, "re");
        if (!f) continue;
        long v = 0;
        if (fscanf(f, "%ld", &v) != 1 || v <= 0) v = 0;
        fclose(f);
        g_topo.max_khz[c] = v;
        if (v > 0) {
            if (v > g_topo.best) g_topo.best = v;
            if (!g_topo.low || v < g_topo.low) g_topo.low = v;
            CPU_SET(c, &g_topo.all);
            g_topo.n_all++;
        }
        g_topo.n = c + 1;
    }
    if (!g_topo.best) return;
    long big_cut = g_topo.best * 85 / 100;
    for (int c = 0; c < g_topo.n; c++) {
        long v = g_topo.max_khz[c];
        if (v <= 0) continue;
        if (v == g_topo.best) { CPU_SET(c, &g_topo.prime); g_topo.n_prime++; }
        else { CPU_SET(c, &g_topo.no_prime); g_topo.n_no_prime++; }
        if (v >= big_cut) {
            CPU_SET(c, &g_topo.big);
            g_topo.n_big++;
            if (v < g_topo.best) { CPU_SET(c, &g_topo.x4); g_topo.n_x4++; }
        } else {
            CPU_SET(c, &g_topo.eff);
            g_topo.n_eff++;
        }
    }
    g_topo.has_mid_tier = g_topo.n_x4 >= 2 && g_topo.n_prime > 0;
    if (!g_topo.n_x4) { g_topo.x4 = g_topo.big; g_topo.n_x4 = g_topo.n_big; }
    if (!g_topo.n_no_prime) { g_topo.no_prime = g_topo.all; g_topo.n_no_prime = g_topo.n_all; }
    g_topo.hetero = g_topo.n_big > 0 && g_topo.n_eff > 0;
    LOG("[android] cpu topo: %d cores (%ld..%ld MHz), big=%d x4=%d prime=%d eff=%d\n", g_topo.n_all, g_topo.low / 1000,
        g_topo.best / 1000, g_topo.n_big, g_topo.n_x4, g_topo.n_prime, g_topo.n_eff);
}

// LARECOMP_RENDER_AFFINITY=<0|off|big|1|prime|2|x4|3> (default x4 on heterogeneous SoCs)
static int render_affinity_mode(void) {
    static int mode = -1;
    if (mode < 0) {
        pthread_once(&g_topo_once, topo_init);
        const char *e = getenv("LARECOMP_RENDER_AFFINITY");
        if (!e || !*e) mode = g_topo.hetero ? 3 : 0;
        else if (!strcmp(e, "0") || !strcmp(e, "off")) mode = 0;
        else if (!strcmp(e, "big") || !strcmp(e, "1")) mode = 1;
        else if (!strcmp(e, "prime") || !strcmp(e, "2")) mode = 2;
        else if (!strcmp(e, "x4") || !strcmp(e, "3")) mode = 3;
        else mode = 0;
    }
    return mode;
}

static bool avoid_prime_on(void) {
    static int on = -1;
    if (on < 0) {
        pthread_once(&g_topo_once, topo_init);
        const char *e = getenv("LARECOMP_ALLOW_PRIME");
        on = g_topo.hetero && g_topo.has_mid_tier && !(e && atoi(e) != 0);
    }
    return on != 0;
}

typedef struct {
    char name[280];
    uint64_t num;
} SaveBackupEntry;

static bool parse_save_backup_name(const char *name, uint64_t *num_out) {
    static const char prefix[] = "save_0.before-import";
    size_t plen = sizeof(prefix) - 1;
    if (strncmp(name, prefix, plen) != 0) return false;
    if (name[plen] == '\0') { *num_out = 1; return true; }
    if (name[plen] != '-') return false;
    const char *p = name + plen + 1;
    if (!*p) return false;
    for (const char *c = p; *c; c++)
        if (*c < '0' || *c > '9') return false;
    errno = 0;
    unsigned long long v = strtoull(p, NULL, 10);
    if (errno == ERANGE) return false;
    *num_out = (uint64_t)v;
    return true;
}

static int cmp_save_backup_desc(const void *pa, const void *pb) {
    const SaveBackupEntry *a = pa, *b = pb;
    if (b->num != a->num) return b->num > a->num ? 1 : -1;
    return strcmp(b->name, a->name);
}

static void prune_save_backups_in_dir(const char *save_dir, int keep) {
    DIR *d = opendir(save_dir);
    if (!d) return;
    size_t n = 0, cap = 0;
    SaveBackupEntry *ents = NULL;
    for (struct dirent *e; (e = readdir(d));) {
        uint64_t num = 0;
        if (!parse_save_backup_name(e->d_name, &num)) continue;
        if (strlen(e->d_name) >= sizeof ents[0].name) continue;
        char full[1400];
        int fn = snprintf(full, sizeof full, "%s/%s", save_dir, e->d_name);
        if (fn < 0 || (size_t)fn >= sizeof full) continue;
        struct stat st;
        if (lstat(full, &st) != 0 || !S_ISDIR(st.st_mode)) continue;  // directories only; never files/symlinks
        if (n == cap) {
            size_t ncap = cap ? cap * 2 : 16;
            SaveBackupEntry *ne = realloc(ents, ncap * sizeof *ents);
            if (!ne) break;
            ents = ne;
            cap = ncap;
        }
        snprintf(ents[n].name, sizeof ents[n].name, "%s", e->d_name);
        ents[n].num = num;
        n++;
    }
    closedir(d);
    if ((int)n <= keep) { free(ents); return; }
    qsort(ents, n, sizeof *ents, cmp_save_backup_desc);
    int removed = 0, failed = 0;
    for (size_t i = (size_t)keep; i < n; i++) {
        char full[1400];
        int fn = snprintf(full, sizeof full, "%s/%s", save_dir, ents[i].name);
        if (fn < 0 || (size_t)fn >= sizeof full) { failed++; continue; }
        if (plat_remove_tree(full)) removed++;
        else failed++;
    }
    if (removed || failed)
        LOG("[android] save backups in %s: pruned %d, failed %d (kept newest %d)\n", save_dir, removed, failed, keep);
    free(ents);
}

static pthread_once_t g_prune_saves_once = PTHREAD_ONCE_INIT;
static void prune_save_backups_once(void) {
    // Runs after rt_paths_init() so save_0.before-import* stays well below TOTKRecompAndroidActivity's < 100 cap.
    const char *en = getenv("LARECOMP_PRUNE_SAVE_BACKUPS");
    if (en && *en && atoi(en) == 0) return;
    int keep = 5;
    const char *ke = getenv("LARECOMP_SAVE_BACKUP_KEEP");
    if (ke && *ke) {
        int v = atoi(ke);
        if (v >= 1 && v <= 90) keep = v;
    }
    const char *root = rt_data_root();
    if (!root || !*root) return;
    char dir[1400];
    int dn = snprintf(dir, sizeof dir, "%s/save", root);
    if (dn > 0 && (size_t)dn < sizeof dir) prune_save_backups_in_dir(dir, keep);
    DIR *rd = opendir(root);
    if (!rd) return;
    for (struct dirent *e; (e = readdir(rd));) {
        if (e->d_name[0] != 'v' || e->d_name[1] < '0' || e->d_name[1] > '9') continue;
        bool digits = true;
        for (const char *c = e->d_name + 1; *c; c++)
            if (*c < '0' || *c > '9') { digits = false; break; }
        if (!digits) continue;
        char vdir[1200], sdir[1400];
        int vn = snprintf(vdir, sizeof vdir, "%s/%s", root, e->d_name);
        if (vn < 0 || (size_t)vn >= sizeof vdir) continue;
        struct stat st;
        if (lstat(vdir, &st) != 0 || !S_ISDIR(st.st_mode)) continue;
        int sn = snprintf(sdir, sizeof sdir, "%s/save", vdir);
        if (sn > 0 && (size_t)sn < sizeof sdir) prune_save_backups_in_dir(sdir, keep);
    }
    closedir(rd);
}

// The render thread (vulkan/async.c, ours: no part of the game's job system that LARECOMP_PIN broke) on the fastest
// cores. Left to the scheduler on a Galaxy Tab A9+ (Snapdragon 695: 2 x A78, 6 x A55) it sat on a little core,
// 90 ms a frame translating the world, while the game's thread had a big one (2026-11-08). Default: on low RAM
// (vulkan/exec.c vk_low_ram - the weak phones); LARECOMP_RENDER_BIG=1 / 0.
static pthread_mutex_t g_render_aff_lock = PTHREAD_MUTEX_INITIALIZER;
static cpu_set_t g_render_target_set;
static bool g_have_render_target;
static _Atomic uint64_t s_repin_backoff_until_ns;
static atomic_int s_repin_backoff_logged;

static int render_repin_on(void) {
    uint64_t until = atomic_load_explicit(&s_repin_backoff_until_ns, memory_order_acquire);
    if (until && plat_now_ns() < until) return 0;
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("LARECOMP_RENDER_REPIN");
        on = !e || !*e || atoi(e) != 0;
    }
    return on;
}

static void render_target_publish(const cpu_set_t *s) {
    pthread_mutex_lock(&g_render_aff_lock);
    g_render_target_set = *s;
    g_have_render_target = true;
    pthread_mutex_unlock(&g_render_aff_lock);
}

static void render_repin_tid(pid_t tid, const char *why) {
    if (!render_repin_on() || tid < 0) return;
    cpu_set_t want, cur, verify;
    bool have;
    pthread_mutex_lock(&g_render_aff_lock);
    want = g_render_target_set;
    have = g_have_render_target;
    pthread_mutex_unlock(&g_render_aff_lock);
    if (!have) return;
    CPU_ZERO(&cur);
    if (sched_getaffinity(tid, sizeof cur, &cur) != 0 || CPU_EQUAL(&cur, &want)) return;
    int r = sched_setaffinity(tid, sizeof want, &want);
    if (r == 0) {
        CPU_ZERO(&verify);
        if (sched_getaffinity(tid, sizeof verify, &verify) == 0 && CPU_EQUAL(&verify, &cur) && !CPU_EQUAL(&verify, &want)) {
            atomic_store_explicit(&s_repin_backoff_until_ns, plat_now_ns() + 2000000000ull, memory_order_release);
            if (!atomic_exchange(&s_repin_backoff_logged, 1))
                LOG("[android] kernel/ADPF overrode sched_setaffinity; backing off repin (2s)\n");
            return;
        }
    }
    static atomic_int dlog;
    if (atomic_fetch_add(&dlog, 1) < 12)
        LOG("[android] render thread affinity drifted (%s: %d->%d cores): %s\n", why,
            CPU_COUNT(&cur), CPU_COUNT(&want), r ? strerror(errno) : "repinned");
}

void plat_render_thread_pin(void) {
    pthread_once(&g_prune_saves_once, prune_save_backups_once);
    pthread_once(&g_topo_once, topo_init);
    int rmode = render_affinity_mode();
    if (rmode && g_topo.hetero) {
        // In 'prime' mode, start on big (4..7) so tex hash/tex check threads spawned here inherit all 4 X-cores;
        // plat_render_follow_clock() narrows render_main alone to prime (core 7) after startup.
        const cpu_set_t *s = rmode == 3 ? &g_topo.x4 : &g_topo.big;
        int r = sched_setaffinity(0, sizeof *s, s);
        render_target_publish(s);
        const char *ne = getenv("LARECOMP_RENDER_NICE");
        int nice_v = ne && *ne ? atoi(ne) : -10;
        setpriority(PRIO_PROCESS, (id_t)gettid(), nice_v);
        const char *ue = getenv("LARECOMP_RENDER_UCLAMP");
        static atomic_int ulog;
        if (ue && atoi(ue) > 0) apply_uclamp(atoi(ue), "render thread", &ulog);
        LOG("[android] render thread affinity mode=%d (%d cores, nice %d): %s\n", rmode, CPU_COUNT(s), nice_v,
            r ? strerror(errno) : "ok");
        return;
    }
    const char *e = getenv("LARECOMP_RENDER_BIG");
    extern bool vk_low_ram(void);
    if (e ? !atoi(e) : !vk_low_ram()) return;
    if (!g_topo.best || g_topo.n_prime == 0 || g_topo.n_prime == g_topo.n_all) return;
    int r = sched_setaffinity(0, sizeof g_topo.prime, &g_topo.prime);
    LOG("[android] render thread on the %d fastest cores (%ld MHz): %s\n", g_topo.n_prime, g_topo.best / 1000,
        r ? strerror(errno) : "ok");
}

void plat_thread_unpin(void) {
    pthread_once(&g_topo_once, topo_init);
    if (avoid_prime_on()) sched_setaffinity(0, sizeof g_topo.no_prime, &g_topo.no_prime);
    else if (g_pinned) sched_setaffinity(0, sizeof g_all_cores, &g_all_cores);
    uclamp_min_thread();
}

// Guest thread affinity / uclamp (called from kernel.c thread_main after plat_thread_unpin).
// LARECOMP_GUEST_AFFINITY=<0|off|big|1|x4|2|prio|3>, LARECOMP_GUEST_PRIO_CUT=<48>, LARECOMP_GUEST_UCLAMP=<1..1024>.
static int g_guest_mode, g_guest_prio_cut, g_guest_x4, g_guest_uclamp;
static pthread_once_t g_guest_cfg_once = PTHREAD_ONCE_INIT;
static void guest_cfg_init(void) {
    const char *e = getenv("LARECOMP_GUEST_AFFINITY");
    if (!e || !*e) g_guest_mode = 3;  // default prio (only active when g_topo.hetero)
    else if (!strcmp(e, "0") || !strcmp(e, "off")) g_guest_mode = 0;
    else if (!strcmp(e, "big") || !strcmp(e, "1")) g_guest_mode = 1;
    else if (!strcmp(e, "x4") || !strcmp(e, "2")) g_guest_mode = 2;
    else if (!strcmp(e, "prio") || !strcmp(e, "3")) g_guest_mode = 3;
    else g_guest_mode = 0;
    const char *pc = getenv("LARECOMP_GUEST_PRIO_CUT");
    g_guest_prio_cut = pc && *pc ? atoi(pc) : 48;
    const char *gx = getenv("LARECOMP_GUEST_X4");
    if (gx && *gx) g_guest_x4 = atoi(gx) != 0;
    else {
        pthread_once(&g_topo_once, topo_init);
        // On 3-tier SoCs (e.g. Dimensity 9400: 1x X925 + 3x X4 + 4x A720), keep high-prio guest threads on the
        // 3x X4 cluster instead of waking the power-hungry X925 prime core (-1.5 to -2.5 W, -10C SoC).
        g_guest_x4 = g_topo.hetero && g_topo.n_x4 >= 2 && g_topo.n_prime > 0;
    }
    const char *ue = getenv("LARECOMP_GUEST_UCLAMP");
    g_guest_uclamp = ue && atoi(ue) > 0 ? atoi(ue) : 0;
}
void plat_guest_thread_init(int prio, int core) {
    (void)core;
    pthread_once(&g_prune_saves_once, prune_save_backups_once);
    pthread_once(&g_guest_cfg_once, guest_cfg_init);
    if (!g_guest_mode && !g_guest_uclamp) return;
    pthread_once(&g_topo_once, topo_init);
    bool is_high = g_guest_mode != 3 || prio <= g_guest_prio_cut;
    if (g_guest_mode && g_topo.hetero) {
        const cpu_set_t *s = (g_guest_mode == 1) ? &g_topo.big :
                             (g_guest_mode == 2) ? &g_topo.x4 :
                             is_high             ? (g_guest_x4 ? &g_topo.x4 : &g_topo.big) :
                                                   &g_topo.eff;
        sched_setaffinity(0, sizeof *s, s);
        static atomic_int glog;
        if (!atomic_exchange(&glog, 1))
            LOG("[android] guest thread affinity mode=%d (cut %d, x4=%d)\n", g_guest_mode, g_guest_prio_cut, g_guest_x4);
    }
    if (g_guest_uclamp > 0 && is_high) {
        static atomic_int ulog;
        apply_uclamp(g_guest_uclamp, "guest threads", &ulog);
    }
}

// The render thread on the cores whose clock is allowed higher right now (called on its presents; looks once a
// second). HyperOS throttles the two prime cores hardest when the phone is hot - 1.69 GHz against 2.2-3.5 for the
// other six (2026-10-31, TOTK in the woods with Game Space) - and the scheduler kept the render thread, the frame's
// limit, on a prime core. The 8 Elite's cores are one design, only the clocks differ. Only while the prime cores are
// held below the others; otherwise the thread may run anywhere, as before. LARECOMP_FOLLOW_CLOCK=0: off;
// LARECOMP_AB=<frames>:followclk alternates it (side 0: anywhere).
void plat_render_follow_clock(void) {
    static int on = -1, pct = -1;
    if (on < 0) {
        on = !getenv("LARECOMP_FOLLOW_CLOCK") || atoi(getenv("LARECOMP_FOLLOW_CLOCK"));
        const char *pe = getenv("LARECOMP_FOLLOW_CLOCK_PCT");
        pct = pe && atoi(pe) > 0 && atoi(pe) <= 100 ? atoi(pe) : 100;
    }
    if (!on) return;
    pthread_once(&g_topo_once, topo_init);
    int rmode = render_affinity_mode();
    static uint64_t next, presents;
    presents++;
    static int applied = -1;  // (0: anywhere, 1: the faster cores)
    static cpu_set_t fast, any, last_set;
    static bool have_last;
    extern int vk_ab(const char *what);
    int ab = vk_ab("followclk");
    uint64_t now = plat_now_ns();
    if (now >= next) {
        next = now + 1000000000ull;
        long mx[64] = {0}, best = 0, low = 0;
        long big_best = 0, x4_max = 0, prime_max = 0, eff_max = 0;
        static int sysfs_denied = 0;
        int n = 0;
        int ncpu = (g_topo.n > 0 && g_topo.n <= 64) ? g_topo.n : 64;
        if (!sysfs_denied) {
            for (int c = 0; c < ncpu; c++) {
                char path[96];
                snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cpufreq/scaling_max_freq", c);
                FILE *f = fopen(path, "re");
                if (!f) continue;
                if (fscanf(f, "%ld", &mx[c]) != 1) mx[c] = 0;
                fclose(f);
                n = c + 1;
            }
            if (n == 0 && g_topo.n > 0) sysfs_denied = 1;
        }
        // ColorOS denies scaling_max_freq (EACCES) to apps; fall back to cpuinfo_max_freq in g_topo so
        // cluster selection does not reset to all 8 cores with "0..0 MHz".
        if (!n && g_topo.n > 0) {
            for (int c = 0; c < g_topo.n; c++) mx[c] = g_topo.max_khz[c];
            n = g_topo.n;
        }
        for (int c = 0; c < n; c++) {
            if (mx[c] > best) best = mx[c];
            if (!low || (mx[c] && mx[c] < low)) low = mx[c];
            if (g_topo.hetero) {
                if (CPU_ISSET(c, &g_topo.big) && mx[c] > big_best) big_best = mx[c];
                if (CPU_ISSET(c, &g_topo.x4) && mx[c] > x4_max) x4_max = mx[c];
                if (CPU_ISSET(c, &g_topo.prime) && mx[c] > prime_max) prime_max = mx[c];
                if (CPU_ISSET(c, &g_topo.eff) && mx[c] > eff_max) eff_max = mx[c];
            }
        }
        CPU_ZERO(&fast);
        CPU_ZERO(&any);
        if (rmode && g_topo.hetero) {
            any = g_topo.all;
            extern int framepace_thermal_level(void);
            int tl = framepace_thermal_level();
            if (rmode == 2 && presents >= 120) {
                if (tl == 0 && prime_max >= x4_max * 9 / 10 && prime_max >= eff_max * 11 / 10) fast = g_topo.prime;
                else if (x4_max >= eff_max * 9 / 10) fast = g_topo.x4;
                else fast = g_topo.all;
            } else if (rmode == 3) {
                fast = x4_max >= eff_max * 9 / 10 ? g_topo.x4 : g_topo.all;
            } else {
                int k = 0;
                for (int c = 0; c < n; c++)
                    if (CPU_ISSET(c, &g_topo.big) && mx[c] >= big_best * 85 / 100) { CPU_SET(c, &fast); k++; }
                if (!k || big_best < eff_max * 85 / 100) fast = g_topo.all;
            }
            static long last_best, last_low;
            static int last_tl = -1;
            if (best != last_best || low != last_low || tl != last_tl) {
                static int nlog;
                if (nlog++ < 40)
                    LOG("[android] cpu clock caps: %ld..%ld MHz (tl %d); render thread on %d cores\n", low / 1000,
                        best / 1000, tl, CPU_COUNT(&fast));
                last_best = best, last_low = low, last_tl = tl;
            }
        } else {
            int k = 0;
            for (int c = 0; c < n; c++) {
                if (mx[c]) CPU_SET(c, &any);
                if (mx[c] && mx[c] >= best * pct / 100) { CPU_SET(c, &fast); k++; }
            }
            // (the faster ones only when some cores are held at least 10% below them and they are more than two - not the
            // prime pair alone when cool)
            bool split = best && low && low < best * 9 / 10 && k > 2;
            if (!split) fast = any;
            static long last_best, last_low;
            if (best != last_best || low != last_low) {
                static int nlog;
                if (nlog++ < 40) LOG("[android] cpu clock caps: %ld..%ld MHz; render thread on %d cores\n", low / 1000, best / 1000, split ? k : CPU_COUNT(&any));
                last_best = best, last_low = low;
            }
        }
        applied = -1;  // (re-applied below)
    }
    int want = ab == 0 ? 0 : 1;
    const cpu_set_t *target_set = want ? &fast : &any;
    if (applied != want || !have_last || !CPU_EQUAL(&last_set, target_set)) {
        applied = want;
        last_set = *target_set;
        have_last = true;
        sched_setaffinity(0, sizeof(cpu_set_t), target_set);
        render_target_publish(target_set);
        plat_adpf_repin_check();
    } else {
        // ColorOS ADPF (setThreads / hints) can reset cpus_allowed back to 0..7 ~2ms after report2.
        render_repin_tid(0, "present");
        plat_adpf_repin_check();
    }
}

static void pin_to_fastest_cores(void) {
    if (!getenv("LARECOMP_PIN")) return;
    long best = 0, mhz[CPU_SETSIZE] = {0};
    int n = 0;
    for (int c = 0; c < CPU_SETSIZE && c < 64; c++) {
        char path[96];
        snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", c);
        FILE *f = fopen(path, "re");
        if (!f) continue;
        if (fscanf(f, "%ld", &mhz[c]) != 1) mhz[c] = 0;
        fclose(f);
        if (mhz[c] > best) best = mhz[c];
        n = c + 1;
    }
    cpu_set_t set;
    CPU_ZERO(&set);
    int k = 0;
    for (int c = 0; c < n; c++)
        if (mhz[c] == best) {
            CPU_SET(c, &set);
            k++;
        }
    if (!best || k == 0 || k == n) return;  // (one cluster: nothing to pick)
    if (sched_getaffinity(0, sizeof g_all_cores, &g_all_cores)) return;
    g_pinned = true;  // (before: a thread started from here from now on goes back to g_all_cores)
    int r = sched_setaffinity(0, sizeof set, &set);
    LOG("[android] presenting thread on the %d fastest cores (%ld MHz): %s\n", k, best / 1000, r ? strerror(errno) : "ok");
}

// One session for both threads by default (the presenting thread and the render thread; LARECOMP_ADPF_SPLIT=1 for
// two separate sessions). The presenting thread reports the frame's critical path (max of both threads' busy times).
typedef struct AWorkDuration AWorkDuration;
static int loaded;  // 0 untried, 1 on, -1 off, -2 disabled
static int s_split = -1;
static int s_errors, s_last_error, s_recreated;
static int32_t s_presenting_tid, s_render_tid;
static _Atomic int32_t s_presenting_tid_a, s_render_tid_a;
static _Atomic uint64_t g_pres_repin_cnt;
static int s_session_threads;
static float s_target_ms, s_work_ms, s_game_ms, s_render_ms;
static int s_game_cpu = -1, s_render_cpu = -1;

static pthread_mutex_t adpf_lock = PTHREAD_MUTEX_INITIALIZER;
// The game's busiest threads (kernel_hot_tids), in the single session beside the presenting and render threads:
// the frame waits on its job workers. s_extra_dirty: set_threads again at the next report.
static int32_t s_extra[16], s_active_extra[16];
static int s_nextra, s_nactive_extra;
static bool s_extra_dirty;
void plat_adpf_extra_threads(const int32_t *tids, int n) {
    pthread_mutex_lock(&adpf_lock);
    if (n > 16) n = 16;
    if (n != s_nextra || memcmp(tids, s_extra, (size_t)n * sizeof *tids)) {
        memcpy(s_extra, tids, (size_t)n * sizeof *tids);
        s_nextra = n;
        s_extra_dirty = true;
    }
    pthread_mutex_unlock(&adpf_lock);
}

static void repin_tid_to(pid_t tid, const cpu_set_t *want) {
    if (!render_repin_on() || tid < 0) return;
    cpu_set_t cur, verify;
    CPU_ZERO(&cur);
    if (sched_getaffinity(tid, sizeof cur, &cur) == 0 && !CPU_EQUAL(&cur, want)) {
        int r = sched_setaffinity(tid, sizeof *want, want);
        if (r == 0) {
            CPU_ZERO(&verify);
            if (sched_getaffinity(tid, sizeof verify, &verify) == 0 && CPU_EQUAL(&verify, &cur) && !CPU_EQUAL(&verify, want)) {
                atomic_store_explicit(&s_repin_backoff_until_ns, plat_now_ns() + 2000000000ull, memory_order_release);
                if (!atomic_exchange(&s_repin_backoff_logged, 1))
                    LOG("[android] kernel/ADPF overrode sched_setaffinity; backing off repin (2s)\n");
                return;
            }
        }
        if (tid == 0 || tid == atomic_load_explicit(&s_presenting_tid_a, memory_order_relaxed)) {
            uint64_t c = atomic_fetch_add(&g_pres_repin_cnt, 1);
            if (c < 6)
                LOG("[android] presenting thread affinity drifted (%d->%d cores): %s\n",
                    CPU_COUNT(&cur), CPU_COUNT(want), r ? strerror(errno) : "repinned");
        }
    }
}

static void adpf_repin_session_locked(const char *why) {
    if (s_render_tid > 0) render_repin_tid(s_render_tid, why);
    if (!avoid_prime_on()) return;
    pthread_once(&g_guest_cfg_once, guest_cfg_init);
    const cpu_set_t *want = (g_guest_mode && g_guest_x4) ? &g_topo.x4 : &g_topo.no_prime;
    if (s_presenting_tid > 0) repin_tid_to(0, want);
    for (int i = 0; i < s_nactive_extra; i++)
        if (s_active_extra[i] > 0) repin_tid_to(s_active_extra[i], want);
}

void plat_adpf_repin_check(void) {
    if (!render_repin_on()) return;
    pthread_once(&g_topo_once, topo_init);
    int32_t rtid = atomic_load_explicit(&s_render_tid_a, memory_order_acquire);
    if (rtid > 0) render_repin_tid(rtid, "check");
    if (!avoid_prime_on()) return;
    int32_t ptid = atomic_load_explicit(&s_presenting_tid_a, memory_order_acquire);
    if (ptid > 0) {
        pthread_once(&g_guest_cfg_once, guest_cfg_init);
        const cpu_set_t *want = (g_guest_mode && g_guest_x4) ? &g_topo.x4 : &g_topo.no_prime;
        repin_tid_to(ptid, want);
    }
}

// Caller holds adpf_lock, including initialization and session replacement.
static void adpf_work_locked(int slot, uint64_t work_ns, uint64_t target_ns, uint64_t gpu_ns, uint64_t game_ns) {
    static APerformanceHintManager *(*get_manager)(void);
    static APerformanceHintSession *(*create)(APerformanceHintManager *, const int32_t *, size_t, int64_t);
    static int (*report)(APerformanceHintSession *, int64_t);
    static int (*retarget)(APerformanceHintSession *, int64_t);
    static int (*set_threads)(APerformanceHintSession *, const int32_t *, size_t);
    static void (*close_session)(APerformanceHintSession *);
    static int state[2];  // per slot: 0 untried, 1 on, -1 off
    static APerformanceHintSession *session[2];
    static uint64_t target[2];
    // (API 35+: a work duration with the GPU's time - the governor then raises the GPU's clock too)
    static AWorkDuration *(*wd_create)(void);
    static void (*wd_start)(AWorkDuration *, int64_t), (*wd_total)(AWorkDuration *, int64_t), (*wd_cpu)(AWorkDuration *, int64_t),
        (*wd_gpu)(AWorkDuration *, int64_t);
    static int (*report2)(APerformanceHintSession *, AWorkDuration *);
    static AWorkDuration *wd;
    if (loaded < 0 || state[slot] < 0) return;
    if (!loaded) {
        if (getenv("LARECOMP_NO_ADPF")) { loaded = -2; return; }
        loaded = -1;
        void *lib = dlopen("libandroid.so", RTLD_NOW);
        if (!lib) return;
        get_manager = (APerformanceHintManager * (*)(void)) dlsym(lib, "APerformanceHint_getManager");
        create = (APerformanceHintSession * (*)(APerformanceHintManager *, const int32_t *, size_t, int64_t))
            dlsym(lib, "APerformanceHint_createSession");
        report = (int (*)(APerformanceHintSession *, int64_t))dlsym(lib, "APerformanceHint_reportActualWorkDuration");
        retarget = (int (*)(APerformanceHintSession *, int64_t))dlsym(lib, "APerformanceHint_updateTargetWorkDuration");
        set_threads = (int (*)(APerformanceHintSession *, const int32_t *, size_t))dlsym(lib, "APerformanceHint_setThreads");
        close_session = (void (*)(APerformanceHintSession *))dlsym(lib, "APerformanceHint_closeSession");
        if (!get_manager || !create || !report || !retarget) return;
        wd_create = (AWorkDuration * (*)(void)) dlsym(lib, "AWorkDuration_create");
        wd_start = (void (*)(AWorkDuration *, int64_t))dlsym(lib, "AWorkDuration_setWorkPeriodStartTimestampNanos");
        wd_total = (void (*)(AWorkDuration *, int64_t))dlsym(lib, "AWorkDuration_setActualTotalDurationNanos");
        wd_cpu = (void (*)(AWorkDuration *, int64_t))dlsym(lib, "AWorkDuration_setActualCpuDurationNanos");
        wd_gpu = (void (*)(AWorkDuration *, int64_t))dlsym(lib, "AWorkDuration_setActualGpuDurationNanos");
        report2 = (int (*)(APerformanceHintSession *, AWorkDuration *))dlsym(lib, "APerformanceHint_reportActualWorkDuration2");
        if (wd_create && wd_start && wd_total && wd_cpu && wd_gpu && report2) wd = wd_create();
        LOG("[android] performance hints with the GPU's time: %s\n", wd ? "yes" : "no (API < 35)");
        {   // (whether the GPU's clock can be read, logged once: below)
            void plat_gpu_clock_mhz(int *now_mhz, int *cap_mhz);
            int g, cap;
            plat_gpu_clock_mhz(&g, &cap);
        }
        loaded = 1;
    }
    if (s_split < 0) s_split = getenv("LARECOMP_ADPF_SPLIT") != NULL;

    // Target duration adjustment: default 0% margin on heterogeneous SoCs (20% elsewhere); LARECOMP_ADPF_MARGIN=n,
    // LARECOMP_ADPF_TARGET_US=n. Clamped to actual g_settings.fps_mode (22.5 ms for 40 fps so Dimensity 9400 keeps
    // clocks inside the 24.64 ms 121.7Hz/3 grid, 33.3 ms for 30 fps).
    // LARECOMP_ADPF_THERMAL=2 (default): aligned with framepace.c real thermal thresholds — do NOT inflate ADPF
    // target_ns to 27.5/30/33.3 ms at normal cool play (thermal status 0, bat 36-40C, headroom 0.34-0.58), which
    // previously downclocked Dimensity 9400 into 36/33/30 fps plateaus while the SoC was completely cool.
    static int target_override_us = -1, margin_pct = -1, max_extra = -1, max_extra_env = 0, split_extra = -1, adpf_therm = -1;
    static int adpf_skip_render = -1;
    static int batt_warm_dc = -1, batt_hot_dc = -1, batt_crit_dc = -1;
    if (target_override_us < 0) {
        pthread_once(&g_topo_once, topo_init);
        const char *ir = getenv("LARECOMP_ADPF_INCLUDE_RENDER");
        adpf_skip_render = (ir && *ir) ? (atoi(ir) == 0) : 0;
        const char *to = getenv("LARECOMP_ADPF_TARGET_US");
        target_override_us = to ? atoi(to) : 0;
        const char *mp = getenv("LARECOMP_ADPF_MARGIN");
        margin_pct = mp && *mp ? atoi(mp) : (g_topo.hetero ? 0 : 20);
        const char *me = getenv("LARECOMP_ADPF_MAX_EXTRA");
        max_extra_env = (me && *me) ? 1 : 0;
        max_extra = max_extra_env ? atoi(me) : 4;
        if (max_extra < 0) max_extra = 0;
        if (max_extra > 16) max_extra = 16;
        split_extra = getenv("LARECOMP_ADPF_SPLIT_EXTRA") && atoi(getenv("LARECOMP_ADPF_SPLIT_EXTRA")) != 0;
        const char *at = getenv("LARECOMP_ADPF_THERMAL");
        adpf_therm = at && *at ? atoi(at) : 2;
        const char *bw = getenv("LARECOMP_ADPF_BATT_WARM_DC");
        const char *bh = getenv("LARECOMP_ADPF_BATT_HOT_DC");
        const char *bc = getenv("LARECOMP_ADPF_BATT_CRIT_DC");
        batt_warm_dc = bw && *bw ? atoi(bw) : 376;
        batt_hot_dc  = bh && *bh ? atoi(bh) : 385;
        batt_crit_dc = bc && *bc ? atoi(bc) : 398;
    }
    int fm = __atomic_load_n(&g_settings.fps_mode, __ATOMIC_RELAXED);
    extern bool rt_in_cutscene(void);
    extern int g_present_interval;
    extern bool vk_fg_wants_headroom(void);
    bool game_30 = rt_in_cutscene() || __atomic_load_n(&g_present_interval, __ATOMIC_RELAXED) >= 2;
    bool fg_hr = vk_fg_wants_headroom() && !rt_in_cutscene();
    extern int framepace_thermal_level(void);
    int cur_tl = framepace_thermal_level();
    int cur_bt = adpf_therm >= 2 ? read_batt_deci_c() : 0;
    int cur_hm = adpf_therm >= 2 ? atomic_load_explicit(&g_headroom_milli, memory_order_relaxed) : 0;
    // v99: Closed-loop thermal-efficient ADPF target for 30.43 fps (Native 30 & 2x FG, 32.87 ms period).
    // Replaces permanent 23.0 ms overvolt (7.0-10.55 W -> ColorOS Stage 10 14 FPS cliff) with 26.5-28.0 ms cruise
    // that instantaneously tightens toward 23.0 ms ONLY when actual/EMA work approaches the 32.87 ms deadline.
    static int fg30_base_us = -1, fg30_auto = -1;
    static AdpfFm1AutoState fm1_auto_st;
    if (fg30_base_us < 0) {
        const char *fe = getenv("LARECOMP_ADPF_FG30_US");
        fg30_base_us = fe && atoi(fe) > 0 ? atoi(fe) : 0;
        const char *fa = getenv("LARECOMP_ADPF_FG30_AUTO");
        fg30_auto = fg30_base_us > 0 ? 0 : (!fa || atoi(fa) != 0);
    }
    int eff_fm1_us = fg30_base_us > 0 ? fg30_base_us : (fg_hr ? 23000 : 26000);
    // v105: In fm==1 (already 30.43 fps), keep adpf_fm1_auto_target_us active even when rt_in_cutscene() triggers
    // (cutscenes already clear fg_hr -> cooler !fg_hr curve; bypassing with a fixed 29.5 ms lock starved heavy
    // 4,400-draw scenes/dialogues straight down to 16-18 fps with 0.6 ms GPU wait in the v104 live log!).
    if (fm == 1 && fg30_auto && slot == 0) {
        uint64_t crit_ns = work_ns > gpu_ns ? work_ns : gpu_ns;
        eff_fm1_us = adpf_fm1_auto_target_us(&fm1_auto_st, (float)crit_ns / 1e6f, fg_hr, cur_tl, cur_hm, cur_bt);
    } else if (fm == 1 && fg30_auto && fm1_auto_st.tgt_us > 0) {
        eff_fm1_us = fm1_auto_st.tgt_us;
    }
    if (!target_override_us) {
        extern int vk_between_fps(void);
        uint64_t mode_ns = 0;
        if (fm == 1) mode_ns = (uint64_t)eff_fm1_us * 1000ull;
        else if (fm == 3) mode_ns = 50000000ull;
        else if (game_30 && !fg_hr && (fm == 0 || fm == 2 || fm == 4 || fm == 5)) {
            mode_ns = 31000000ull;  // game itself is locked to 30 fps (cutscene / map / inventory / dialogue / Game Over)
        } else if (fm == 4) {
            int bfps = vk_between_fps();
            if (bfps >= 40) mode_ns = 22500000ull;  // ~9% headroom inside 24.64 ms (121.74 Hz / 3)
            else mode_ns = 1000000000ull / (uint64_t)(bfps > 0 ? bfps : 30);
        }
#ifndef LARECOMP_NO_FFMPEG
        // The 30 fps opener has ~32.9 ms per frame even when gameplay targets
        // 40/60 fps. Give its decoder/render work 30 ms, leaving presentation slack.
        extern bool movie_showing_opening(void);
        if ((fm == 0 || fm == 2 || fm == 4 || fm == 5) && !game_30 && mode_ns < 30000000ull &&
            movie_showing_opening() && !getenv("LARECOMP_MOVIE_FPS"))
            mode_ns = 30000000ull;
#endif
        if (fm == 1 && fg30_auto) target_ns = mode_ns;
        else if (target_ns < mode_ns) target_ns = mode_ns;
    }
    int eff_margin = margin_pct;
    if (adpf_therm) {
        int tl = cur_tl;
        int hm = cur_hm;
        int bt = cur_bt;
        // Gate headroom inflation on cur_tl >= 1 so noisy headroom=0.85-0.91 at status 0 (cold room, 35.9C batt)
        // never downclocks 40.58 fps into 30/35 fps plateaus.
        // v99/v105: When fg30_auto manages fm==1, honor its closed-loop thermal-safe target directly instead of
        // slamming a hard 29.5 ms floor; otherwise keep v98e's graded floor_30.
        uint64_t floor_30 = (fm == 1 && fg30_auto) ? (uint64_t)eff_fm1_us * 1000ull
                          : (fg_hr && tl <= 2 && hm < 800 && (bt <= 0 || bt < 410)) ? (uint64_t)eff_fm1_us * 1000ull
                          : (fg_hr && hm < 880) ? 26500000ull
                          : (fm == 1 && hm < 920) ? 29500000ull
                          : (fm == 1) ? 31500000ull : 33333333ull;
        if (tl >= 3) {
            eff_margin = 0;
            if (target_ns < floor_30) target_ns = floor_30;
        } else if (tl >= 2 || (adpf_therm >= 2 && ((tl >= 1 && hm >= 900) || (bt > 0 && bt >= batt_crit_dc)))) {
            eff_margin = 0;
            if (target_ns < floor_30) target_ns = floor_30;
        } else if (adpf_therm >= 2 && ((tl >= 1 && hm >= 850) || (bt > 0 && bt >= batt_hot_dc))) {
            eff_margin = 0;
            if (fm != 1 && target_ns < 28500000ull) target_ns = 28500000ull;
            else if (fm == 1 && target_ns < floor_30) target_ns = floor_30;
        } else if (tl == 1 || (adpf_therm >= 2 && (bt > 0 && bt >= batt_warm_dc))) {
            eff_margin = 0;
            uint64_t warm_ns = adpf_therm >= 2 ? 22800000ull : 20000000ull;
            if (target_ns < warm_ns) target_ns = warm_ns;
        }
    }
    int eff_max_extra = max_extra;
    if (!max_extra_env && adpf_therm) {
        int tl_cap = (cur_hm >= 920) ? 1
                   : (cur_tl >= 3 || (cur_tl >= 2 && (!fg_hr || cur_hm >= 800)) || (game_30 && !fg_hr) || (fm == 1 && !fg_hr && cur_tl >= 1)) ? 2
                   : (cur_tl >= 1 ? (fg_hr ? 3 : 2) : 4);
        // v98/v105: In 30 fps mode, avoid boosting idle guest worker threads on light scenes (saves -0.8 to -1.5 W),
        // BUT promote 1-2 busy guest workers on demand when critical-path CPU time (s_crit_ms = period - vsync - gpu_wt)
        // exceeds 25.5 / 28.5 ms (prevents 40-96 ms [kernel] core 0 worker starvation stalls in heavy open-world areas!).
        if (fm == 1) {
            static int fm1_extra_cap = 0;
            static float s_crit_ms = 0.0f;
            if (slot == 0 && work_ns > 0) {
                float cw = (float)work_ns / 1e6f;
                if (cw > 65.0f) cw = 65.0f;
                s_crit_ms = s_crit_ms > 0.0f ? (cw > s_crit_ms ? s_crit_ms * 0.75f + cw * 0.25f : s_crit_ms * 0.92f + cw * 0.08f) : cw;
            }
            bool allow_boost = cur_tl < 3 && cur_hm < 750 && (cur_bt <= 0 || cur_bt < 410);
            if (s_game_ms > 15.0f || (allow_boost && s_crit_ms > 28.5f)) fm1_extra_cap = 2;
            else if (s_game_ms > 11.0f || (allow_boost && s_crit_ms > 25.5f)) { if (fm1_extra_cap < 1) fm1_extra_cap = 1; }
            else if (s_game_ms < 8.0f && s_crit_ms < 22.0f) fm1_extra_cap = 0;
            else if (s_game_ms < 12.5f && s_crit_ms < 26.0f && fm1_extra_cap > 1) fm1_extra_cap = 1;
            if (!allow_boost && fm1_extra_cap > 1) fm1_extra_cap = 1;
            if (tl_cap > fm1_extra_cap) tl_cap = fm1_extra_cap;
        }
        if (eff_max_extra > tl_cap) eff_max_extra = tl_cap;
    }
    static int last_eff_max = -1;
    if (eff_max_extra != last_eff_max) {
        last_eff_max = eff_max_extra;
        if (session[0]) s_extra_dirty = true;
    }
    if (target_override_us > 0) target_ns = (uint64_t)target_override_us * 1000ull;
    else if (eff_margin > 0 && eff_margin < 100) target_ns = target_ns * (100 - eff_margin) / 100;

    if (slot == 0) {  // Presenting thread (game's main loop)
        s_presenting_tid = (int32_t)gettid();
        atomic_store_explicit(&s_presenting_tid_a, s_presenting_tid, memory_order_release);
        s_game_cpu = sched_getcpu();
        float gms = (float)(game_ns ? game_ns : work_ns) / 1e6f;
        s_game_ms = s_game_ms > 0 ? s_game_ms * 0.9f + gms * 0.1f : gms;
        s_work_ms = (float)work_ns / 1e6f;
        s_target_ms = (float)target_ns / 1e6f;
    } else {          // Render thread (Vulkan command translation)
        s_render_tid = (int32_t)gettid();
        atomic_store_explicit(&s_render_tid_a, s_render_tid, memory_order_release);
        s_render_cpu = sched_getcpu();
        float rms = (float)work_ns / 1e6f;
        s_render_ms = s_render_ms > 0 ? s_render_ms * 0.9f + rms * 0.1f : rms;
    }

    // Only the presenting thread owns the unified session; render publishes telemetry.
    if (!s_split && slot != 0) return;

    APerformanceHintManager *m = get_manager();
    if (!m) return;

    if (!s_split) {
        // --- Single session mode (both threads in session[0]) ---
        if (!session[0]) {
            if (slot == 0) pin_to_fastest_cores();
            int32_t tids[2];
            int ntids = 0;
            if (s_presenting_tid > 0) tids[ntids++] = s_presenting_tid;
            if (!adpf_skip_render && s_render_tid > 0) tids[ntids++] = s_render_tid;
            if (ntids > 0) {
                session[0] = create(m, tids, (size_t)ntids, (int64_t)target_ns);
                if (session[0]) {
                    s_session_threads = ntids;
                    s_nactive_extra = 0;
                    target[0] = target_ns;
                    state[0] = 1;
                    adpf_repin_session_locked("adpf_create");
                    LOG("[android] performance hint single session (%d thread%s%s): on\n", ntids, ntids > 1 ? "s" : "",
                        adpf_skip_render ? ", render pinned on X4 outside ADPF" : "");
                } else {
                    s_errors++;
                    s_last_error = errno;
                }
            }
        } else if (s_extra_dirty && set_threads && s_presenting_tid > 0 && (adpf_skip_render || s_render_tid > 0)) {
            int32_t tids[18];
            int nt = 0;
            tids[nt++] = s_presenting_tid;
            if (!adpf_skip_render && s_render_tid > 0) tids[nt++] = s_render_tid;
            int base_nt = nt;
            int lim = s_nextra < eff_max_extra ? s_nextra : eff_max_extra;
            for (int i = 0; i < lim; i++)
                if (s_extra[i] != s_presenting_tid && s_extra[i] != s_render_tid) tids[nt++] = s_extra[i];
            if (nt == base_nt && s_session_threads == base_nt) {
                s_extra_dirty = false;
            } else {
                int r = set_threads(session[0], tids, (size_t)nt);
                if (r == 0) {
                    s_session_threads = nt;
                    s_nactive_extra = nt > base_nt ? nt - base_nt : 0;
                    if (s_nactive_extra > 16) s_nactive_extra = 16;
                    for (int i = 0; i < s_nactive_extra; i++) s_active_extra[i] = tids[base_nt + i];
                    adpf_repin_session_locked("adpf_set_threads");
                }
                else { s_errors++; s_last_error = r; }
                static int nlog, last_logged_tl = -1, last_logged_nt = -1;
                if ((cur_tl != last_logged_tl || nt != last_logged_nt) && nlog++ < 24) {
                    last_logged_tl = cur_tl;
                    last_logged_nt = nt;
                    LOG("[android] performance hint session: %d threads (tl=%d): %s\n", nt, cur_tl, r ? "error" : "ok");
                }
                s_extra_dirty = false;
            }
        } else if (!adpf_skip_render && s_session_threads < 2 && s_presenting_tid > 0 && s_render_tid > 0) {
            // Add the second thread to the active session
            int32_t tids[2] = {s_presenting_tid, s_render_tid};
            int ok = 0;
            if (set_threads) {
                int r = set_threads(session[0], tids, 2);
                if (r == 0) { ok = 1; s_session_threads = 2; s_nactive_extra = 0; adpf_repin_session_locked("adpf_add_render"); }
                else { s_errors++; s_last_error = r; }
            }
            if (!ok) {
                if (close_session) close_session(session[0]);
                session[0] = create(m, tids, 2, (int64_t)target_ns);
                if (session[0]) {
                    s_session_threads = 2;
                    s_nactive_extra = 0;
                    s_recreated++;
                    adpf_repin_session_locked("adpf_recreate");
                    LOG("[android] performance hint session recreated with 2 threads: on\n");
                } else {
                    s_errors++;
                    s_last_error = errno;
                }
            }
        }
        if (slot != 0 || !session[0]) return;  // Render thread doesn't report separately in single-session mode

        if (target_ns != target[0]) {
            int r = retarget(session[0], (int64_t)target_ns);
            if (r != 0) { s_errors++; s_last_error = r; }
            target[0] = target_ns;
        }
        static int uclamp_env = -1;
        if (uclamp_env < 0) { const char *e = getenv("LARECOMP_THERMAL_UCLAMP_MAX"); uclamp_env = (!e || atoi(e) != 0) ? 1 : 0; }
        if (slot == 0 && uclamp_env) {
            static int last_umax = 1024;
            int want_umax = cur_tl >= 3 ? 600 : (cur_tl == 2 ? 720 : 1024);
            if (want_umax != last_umax && !atomic_load_explicit(&g_uclamp_max_denied, memory_order_acquire)) {
                last_umax = want_umax;
                static atomic_int up_log, ur_log;
                if (s_presenting_tid > 0) apply_uclamp_max(s_presenting_tid, want_umax, "presenting", &up_log);
                if (s_render_tid > 0) apply_uclamp_max(s_render_tid, want_umax, "render", &ur_log);
            }
        }
        // v100c/v105: Anti-Stage-10 cap_pct: never blast 165% ADPF overrun at hot tl==2 (spiked SKIN to 45.35 C
        // -> horae Stage 10 15 FPS wall in v100b). In fm==1, trigger gentle rescue at >33.5 ms (just over 32.87 ms
        // deadline) and allow a Stage-10-safe 122% rescue at tl==2 while hm<700 && bt<41.0 C so 30.43 fps holds flat.
        uint64_t rescue_ns = (fm == 1) ? 33500000ull : 36000000ull;
        uint64_t cap_pct = cur_tl >= 3 ? 105ull : (cur_tl == 2 ? 110ull : (cur_tl == 1 ? 116ull : 122ull));
        if (cur_tl <= 1 && work_ns > rescue_ns && cap_pct < 145ull) cap_pct = 145ull;
        else if (cur_tl == 2 && cur_hm < 700 && (cur_bt <= 0 || cur_bt < 410) && work_ns > rescue_ns && cap_pct < 122ull) cap_pct = 122ull;
        else if (cur_tl >= 3 && work_ns > 42000000ull && cap_pct < 112ull) cap_pct = 112ull;
        if (gpu_ns && wd) {
            int64_t now = (int64_t)plat_now_ns(), cpu = (int64_t)(work_ns ? work_ns : 1), gpu = (int64_t)gpu_ns;
            if (target_ns > 0) {
                // Anti-death-spiral guard: cap reported durations per thermal tier so ADPF PID stops overvolting.
                int64_t cap = (int64_t)(target_ns * cap_pct / 100ull);
                if (cpu > cap) cpu = cap;
                if (gpu > cap) gpu = cap;
            }
            wd_start(wd, now - (cpu > gpu ? cpu : gpu));
            wd_total(wd, cpu > gpu ? cpu : gpu);
            wd_cpu(wd, cpu);
            wd_gpu(wd, gpu);
            adpf_repin_session_locked("adpf_pre");
            int r = report2(session[0], wd);
            adpf_repin_session_locked("adpf_report2");
            if (r != 0) {
                s_errors++;
                s_last_error = r;
                static bool told;
                if (!told) { told = true; LOG("[android] performance hint with GPU: error %d\n", r); }
            } else {
                return;
            }
        }
        if (work_ns) {
            uint64_t rep_ns = work_ns;
            if (target_ns > 0) {
                uint64_t cap = target_ns * cap_pct / 100ull;
                if (rep_ns > cap) rep_ns = cap;
            }
            adpf_repin_session_locked("adpf_pre");
            int r = report(session[0], (int64_t)rep_ns);
            adpf_repin_session_locked("adpf_report");
            if (r != 0) {
                s_errors++;
                s_last_error = r;
                static bool told;
                if (!told) { told = true; LOG("[android] performance hint report error %d\n", r); }
            }
        }
    } else {
        // --- Split session mode (one session per thread) ---
        if (!state[slot]) {
            state[slot] = -1;
            if (slot == 0) pin_to_fastest_cores();
            int32_t tid = (int32_t)gettid();
            session[slot] = create(m, &tid, 1, (int64_t)target_ns);
            LOG("[android] performance hint session (%s thread): %s\n", slot ? "render" : "presenting",
                session[slot] ? "on" : "not available");
            if (!session[slot]) { s_errors++; s_last_error = errno; return; }
            target[slot] = target_ns;
            state[slot] = 1;
            s_session_threads = (session[0] ? 1 : 0) + (session[1] ? 1 : 0);
        }
        if (!session[slot]) return;
        if (slot == 0 && split_extra && s_extra_dirty && set_threads && s_presenting_tid > 0) {
            int32_t tids[17];
            int nt = 0;
            tids[nt++] = s_presenting_tid;
            int lim = s_nextra < max_extra ? s_nextra : max_extra;
            for (int i = 0; i < lim; i++)
                if (s_extra[i] != s_presenting_tid && s_extra[i] != s_render_tid) tids[nt++] = s_extra[i];
            int r = set_threads(session[0], tids, (size_t)nt);
            if (r == 0) s_session_threads = nt + (session[1] ? 1 : 0);
            else { s_errors++; s_last_error = r; }
            static int nlog;
            if (nlog++ < 4) LOG("[android] performance hint split session[0]: %d threads: %s\n", nt, r ? "error" : "ok");
            s_extra_dirty = false;
        }
        if (target_ns != target[slot]) {
            int r = retarget(session[slot], (int64_t)target_ns);
            if (r != 0) { s_errors++; s_last_error = r; }
            target[slot] = target_ns;
        }
        if (slot == 0 && gpu_ns && wd) {
            int64_t now = (int64_t)plat_now_ns(), cpu = (int64_t)(work_ns ? work_ns : 1), gpu = (int64_t)gpu_ns;
            wd_start(wd, now - (cpu > gpu ? cpu : gpu));
            wd_total(wd, cpu > gpu ? cpu : gpu);
            wd_cpu(wd, cpu);
            wd_gpu(wd, gpu);
            int r = report2(session[slot], wd);
            if (r != 0) { s_errors++; s_last_error = r; }
            else return;
        }
        if (work_ns) {
            int r = report(session[slot], (int64_t)work_ns);
            if (r != 0) { s_errors++; s_last_error = r; }
        }
    }
}

static int g_adpf_fast_hot, g_adpf_log_s;
static pthread_once_t g_adpf_cfg_once = PTHREAD_ONCE_INIT;
static void adpf_cfg_init(void) {
    g_adpf_fast_hot = getenv("LARECOMP_ADPF_FAST_HOT") && atoi(getenv("LARECOMP_ADPF_FAST_HOT")) != 0;
    const char *ls = getenv("LARECOMP_ADPF_LOG_S");
    g_adpf_log_s = ls && atoi(ls) > 0 ? atoi(ls) : (getenv("LARECOMP_LOG_ADPF") ? 15 : 0);
}
static void adpf_work(int slot, uint64_t work_ns, uint64_t target_ns, uint64_t gpu_ns, uint64_t game_ns) {
    pthread_once(&g_adpf_cfg_once, adpf_cfg_init);
    if (g_adpf_fast_hot && slot == 0) {
        static uint64_t frames;
        frames++;
        if (frames == 120 || frames == 300 || frames == 850) {
            extern int kernel_hot_tids(int32_t *out, int max);
            int32_t tids[8];
            int n = kernel_hot_tids(tids, 8);
            if (n > 0) plat_adpf_extra_threads(tids, n);
        }
    }
    bool do_log = false;
    PlatAdpfStats snap;
    pthread_mutex_lock(&adpf_lock);
    adpf_work_locked(slot, work_ns, target_ns, gpu_ns, game_ns);
    if (g_adpf_log_s > 0 && slot == 0) {
        static uint64_t next_log;
        uint64_t now = plat_now_ns();
        if (!next_log) next_log = now + (uint64_t)g_adpf_log_s * 1000000000ull;
        else if (now >= next_log) {
            next_log = now + (uint64_t)g_adpf_log_s * 1000000000ull;
            do_log = true;
            snap.state = loaded;
            snap.sessions = s_split ? 2 : 1;
            snap.threads = s_session_threads;
            snap.errors = s_errors;
            snap.last_error = s_last_error;
            snap.target_ms = s_target_ms;
            snap.work_ms = s_work_ms;
            snap.game_ms = s_game_ms;
            snap.render_ms = s_render_ms;
            snap.game_cpu = s_game_cpu;
            snap.render_cpu = s_render_cpu;
        }
    }
    pthread_mutex_unlock(&adpf_lock);
    if (do_log)
        LOG("[adpf] st=%d sess=%d thr=%d target=%.1f work=%.1f game=%.1f render=%.1f cpu=%d/%d err=%d(%d)\n",
            snap.state, snap.sessions, snap.threads, snap.target_ms, snap.work_ms, snap.game_ms, snap.render_ms,
            snap.game_cpu, snap.render_cpu, snap.errors, snap.last_error);
}

void plat_frame_work(uint64_t work_ns, uint64_t target_ns) { adpf_work(0, work_ns, target_ns, 0, work_ns); }
void plat_frame_work_gpu(uint64_t cpu_ns, uint64_t gpu_ns, uint64_t target_ns, uint64_t game_ns) {
    adpf_work(0, cpu_ns, target_ns, gpu_ns, game_ns);
}
void plat_render_work(uint64_t work_ns, uint64_t target_ns) { render_repin_tid(0, "render_work"); plat_adpf_repin_check(); adpf_work(1, work_ns, target_ns, 0, 0); }

// The GPU's clock now and the system's cap on it, MHz, from the kernel (Adreno: kgsl-3d0 gpuclk and max_gpuclk, in Hz),
// for the log - whether the clock sat low where the frame rate drops (BOTWRecomp 2960190a, #557, #367; Swap2-Native saw
// an Adreno 830's cap walked down by the system after a menu). -1 each when the system doesn't let the app read them
// (adb's shell can't on the POCO F7 Ultra); the first call logs which. (BOTW also prints it in framepace's "trying 30
// again" line; TOTK's framepace has no such step.)
static int gpu_clock_file(const char *name) {
    char p[96];
    snprintf(p, sizeof p, "/sys/class/kgsl/kgsl-3d0/%s", name);
    return open(p, O_RDONLY | O_CLOEXEC);
}
static int gpu_clock_read(int fd) {
    char b[32];
    ssize_t n = fd >= 0 ? pread(fd, b, sizeof b - 1, 0) : -1;
    if (n <= 0) return -1;
    b[n] = 0;
    long long hz = atoll(b);
    return hz > 1000000 ? (int)(hz / 1000000) : hz > 0 ? (int)hz : -1;  // (Hz; some kernels say MHz)
}
void plat_gpu_clock_mhz(int *now_mhz, int *cap_mhz) {
    static int fd_now = -2, fd_cap = -2;
    if (fd_now == -2) {
        fd_now = gpu_clock_file("gpuclk");
        int e1 = fd_now < 0 ? errno : 0;
        fd_cap = gpu_clock_file("max_gpuclk");
        int a = gpu_clock_read(fd_now), c = gpu_clock_read(fd_cap);
        LOG("[android] GPU clock: %s%s\n", a > 0 ? "readable" : "not readable",
            a > 0 ? "" : e1 == EACCES ? " (permission denied)" : e1 ? " (no kgsl-3d0)" : "");
        if (a > 0) LOG("[android] GPU clock now %d MHz, cap %d MHz\n", a, c);
    }
    *now_mhz = gpu_clock_read(fd_now);
    *cap_mhz = gpu_clock_read(fd_cap);
}

void plat_adpf_stats(PlatAdpfStats *out) {
    if (!out) return;
    pthread_mutex_lock(&adpf_lock);
    memset(out, 0, sizeof(*out));
    out->state = loaded;
    out->sessions = s_split ? 2 : 1;
    out->threads = s_session_threads;
    out->errors = s_errors;
    out->last_error = s_last_error;
    out->recreated = s_recreated;
    out->target_ms = s_target_ms;
    out->work_ms = s_work_ms;
    out->game_ms = s_game_ms;
    out->render_ms = s_render_ms;
    out->game_cpu = s_game_cpu;
    out->render_cpu = s_render_cpu;
    pthread_mutex_unlock(&adpf_lock);
}

// Maximum refresh rate supported by the active Android display (Display.getSupportedModes), cached once.
// SDL_GetFullscreenDisplayModes() returns 0 modes on Android, which caused 120 Hz LTPO panels starting at 60 Hz
// to be misdetected as 60 Hz-only displays (trapping mode 4 at 30 fps and never waking 120 Hz).
float plat_display_max_hz(void) {
    static int cached_mhz;  // millihertz; > 0 once queried
    int c = __atomic_load_n(&cached_mhz, __ATOMIC_RELAXED);
    if (c > 0) return c / 1000.0f;
    float best = 0.0f;
    JNIEnv *env = (JNIEnv *)SDL_GetAndroidJNIEnv();
    jobject act = (jobject)SDL_GetAndroidActivity();
    if (env && act && (*env)->PushLocalFrame(env, 32) == 0) {
        jclass ac = (*env)->GetObjectClass(env, act);
        jmethodID m_disp = ac ? (*env)->GetMethodID(env, ac, "getDisplay", "()Landroid/view/Display;") : NULL;
        jobject disp = m_disp ? (*env)->CallObjectMethod(env, act, m_disp) : NULL;
        if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); disp = NULL; }
        if (!disp && ac) {
            jmethodID m_wm = (*env)->GetMethodID(env, ac, "getWindowManager", "()Landroid/view/WindowManager;");
            jobject wm = m_wm ? (*env)->CallObjectMethod(env, act, m_wm) : NULL;
            if (wm) {
                jclass wmc = (*env)->GetObjectClass(env, wm);
                jmethodID m_def = wmc ? (*env)->GetMethodID(env, wmc, "getDefaultDisplay", "()Landroid/view/Display;") : NULL;
                if (m_def) disp = (*env)->CallObjectMethod(env, wm, m_def);
            }
            if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); disp = NULL; }
        }
        if (disp) {
            jclass dc = (*env)->GetObjectClass(env, disp);
            jmethodID m_modes = dc ? (*env)->GetMethodID(env, dc, "getSupportedModes", "()[Landroid/view/Display$Mode;") : NULL;
            jobjectArray modes = m_modes ? (jobjectArray)(*env)->CallObjectMethod(env, disp, m_modes) : NULL;
            if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); modes = NULL; }
            if (modes) {
                jsize n = (*env)->GetArrayLength(env, modes);
                jclass mc = (*env)->FindClass(env, "android/view/Display$Mode");
                jmethodID m_hz = mc ? (*env)->GetMethodID(env, mc, "getRefreshRate", "()F") : NULL;
                for (jsize i = 0; i < n && m_hz; i++) {
                    jobject mo = (*env)->GetObjectArrayElement(env, modes, i);
                    if (!mo) continue;
                    float hz = (*env)->CallFloatMethod(env, mo, m_hz);
                    if (hz > best) best = hz;
                    (*env)->DeleteLocalRef(env, mo);
                }
            }
        }
        if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
        (*env)->PopLocalFrame(env, NULL);
    }
    if (act && env) (*env)->DeleteLocalRef(env, act);
    if (best > 0.0f) __atomic_store_n(&cached_mhz, (int)(best * 1000.0f + 0.5f), __ATOMIC_RELAXED);
    return best;
}

// Query Android PowerManager.isPowerSaveMode() via JNI (1 Hz poll from render thread; lock-free cached read).
// Allows mode 4 (40/45 fps) to drop cleanly to 30 fps (60/2) when Battery Saver locks the display to 60 Hz,
// and immediately wake 120 Hz / 40 fps when Battery Saver is turned off — without requiring an APK rebuild.
int plat_batt_deci_c(void) { return atomic_load_explicit(&g_batt_deci_c, memory_order_relaxed); }

static int g_power_save;
bool plat_power_save(void) { return __atomic_load_n(&g_power_save, __ATOMIC_RELAXED) != 0; }
bool plat_power_save_poll(void) {
    static int env_ov = -2;
    if (env_ov == -2) {
        const char *e = getenv("LARECOMP_POWER_SAVE");
        env_ov = e && *e ? (atoi(e) != 0 ? 1 : 0) : -1;
    }
    if (env_ov >= 0) {
        __atomic_store_n(&g_power_save, env_ov, __ATOMIC_RELAXED);
        return env_ov != 0;
    }
    static uint64_t next_ns;
    static int last_logged = -1;
    uint64_t now = plat_now_ns();
    if (now < next_ns) return plat_power_save();
    next_ns = now + 1000000000ull;
    int ps = __atomic_load_n(&g_power_save, __ATOMIC_RELAXED);
    JNIEnv *env = (JNIEnv *)SDL_GetAndroidJNIEnv();
    jobject act = (jobject)SDL_GetAndroidActivity();
    if (env && act && (*env)->PushLocalFrame(env, 16) == 0) {
        jclass ac = (*env)->GetObjectClass(env, act);
        jmethodID m_svc = ac ? (*env)->GetMethodID(env, ac, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;") : NULL;
        jstring s_pwr = m_svc ? (*env)->NewStringUTF(env, "power") : NULL;
        jobject pm = (m_svc && s_pwr) ? (*env)->CallObjectMethod(env, act, m_svc, s_pwr) : NULL;
        if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); pm = NULL; }
        if (pm) {
            jclass pmc = (*env)->GetObjectClass(env, pm);
            jmethodID m_ps = pmc ? (*env)->GetMethodID(env, pmc, "isPowerSaveMode", "()Z") : NULL;
            if (m_ps) {
                jboolean b = (*env)->CallBooleanMethod(env, pm, m_ps);
                if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
                else ps = b ? 1 : 0;
            }
        }
        (*env)->PopLocalFrame(env, NULL);
    }
    if (act && env) (*env)->DeleteLocalRef(env, act);
    __atomic_store_n(&g_power_save, ps, __ATOMIC_RELAXED);
    if (ps != last_logged) {
        last_logged = ps;
        LOG("[android] power save mode: %s\n", ps ? "on (60 Hz -> 30 fps fallback)" : "off");
    }
    return ps != 0;
}

// Query Android WindowInsets -> DisplayCutout safe insets (pixels: L, T, R, B) via JNI.
// Cached atomically and refreshed at most once per second so UI/touch layout reads stay lock-free.
void plat_safe_insets(int *left, int *top, int *right, int *bottom) {
    static int env_init;
    static int env_vals[4];
    if (!__atomic_load_n(&env_init, __ATOMIC_ACQUIRE)) {
        const char *e = getenv("LARECOMP_SAFE_INSETS");
        if (e && sscanf(e, "%d%*[,:x]%d%*[,:x]%d%*[,:x]%d", &env_vals[0], &env_vals[1], &env_vals[2], &env_vals[3]) == 4) {
            for (int i = 0; i < 4; i++) if (env_vals[i] < 0) env_vals[i] = 0;
            __atomic_store_n(&env_init, 1, __ATOMIC_RELEASE);
        } else {
            __atomic_store_n(&env_init, -1, __ATOMIC_RELEASE);
        }
    }
    if (__atomic_load_n(&env_init, __ATOMIC_ACQUIRE) > 0) {
        if (left) *left = env_vals[0];
        if (top) *top = env_vals[1];
        if (right) *right = env_vals[2];
        if (bottom) *bottom = env_vals[3];
        return;
    }

    static int cached[4];
    static int last_logged[4];
    static uint64_t next_ns;
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    uint64_t now = plat_now_ns();
    if (now >= __atomic_load_n(&next_ns, __ATOMIC_RELAXED) && pthread_mutex_trylock(&mu) == 0) {
        if (now >= next_ns) {
            __atomic_store_n(&next_ns, now + 1000000000ull, __ATOMIC_RELAXED);
            JNIEnv *env = (JNIEnv *)SDL_GetAndroidJNIEnv();
            jobject act = (jobject)SDL_GetAndroidActivity();
            if (env && act && (*env)->PushLocalFrame(env, 32) == 0) {
                int v[4] = {0, 0, 0, 0};
                jclass ac = (*env)->GetObjectClass(env, act);
                jmethodID m_win = ac ? (*env)->GetMethodID(env, ac, "getWindow", "()Landroid/view/Window;") : NULL;
                jobject win = m_win ? (*env)->CallObjectMethod(env, act, m_win) : NULL;
                if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); win = NULL; }
                jclass wc = win ? (*env)->GetObjectClass(env, win) : NULL;
                jmethodID m_dv = wc ? (*env)->GetMethodID(env, wc, "getDecorView", "()Landroid/view/View;") : NULL;
                jobject dv = m_dv ? (*env)->CallObjectMethod(env, win, m_dv) : NULL;
                if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); dv = NULL; }
                jclass vc = dv ? (*env)->GetObjectClass(env, dv) : NULL;
                jmethodID m_in = vc ? (*env)->GetMethodID(env, vc, "getRootWindowInsets", "()Landroid/view/WindowInsets;") : NULL;
                jobject ins = m_in ? (*env)->CallObjectMethod(env, dv, m_in) : NULL;
                if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); ins = NULL; }
                jclass ic = ins ? (*env)->GetObjectClass(env, ins) : NULL;
                jmethodID m_dc = ic ? (*env)->GetMethodID(env, ic, "getDisplayCutout", "()Landroid/view/DisplayCutout;") : NULL;
                jobject dc = m_dc ? (*env)->CallObjectMethod(env, ins, m_dc) : NULL;
                if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); dc = NULL; }
                if (dc) {
                    jclass dcc = (*env)->GetObjectClass(env, dc);
                    static const char *const fn[4] = {"getSafeInsetLeft", "getSafeInsetTop", "getSafeInsetRight", "getSafeInsetBottom"};
                    for (int i = 0; i < 4; i++) {
                        jmethodID m = dcc ? (*env)->GetMethodID(env, dcc, fn[i], "()I") : NULL;
                        if (m) {
                            jint iv = (*env)->CallIntMethod(env, dc, m);
                            if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
                            else v[i] = iv > 0 ? (int)iv : 0;
                        }
                    }
                    for (int i = 0; i < 4; i++) __atomic_store_n(&cached[i], v[i], __ATOMIC_RELAXED);
                    if ((v[0] || v[1] || v[2] || v[3]) && memcmp(v, last_logged, sizeof v) != 0) {
                        memcpy(last_logged, v, sizeof v);
                        LOG("[android] display cutout safe insets: L=%d T=%d R=%d B=%d\n", v[0], v[1], v[2], v[3]);
                    }
                }
                (*env)->PopLocalFrame(env, NULL);
            }
            if (act && env) (*env)->DeleteLocalRef(env, act);
        }
        pthread_mutex_unlock(&mu);
    }

    if (left) *left = __atomic_load_n(&cached[0], __ATOMIC_RELAXED);
    if (top) *top = __atomic_load_n(&cached[1], __ATOMIC_RELAXED);
    if (right) *right = __atomic_load_n(&cached[2], __ATOMIC_RELAXED);
    if (bottom) *bottom = __atomic_load_n(&cached[3], __ATOMIC_RELAXED);
}
