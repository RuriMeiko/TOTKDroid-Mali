// Executes recorded NVN command lists with Vulkan (port of renderer.m; same structure, same behaviour).
#include <SDL3/SDL_cpuinfo.h>
#include "writeback_policy.h"
#include <SDL3/SDL_timer.h>
#include <dlfcn.h>
#include <float.h>
#include <math.h>
#include <stdarg.h>
#include <pthread.h>
#include <stdatomic.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __ANDROID__
#include <errno.h>
#include <sys/mman.h>
#endif

#include "../../hle.h"
#include "../../kernel.h"
#include "shaders.h"
#include "glsl_input_att.h"
#include "shader_meta_cache.h"
#include "vk.h"
#include "s2nfg.h"
#include "s2nsr.h"
#if defined(__has_include)
#if __has_include("mw_translator_id.h")
#include "mw_translator_id.h"  // (MW_TRANSLATOR_ID: the build's translator sources, android/.../cpp/mw_translator_id.cmake)
#endif
#endif
#ifndef MW_TRANSLATOR_ID
#define MW_TRANSLATOR_ID __DATE__ " " __TIME__  // (no cmake id: this file's build)
#endif
#include "vk_fpenv.h"
#include "buffer_copy.h"
#include "job_queue.h"
#include "timing_trace.h"
#include "object_cache.h"
#include "replay.h"
#include "dyn_vi.h"
#include "snap_large.h"
#include "../renderer.h"
#include "../../settings.h"
#include "../../paths.h"

// LARECOMP_AB (vk_ab, below): AB() costs no call while it is not set - it is asked per constant buffer and per pass
static int ab_n = -1;  // (LARECOMP_AB's frame count; 0: no A/B)
int vk_ab(const char *what);
#define AB(what) (ab_n == 0 ? -1 : vk_ab(what))
static uint64_t hash_words(uint64_t h, const void *p, size_t n);

static uint64_t stat_draws, stat_skipped, stat_passes, stat_dispatches, stat_wait_ns, stat_flushes, stat_feedback_copies;
static uint64_t stat_dchained;  // (dispatches with no barrier before them: dchain)
static uint64_t stat_feedback_reads;  // (attachments sampled as they are: only read, resolve_feedback)
static uint64_t stat_inplace_breaks;  // (passes ended so a draw reads a target the pass wrote: resolve_feedback)
// LARECOMP_BREAK_TRACE=1 (diagnostic): those pass ends by fragment shader and target read (depth, or colour target k),
// the 8 most frequent logged with each [vk] line: what a shrine's ~200 pass ends a frame on Mali are made of.
static struct { uint64_t fs; uint32_t what, n, cmin, cmax, w, h, fmt; } brk_row[48];
static int brk_rows, brk_on = -1;
static uint64_t brk_other;
static void break_note(uint32_t bit, const NvnTexture *t, uint32_t count, uint64_t fs) {
    if (brk_on < 0) brk_on = getenv("LARECOMP_BREAK_TRACE") != NULL;
    if (!brk_on || !t) return;
    uint32_t what = bit & (1u << 8) ? 8 : (uint32_t)__builtin_ctz(bit);
    int i = 0;
    while (i < brk_rows && !(brk_row[i].fs == fs && brk_row[i].what == what && brk_row[i].w == t->width && brk_row[i].h == t->height)) i++;
    if (i == brk_rows) {
        if (brk_rows == 48) { brk_other++; return; }
        brk_rows++;
        brk_row[i].fs = fs, brk_row[i].what = what, brk_row[i].n = 0, brk_row[i].cmin = count, brk_row[i].cmax = count;
        brk_row[i].w = t->width, brk_row[i].h = t->height, brk_row[i].fmt = t->format;
    }
    brk_row[i].n++;
    if (count < brk_row[i].cmin) brk_row[i].cmin = count;
    if (count > brk_row[i].cmax) brk_row[i].cmax = count;
}
static uint64_t stat_inplace_bars;  // (LARECOMP_AB=<frames>:fbbar: in-pass barriers instead of those pass ends)
static bool inplace_bar_due;       // (this draw's: emitted once its pass is open - draw)
static uint64_t stat_inplace_atts;  // (LARECOMP_FEEDBACK_INPUT_ATT: draws that read a target their pass wrote as an input attachment, no pass end)
static bool inplace_att_due;        // (this draw's barrier for them: emitted once its pass is open - draw)
static void break_flush(void) {
    if (brk_on <= 0 || (!brk_rows && !stat_inplace_bars && !stat_inplace_atts)) return;
    uint64_t total = brk_other;
    for (int i = 0; i < brk_rows; i++) total += brk_row[i].n;
    LOG("[break] %llu pass ends for in-place reads (%d shader/target pairs; %llu in-pass barriers instead; %llu read as input attachments):",
        (unsigned long long)total, brk_rows, (unsigned long long)stat_inplace_bars, (unsigned long long)stat_inplace_atts);
    stat_inplace_bars = 0;
    stat_inplace_atts = 0;
    for (int k = 0; k < 8; k++) {
        int best = -1;
        for (int i = 0; i < brk_rows; i++) if (brk_row[i].n && (best < 0 || brk_row[i].n > brk_row[best].n)) best = i;
        if (best < 0) break;
        if (brk_row[best].what == 8) LOG(" | fs %016llx depth", (unsigned long long)brk_row[best].fs);
        else LOG(" | fs %016llx colour %u", (unsigned long long)brk_row[best].fs, brk_row[best].what);
        LOG(" %ux%u fmt %#x: %u (count %u-%u)", brk_row[best].w, brk_row[best].h, brk_row[best].fmt, brk_row[best].n,
            brk_row[best].cmin, brk_row[best].cmax);
        brk_row[best].n = 0;
    }
    LOG("\n");
    brk_rows = 0, brk_other = 0;
}
static uint64_t stat_upload_bytes;
static uint64_t stat_cb_bytes[2], stat_cb_n[2], stat_cb_copied, stat_cbwin;  // (LARECOMP_LOG_CBUF_BYTES: game constant buffers bound,
                                                                 // fixed [0] / dynamically indexed [1], and bytes copied)
static uint64_t stat_pipe_binds, stat_set_binds;  // (graphics draws: pipelines / descriptor sets bound)
// LARECOMP_VK_PROF=1: render-thread time per category in the fps log (exec = whole command lists, draw = draw(),
// sets = descriptor sets incl. cbuf copies, vtx = index scan + vertex copies, submit = vkQueueSubmit2)
static int prof = -1;
static uint64_t prof_dsw, prof_cbuf, prof_set_hits, prof_set_miss;  // (sets: driver writes, cbuf copies, set cache)
static uint64_t prof_gcopy;  // (sets: copy mode's global memory tables - gcopy_prepare / gwin_prepare, counted in sets)
static uint64_t stat_gc_memo_hits;  // (gcopy_prepare: tables reused from the draw before)
static uint64_t prof_set_tex, prof_set_def, prof_set_hash;  // (sets: stage_set's texture lookups, deferred bindings, hash + cache)
static uint64_t prof_exec, prof_draw, prof_sets, prof_vtx, prof_submit, prof_pre, prof_key, prof_dyn, prof_tex, prof_up, prof_gpu;
static VkQueryPool prof_qp;
static uint64_t cum_exec, cum_wait, cum_draws, cum_submits;  // (profiling) never reset: hitch log
#ifdef __ANDROID__
uint64_t vk_cum_wait_ns(void) { return cum_wait; }  // (the performance overlay: time spent waiting on the GPU)
#endif
static uint32_t prof_dirty[4];  // (LARECOMP_VK_PROF) passes restarted: in-place read, feedback copy, unbound slot, other targets
static uint32_t prof_end_line[4096];  // passes ended, by the exec.c line that ended them (0: submit / present)
uint64_t prof_views_created;  // textures.c vk_image_view cache misses
uint64_t prof_up_ns = ~0ull;  // textures.c upload checks (~0: profiling off)
uint64_t prof_up_cum;  // (the same, never reset)
#define PROF_T0() uint64_t prof_t0_ = prof ? SDL_GetTicksNS() : 0
#define PROF_ADD(v) do { if (prof) v += SDL_GetTicksNS() - prof_t0_; } while (0)
static _Atomic int stat_compiles;
static _Atomic uint64_t stat_meta_hits, stat_meta_misses;  // (.smeta: programs taken from it / translated with it on; renderer_stats; BOTWRecomp b4e80e7)
static _Atomic uint64_t stat_meta_hits_all, stat_meta_misses_all;
static _Atomic int live_programs, live_gpipes, live_cpipes;  // (made so far: the memory mappings log, vk_live_counts)
static void pipe_evict(void);  // (graphics pipelines: below)
static void prog_evict(void);  // (their programs: below)
static uint32_t g_exec_s;  // seconds, updated at each submission (Prog.used_s, Pipe.used_s: no clock read per draw; from BOTWRecomp fd7ec98)
static uint64_t op_counts[CMD_COUNT];
bool g_debug_frame;
static char stats_text[2048];
void vk_collect_dead(void);

// ================================================================== submissions
// A submission = optional upload command buffer + the main one, signalling the timeline with its number.
#ifdef __ANDROID__
#define SUBS 16  // (LARECOMP_VK_ASYNC submits a frame in chunks: more submissions in flight)
#else
#define SUBS 8
#endif
typedef struct {
    VkCommandBuffer main, upload;
    VkCommandPool cpool;  // (their own pool, reset whole when the slot is reused - begin_cb)
    VkCommandPool upool;  // (with the replay thread, replay.h: the upload buffer's own - it records while the main one does)
    bool main_begun, upload_begun, ts;  // ts: GPU timestamps written (profiling)
    uint64_t seq;
    VkDescriptorPool pools[16];
    int npools, cur_pool;
} Sub;
static Sub subs[SUBS];
static int cur_sub;
static void ss_forget(void);
static uint64_t submit_seq;  // last submitted
#ifdef __ANDROID__
// The last submission with the game's commands in it (backend_execute's), and whether some are not submitted yet.
// The game's fences (nvnQueueFenceSync) right after its submission went to the next one - the window's present,
// which waits for a window image: its waits followed the compositor (SyncWait 8-17 ms a frame) rather than its own
// GPU work, all of which is ahead of the present in the queue. LARECOMP_FENCE_PRESENT=1: as before.
static uint64_t work_seq;
static bool game_pending;
static uint64_t last_submit_ns;  // (begin_pass: LARECOMP_VK_CHUNK_US)
#endif
static pthread_mutex_t seq_lock = PTHREAD_MUTEX_INITIALIZER;
static bool in_pass;
// Clears a pass begins with, done by its load operations instead (begin_pass): the records, and the aspects of each
// (bit 0 colour / depth, bit 1 stencil) the pass's load already cleared
static const void *g_cur_rec;  // (exec_list: the record being run)
static struct { const void *rec; uint32_t aspects; } lclear[16];
static int nlclear;
static uint32_t pass_written;  // (the attachments this pass's draws wrote so far: draw_writes)
static uint32_t pass_att_used;  // (LARECOMP_FEEDBACK_INPUT_ATT: colour targets this pass's draws read as input attachments - memory
                                // lacks the pass's writes to them, a sampled read of one ends the pass: resolve_feedback)
static uint32_t pass_dup_null;  // (color slots left unbound: their image is bound in another slot - begin_pass)

// ---- Color targets a pass never draws into, left out of it (a tiler's: Mali; LARECOMP_DETACH=0 / 1: off / on any
// GPU). A tiler loads every attachment into tile memory when a pass begins and stores it all back when it ends, and
// the game's lighting passes keep the whole G-buffer bound while drawing into one target. Which targets a pass writes
// is known only once its draws have run, so it is remembered per pass (its targets and first fragment shader) and the
// next time that pass begins the others are left out (as pass_dup_null's: a draw writing one ends the pass first, so a
// wrong guess costs a pass, not a picture). From SavageWindRecomp's Mali branch (087f2c5, MIT).
#define DET_TAB 4096
#define DET_F_VS_READS      1u  // (LARECOMP_VS_HAZARD_GPU_OWNED: a draw's vertex stage read a GPU-written texture here)
#define DET_F_WRITTEN_VALID 2u  // (written is known: an entry made by det_note_vs alone predicts no slots)
#define DET_F_READS_DIRTY   4u  // (LARECOMP_BARRIER_ELIDE: a draw here read a target written since the last barrier)
static struct { uint64_t key; uint8_t written; uint8_t flags; } det_tab[DET_TAB];
static uint64_t pass_key;      // (the open pass's, 0: none)
static uint8_t pass_detached;  // color slots left out of the open pass
static bool det_clear_next;    // (a clear begins the next pass: everything attached)
static uint64_t stat_det_passes, stat_det_slots, stat_det_miss;
static uint64_t g_cur_fs_hash;  // (below)
// (vk_divisor.h) streams asking for an instance divisor above 1, counted before vk_divisor_map - layouts: pipeline keys /
// dynamic vertex inputs built with one; draws: those drawn with one. Totals in renderer_stats.
static uint64_t div_layouts, div_layouts_approx, div_draws, div_draws_approx, div_draws_first, div_draws_expanded, div_expand_gpu;
static uint32_t key_div_mask, key_div_approx;  // (static vertex input) the current key's streams: divisor above 1 / approximated
static int det_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("LARECOMP_DETACH");
        on = e ? atoi(e) != 0 : g_vk.props.vendorID == 0x13B5;
        if (on) LOG("[vk] color targets a pass doesn't draw into left out of it\n");
    }
    return on;
}
static uint64_t det_key(void);  // (st's targets: below)
static uint8_t det_predict(uint64_t key, uint8_t present, bool depth) {  // the color slots to leave out
    if (!key || det_clear_next) return 0;
    uint32_t slot = (uint32_t)(key >> 40) & (DET_TAB - 1);
    if (det_tab[slot].key != key || !(det_tab[slot].flags & DET_F_WRITTEN_VALID)) return 0;
    uint8_t out = (uint8_t)(present & ~det_tab[slot].written);
    return out == present && !depth ? 0 : out;  // (never all of them without a depth target)
}
static void det_note(uint64_t key, uint8_t written) {
    if (!key) return;
    uint32_t slot = (uint32_t)(key >> 40) & (DET_TAB - 1);
    if (det_tab[slot].key == key) {
        if (det_tab[slot].flags & DET_F_WRITTEN_VALID) det_tab[slot].written |= written;
        else det_tab[slot].written = written, det_tab[slot].flags |= DET_F_WRITTEN_VALID;
    } else {
        det_tab[slot].key = key, det_tab[slot].written = written, det_tab[slot].flags = DET_F_WRITTEN_VALID;
    }
}
static bool det_predict_vs(uint64_t key) {  // (the pass's vertex stages read GPU-written textures last time)
    if (!key) return false;
    uint32_t slot = (uint32_t)(key >> 40) & (DET_TAB - 1);
    return det_tab[slot].key == key && (det_tab[slot].flags & DET_F_VS_READS) != 0;
}
static void det_note_vs(uint64_t key) {
    if (!key) return;
    uint32_t slot = (uint32_t)(key >> 40) & (DET_TAB - 1);
    if (det_tab[slot].key == key) det_tab[slot].flags |= DET_F_VS_READS;
    else det_tab[slot].key = key, det_tab[slot].written = 0, det_tab[slot].flags = DET_F_VS_READS;
}
static bool det_known_no_dirty_read(uint64_t key) {
    if (!key) return false;
    uint32_t slot = (uint32_t)(key >> 40) & (DET_TAB - 1);
    return det_tab[slot].key == key && (det_tab[slot].flags & DET_F_WRITTEN_VALID) &&
           !(det_tab[slot].flags & DET_F_READS_DIRTY);
}
static void det_note_reads_dirty(uint64_t key) {
    if (!key) return;
    uint32_t slot = (uint32_t)(key >> 40) & (DET_TAB - 1);
    if (det_tab[slot].key == key) det_tab[slot].flags |= DET_F_READS_DIRTY;
    else det_tab[slot].key = key, det_tab[slot].written = 0, det_tab[slot].flags = DET_F_READS_DIRTY;
}

// (diagnosis) LARECOMP_DRV_TIMES=1: time in the driver calls around submissions, per frame every 120 frames ("[drvt]")
enum { DT_RESET_DS, DT_RESET_CMD, DT_BEGIN, DT_END, DT_SUBMIT, DT_COMPLETED, DT_ALLOC_SET, DT_AFTER, DT_N };
static uint64_t drvt_ns[DT_N], drvt_n[DT_N];
static int drvt_on = -1;
static inline uint64_t drvt_t0(void) {
    if (drvt_on < 0) drvt_on = getenv("LARECOMP_DRV_TIMES") != NULL;
    return drvt_on ? plat_now_ns() : 0;
}
static inline void drvt_add(int k, uint64_t t0) { if (t0) drvt_ns[k] += plat_now_ns() - t0, drvt_n[k]++; }
uint64_t drvt_tex_full[3], drvt_tex_full_bytes;  // (textures.c upload_texture: whole hashes by size, and their bytes)
// The last submission the GPU finished. With the waiter thread (seq_thread_on, below) it is read from what that
// thread saw; else asked of the driver, at most every LARECOMP_SEQ_CACHE_US (default 0: every time) - the value in
// between is the last one read: it only grows, and a lower one only makes a caller free or reuse a little later.
// Turnip on KGSL (Galaxy Tab A9+, Adreno 619, v26.0.0 R8) emulates the timeline with a binary sync per submission,
// and reading its value waits in the kernel: asked at every submission (vk_collect_dead, the ring, the caches), it
// was 73% of the render thread's time there (2026-11-13).
static _Atomic uint64_t done_cached, done_asked;  // (vk_completed_seq's last answer, and when it asked)
static void done_note(uint64_t v) {
    uint64_t c = atomic_load_explicit(&done_cached, memory_order_relaxed);
    while (v > c && !atomic_compare_exchange_weak(&done_cached, &c, v)) {}
}
// A thread of its own waits on the GPU, submission after submission, and keeps done_cached: what the GPU finished is
// then read without asking the driver. On Turnip over KGSL (Galaxy Tab A9+) reading the timeline's value waited in
// the kernel until the GPU had finished what was submitted - the render thread stopped after every submission until
// the GPU caught up, so the two never worked at the same time (half of its time; 2026-11-13). Default: on with Turnip
// (any phone: its timeline is emulated over KGSL) and on low RAM (exec.c vk_low_ram); LARECOMP_SEQ_THREAD=1 / 0.
// It waits on a fence per submission (SEQ_FENCES of them, reused in turn), not on the timeline: Mesa emulates the
// timeline there (vk_sync_timeline) behind one mutex, and its waits held it - every vkQueueSubmit2 (which signals the
// timeline) stopped on that mutex until the GPU had finished, ~13% of the render thread's time and ~15 ms of an idle
// GPU inside each world frame (simpleperf --trace-offcpu, 2026-11-14). The others' waits (vk_wait_seq) go by what it
// found (done_cv), so no thread but the submitting one touches the timeline. LARECOMP_SEQ_FENCES=0: the timeline, as
// before.
#define SEQ_FENCES 64
static int seq_thread = -1;
static bool seq_thread_broken, seq_fences_on;
static VkFence seq_fence[SEQ_FENCES];
static pthread_mutex_t sw_m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t sw_cv = PTHREAD_COND_INITIALIZER;
static pthread_cond_t done_cv = PTHREAD_COND_INITIALIZER;  // (sw_m: done_cached grew, or the thread broke)
static _Atomic uint64_t sw_submitted;
static void *seq_waiter(void *arg) {
    (void)arg;
    vk_fp_thread("vk-seq");
    for (;;) {
        pthread_mutex_lock(&sw_m);
        uint64_t done;
        while ((done = atomic_load(&done_cached)) >= atomic_load(&sw_submitted)) pthread_cond_wait(&sw_cv, &sw_m);
        pthread_mutex_unlock(&sw_m);
        uint64_t want = done + 1;
        VkResult r;
        if (seq_fences_on) r = vkWaitForFences(g_vk.dev, 1, &seq_fence[want % SEQ_FENCES], VK_TRUE, 1000000000ull);
        else {
            VkSemaphoreWaitInfo wi = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1,
                                      .pSemaphores = &g_vk.timeline, .pValues = &want};
            r = vkWaitSemaphores(g_vk.dev, &wi, 1000000000ull);
        }
        if (r == VK_SUCCESS) {
            pthread_mutex_lock(&sw_m);
            done_note(want);
            pthread_cond_broadcast(&done_cv);
            pthread_mutex_unlock(&sw_m);
        } else if (r != VK_TIMEOUT) {  // (device lost: the callers' own waits report it)
            pthread_mutex_lock(&sw_m);
            seq_thread_broken = true;
            pthread_cond_broadcast(&done_cv);
            pthread_mutex_unlock(&sw_m);
            return NULL;
        }
    }
}
static bool seq_thread_on(void) {
    if (seq_thread < 0) {
        extern bool vk_low_ram(void);
        const char *e = getenv("LARECOMP_SEQ_THREAD");
        extern bool vk_driver_is_turnip(void);  // (device.c: Mesa's emulated timeline, KGSL - every Turnip phone)
        seq_thread = e ? atoi(e) != 0 : vk_low_ram() || vk_driver_is_turnip();
        if (seq_thread) {
            const char *f = getenv("LARECOMP_SEQ_FENCES");
            seq_fences_on = !f || atoi(f) != 0;
            VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            for (int i = 0; i < SEQ_FENCES && seq_fences_on; i++)
                if (vkCreateFence(g_vk.dev, &fi, NULL, &seq_fence[i]) != VK_SUCCESS) seq_fences_on = false;
            pthread_t th;
            if (pthread_create(&th, NULL, seq_waiter, NULL)) seq_thread = 0;
            else pthread_detach(th);
            LOG("[vk] GPU progress: %s\n", !seq_thread ? "asked of the driver"
                                           : seq_fences_on ? "a thread of its own waits on a fence per submission"
                                                           : "a thread of its own waits on the timeline");
        }
    }
    return seq_thread && !seq_thread_broken;
}
static void seq_submitted(uint64_t s) {
    if (!seq_thread_on()) return;
    pthread_mutex_lock(&sw_m);
    atomic_store(&sw_submitted, s);
    pthread_cond_signal(&sw_cv);
    pthread_mutex_unlock(&sw_m);
}
// The waiter thread has seen submission seq finish (false: it broke - device lost - or 10 s went by)
static bool seq_wait_done(uint64_t seq) {
#ifdef __ANDROID__
    WdMark wm = vk_wd_enter(WD_R_SEQ_WAIT, seq);  // (freeze watchdog; from BOTWRecomp 3f9d546)
#endif
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += 10;
    pthread_mutex_lock(&sw_m);
    int r = 0;
    while (atomic_load(&done_cached) < seq && !seq_thread_broken && r != ETIMEDOUT) r = pthread_cond_timedwait(&done_cv, &sw_m, &until);
    bool ok = atomic_load(&done_cached) >= seq;
    pthread_mutex_unlock(&sw_m);
#ifdef __ANDROID__
    vk_wd_leave(wm);
#endif
    return ok;
}
// The fence for submission seq, unsignalled: its slot's last user (seq - SEQ_FENCES) finished first
static VkFence seq_fence_for(uint64_t seq) {
    if (!seq_thread_on() || !seq_fences_on) return VK_NULL_HANDLE;
    if (seq > SEQ_FENCES && !seq_wait_done(seq - SEQ_FENCES)) return VK_NULL_HANDLE;
    VkFence f = seq_fence[seq % SEQ_FENCES];
    vkResetFences(g_vk.dev, 1, &f);
    return f;
}

uint64_t vk_completed_seq(void) {
    if (seq_thread_on()) return atomic_load_explicit(&done_cached, memory_order_acquire);
    static int64_t every = -1;
    if (every < 0) {
        const char *e = getenv("LARECOMP_SEQ_CACHE_US");
        every = (e ? atoll(e) : 0) * 1000;
    }
    uint64_t now = 0;
    if (every) {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        now = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
        uint64_t at = atomic_load_explicit(&done_asked, memory_order_relaxed);
        if (at && now - at < (uint64_t)every) return atomic_load_explicit(&done_cached, memory_order_acquire);
    }
    uint64_t v = 0, t0 = drvt_t0();
    vkGetSemaphoreCounterValue(g_vk.dev, g_vk.timeline, &v);
    drvt_add(DT_COMPLETED, t0);
    if (every) {
        done_note(v);
        atomic_store_explicit(&done_asked, now, memory_order_relaxed);
        uint64_t c = atomic_load_explicit(&done_cached, memory_order_acquire);
        if (v < c) v = c;
    }
    return v;
}

// A helper thread's wait for submission seq (s2nsr.c), at most 200 ms: false when it isn't done yet. Unlike vk_wait_seq it
// resolves nothing and counts nothing, those being the render thread's. By the waiter thread where that one is on: the
// timeline isn't signalled there (LARECOMP_SEQ_NO_TIMELINE), a wait on it would never end
bool vk_seq_wait_helper(uint64_t seq) {
    if (seq_thread_on()) {
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_nsec += 200000000;
        if (until.tv_nsec >= 1000000000) until.tv_nsec -= 1000000000, until.tv_sec++;
        pthread_mutex_lock(&sw_m);
        int r = 0;
        while (atomic_load(&done_cached) < seq && !seq_thread_broken && r != ETIMEDOUT) r = pthread_cond_timedwait(&done_cv, &sw_m, &until);
        bool ok = atomic_load(&done_cached) >= seq;
        pthread_mutex_unlock(&sw_m);
        return ok;
    }
    VkSemaphoreWaitInfo wi = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1, .pSemaphores = &g_vk.timeline,
                              .pValues = &seq};
    return vkWaitSemaphores(g_vk.dev, &wi, 200000000ull) == VK_SUCCESS;
}

// (LARECOMP_VK_PROF) waits on the GPU by cause: the caller names it in wait_why just before waiting
static __thread const char *wait_why;
static struct { const char *why; uint64_t ns, n; } wait_tab[12];
static pthread_mutex_t wait_tab_lock = PTHREAD_MUTEX_INITIALIZER;
static void wait_account(uint64_t ns) {
    const char *why = wait_why ? wait_why : "other";
    wait_why = NULL;
    pthread_mutex_lock(&wait_tab_lock);
    for (int i = 0; i < 12; i++)
        if (!wait_tab[i].why || wait_tab[i].why == why) { wait_tab[i].why = why; wait_tab[i].ns += ns; wait_tab[i].n++; break; }
    pthread_mutex_unlock(&wait_tab_lock);
}

static void cq_resolve_done(uint64_t done);
static void wb_apply(uint64_t done);

#ifdef __ANDROID__
static bool gcopy_mode;   // (no heap import: global memory copied by the CPU, gcopy_prepare)
// Page write tracking and the vertex cache's page tables (vcache_lookup) span [VC_BASE, HEAP_BASE + HEAP_MAX). On
// Android that starts at the physical memory region (ALIAS_BASE), below the heap: TOTK keeps its vertices there, and
// without placed memory (Mali, Xclipse) 1.25 GB of them were copied every 2 s, for want of tracking to cache them by
// (2026-11-15, the copy mode on the POCO). Heap offsets are VC_HEAP_OFF further in.
#ifdef __ANDROID__
#define VC_BASE ALIAS_BASE
#else
#define VC_BASE HEAP_BASE
#endif
#define VC_HEAP_OFF (HEAP_BASE - VC_BASE)
#define VC_SPAN (VC_HEAP_OFF + HEAP_MAX)
// LARECOMP_VC_ALIAS=0: the tracking and the cache on the heap alone, as in 0.3.0 (an A/B)
static bool vc_alias_on(void) {
    static int on = -1;
    if (on < 0) on = !getenv("LARECOMP_VC_ALIAS") || atoi(getenv("LARECOMP_VC_ALIAS")) != 0;
    return on;
}
#define VC_TRACK_LO (vc_alias_on() ? VC_BASE : HEAP_BASE)
#ifdef __ANDROID__
static bool gwin_mode;    // (heap placed, larger than a storage buffer reaches, no pointer: draws get a window of it, gwin_prepare)
static uint64_t gmem_bda;  // the placed heap's device address when shaders reach it by pointer (vk_heap_place), else 0
static uint64_t hch_size;  // (the heap in blocks: bytes a block, 0 one buffer - hch below gmem_buf)
#endif
static VkSpan gc_span;    // this draw's / dispatch's copy, gc_size bytes (0: none)
static uint64_t gc_size;
static void gcopy_retire(uint64_t done);
static void ga_flush_dirty(void);
static void ga_invalidate(const void *p, uint64_t len);
#endif

void vk_wait_seq(uint64_t seq) {
    if (!seq) { wait_why = NULL; return; }
    VkSemaphoreWaitInfo wi = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1, .pSemaphores = &g_vk.timeline,
                              .pValues = &seq};
#ifdef __ANDROID__
    WdMark wd_mark = vk_wd_enter(WD_GPU_WAIT, seq);  // (freeze watchdog)
#endif
    uint64_t t0 = SDL_GetTicksNS();
    VkResult r = seq_thread_on() && atomic_load(&done_cached) >= seq ? VK_SUCCESS  // (finished already: no driver call)
                 : seq_thread_on() && seq_fences_on ? (seq_wait_done(seq) ? VK_SUCCESS  // (the waiter thread's word)
                                                       : seq_thread_broken ? VK_ERROR_DEVICE_LOST : VK_TIMEOUT)
                 : vkWaitSemaphores(g_vk.dev, &wi, 10ull * 1000000000ull);
#ifdef __ANDROID__
    vk_wd_leave(wd_mark);
#endif
    stat_wait_ns += SDL_GetTicksNS() - t0;
    cum_wait += SDL_GetTicksNS() - t0;
    wait_account(SDL_GetTicksNS() - t0);
#ifdef __ANDROID__
    if (vk_timing_trace_on()) vk_timing_trace_wait(VK_TIMING_TIMELINE, SDL_GetTicksNS() - t0);
#endif
    if (r == VK_TIMEOUT) LOG("[vk] GPU did not finish submission %llu within 10 s (device lost?)\n", (unsigned long long)seq);
    if (r == VK_SUCCESS) done_note(seq), cq_resolve_done(seq);  // (the game reads its timing counters after waiting)
#ifdef __ANDROID__
    else {  // (a timeout too: what follows would take the submission for done)
#else
    else if (r != VK_TIMEOUT) {
#endif
        extern void vk_devlost_dump(void);
        vk_devlost_dump();
        vk_device_fault_report();
        FATAL("vkWaitSemaphores: %d (device lost)\n", r);
    }
}

uint64_t vk_pending_seq(void) { return submit_seq + 1; }
#ifdef __ANDROID__
// The freeze watchdog's look at the GPU's numbers: plain reads, no lock (the render thread may be stuck holding
// seq_lock). submit_age_ns: since the last submission was made (from BOTWRecomp 3f9d546).
void vk_wd_gpu_info(uint64_t *submitted, uint64_t *done, uint64_t *submit_age_ns, bool *waiter) {
    *submitted = __atomic_load_n(&submit_seq, __ATOMIC_RELAXED);
    *done = atomic_load_explicit(&done_cached, memory_order_relaxed);
    uint64_t t = __atomic_load_n(&last_submit_ns, __ATOMIC_RELAXED), now = SDL_GetTicksNS();
    *submit_age_ns = t && now > t ? now - t : 0;
    *waiter = seq_thread > 0 && !seq_thread_broken;
}
// What the driver says the timeline is at - asked from the watchdog's own helper thread only (it may not return);
// not with the waiter thread on fences: that signals no timeline, and on Turnip the read waits in the kernel.
uint64_t vk_wd_timeline_value(void) {
    uint64_t v = 0;
    if (seq_thread > 0 && seq_fences_on) return 0;
    vkGetSemaphoreCounterValue(g_vk.dev, g_vk.timeline, &v);
    return v;
}
#endif
// The submission holding the last draw or dispatch that stores to global memory - the game's own memory on the GPU
// (vk_heap_place): what the CPU may read after a fence (nvnSyncWait's sync lag waits for it). Render thread writes.
static _Atomic uint64_t g_gmem_store_seq;
uint64_t vk_last_gmem_store_seq(void) { return atomic_load(&g_gmem_store_seq); }
#ifdef __ANDROID__
// CPU snapshots must never override a buffer written by an earlier NVN command, even after its fence retires.
// Keep device-written pages on the ordered binding path for the rest of this game. Model offsets fit in 32 bits.
static uint8_t model_device_pages[1 << 20];
static void model_device_write(uint64_t addr, uint64_t bytes) {
    static int enabled = -1;
    if (enabled < 0) enabled = getenv("LARECOMP_MODEL_SNAPSHOT") && atoi(getenv("LARECOMP_MODEL_SNAPSHOT"));
    if (!enabled || g_game_version != 143 || !bytes || addr < HEAP_BASE || addr - HEAP_BASE > UINT32_MAX) return;
    uint64_t offset = addr - HEAP_BASE;
    if (bytes > (1ull << 32) - offset) bytes = (1ull << 32) - offset;
    size_t first = offset >> 12, last = (offset + bytes - 1) >> 12;
    memset(model_device_pages + first, 1, last - first + 1);
}
#else
static inline void model_device_write(uint64_t addr, uint64_t bytes) { (void)addr; (void)bytes; }
#endif
static const uint8_t *submitted_model;
static uint64_t submitted_model_addr;
static void note_gmem_store(int stage);  // (below: it reads the bound storage buffers)
static void gmem_flush_pending(void);
static void gmem_invalidate_done(uint64_t done);

// ---- the game's GPU timing counters (nvnCommandBufferReportCounter, two per frame)
// The game times its GPU work with these and drops to 30 fps when frames look slow. They used to get the host clock
// at translation time, so our command translation counted as GPU time: busy scenes (outdoors, ~400 draws) looked slow
// and the game locked itself at 30 even on fast GPUs, at any resolution. Now each counter also records a GPU
// timestamp at its place in the command stream; once that submission is done (the game waits on its fence before
// reading - on the Switch the GPU writes them too) the GPU time replaces the provisional host value, in the host
// clock's terms (offset calibrated at each resolve: a timestamp can't be later than the moment its submission is seen
// done). LARECOMP_VK_COUNTER=cpu: host clock only; =frozen: one value per presented frame (test); =legacy: the host
// clock in ns instead of GPU ticks, as before (test: reproduces the locked 30).
#define CQ_MAX 64
#ifdef __ANDROID__
// (Android) The game's pair of counters spans several of our submissions, and the GPU idles between them while the
// CPU translates the next: that idle counted as GPU time (copy mode outdoors: ~15 ms a pair, the game's 30 fps
// mode). So each submission's start and end are timestamped too (queries CQ_MAX, CQ_MAX + 1), and a pair's end
// counter gets its start's value plus the GPU's busy time in between - the time the Switch's GPU would show. Our
// own slowness is the pacer's business (vk_pace_frame: busy time per presented frame). LARECOMP_COUNTER_IDLE=1: as
// before.
#define CQ_QUERIES (CQ_MAX + 2)
static _Atomic uint64_t gpu_busy_total;  // (GPU ns working, all submissions so far: ADPF's GPU time per frame)
static double g_pace_gpu_ms;  // (the last presented frame's GPU busy time: LARECOMP_LOG_PACE)
// The last presented frame's GPU busy time in ms, -1 unknown (the performance overlay: ui/perf_overlay.mm)
double vk_frame_gpu_ms(void) { return g_pace_gpu_ms > 0 ? g_pace_gpu_ms : -1; }
// Dynamic resolution's GPU frame time (the submissions' timestamps): Mali by default, where it was measured (a Pixel 9
// Pro's G715); LARECOMP_DYN_GPU_TIME=1 / 0: on / off on any GPU.
bool vk_dyn_gpu_time(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("LARECOMP_DYN_GPU_TIME");
        on = e ? atoi(e) != 0 : g_vk.props.vendorID == 0x13B5;
    }
    return on != 0;
}
#else
#define CQ_QUERIES CQ_MAX
bool vk_dyn_gpu_time(void) { return false; }
#endif
typedef struct {
    VkQueryPool pool; uint32_t n; uint64_t seq; uint64_t *out[CQ_MAX]; bool ts;
#ifdef __ANDROID__
    uint64_t frame[CQ_MAX], host_ns[CQ_MAX];  // opt-in diagnostics: identity at command execution, not query resolution
    bool presentation;
#endif
} CounterQ;
static CounterQ cq[SUBS];
static pthread_mutex_t cq_lock = PTHREAD_MUTEX_INITIALIZER;
static int64_t cq_offset;  // host ns - GPU ns (the smallest seen)
// Counter timestamps are in the Switch GPU's ticks (614.4 MHz): the game converts the difference to ns itself
// (x 625 / 384). Writing ns made every GPU time look 1.63x as long.
static uint64_t ns_to_gpu_ticks(uint64_t ns) { return (uint64_t)((unsigned __int128)ns * 384 / 625); }
static bool cq_calibrated;

#ifdef __ANDROID__
// ---- LARECOMP_FRAME_TIMELINE=<frame>: four frames from that one, every step in time order - the game's lists, fences,
// waits and presents, the render thread's translation and submissions, the GPU's start and end of each submission (its
// clock moved onto the CPU's: cq_offset) - in ms from the first. Where a frame's time goes between the three.
uint64_t renderer_present_count(void);
typedef struct { int64_t t; const char *what; uint64_t a, b; } TlEv;
static TlEv tl_ev[8192];
static int tl_n;
static long tl_from = -2;
static pthread_mutex_t tl_lock = PTHREAD_MUTEX_INITIALIZER;
static int tl_cmp(const void *x, const void *y) {
    const TlEv *p = x, *q = y;
    return p->t < q->t ? -1 : p->t > q->t;
}
// LARECOMP_FRAME_TIMELINE_SLOW=<ms>: the same events kept in a ring all along, and the last ~45 ms of them logged
// when a frame takes longer than that (present to present; at most 8 times, 2 s apart) - what a slow frame waited on.
static long tl_slow_ms = -2;
static TlEv tl_ring[2048];
static unsigned tl_ring_n;
static void tl_slow_add(int64_t t, const char *what, uint64_t a, uint64_t b) {
    pthread_mutex_lock(&tl_lock);
    tl_ring[tl_ring_n++ & 2047] = (TlEv){t, what, a, b};
    pthread_mutex_unlock(&tl_lock);
}
static void tl_slow_check(uint64_t period_ns, uint64_t now_ns) {
    static int dumps;
    static uint64_t last_dump;
    if (tl_slow_ms <= 0 || period_ns < (uint64_t)tl_slow_ms * 1000000ull || dumps >= 8 || now_ns - last_dump < 2000000000ull) return;
    if (renderer_present_count() < 2000) return;  // (the world, not the loading)
    dumps++, last_dump = now_ns;
    static int64_t tl_window_ns;  // (LARECOMP_FRAME_TIMELINE_WINDOW=<ms>: how far back, 45 by default)
    if (!tl_window_ns) tl_window_ns = (getenv("LARECOMP_FRAME_TIMELINE_WINDOW") ? atol(getenv("LARECOMP_FRAME_TIMELINE_WINDOW")) : 45) * 1000000ll;
    static TlEv ev[2048];
    pthread_mutex_lock(&tl_lock);
    unsigned n = tl_ring_n < 2048 ? tl_ring_n : 2048, k = 0;
    for (unsigned i = tl_ring_n - n; i != tl_ring_n; i++)
        if ((int64_t)now_ns - tl_ring[i & 2047].t < tl_window_ns) ev[k++] = tl_ring[i & 2047];
    pthread_mutex_unlock(&tl_lock);
    qsort(ev, k, sizeof *ev, tl_cmp);
    LOG("[timeline] slow frame %.1f ms (frame %llu): the last 45 ms, %u events (ms before the present)\n", period_ns / 1e6,
        (unsigned long long)renderer_present_count(), k);
    for (unsigned i = 0; i < k; i++)
        LOG("[timeline] %8.3f %s %llu %llu\n", ((int64_t)now_ns - ev[i].t) / -1e6, ev[i].what, (unsigned long long)ev[i].a,
            (unsigned long long)ev[i].b);
}
static void tl_add(int64_t t, const char *what, uint64_t a, uint64_t b) {
    if (tl_slow_ms == -2) tl_slow_ms = getenv("LARECOMP_FRAME_TIMELINE_SLOW") ? atol(getenv("LARECOMP_FRAME_TIMELINE_SLOW")) : 0;
    if (tl_slow_ms > 0) { tl_slow_add(t, what, a, b); return; }
    if (tl_from == -2) tl_from = getenv("LARECOMP_FRAME_TIMELINE") ? atol(getenv("LARECOMP_FRAME_TIMELINE")) : -1;
    if (tl_from < 0) return;
    uint64_t f = renderer_present_count();
    if ((long)f < tl_from) return;
    pthread_mutex_lock(&tl_lock);
    if ((long)f >= tl_from + 6 && tl_n) {  // (two frames' margin for the GPU's late timestamps)
        qsort(tl_ev, tl_n, sizeof *tl_ev, tl_cmp);
        LOG("[timeline] frames %ld-%ld, %d events (ms from the first)\n", tl_from, tl_from + 3, tl_n);
        for (int i = 0; i < tl_n; i++)
            LOG("[timeline] %8.3f %s %llu %llu\n", (tl_ev[i].t - tl_ev[0].t) / 1e6, tl_ev[i].what,
                (unsigned long long)tl_ev[i].a, (unsigned long long)tl_ev[i].b);
        tl_n = 0;
        tl_from = -1;
    } else if ((long)f < tl_from + 4 && tl_n < 8192) {
        tl_ev[tl_n++] = (TlEv){t, what, a, b};
    }
    pthread_mutex_unlock(&tl_lock);
}
void vk_tl(const char *what, uint64_t a, uint64_t b) { tl_add((int64_t)plat_now_ns(), what, a, b); }
#endif
static int counter_mode = -1;  // 0 cpu, 1 frozen, 2 gpu
static uint64_t stat_counters_gpu;

static int vk_counter_mode(void) {
    if (counter_mode < 0) {
        const char *e = getenv("LARECOMP_VK_COUNTER");
        counter_mode = e && !strcmp(e, "cpu") ? 0 : e && !strcmp(e, "frozen") ? 1 : e && !strcmp(e, "legacy") ? 3 : 2;
        // TOTK (at the user's request, 2026-10-31): its dynamic resolution off - it lowers the 3D scene's resolution when
        // these say the GPU is slow, and ours ran 17-21 ms in the woods, so the image kept dropping and coming back. Both
        // of a frame's counters get one value (frozen): it always sees time to spare. Its 30 / 60 choice doesn't hang
        // on them here (the runtime's: rt_totk_auto60, the Video tab). LARECOMP_VK_COUNTER=gpu: its own, as before.
        extern int g_game_version;
        if (!e && g_game_version == 143) counter_mode = 1;
        if (counter_mode == 2 && !g_vk.props.limits.timestampComputeAndGraphics) counter_mode = 0;
    }
    return counter_mode;
}

// ---- frame pacing: the game's own 30 fps mode when we can't hold 60
// The game advances its world one fixed step per frame in its 60 fps mode, and two steps per frame in its 30 fps mode
// (measured: Link walks twice as far per frame there) - so a 60-mode frame that takes 20 ms plays in slow motion, while
// the 30 mode plays at full speed. The game picks its mode from these counters (GPU time per frame), as on the Switch;
// but our frames can be slow for reasons its GPU time doesn't show (command translation, a slower CPU). So each
// presented frame's busy time is measured (present to present, minus the time the presenting thread was blocked in
// kernel waits and sleeps: idle - the game waits for vsync through its own threads); when
// frames don't fit 60 (12 of the last 60 over 16.2 ms), the counters report a frame of at least PACE_SLOW_NS: the game
// takes its 30 fps mode, at full speed. Back to the real times after 2 s with headroom (busy under 13 ms on average,
// at most 2 of the last 60 frames over). The game itself also tries 60 again now and then.
// LARECOMP_PACE=0: off.
#define PACE_SLOW_NS 20000000ull
extern __thread uint64_t g_blocked_ns;  // kernel.c: this thread's time blocked in waits / sleeps
// Written by the game's presenting thread, read while resolving GPU counters on the render thread.
static _Atomic bool pace_slow;
static uint64_t stat_pace_over;
static _Atomic int pace_on = -1;

void vk_pace_frame(void) {
    {   // (write-backs of passes the GPU has finished since: the game may read them this frame)
        uint64_t v = 0;
        if ((v = vk_completed_seq())) {
#ifdef __ANDROID__
            gcopy_retire(v);
#endif
            wb_apply(v);
            gmem_invalidate_done(v);
        }
    }
    if (pace_on < 0) { const char *e = getenv("LARECOMP_PACE"); pace_on = !e || atoi(e) != 0; }
    static uint64_t last, last_wait;
    static uint8_t over[60];
    static int idx, nover, calm;
    static double avg;  // busy ms, moving average (~20 frames)
#ifdef __ANDROID__
    static uint64_t slow_since, probe_at, probe_wait = 10000000000ull;
    static int last_mode = -1, last_resolution = -1;
    // A failed trial describes the old workload. Reconsider Auto immediately when the user changes resolution
    // or returns from a fixed FPS mode; otherwise its old exponential backoff can keep the new workload at 30
    // for up to 80 seconds. Keep ordinary hitches from restarting trials (and causing repeated oscillation).
    bool changed = last_mode != g_settings.fps_mode || last_resolution != g_settings.res_mode;
    last_mode = g_settings.fps_mode;
    last_resolution = g_settings.res_mode;
    if (changed) {
        memset(over, 0, sizeof over);
        idx = nover = calm = 0;
        avg = 0;
        slow_since = probe_at = 0;
        probe_wait = 10000000000ull;
        pace_slow = pace_on && g_settings.fps_mode == 1;
        last = 0;  // discard the transition frame's timing, including menu time and resource reallocation
        LOG("[pace] settings changed: fresh %s pacing history\n", g_settings.fps_mode ? "fixed" : "auto");
    }
#endif
    uint64_t now = plat_now_ns(), w = g_blocked_ns;
    uint64_t p = now - last, wt = w - last_wait;
#ifdef __ANDROID__
    if (last) tl_slow_check(p, now);
#endif
    bool first = !last;
    last = now, last_wait = w;
    if (first || p > 100000000ull) return;  // (loading, a hitch: not a pace)
    double busy = (p > wt ? p - wt : 0) / 1e6;
#ifdef __ANDROID__
    // LARECOMP_VK_ASYNC: the frame is two threads' work - the game's (busy) and the render thread's (its last frame)
    extern bool vk_async_on(void);
    extern uint64_t vk_async_frame_work_ns(void);
    double render_busy = vk_async_on() ? vk_async_frame_work_ns() / 1e6 : 0;
    double game_busy = busy;
    if (render_busy > busy) busy = render_busy;
#endif
#ifdef __ANDROID__
    // (ADPF: clocks for 60 fps even in the 30 fps mode - with that mode's 33 ms as the target, a 21 ms frame looked
    // comfortable, the clocks stayed low and so did the mode)
    static int follow = -1;  // LARECOMP_ADPF_FOLLOW=1: the old target (the mode's own)
    if (follow < 0) follow = getenv("LARECOMP_ADPF_FOLLOW") != NULL;
    {   // LARECOMP_ADPF_GPU=1 (a test): the GPU's time too (API 35+), so its governor would raise its clock for 60 fps
        // as well. Accepted on the Snapdragon 8 Elite (2026-10-16) but nothing measurable changed: off by default.
        static int no_gpu = -1;
        if (no_gpu < 0) no_gpu = getenv("LARECOMP_ADPF_GPU") == NULL;
        static uint64_t last_busy;
        uint64_t total = gpu_busy_total, gpu = total - last_busy;
        last_busy = total;
        g_pace_gpu_ms = gpu / 1e6;
        // (per presented frame, against 60 fps's budget in either mode: a 30 fps frame renders one image too - its GPU
        // time is what a 60 fps frame would take, and halved it looked comfortable: the clock stayed low)
        // The render hint defaults to the established wall-time signal; CPU-only timing is opt-in.
        extern uint64_t vk_async_frame_cpu_ns(void);
        double hint_busy = game_busy;
        double render_cpu = vk_async_on() ? vk_async_frame_cpu_ns() / 1e6 : 0;
        if (render_cpu > hint_busy) hint_busy = render_cpu;
        // The frame's whole period but its wait for the present's vsync, and the game's busiest threads in the
        // session: its frame waits on its job workers (a 25 ms frame was ~9 ms of the two threads' own work, ~20 ms
        // waiting for the workers), and that work never showed - the session saw headroom, the CPUs stayed at
        // ~2.4 GHz. LARECOMP_ADPF_PERIOD=0: the threads' own work only, as before; LARECOMP_AB=<n>:adpfw alternates.
        static int adpf_period = -1;
        if (adpf_period < 0) adpf_period = !getenv("LARECOMP_ADPF_PERIOD") || atoi(getenv("LARECOMP_ADPF_PERIOD")) != 0;
        int abw = AB("adpfw");
        if (abw >= 0 ? abw == 1 : adpf_period) {
            extern uint64_t g_present_vsync_wait_ns;  // (nvn/objects.c: this frame's wait for the vsync grid)
            uint64_t crit = p > g_present_vsync_wait_ns ? p - g_present_vsync_wait_ns : 0;
            if (crit / 1e6 > hint_busy) hint_busy = crit / 1e6;
            static uint64_t hot_at;
            if (renderer_present_count() >= hot_at) {
                hot_at = renderer_present_count() + 600;
                extern int kernel_hot_tids(int32_t *out, int max);
                int32_t tids[9];
                int n = kernel_hot_tids(tids, 8);
                if (vk_rp_tid()) tids[n++] = vk_rp_tid();  // (the replay thread's work is on the frame's path too)
                if (n) plat_adpf_extra_threads(tids, n);
            }
        }
        plat_frame_work_gpu((uint64_t)(hint_busy * 1e6), no_gpu ? 0 : gpu, follow && pace_slow ? 33333333ull : 16666667ull,
                            (uint64_t)(game_busy * 1e6));
    }
#endif
#ifdef __ANDROID__
    // Per world step: the game picks its present interval frame by frame (1: one step, 60 fps; 2: two steps, 30 fps),
    // and a 2-step frame's ~19 ms counted as a 60 fps frame over its budget - the pacer forced the 30 fps mode, which
    // made the game choose more 2-step frames, which kept it forced (2026-10-16, standing still in Mabe Village: left
    // alone the game kept 60 in 96% of its frames, forced 32% were at 30). Only a 1-step frame over 16.2 ms is slow
    // motion; the average is per step. LARECOMP_PACE_PER_FRAME=1: as before.
    extern int g_present_interval;
    static int per_frame = -1;
    if (per_frame < 0) per_frame = getenv("LARECOMP_PACE_PER_FRAME") != NULL;
    int steps = per_frame || g_present_interval < 1 ? 1 : g_present_interval;
    double step_busy = busy / steps;
    avg = avg ? avg + (step_busy - avg) * 0.05 : step_busy;
#else
    avg = avg ? avg + (busy - avg) * 0.05 : busy;
#endif
    static int log = -1;  // LARECOMP_LOG_PACE=1: each frame's period, vsync wait and busy time
    if (log < 0) log = getenv("LARECOMP_LOG_PACE") != NULL;
    if (log) {  // (with LARECOMP_VK_PROF also the frame's command translation and, of it, texture checks / uploads)
        static uint64_t le, lu;
#ifdef __ANDROID__
        extern int g_present_interval;
        extern int vk_ab(const char *what);
        LOG("[pace] period %.2f blocked %.2f busy %.2f ms exec %.2f tex %.2f interval %d slow %d game %.2f render %.2f gpu %.2f ab %d\n",
            p / 1e6, wt / 1e6, busy, (cum_exec - le) / 1e6, (prof_up_cum - lu) / 1e6, g_present_interval, pace_slow,
            game_busy, render_busy, g_pace_gpu_ms, vk_ab(NULL));
#else
        LOG("[pace] period %.2f blocked %.2f busy %.2f ms exec %.2f tex %.2f\n", p / 1e6, wt / 1e6, busy,
            (cum_exec - le) / 1e6, (prof_up_cum - lu) / 1e6);
#endif
        le = cum_exec, lu = prof_up_cum;
    }
#ifdef __ANDROID__
    // (or one that missed its vsync, whatever held it: with the render thread both halves can fit and the frame still
    // take two vsyncs - slow motion all the same)
    int o = steps == 1 && (busy > 16.2 || p > 20000000ull);
    // Low-volume diagnostics: distinguish real work from a late presentation without per-frame logcat traffic.
    // Deliberately independent of ADPF and of the decision below.
    static int trace = -1;
    if (trace < 0) { const char *e = getenv("LARECOMP_PACE_TRACE"); trace = e && atoi(e) != 0; }
    if (trace) {
        static uint64_t since;
        static int n, one, late_only, work_over, slow_n;
        static double game_sum, render_sum, period_sum, blocked_sum, busy_max;
        if (!since) since = now;
        n++; one += steps == 1; slow_n += pace_slow;
        late_only += steps == 1 && p > 20000000ull && busy <= 16.2;
        work_over += steps == 1 && busy > 16.2;
        game_sum += game_busy; render_sum += render_busy;
        period_sum += p / 1e6; blocked_sum += wt / 1e6;
        if (busy > busy_max) busy_max = busy;
        if (now - since >= 2000000000ull) {
            LOG("[pace-trace] n %d one %d late-only %d work-over %d forced30 %d period %.2f blocked %.2f game %.2f render %.2f max %.2f avg-step %.2f over %d retry %.0f\n",
                n, one, late_only, work_over, slow_n, period_sum / n, blocked_sum / n, game_sum / n,
                render_sum / n, busy_max, avg, nover, probe_wait / 1e9);
            since = now;
            n = one = late_only = work_over = slow_n = 0;
            game_sum = render_sum = period_sum = blocked_sum = busy_max = 0;
        }
    }
#else
    int o = busy > 16.2;
#endif
    stat_pace_over += o;
    nover += o - over[idx];
    over[idx] = (uint8_t)o;
    idx = (idx + 1) % 60;
    if (!pace_on) return;  // (measured and counted all the same: LARECOMP_LOG_PACE, the stats)
#ifdef __ANDROID__
    extern bool rt_totk_auto(void), rt_totk_auto60(void);  // (nvn/objects.c: TOTK's Auto picks 30 / 60 there)
    if (g_settings.fps_mode || rt_totk_auto()) {  // (Video: Frame rate 30 / 60) fixed: no measuring, no trials
        bool slow = (g_settings.fps_mode == 1 || g_settings.fps_mode == 3) || (!g_settings.fps_mode && !rt_totk_auto60());
        if (slow != pace_slow) LOG("[pace] frame rate set to %d fps\n", slow ? 30 : 60);
        pace_slow = slow;
        return;
    }
#endif
#ifdef __ANDROID__
    // Trials: a 30 fps frame carries more of the game's CPU work than a 60 fps one, so the headroom test below rarely
    // passes there - one hitch (a pipeline compile) kept the overworld at 30 for good. Every probe_wait seconds at
    // 30 the game's own choice comes back for a trial; frames that don't fit within 3 s bring the 30 back (each
    // failed trial doubles the wait, up to 80 s; a trial that holds resets it).
    if (pace_slow && !slow_since) slow_since = now;
    if (probe_at && now - probe_at < 1000000000ull) nover = 0, memset(over, 0, sizeof over);  // (the game switching)
    if (probe_at && !pace_slow && now - probe_at >= 3000000000ull) probe_at = 0, probe_wait = 10000000000ull;
#endif
    if (!pace_slow && nover >= 12) {
        pace_slow = true, calm = 0;
        LOG("[pace] frames don't fit 60 fps (%d of the last 60 over 16.2 ms busy): the game's 30 fps mode\n", nover);
#ifdef __ANDROID__
        if (probe_at && now - probe_at < 3000000000ull && probe_wait < 80000000000ull) probe_wait *= 2;
        probe_at = 0;
        slow_since = now;
#endif
    } else if (pace_slow) {
        // headroom: busy well under a 60 fps frame on average, hardly a frame over (single spikes are normal play)
        calm = avg < 13.0 && nover <= 2 ? calm + 1 : 0;
#ifdef __ANDROID__
        // (headroom at 30 doesn't mean 60 fits: in the overworld this went back and forth every few seconds, slow
        // motion each time - it is a trial too, so a quick failure doubles the wait, and it waits a quarter of it)
        if (calm >= 120 && now - slow_since >= probe_wait / 4) {
            pace_slow = false, nover = 0;
            memset(over, 0, sizeof over);
            probe_at = now;
            LOG("[pace] 120 frames with headroom: back to the game's own choice\n");
        }
#else
        if (calm >= 120) {
            pace_slow = false, nover = 0;
            memset(over, 0, sizeof over);
            LOG("[pace] 2 s with headroom: back to the game's own choice\n");
        }
#endif
#ifdef __ANDROID__
        else if (now - slow_since >= probe_wait) {
            pace_slow = false, nover = 0;
            memset(over, 0, sizeof over);
            probe_at = now;
            LOG("[pace] trial: the game's own choice for a while (after %.0f s at 30 fps)\n", probe_wait / 1e9);
        }
        if (!pace_slow) slow_since = 0;
#endif
    }
}

// a pair's end counter (the 16 bytes after its start) is at least PACE_SLOW_NS after it while pace_slow
#ifdef __ANDROID__
// LARECOMP_FAST_COUNTERS=1 (a test): at most PACE_FAST_NS after it otherwise, so the game always tries its 60 fps
// mode and the pacer alone brings the 30 back. In the overworld its 60 fps frames averaged 10.5 ms busy, but 4.5%
// went over 16 ms in bursts: slow motion (the game steps its world once per frame), which the game's own threshold
// (it keeps 30 there at ~13-14 ms of GPU a frame) avoids. So by default the game chooses from the real times.
#define PACE_FAST_NS 8000000ull
#endif
static uint64_t pace_end_counter(const uint64_t *start_entry, const uint64_t *entry, uint64_t value) {
    if (!start_entry || (const uint8_t *)entry - (const uint8_t *)start_entry != 16) return value;
#ifdef __ANDROID__
    static int fast = -1;
    if (fast < 0) fast = getenv("LARECOMP_FAST_COUNTERS") ? atoi(getenv("LARECOMP_FAST_COUNTERS")) : 0;
    if ((!pace_slow && pace_on > 0 && (fast || g_settings.fps_mode == 2 || g_settings.fps_mode == 4 || g_settings.fps_mode == 5)) || fast == 2) {  // (2: with LARECOMP_PACE=0 too, a test)
        uint64_t max = start_entry[1] + ns_to_gpu_ticks(PACE_FAST_NS);
        return value > max ? max : value;
    }
#endif
    if (!pace_slow) return value;
    uint64_t min = start_entry[1] + ns_to_gpu_ticks(PACE_SLOW_NS);
    return value < min ? min : value;
}

static void cq_resolve(int i) {  // (cq_lock held) submission slot i is done: its counters get their GPU times
    CounterQ *q = &cq[i];
#ifdef __ANDROID__
    static int keep_idle = -1;
    if (keep_idle < 0) keep_idle = getenv("LARECOMP_COUNTER_IDLE") != NULL;
    static int64_t last_end = -1, idle;  // (GPU ns: the previous submission's end; the idle between submissions so far)
    if (q->ts) {
        q->ts = false;
        uint64_t se[2];
        VkResult result = vkGetQueryPoolResults(g_vk.dev, q->pool, CQ_MAX, 2, sizeof se, se, 8, VK_QUERY_RESULT_64_BIT);
        if (result == VK_SUCCESS) {
            double per = g_vk.props.limits.timestampPeriod;
            int64_t s0 = (int64_t)((double)se[0] * per), s1 = (int64_t)((double)se[1] * per);
            if (last_end >= 0 && s0 > last_end) idle += s0 - last_end;
            if (cq_calibrated) {
                tl_add(s0 + cq_offset, "gpu: start of submission", q->seq, q->presentation);
                tl_add(s1 + cq_offset, "gpu: end of submission", q->seq, q->presentation);
            }
            {   // LARECOMP_LOG_GPU_IDLE=1: the GPU's idle between submissions, every ~2 s - after a frame's present (the
                // frame boundary) and inside a frame (the render thread's next chunk late), per frame and the largest
                static int on = -1;
                static bool prev_present;
                static int64_t gi_after, gi_within, gi_max, gi_t0;
                static int gi_frames, gi_big;
                if (on < 0) on = getenv("LARECOMP_LOG_GPU_IDLE") != NULL;
                if (on && last_end >= 0) {
                    int64_t gap = s0 > last_end ? s0 - last_end : 0;
                    if (prev_present) gi_after += gap, gi_frames++;
                    else gi_within += gap;
                    if (gap > gi_max) gi_max = gap;
                    gi_big += gap > 1000000;
                    if (!gi_t0) gi_t0 = s0;
                    if (s0 - gi_t0 > 2000000000 && gi_frames) {
                        LOG("[gpu-idle] per frame: %.2f ms after the present, %.2f ms within the frame (%d frames, %d gaps "
                            "over 1 ms, largest %.2f ms)\n", gi_after / 1e6 / gi_frames, gi_within / 1e6 / gi_frames, gi_frames,
                            gi_big, gi_max / 1e6);
                        gi_after = gi_within = gi_max = 0, gi_frames = gi_big = 0, gi_t0 = s0;
                    }
                }
                prev_present = q->presentation;
            }
            if (s1 > s0) {
                uint64_t ns = (uint64_t)(s1 - (s0 > last_end ? s0 : last_end > s1 ? s1 : last_end));
                gpu_busy_total += ns;
                vk_timing_trace_submission(ns, q->presentation);
            }
            if (s1 > last_end) last_end = s1;
        } else vk_timing_trace_query_failure(result, 0, q->seq);
    }
#endif
    if (!q->n) return;
    uint64_t t[CQ_MAX];
    VkResult result = vkGetQueryPoolResults(g_vk.dev, q->pool, 0, q->n, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT);
    if (result == VK_SUCCESS) {
        double per = g_vk.props.limits.timestampPeriod;
        int64_t cand = (int64_t)plat_now_ns() - (int64_t)((double)t[q->n - 1] * per);
        if (!cq_calibrated || cand < cq_offset) cq_offset = cand, cq_calibrated = true;
        static int log = -1;  // LARECOMP_LOG_COUNTER=1: the host (provisional) and GPU times of each counter
        if (log < 0) log = getenv("LARECOMP_LOG_COUNTER") != NULL;
        for (uint32_t k = 0; k < q->n; k++) {
            uint64_t gpu = ns_to_gpu_ticks((uint64_t)((int64_t)((double)t[k] * per) + cq_offset));
            const uint64_t *start = k ? q->out[k - 1] : NULL;
#ifdef __ANDROID__
            bool idle_matched = false;
            {   // a pair's end (16 bytes after a start seen before): the start's value + the busy time in between
                static struct { uint64_t *out; uint64_t val; int64_t raw, idle; } seen[4];
                static int nseen;
                int64_t raw = (int64_t)((double)t[k] * per);
                for (int j = 0; j < 4 && !keep_idle; j++)
                    if (seen[j].out && seen[j].out + 2 == q->out[k]) {
                        int64_t busy = raw - seen[j].raw - (idle - seen[j].idle);
                        uint64_t v = seen[j].val + ns_to_gpu_ticks((uint64_t)(busy > 0 ? busy : 0));
                        if (v < gpu) gpu = v;
                        start = seen[j].out;
                        idle_matched = true;
                        break;
                    }
                seen[nseen & 3].out = q->out[k];
                seen[nseen & 3].val = gpu;
                seen[nseen & 3].raw = raw;
                seen[nseen & 3].idle = idle;
                nseen++;
            }
#endif
            if (log) LOG("[counter] seq %llu #%u at %llx host %.3f gpu %.3f ms\n", (unsigned long long)q->seq, k,
                         (unsigned long long)(uintptr_t)q->out[k], q->out[k][1] * 625.0 / 384 / 1e6, gpu * 625.0 / 384 / 1e6);
            uint64_t delivered = pace_end_counter(start, q->out[k], gpu);
#ifdef __ANDROID__
            if (vk_timing_trace_on()) {
                VkTimingCounter sample = {.address = (uint64_t)(uintptr_t)q->out[k], .frame = q->frame[k],
                    .seq = q->seq, .host_ns = q->host_ns[k], .raw_ns = (int64_t)((double)t[k] * per), .idle_ns = idle,
                    .gpu_ticks = gpu, .delivered_ticks = delivered, .idle_matched = idle_matched};
                vk_timing_trace_counter(&sample);
            }
#endif
            q->out[k][1] = delivered;
        }
        stat_counters_gpu += q->n;
    }
#ifdef __ANDROID__
    else vk_timing_trace_query_failure(result, q->n, q->seq);
#endif
    q->n = 0;
}

// ---- events the GPU signals (nvnCommandBufferSignalEvent): the value lands in the event's memory when the
// submission holding the command is done, as the GPU writes it there - the game reads it (nvnEventGetValue) to see how
// far the GPU got. They were recorded and never executed: the game's events never moved.
typedef struct { uint32_t *addr; uint32_t value; bool add; uint64_t seq; } EventWrite;
static EventWrite ev_pend[512];
static uint32_t ev_head, ev_tail;  // (cq_lock) a ring: oldest at ev_head
static void events_apply(uint64_t done) {  // (cq_lock held)
    while (ev_head != ev_tail && ev_pend[ev_head % 512].seq <= done) {
        EventWrite *e = &ev_pend[ev_head++ % 512];
        __atomic_store_n(e->addr, e->add ? *e->addr + e->value : e->value, __ATOMIC_RELEASE);
    }
}
static void event_signal(const CmdRec *r) {  // SignalEvent(event, mode, location, flags, value)
    uint64_t ev = r->x[0];
    uint32_t *addr = ev ? (uint32_t *)(uintptr_t)*(const uint64_t *)(uintptr_t)ev : NULL;  // (nvnEventInitialize: storage at +0)
    static int nlog, log = -1;  // LARECOMP_LOG_EVENTS=1: the first 60 (and nvnEventGetValue's)
    if (log < 0) log = getenv("LARECOMP_LOG_EVENTS") != NULL;
    if (log && nlog++ < 60)
        LOG("[nvn] SignalEvent %p mode %llu location %llu flags %#llx value %u (submission %llu)\n", (void *)addr,
            (unsigned long long)r->x[1], (unsigned long long)r->x[2], (unsigned long long)r->x[3], (uint32_t)r->x[4],
            (unsigned long long)vk_pending_seq());
    if (!addr || (uint64_t)(uintptr_t)addr < GUEST_LO || (uint64_t)(uintptr_t)addr >= GUEST_HI) return;
    model_device_write((uintptr_t)addr, sizeof *addr);
    vk_cmd();  // (the submission these commands go into: vk_pending_seq)
    pthread_mutex_lock(&cq_lock);
    if (ev_tail - ev_head == 512) {  // (full: the oldest now, as if its submission were done)
        EventWrite *e = &ev_pend[ev_head++ % 512];
        __atomic_store_n(e->addr, e->add ? *e->addr + e->value : e->value, __ATOMIC_RELEASE);
    }
    ev_pend[ev_tail++ % 512] = (EventWrite){addr, (uint32_t)r->x[4], r->x[1] == 1, vk_pending_seq()};
    pthread_mutex_unlock(&cq_lock);
}
// nvnEventGetValue (objects.c): events of submissions the GPU has finished since anything waited, written now
void renderer_events_poll(void) {
    pthread_mutex_lock(&cq_lock);
    bool any = ev_head != ev_tail;
    pthread_mutex_unlock(&cq_lock);
    if (any) cq_resolve_done(vk_completed_seq());
}

static void cq_resolve_done(uint64_t done) {  // every slot whose submission is done
    // (what shaders stored is in guest memory before the events say so: the game read the old bytes after a poll that
    // saw its event signalled, as the copies only landed at the next wait)
#ifdef __ANDROID__
    gcopy_retire(done);
#endif
    wb_apply(done);
    gmem_invalidate_done(done);
    pthread_mutex_lock(&cq_lock);
    events_apply(done);
#ifdef __ANDROID__
    for (;;) {  // oldest first
        int best = -1;
        for (int i = 0; i < SUBS; i++)
            if ((cq[i].n || cq[i].ts) && cq[i].seq <= done && (best < 0 || cq[i].seq < cq[best].seq)) best = i;
        if (best < 0) break;
        cq_resolve(best);
        cq[best].ts = false;
    }
#else
    for (int i = 0; i < SUBS; i++) if (cq[i].n && cq[i].seq <= done) cq_resolve(i);
#endif
    pthread_mutex_unlock(&cq_lock);
}

static Sub *sub(void) {
    Sub *s = &subs[cur_sub];
    if (s->seq != submit_seq + 1) {  // slot reused: its previous submission must be done
        wait_why = "ring slot";
        vk_wait_seq(s->seq);
        cq_resolve_done(s->seq);
        if (s->ts) {  // (profiling) GPU time of that submission
            uint64_t t[2];
            if (vkGetQueryPoolResults(g_vk.dev, prof_qp, (uint32_t)cur_sub * 2, 2, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS && t[1] > t[0])
                prof_gpu += (uint64_t)((double)(t[1] - t[0]) * g_vk.props.limits.timestampPeriod);
            s->ts = false;
        }
        uint64_t t0 = drvt_t0();
        for (int i = 0; i < s->npools; i++) vkResetDescriptorPool(g_vk.dev, s->pools[i], 0);
        drvt_add(DT_RESET_DS, t0);
        t0 = drvt_t0();
        if (s->cpool) vkResetCommandPool(g_vk.dev, s->cpool, 0);
        if (s->upool) vkResetCommandPool(g_vk.dev, s->upool, 0);
        drvt_add(DT_RESET_CMD, t0);
        s->cur_pool = 0;
        s->seq = submit_seq + 1;
        s->main_begun = s->upload_begun = false;
    }
    return s;
}

// A submission slot's command buffers come from its own pool, reset whole (keeping its memory) when the slot is reused
// (sub). Begun again instead, each buffer reset itself implicitly: Qualcomm's driver then gave its memory back and
// allocated it again while recording (vkBeginCommandBuffer ~6% of the render thread, plus malloc / munmap).
static void begin_cb(Sub *s, VkCommandBuffer *cb, bool *begun) {
    if (*begun) return;
    // (a command pool's buffers may not record on two threads at once: with the replay thread the upload buffer has
    // a pool of its own)
    VkCommandPool *pool = cb == &s->upload && vk_rp_installed() ? &s->upool : &s->cpool;
    if (!*pool) {
        VkCommandPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = g_vk.qfam};
        VK_CHECK(vkCreateCommandPool(g_vk.dev, &pi, NULL, pool));
    }
    if (!*cb) {
        VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = *pool,
                                          .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
        VK_CHECK(vkAllocateCommandBuffers(g_vk.dev, &ai, cb));
    }
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    uint64_t t0 = drvt_t0();
    VK_CHECK(vkBeginCommandBuffer(*cb, &bi));
    drvt_add(DT_BEGIN, t0);
    *begun = true;
}

static void gp_mark(VkCommandBuffer cb, const char *fmt, ...);
static void upload_begin_barrier(VkCommandBuffer cb) {
#ifdef __ANDROID__
    static int narrow = -1;
    if (narrow < 0) {
        const char *e = getenv("LARECOMP_VK_UPLOAD_BARRIER");
        narrow = e && atoi(e) != 0;  // experimental: no repeatable frame-time benefit established yet
    }
    if (narrow) {
        // This buffer only records copies, clears and initial image-layout transitions. Prior submissions may
        // still read or write the upload destinations: retain ALL_COMMANDS on the source side (including WAR
        // execution ordering), but only the following transfer reads/writes need to wait. Image initialization
        // supplies its own image barrier; the end-of-upload publication barrier remains conservative.
        VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                               .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                               .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
                               .dstStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                               .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT};
        VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
        vkCmdPipelineBarrier2(cb, &di);
        return;
    }
#endif
    vk_full_barrier(cb);
}
// vk_cmd_rp: the main buffer for packets (replay.h) - its caller records only through rpCmd*; vk_cmd: for recording
// here, after the replay thread has caught up
static VkCommandBuffer vk_cmd_rp(void);
VkCommandBuffer vk_cmd(void) {
#ifdef __ANDROID__
    if (atomic_load_explicit(&rp_rpos, memory_order_acquire) != rp_w) vk_rp_drain_at(__builtin_return_address(0));
#endif
    return vk_cmd_rp();
}
static VkCommandBuffer vk_cmd_rp(void) {
    Sub *s = sub();
    if (!s->main_begun) {
        begin_cb(s, &s->main, &s->main_begun);
        ss_forget();  // (a new command buffer starts with no state)
        if (vk_counter_mode() == 2 || (g_settings.res_mode == RES_DYNAMIC && vk_dyn_gpu_time())) {  // this slot's timing counter queries (reset outside any render pass; Dynamic resolution: its start and end)
            CounterQ *q = &cq[cur_sub];
            if (!q->pool) {
                VkQueryPoolCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP,
                                            .queryCount = CQ_QUERIES};
                if (vkCreateQueryPool(g_vk.dev, &qi, NULL, &q->pool) != VK_SUCCESS) q->pool = VK_NULL_HANDLE;
            }
            pthread_mutex_lock(&cq_lock);
            q->n = 0;  // (resolved when the slot was freed: sub())
            q->seq = s->seq;
            pthread_mutex_unlock(&cq_lock);
            if (q->pool) vkCmdResetQueryPool(s->main, q->pool, 0, CQ_QUERIES);
#ifdef __ANDROID__
            if (q->pool) vkCmdWriteTimestamp2(s->main, VK_PIPELINE_STAGE_2_NONE, q->pool, CQ_MAX);  // (the start)
#endif
        }
        gp_mark(s->main, "(submission start; includes GPU idle before it)");
        if (prof && prof_qp) {
            vkCmdResetQueryPool(s->main, prof_qp, (uint32_t)cur_sub * 2, 2);
            vkCmdWriteTimestamp2(s->main, VK_PIPELINE_STAGE_2_NONE, prof_qp, (uint32_t)cur_sub * 2);
            s->ts = true;
        }
    }
    return s->main;
}

VkCommandBuffer vk_upload_cmd(void) {
    Sub *s = sub();
    if (!s->upload_begun) {
        begin_cb(s, &s->upload, &s->upload_begun);
        // after everything submitted before it: a submission's commands may start while the previous one's still run,
        // and these copies overwrite what those may read (textures being replaced, vertex cache pages)
        upload_begin_barrier(s->upload);
    }
    return s->upload;
}

// Pass barriers held to fragment work (begin_pass, frag_barrier_on): GPU work outside passes (copies, dispatches - each
// behind a full barrier) or a draw storing to memory may have written what a later pass's vertex stage reads (vertex
// data, instances a compute shader culled): the next pass begins behind a full barrier then. From SavageWindRecomp's
// Mali branch (8defa9b, MIT).
static bool vtx_hazard = true;
static bool pass_frag_only;      // the open pass began behind a fragment-only barrier
static bool pass_vs_reads_next;  // the pass about to begin has a draw whose vertex stage reads textures or memory
static uint64_t stat_frag_barriers, stat_frag_restarts;
#define PASS_DIRTY_MAX 32
typedef struct { VkImage img; uint64_t addr; uint16_t layer, level; uint8_t multi; } PassDirtySub;
typedef struct { VkImage img; uint64_t addr; } PassDirtyTex;
static PassDirtySub pass_dirty_sub[PASS_DIRTY_MAX];
static int pass_ndirty_sub;
static PassDirtyTex pass_dirty_tex[PASS_DIRTY_MAX];
static int pass_ndirty_tex;
static bool pass_elided_barrier;
static bool pass_open_reads_dirty;
static bool pass_force_barrier_next;
static uint64_t stat_pass_bar_elided, stat_pass_bar_miss;
static PassDirtyTex pass_read_tex[PASS_DIRTY_MAX];  // (textures the draws since the last barrier sampled: write-after-read)
static int pass_nread_tex;
static inline void pass_dirty_clear(void) {
    pass_ndirty_sub = 0;
    pass_ndirty_tex = 0;
    pass_nread_tex = 0;
    pass_elided_barrier = false;
}
// LARECOMP_VS_HAZARD_GPU_OWNED=1: a vertex stage's textures count as a hazard only when the GPU writes them (gpu_owned),
// and the passes whose vertex stages read such remember it (det_tab); off (default): any vertex texture or memory read
static bool vs_haz_narrow_on(void) {
    static int on = -1;
    if (on < 0) on = getenv("LARECOMP_VS_HAZARD_GPU_OWNED") && atoi(getenv("LARECOMP_VS_HAZARD_GPU_OWNED"));
    return on;
}
static bool frag_barrier_on(void) {  // (Mali only by default; LARECOMP_BARRIER_FRAG=0 / 1: off / on any GPU)
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("LARECOMP_BARRIER_FRAG");
        on = e ? atoi(e) != 0 : g_vk.props.vendorID == 0x13B5;
        if (on) LOG("[vk] pass barriers hold back fragment work only, unless a vertex stage may read fresh GPU writes\n");
    }
    return on;
}
static bool pass_elide_on(void) {  // opt-in (LARECOMP_BARRIER_ELIDE=1): elide pass barriers between disjoint render targets
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("LARECOMP_BARRIER_ELIDE");
        on = (frag_barrier_on() && e && atoi(e) != 0) ? 1 : 0;
        if (on) LOG("[vk] disjoint render-pass barriers elided across non-overlapping targets\n");
    }
    return on != 0;
}
void vk_full_barrier(VkCommandBuffer cb) {
    vtx_hazard = true;  // (begin_pass clears it after its own)
    // (not one in the upload buffer: it runs before the main buffer, so before the open pass too - a pass the elision
    // left unbarriered still needs the next one)
    if (cb != subs[cur_sub].upload) pass_dirty_clear();
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vkCmdPipelineBarrier2(cb, &di);
}

static void ring_retire(void);
void vc_flush(void);

// ---- LARECOMP_GPUPROF_AT=<frame>: GPU time per pass / dispatch / copy of that frame, logged as "[gpuprof]".
// A timestamp (ALL_COMMANDS: after everything before it) at each mark; a row = the work since the previous mark.
bool g_gpuprof_frame;
static VkQueryPool gp_qp;
static int gp_n;
#ifdef __ANDROID__
#define GP_MAX 8192  // (LARECOMP_GPUPROF_DRAWS=1: a mark after every draw too - its shaders, size and GPU time; ~2,700 a 1.8.2 frame)
#else
#define GP_MAX 512
#endif
static char gp_label[GP_MAX][112];
static uint32_t gp_draws[GP_MAX];
// The last GPU operations, dumped when the device is lost or a wait times out: from the first submission the GPU hasn't
// finished, DL_DUMP of them (with LARECOMP_SYNC_SUBMIT=1 the dump ends with the command list that faulted). On by default
// on Mali (#90 #119 #123). LARECOMP_VK_DEVLOST_TRACE=1 / 0: on / off on any GPU; 2: each pass and copy its own
// submission, with its draws listed (slow)
#define DL_N 4096
#define DL_DUMP 400
static char dl_ring[DL_N][128];
static uint64_t dl_seq[DL_N];
static unsigned dl_n;
static int dl_on = -1;
static bool dl_each(void) {  // (LARECOMP_VK_DEVLOST_TRACE=2, from frame LARECOMP_VK_DEVLOST_FROM on)
    static long from = -1;
    if (dl_on != 2) return false;
    if (from < 0) from = getenv("LARECOMP_VK_DEVLOST_FROM") ? atol(getenv("LARECOMP_VK_DEVLOST_FROM")) : 0;
    return (long)renderer_present_count() >= from;
}
static void dl_note(const char *fmt, ...) {
    if (dl_on < 0) dl_on = getenv("LARECOMP_VK_DEVLOST_TRACE") ? atoi(getenv("LARECOMP_VK_DEVLOST_TRACE")) : g_vk.props.vendorID == 0x13B5;
    if (!dl_on) return;
    va_list ap;
    va_start(ap, fmt);
    dl_seq[dl_n % DL_N] = vk_pending_seq();
    vsnprintf(dl_ring[dl_n++ % DL_N], sizeof dl_ring[0], fmt, ap);
    va_end(ap);
}
void vk_dl_note_upload(void *img, uint32_t w, uint32_t h, uint32_t lv) { dl_note("  upload %p %ux%u lv%u", img, w, h, lv); }
void vk_devlost_dump(void) {
    if (!dl_on) return;
    uint64_t done = atomic_load_explicit(&done_cached, memory_order_relaxed), v = 0;
    // (without the waiter thread done_cached is the last wait's. A lost device's timeline reads as all done: not taken)
    if (!seq_fences_on && vkGetSemaphoreCounterValue(g_vk.dev, g_vk.timeline, &v) == VK_SUCCESS && v > done && v < submit_seq) done = v;
    unsigned i = dl_n > DL_N ? dl_n - DL_N : 0;
    while (i < dl_n && dl_seq[i % DL_N] <= done) i++;
    unsigned end = dl_n - i > DL_DUMP ? i + DL_DUMP : dl_n;
    LOG("[vk] GPU operations from submission %llu on, the first not finished (%u of %u, oldest first):\n",
        (unsigned long long)done + 1, end - i, dl_n - i);
    for (; i < end; i++) LOG("[vk]   %llu %s\n", (unsigned long long)dl_seq[i % DL_N], dl_ring[i % DL_N]);
}
static void gp_mark(VkCommandBuffer cb, const char *fmt, ...) {
    if (!g_gpuprof_frame || gp_n >= GP_MAX - 1) return;
    if (!gp_n && (in_pass || !strncmp(fmt, "present:", 8))) return;  // (vkCmdResetQueryPool must stay outside render passes)
    if (!gp_qp) {
        VkQueryPoolCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = GP_MAX};
        if (vkCreateQueryPool(g_vk.dev, &qi, NULL, &gp_qp) != VK_SUCCESS) { g_gpuprof_frame = false; return; }
    }
    if (!gp_n) vkCmdResetQueryPool(cb, gp_qp, 0, GP_MAX);
    vkCmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, gp_qp, (uint32_t)gp_n);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(gp_label[gp_n], sizeof gp_label[0], fmt, ap);
    va_end(ap);
    gp_draws[gp_n] = 0;
    gp_n++;
}
void vk_gp_note(VkCommandBuffer cb, const char *what) { gp_mark(cb, "%s", what); }  // (s2nfg.c, s2nsr.c)
void renderer_flush(void);
void vk_gpuprof_report(void) {
    if (!gp_n) return;
    renderer_flush();
    static uint64_t t[GP_MAX];
    if (vkGetQueryPoolResults(g_vk.dev, gp_qp, 0, (uint32_t)gp_n, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) == VK_SUCCESS) {
        double per = g_vk.props.limits.timestampPeriod / 1e6, total = (t[gp_n - 1] - t[0]) * per;
        LOG("[gpuprof] %d marks, %.2f ms first to last (rows: the work after each mark, until the next)\n", gp_n, total);
        for (int i = 0; i + 1 < gp_n; i++) {
            double ms = (t[i + 1] - t[i]) * per;
            LOG("[gpuprof] %6.3f ms %5.1f%%  %s%s", ms, 100 * ms / (total > 0 ? total : 1), gp_label[i], gp_draws[i] ? "" : "\n");
            if (gp_draws[i]) LOG(", %u draws\n", gp_draws[i]);
        }
        LOG("[gpuprof] (last mark: %s)\n", gp_label[gp_n - 1]);
    }
    gp_n = 0;
}

// Dispatch chaining's state (dispatch_compute, below; the submission flushes what is owed)
static bool dchain;              // the last GPU work recorded was a dispatch; since then only binds and state
static VkCommandBuffer dchain_cb;
static bool dchain_after;        // that dispatch's barrier after it is still owed

// Submit the pending work (if any). wait/signal: binary semaphores for presentation (may be null).
void vk_submit_extra(VkSemaphore wait, VkSemaphore signal, VkCommandBuffer extra) {
    (void)extra;
    vk_end_pass();
    Sub *s = sub();
    if (!s->main_begun && !s->upload_begun && !wait && !signal) return;
    VkCommandBufferSubmitInfo cbs[2];
    int n = 0;
    vc_flush();
    gmem_flush_pending();
#ifdef __ANDROID__
    ga_flush_dirty();  // (the arena's CPU writes, before the GPU reads them)
#endif
    if (s->upload_begun) {
        vk_full_barrier(s->upload);  // uploads complete before anything in the main buffer reads them
        VK_CHECK(vkEndCommandBuffer(s->upload));
        cbs[n++] = (VkCommandBufferSubmitInfo){.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = s->upload};
    }
    vk_cmd();  // (an empty main buffer still carries the semaphores)
#ifdef __ANDROID__
    {   // What the GPU stored or copied is the CPU's to read once the fence is signalled: a fence alone doesn't make it
        // visible to the host (only wb_queue's copies had this barrier). Mali; LARECOMP_HOST_BARRIER=0 / 1: off / on
        static int hb = -1;
        if (hb < 0) {
            const char *e = getenv("LARECOMP_HOST_BARRIER");
            hb = e ? atoi(e) != 0 : g_vk.props.vendorID == 0x13B5;
        }
        if (hb) {
            VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                   .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT,
                                   .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT};
            VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
            vkCmdPipelineBarrier2(s->main, &di);
        }
    }
#endif
    if (dchain_after) vk_full_barrier(s->main);  // (the barrier a chained storing dispatch still owes, from BOTWRecomp 7845d58)
    dchain = dchain_after = false;
#ifdef __ANDROID__
    // the submission's end (cq_resolve: the idle between submissions, and the GPU's busy time - which Dynamic resolution
    // needs too: TOTK's counters are frozen, mode 1, and without it the scale only probed upwards blind)
    if ((vk_counter_mode() == 2 || (g_settings.res_mode == RES_DYNAMIC && vk_dyn_gpu_time())) && cq[cur_sub].pool) {
        vkCmdWriteTimestamp2(s->main, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, cq[cur_sub].pool, CQ_MAX + 1);
        pthread_mutex_lock(&cq_lock);
        cq[cur_sub].ts = true;
        cq[cur_sub].presentation = wait != VK_NULL_HANDLE || signal != VK_NULL_HANDLE;
        pthread_mutex_unlock(&cq_lock);
    }
#endif
    if (s->ts) vkCmdWriteTimestamp2(s->main, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, prof_qp, (uint32_t)cur_sub * 2 + 1);
    uint64_t te = drvt_t0();
    VK_CHECK(vkEndCommandBuffer(s->main));  // (after the replay thread's packets: replay.c's check in front of it)
    drvt_add(DT_END, te);
    {   // the replay thread (replay.h) on or off from the next submission: LARECOMP_VK_REPLAY / LARECOMP_AB=<frames>:replay
        static int env = -1;
        if (env < 0) env = getenv("LARECOMP_VK_REPLAY") && atoi(getenv("LARECOMP_VK_REPLAY")) != 0;
        int ab = vk_rp_installed() ? AB("replay") : -1;
        vk_rp_latch(ab >= 0 ? ab == 1 : env);
        vk_rp_frame();
    }
    cbs[n++] = (VkCommandBufferSubmitInfo){.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = s->main};
    VkSemaphoreSubmitInfo sig[2] = {{.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = g_vk.timeline,
                                     .value = submit_seq + 1, .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT},
                                    {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = signal,
                                     .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT}};
    VkSemaphoreSubmitInfo wt = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = wait,
                                .stageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT};
    VkSubmitInfo2 si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2, .commandBufferInfoCount = (uint32_t)n, .pCommandBufferInfos = cbs,
                        .signalSemaphoreInfoCount = signal ? 2 : 1, .pSignalSemaphoreInfos = sig,
                        .waitSemaphoreInfoCount = wait ? 1 : 0, .pWaitSemaphoreInfos = &wt};
    {   // With the waiter thread on fences nothing reads the timeline, so it isn't signalled: each signal of Mesa's
        // emulated one (Turnip over KGSL) waited in the kernel for the GPU - Galaxy Tab A9+ 14.8 / 15.7 -> 19.7 fps in
        // BOTW's world, the GPU's idle inside a frame ~14 -> ~7.5 ms (BOTWRecomp b8a1d05, 2026-11-14).
        // LARECOMP_SEQ_NO_TIMELINE=0: signalled.
        static int no_tl = -1;
        if (no_tl < 0) no_tl = !getenv("LARECOMP_SEQ_NO_TIMELINE") || atoi(getenv("LARECOMP_SEQ_NO_TIMELINE")) != 0;
        if (no_tl && seq_thread_on() && seq_fences_on) {
            si.signalSemaphoreInfoCount = signal ? 1 : 0;
            si.pSignalSemaphoreInfos = signal ? &sig[1] : NULL;
        }
    }
    {
        PROF_T0();
        dl_note("submit %llu", (unsigned long long)submit_seq + 1);
#ifdef __ANDROID__
        uint64_t trace_start = vk_timing_trace_on() ? SDL_GetTicksNS() : 0;
#endif
#ifdef __ANDROID__
        WdMark wd_mark = vk_wd_enter(WD_R_SUBMIT, submit_seq + 1);  // (freeze watchdog; seq_fence_for may wait inside it)
#endif
        VkFence sfence = seq_fence_for(submit_seq + 1);  // (the waiter thread's)
        uint64_t ts = drvt_t0();
        vk_queue_lock(true);  // (S2NFG's present thread uses the queue too: device.c)
        VkResult sr = vkQueueSubmit2(g_vk.queue, 1, &si, sfence);
        vk_queue_lock(false);
        drvt_add(DT_SUBMIT, ts);
#ifdef __ANDROID__
        vk_wd_leave(wd_mark);
        tl_add((int64_t)plat_now_ns(), wait || signal ? "render: submitted (present)" : "render: submitted", submit_seq + 1, 0);
        if (trace_start) vk_timing_trace_wait(VK_TIMING_SUBMIT, SDL_GetTicksNS() - trace_start);
#endif
        if (sr == VK_ERROR_DEVICE_LOST) vk_devlost_dump();
        VK_CHECK(sr);
        PROF_ADD(prof_submit);
    }
    pthread_mutex_lock(&seq_lock);
    submit_seq++;
    seq_submitted(submit_seq);
#ifdef __ANDROID__
    last_submit_ns = SDL_GetTicksNS();
    if (game_pending) work_seq = submit_seq;  // (cleared when backend_execute is done: flushes inside it come first)
#endif
    pthread_mutex_unlock(&seq_lock);
    {
        static int log = -1;  // (LARECOMP_LOG_SYNCSEQ, renderer_wait_seq)
        if (log < 0) log = getenv("LARECOMP_LOG_SYNCSEQ") != NULL;
        if (log) LOG("[syncseq] t %.2f submitted seq %llu%s\n", SDL_GetTicksNS() / 1e6, (unsigned long long)submit_seq, signal ? " (present)" : "");
    }
    cur_sub = (cur_sub + 1) % SUBS;
    stat_flushes++;
    cum_submits++;
    uint64_t ta = drvt_t0();
    ring_retire();
    vk_collect_dead();
    g_exec_s = (uint32_t)(SDL_GetTicksNS() / 1000000000ull);  // (Prog.used_s, Pipe.used_s)
    pipe_evict();
    prog_evict();
    drvt_add(DT_AFTER, ta);
    if (drvt_on > 0) {
        static uint64_t at;
        uint64_t f = renderer_present_count();
        if (f >= at + 120) {
            static const char *nm[DT_N] = {"reset ds pools", "reset cmd pool", "begin cb", "end cb", "submit", "completed seq", "alloc set", "after submit"};
            uint64_t frames = at ? f - at : 1;
            for (int k = 0; k < DT_N && at; k++)
                LOG("[drvt] %-15s %6.3f ms/frame, %7.1f calls/frame, %6.1f us/call\n", nm[k], drvt_ns[k] / 1e6 / frames,
                    (double)drvt_n[k] / frames, drvt_n[k] ? drvt_ns[k] / 1e3 / drvt_n[k] : 0.0);
            extern uint64_t prof_tex_helper_jobs, prof_tex_helper_hits;
            if (at) LOG("[drvt] texture checks on the helper: %.1f a frame, %.2f found differing\n", (double)prof_tex_helper_jobs / frames,
                        (double)prof_tex_helper_hits / frames);
            prof_tex_helper_jobs = prof_tex_helper_hits = 0;
            if (at) LOG("[drvt] whole texture hashes a frame: %.1f under 256 KB, %.1f to 2 MB, %.1f larger; %.2f MB\n",
                        (double)drvt_tex_full[0] / frames, (double)drvt_tex_full[1] / frames, (double)drvt_tex_full[2] / frames,
                        drvt_tex_full_bytes / 1048576.0 / frames);
            memset(drvt_tex_full, 0, sizeof drvt_tex_full), drvt_tex_full_bytes = 0;
            {   extern uint64_t prof_tex_snap_bytes, prof_tex_checks;  // (textures.c: snapshot compares, upload checks)
                static uint64_t snap0, checks0;
                if (at) LOG("[drvt] texture upload checks a frame: %.1f; snapshot compares %.2f MB\n",
                            (double)(prof_tex_checks - checks0) / frames, (prof_tex_snap_bytes - snap0) / 1048576.0 / frames);
                snap0 = prof_tex_snap_bytes, checks0 = prof_tex_checks;
            }
            {   // the GPU waits by cause (wait_tab: every thread's)
                char b[768];
                int n = 0;
                pthread_mutex_lock(&wait_tab_lock);
                for (int i = 0; i < 12 && wait_tab[i].why && n < 700; i++) {
                    if (at) n += snprintf(b + n, sizeof b - n, " %s %.1f/%.3fms", wait_tab[i].why, (double)wait_tab[i].n / frames,
                                          wait_tab[i].ns / 1e6 / frames);
                    wait_tab[i].n = wait_tab[i].ns = 0;
                }
                pthread_mutex_unlock(&wait_tab_lock);
                if (at && n) LOG("[drvt] GPU waits a frame:%s\n", b);
            }
            memset(drvt_ns, 0, sizeof drvt_ns), memset(drvt_n, 0, sizeof drvt_n);
            at = f;
        }
    }
}

void renderer_submit(void) { vk_submit_extra(VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE); }

void renderer_flush(void) {
    renderer_submit();
    if (!wait_why) wait_why = "flush";
    vk_wait_seq(submit_seq);
}

void renderer_sync(void) {
    pthread_mutex_lock(&seq_lock);
    uint64_t s = submit_seq;
    pthread_mutex_unlock(&seq_lock);
    wait_why = "QueueFinish / sync all";
    vk_wait_seq(s);
}

uint64_t renderer_fence_seq(void) {
    pthread_mutex_lock(&seq_lock);
    uint64_t q = submit_seq + (subs[cur_sub].main_begun || subs[cur_sub].upload_begun ? 1 : 0);
#ifdef __ANDROID__
    static int fence_present = -1;
    if (fence_present < 0) fence_present = getenv("LARECOMP_FENCE_PRESENT") != NULL;
    if (!game_pending && work_seq && !fence_present) q = work_seq;
    static int log = -1;
    if (log < 0) log = getenv("LARECOMP_LOG_SYNCSEQ") != NULL;
    if (log) LOG("[syncseq] t %.2f fence -> seq %llu (submitted %llu, work %llu, begun %d/%d, tid %d)\n", SDL_GetTicksNS() / 1e6,
                 (unsigned long long)q, (unsigned long long)submit_seq, (unsigned long long)work_seq, subs[cur_sub].main_begun,
                 subs[cur_sub].upload_begun, (int)pthread_gettid_np(pthread_self()));
#endif
    pthread_mutex_unlock(&seq_lock);
    return q;
}

void renderer_wait_seq(uint64_t seq) {
    if (!seq) return;
    pthread_mutex_lock(&seq_lock);
    uint64_t s = submit_seq;
    pthread_mutex_unlock(&seq_lock);
    wait_why = seq > s ? "SyncWait (fence not submitted yet)" : "SyncWait";
#ifdef __ANDROID__
    vk_timing_trace_fence(seq, s);
#endif
    static int log = -1;  // LARECOMP_LOG_SYNCSEQ=1: which submission each SyncWait waits for (vs the last one) and how long
    if (log < 0) log = getenv("LARECOMP_LOG_SYNCSEQ") != NULL;
    uint64_t t0 = log ? SDL_GetTicksNS() : 0;
    vk_wait_seq(seq > s ? s : seq);  // not submitted yet (other thread): everything submitted so far
    if (log) LOG("[syncseq] t %.2f wait seq %llu (submitted %llu): %.2f ms, frame %llu\n", t0 / 1e6, (unsigned long long)seq,
                 (unsigned long long)s, (SDL_GetTicksNS() - t0) / 1e6, (unsigned long long)vk_frame_counter());
}

VkDescriptorSet vk_alloc_set(VkDescriptorSetLayout layout) {
    Sub *s = sub();
    for (;;) {
        if (s->cur_pool == s->npools) {
            if (s->npools == 16) FATAL("descriptor pools exhausted\n");
            VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 32768}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 4096},
                                            {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 32768},
                                            {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1024}, {VK_DESCRIPTOR_TYPE_SAMPLER, 1024},
                                            {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 32768},
                                            {VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, 1024},  // (LARECOMP_FEEDBACK_INPUT_ATT)
                                            {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 256}};  // (S2NFG, S2NSR: their passes)
            VkDescriptorPoolCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 8192,
                                             .poolSizeCount = 8, .pPoolSizes = sizes};
            VK_CHECK(vkCreateDescriptorPool(g_vk.dev, &ci, NULL, &s->pools[s->npools++]));
        }
        VkDescriptorSetAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                          .descriptorPool = s->pools[s->cur_pool], .descriptorSetCount = 1, .pSetLayouts = &layout};
        VkDescriptorSet set;
        uint64_t t0 = drvt_t0();
        VkResult r = vkAllocateDescriptorSets(g_vk.dev, &ai, &set);
        drvt_add(DT_ALLOC_SET, t0);
        if (r == VK_SUCCESS) return set;
        s->cur_pool++;
    }
}

// ================================================================== transient memory ring
// 64 MB host-visible chunks (device-local when the GPU exposes resizable BAR); a chunk is reused once every
// submission that allocated from it has completed, and given back after 10 s unused (down to RING_KEEP of them).
// On 4 GB devices (a 4 GB tablet: ~1 GB free with the game running), 16 MB chunks and 2 kept - the 64 MB ones, 4
// kept, were a quarter of the GPU memory the Android killed the game over, as the world loaded (Galaxy Tab A9+,
// 2026-11-08). Leave 6 GB devices on the normal path. Video > "RAM saving" (g_settings.low_ram: Automatic / On / Off)
// chooses, read once as the app starts; LARECOMP_LOW_RAM=1 / 0 overrides both.
// What Automatic picks on this device, and its MemTotal in MB (the menu says it)
bool vk_low_ram_auto(long *total_mb) {
    static long total_kb = -1;
    if (total_kb < 0) {
        total_kb = 0;
        FILE *f = fopen("/proc/meminfo", "r");
        if (f) {
            if (fscanf(f, "MemTotal: %ld kB", &total_kb) != 1) total_kb = 0;
            fclose(f);
        }
    }
    if (total_mb) *total_mb = total_kb >> 10;
    return total_kb && total_kb <= 4L * 1024 * 1024;  // (TOTK: up to 4 GB, the user's choice of 2026-11-13)
}

bool vk_low_ram(void) {
    static int low = -1;
    if (low < 0) {
        const char *e = getenv("LARECOMP_LOW_RAM");
        long total_mb = 0;
        bool autolow = vk_low_ram_auto(&total_mb);
        int set = -1;
#ifdef __ANDROID__
        set = g_settings.low_ram;
#endif
        low = e ? atoi(e) != 0 : set >= 0 ? set != 0 : autolow;
        LOG("[vk] RAM saving %s (%ld MB; %s)\n", low ? "on: smaller buffers" : "off", total_mb,
            e ? "LARECOMP_LOW_RAM" : set >= 0 ? "chosen in Video" : "automatic");
    }
    return low;
}
#define CHUNK_SIZE (vk_low_ram() ? 16ull << 20 : 64ull << 20)
#define RING_KEEP (vk_low_ram() ? 2 : 4)
typedef struct { VkBuffer buf; VmaAllocation mem; uint8_t *ptr; uint64_t size, used, seq, frame; } Chunk;  // frame: last picked
static Chunk *chunks;
static int nchunks, active = -1;

static int new_chunk(uint64_t size) {
    chunks = realloc(chunks, (nchunks + 1) * sizeof *chunks);
    Chunk *c = &chunks[nchunks];
    memset(c, 0, sizeof *c);
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
                             .usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                      VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                      VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO,
                                  .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
    if (getenv("LARECOMP_VK_RING_SYSMEM")) ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;  // (test: a GPU without resizable BAR)
    VmaAllocationInfo info;
    VK_CHECK(vmaCreateBuffer(g_vk.vma, &bi, &ai, &c->buf, &c->mem, &info));
    c->ptr = info.pMappedData;
    c->size = size;
    if (!nchunks) {  // where the ring lives: device-local (resizable BAR) or system memory read across PCIe
        VkMemoryPropertyFlags f;
        vmaGetMemoryTypeProperties(g_vk.vma, info.memoryType, &f);
        LOG("[vk] transient ring: memory type %u (%s%s%s)\n", info.memoryType, f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT ? "device-local " : "system memory ",
            f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT ? "host-visible " : "", f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT ? "cached" : "");
    }
    return nchunks++;
}

static void ring_retire(void) {}  // chunks are recycled lazily in vk_transient

// LARECOMP_UPLOAD_STATS=1: the ring's bytes by caller (the return address; vk_transient_copy's caller for its copies),
// the largest every 2 s as offsets in libmain.so for llvm-symbolizer - "upload" in the [vk] line is all of them
// (textures, constants, indices, vertex copies, copy mode's pages). Diagnostics only: unlocked, approximate.
static int up_stats = -1;
static __thread void *up_ra;  // (vk_transient_copy: its own caller)
enum { UP_TAB = 128 };
static struct { void *ra; uint64_t bytes, calls; } up_tab[UP_TAB];
static void up_note(void *ra, uint64_t size) {
    uint32_t h = (uint32_t)(((uintptr_t)ra >> 2) * 2654435761u) & (UP_TAB - 1);
    for (int i = 0; i < UP_TAB; i++, h = (h + 1) & (UP_TAB - 1))
        if (up_tab[h].ra == ra || !up_tab[h].ra) { up_tab[h].ra = ra; up_tab[h].bytes += size; up_tab[h].calls++; return; }
}
static void up_log(void) {
    if (up_stats <= 0) return;
    uint64_t total = 0;
    for (int i = 0; i < UP_TAB; i++) total += up_tab[i].bytes;
    if (!total) return;
    Dl_info di = {0};
    dladdr((void *)up_log, &di);
    LOG("[upload] %.1f MB by caller (offset in libmain.so: MB, calls):", total / 1048576.0);
    for (int k = 0; k < 10; k++) {
        int best = -1;
        for (int i = 0; i < UP_TAB; i++) if (up_tab[i].bytes && (best < 0 || up_tab[i].bytes > up_tab[best].bytes)) best = i;
        if (best < 0) break;
        LOG(" %#llx: %.1f, %llu;", (unsigned long long)((uintptr_t)up_tab[best].ra - (uintptr_t)di.dli_fbase),
            up_tab[best].bytes / 1048576.0, (unsigned long long)up_tab[best].calls);
        up_tab[best].bytes = 0;
    }
    LOG("\n");
    memset(up_tab, 0, sizeof up_tab);
}

VkSpan vk_transient(uint64_t size, uint64_t align) {
    if (up_stats < 0) up_stats = getenv("LARECOMP_UPLOAD_STATS") && atoi(getenv("LARECOMP_UPLOAD_STATS"));
    if (up_stats) { up_note(up_ra ? up_ra : __builtin_return_address(0), size); up_ra = NULL; }
    if (align < 16) align = 16;
    uint64_t pending = vk_pending_seq();
    if (active >= 0) {
        Chunk *c = &chunks[active];
        uint64_t off = (c->used + align - 1) & ~(align - 1);
        if (off + size <= c->size) {
            c->used = off + size;
            c->seq = pending;
            stat_upload_bytes += size;
            return (VkSpan){c->buf, off, c->ptr + off};
        }
    }
    uint64_t done = vk_completed_seq();
#ifdef __ANDROID__
    gcopy_retire(done);  // (copies back out of chunks about to be reused)
#endif
    // Chunks idle for 10 s go back to the driver: a burst of copies (hundreds of MB a frame after a load on a Mali,
    // BOTWRecompAndroid #89) grew the ring for good, and the app's memory with it - 256 MB steps up to the crash in
    // #131. The first free one is always picked, so after a burst the extra chunks stay unpicked.
    uint64_t now = renderer_present_count();
    for (int i = nchunks - 1; i >= 0 && nchunks > RING_KEEP; i--) {
        if (i == active || chunks[i].seq > done || now - chunks[i].frame < 300) continue;
        vmaDestroyBuffer(g_vk.vma, chunks[i].buf, chunks[i].mem);
        chunks[i] = chunks[--nchunks];
        if (active == nchunks) active = i;
    }
    int pick = -1;
    for (int i = 0; i < nchunks; i++)
        if (i != active && chunks[i].seq <= done && chunks[i].size >= size) { pick = i; break; }
    if (pick < 0) pick = new_chunk(size > CHUNK_SIZE ? size : CHUNK_SIZE);
    active = pick;
    chunks[pick].used = size;
    chunks[pick].seq = pending;
    chunks[pick].frame = now;
    stat_upload_bytes += size;
    return (VkSpan){chunks[pick].buf, 0, chunks[pick].ptr};
}

// GPU -> CPU copies: the ring is write-combined (often device-local over the BAR), where CPU reads crawl (a
// 1280x720 screenshot took 7 s). Readbacks use one host-cached buffer instead. Every user waits for the GPU and
// reads the data before the next readback (render thread), so a single grow-only buffer suffices.
// Cached, and on Mali not coherent (types 0x7 and 0xb: none both): the GPU's data is read after vk_readback_ready.
// (0.2.3 asked for coherent memory instead - on Mali the uncached type, where the CPU's reads crawled.)
static VmaAllocation rb_mem;
VkSpan vk_readback(uint64_t size) {
    static VkBuffer buf;
    static uint8_t *ptr;
    static uint64_t cap;
    if (size > cap) {
        if (buf) { vk_wait_seq(submit_seq); vmaDestroyBuffer(g_vk.vma, buf, rb_mem); }
        cap = (size + (16 << 20) - 1) & ~((16ull << 20) - 1);
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = cap, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                      .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
        VmaAllocationInfo info;
        VK_CHECK(vmaCreateBuffer(g_vk.vma, &bi, &ai, &buf, &rb_mem, &info));
        ptr = info.pMappedData;
    }
    return (VkSpan){buf, 0, ptr};
}

// The readback's first size bytes as the GPU wrote them, once its submission is done (no-op on coherent memory)
void vk_readback_ready(uint64_t size) {
    if (rb_mem) vmaInvalidateAllocation(g_vk.vma, rb_mem, 0, size);
}

VkSpan vk_transient_copy(const void *data, uint64_t size, uint64_t align) {
    if (up_stats > 0) up_ra = __builtin_return_address(0);  // (LARECOMP_UPLOAD_STATS: counted for this function's caller)
    VkSpan s = vk_transient(size ? size : 16, align);
    if (size) memcpy(s.ptr, data, size);
    return s;
}

// Per-draw constants that usually repeat the previous draw's (scale table, tint, driver constants): reuse that copy
// while it's identical, within one submission. slot: one per kind of data.
enum { DEDUPE_RSCALE_V, DEDUPE_RSCALE_F, DEDUPE_RSCALE_C, DEDUPE_TINT, DEDUPE_DRV_V, DEDUPE_DRV_F, DEDUPE_DRV_C, DEDUPE_CBP_V, DEDUPE_CBP_F, DEDUPE_SLOTS };
#ifdef __ANDROID__
// This draw's gmap table (gmap_tab) in transient memory, shared with the draws of the submission that have the same
// one (the last 8 kept): the copy mode gives every draw that reaches global memory a table, and a new copy each time
// made each of their descriptor sets new too - the overworld's lit draws all have the same table, and Qualcomm's
// driver is slow at writing descriptor sets (~4 ms a frame on them)
static uint32_t gmap_tab[(GMAP_MAX + 1) * 4];
static VkSpan gmap_copy(void) {
    static struct { uint64_t seq; uint32_t tab[(GMAP_MAX + 1) * 4]; VkSpan span; } c[8];
    static int next;
    uint64_t seq = vk_pending_seq();
    for (int i = 0; i < 8; i++)
        if (c[i].seq == seq && !memcmp(c[i].tab, gmap_tab, sizeof c[i].tab)) return c[i].span;
    VkSpan sp = vk_transient_copy(gmap_tab, sizeof c[0].tab, 256);
    c[next].seq = seq;
    memcpy(c[next].tab, gmap_tab, sizeof c[next].tab);
    c[next].span = sp;
    next = (next + 1) % 8;
    return sp;
}
#endif

static VkSpan copy_dedupe(int slot, const void *data, uint64_t size, uint64_t align) {
    static struct { uint64_t seq, size; uint8_t data[0x800]; VkSpan span; } last[DEDUPE_SLOTS];
    uint64_t seq = vk_pending_seq();
    if (size > sizeof last[0].data) return vk_transient_copy(data, size, align);
    if (last[slot].seq == seq && last[slot].size == size && !memcmp(last[slot].data, data, size)) return last[slot].span;
    VkSpan s = vk_transient_copy(data, size, align);
    last[slot].seq = seq; last[slot].size = size; memcpy(last[slot].data, data, size); last[slot].span = s;
    return s;
}

// Guest memory copied once per submission: draws binding the same range share the copy.
#define GCOPY_TAB 4096
static struct { uint64_t addr, size, seq; VkSpan span; } gcopy[GCOPY_TAB];
static uint16_t gcopy_active[GCOPY_TAB];
static int gcopy_nactive;
static uint64_t gcopy_active_seq;
static uint64_t gcopy_gen;  // bumped to drop every shared copy (guest memory written mid-list)
static void guest_copy_flush(void) { gcopy_gen++; gcopy_nactive = 0; }
static void guest_copy_invalidate(uint64_t lo, uint64_t hi) {
    if (submitted_model && submitted_model_addr < hi && lo < submitted_model_addr + NVN_MODEL_BLOCK_BYTES) submitted_model = NULL;
    uint64_t seq = vk_pending_seq() + (gcopy_gen << 40);
    if (gcopy_active_seq != seq) return;
    for (int i = 0; i < gcopy_nactive; i++) {
        uint16_t s = gcopy_active[i];
        if (gcopy[s].seq == seq && gcopy[s].addr < hi && lo < gcopy[s].addr + gcopy[s].size) gcopy[s].seq = 0;
    }
}
// Buffer copies made on the GPU (gpu_buffer_copy, below): their destinations, until the submission that copies is done.
// The CPU copy they replace was in guest memory at once, so a draw reading one (guest_copy) reads the GPU's bytes.
#define BCOPY_PEND 16
static VkBuffer gmem_buf;  // (the heap's GPU buffer, below)
static bool heap_at(uint64_t off, uint64_t size, VkBuffer *b, VkDeviceSize *o);  // (the heap in blocks: below gmem_buf)
static struct { uint64_t lo, hi, seq; } bcopy_pend[BCOPY_PEND];
static int bcopy_npend;
static uint64_t bcopy_done, bcopy_done_at;  // (bcopy_pending: the GPU's progress as last asked, and in which submission)
static bool bcopy_pending(uint64_t lo, uint64_t hi) {  // (render thread) drops the done ones; is [lo, hi) still to land?
    // The GPU's progress is a driver call (vkGetSemaphoreCounterValue: an ioctl on Turnip / KGSL, ~0.8 us), and every
    // guest_copy came here while any copy was pending: ~3000 a frame on the surface, 1.7 ms of the render thread's
    // ~17 (POCO F7 Ultra, 2026-11-14). Asked once a submission instead (gpu_buffer_copy always asks): for guest_copy
    // an older answer only keeps a landed copy's range bound in place in the heap, which holds its bytes all the same.
    // LARECOMP_BCOPY_ASK_EVERY=1: asked every call, as before; LARECOMP_AB=<frames>:bcpoll alternates it.
    static int every = -1;
    if (every < 0) every = getenv("LARECOMP_BCOPY_ASK_EVERY") && atoi(getenv("LARECOMP_BCOPY_ASK_EVERY"));
    int ab = AB("bcpoll");
    uint64_t done;
    if (bcopy_done_at == vk_pending_seq() && (ab >= 0 ? ab == 1 : !every)) done = bcopy_done;
    else done = bcopy_done = vk_completed_seq(), bcopy_done_at = vk_pending_seq();
    bool hit = false;
    int k = 0;
    for (int i = 0; i < bcopy_npend; i++) {
        if (bcopy_pend[i].seq <= done) continue;
        if (bcopy_pend[i].lo < hi && lo < bcopy_pend[i].hi) hit = true;
        bcopy_pend[k++] = bcopy_pend[i];
    }
    bcopy_npend = k;
    return hit;
}

uint64_t prof_gcopy_bytes, prof_gcopy_reused;  // (LARECOMP_VK_PROF: bytes copied, and bytes a copy already made served)
// (LARECOMP_VK_PROF: bytes copied by kind - shader constants, uniform buffers, vertices - and by where the source is:
// the heap, the physical memory alias region, elsewhere)
enum { GC_CONST, GC_UBO, GC_VTX };
static uint64_t prof_gcopy_kind[3], prof_gcopy_where[3], prof_gcopy_alias[16];  // (alias: by 256 MB from its base)
static VkSpan guest_copy(uint64_t addr, uint64_t size, int kind) {
    // Keyed by the address alone: one with the same start and at least this size, made for this submission, serves.
    // A draw's vertex copy is its highest index times the stride, so draws reading the same buffer asked for
    // different sizes and each made its own copy - TOTK's vertex data in its physical memory region, outside the
    // heap's GPU buffer: ~31% of the render thread's memcpy, 2026-10-30.
    // A range a GPU buffer copy still writes: bound in the heap's own buffer (the copies are only made with the heap
    // placed), read after the copy in queue order. Never a wait here - this runs inside a draw, with its pass begun and
    // its command buffer in hand, and a submission there crashed Turnip (2026-10-30). A uniform range off the offset
    // alignment can't be bound in place: it gets the bytes from before the copy (logged).
    if (bcopy_npend && bcopy_pending(addr, addr + size)) {
        uint64_t off = addr - HEAP_BASE;
        VkBuffer hb;
        VkDeviceSize ho;
        if ((kind == GC_VTX || !(off % g_vk.props.limits.minUniformBufferOffsetAlignment)) && heap_at(off, size, &hb, &ho))
            return (VkSpan){hb, ho, (void *)(uintptr_t)addr};
        static int nlog;
        if (nlog++ < 8) LOG("[vk] uniforms at %llx read before a GPU buffer copy into them lands (offset not aligned)\n", (unsigned long long)addr);
    }
    uint64_t seq = vk_pending_seq() + (gcopy_gen << 40), h = addr * 0x9E3779B97F4A7C15ull;
    if (gcopy_active_seq != seq) { gcopy_active_seq = seq; gcopy_nactive = 0; }
    uint32_t slot = (uint32_t)(h ^ (h >> 32)) & (GCOPY_TAB - 1);
    if (gcopy[slot].seq == seq && gcopy[slot].addr == addr && (gcopy[slot].size == size || (gcopy[slot].size > size && AB("gcreuse") != 0))) {
        prof_gcopy_reused += size;
        return gcopy[slot].span;
    }
    prof_gcopy_bytes += size;
    prof_gcopy_kind[kind] += size;
    prof_gcopy_where[addr >= HEAP_BASE && addr < HEAP_BASE + HEAP_MAX ? 0 : addr >= ALIAS_BASE && addr < ALIAS_BASE + ALIAS_SIZE ? 1 : 2] += size;
    if (addr >= ALIAS_BASE && addr < ALIAS_BASE + ALIAS_SIZE) prof_gcopy_alias[(addr - ALIAS_BASE) >> 28] += size;
    if (gcopy[slot].seq != seq && gcopy_nactive < GCOPY_TAB) gcopy_active[gcopy_nactive++] = (uint16_t)slot;
    VkSpan s = vk_transient_copy((const void *)(uintptr_t)addr, size, 256);
    static int log_copy = -1, logged_copy;
    if (log_copy < 0) log_copy = getenv("LARECOMP_LOG_GUEST_COPY") != NULL;
    static long log_copy_from = -1;
    if (log_copy_from < 0) { const char *e = getenv("LARECOMP_LOG_GUEST_COPY_FROM"); log_copy_from = e ? atol(e) : 0; }
    if (log_copy && renderer_present_count() >= (uint64_t)log_copy_from && size >= 65536 && logged_copy++ < 32)
        LOG("[guest-copy] addr %llx size %llu seq %llu\n", (unsigned long long)addr,
            (unsigned long long)size, (unsigned long long)vk_pending_seq());
    stat_cb_copied += size;
    gcopy[slot].addr = addr; gcopy[slot].size = size; gcopy[slot].seq = seq; gcopy[slot].span = s;
    return s;
}

// ================================================================== worker threads (shader / pipeline builds)
// First-use compiles run off the render thread; draws needing them are skipped until ready (as on Metal).
// LARECOMP_SYNC_SHADERS=1 builds on first use, blocking (deterministic tests).
typedef MwJob Job;
static Job *jobs_head, *jobs_tail;
static pthread_mutex_t jobs_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t jobs_cond = PTHREAD_COND_INITIALIZER;

// Waited-on builds go first (from BOTWRecomp e8fac0f): a draw that waits (wait_built_job) marks its program, the job
// is queued at the head of its queue, and the waiting thread takes the job still queued for its object and runs it
// itself (g_inline_steal: what it starts runs inline too) - it no longer waits behind the FIFO, nor for a free worker
// or a gate slot. A running job is waited for on build_done_cond (every state change signals it) instead of a poll.
// LARECOMP_URGENT_BUILDS=0: the FIFO as before. Lock order when nesting: build_done_lock -> jobs_lock -> tjobs_lock
// (workers never signal with a queue lock held).
static pthread_mutex_t build_done_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t build_done_cond = PTHREAD_COND_INITIALIZER;
static _Atomic bool jobs_abort;     // (jobs_drain: queued jobs end at once with state 2, nothing new starts work)
static __thread bool g_inline_steal;  // (this thread is running a stolen job: its follow-up jobs run inline)
static __thread bool g_render_build;  // (this thread waits for the build it runs: schedule_pipeline_build, a stolen job)
static _Atomic uint64_t stat_stolen_jobs;

static bool urgent_builds_on(void) {
    static _Atomic int on = -1;
    int v = atomic_load_explicit(&on, memory_order_relaxed);
    if (v < 0) {
        const char *e = getenv("LARECOMP_URGENT_BUILDS");
        v = e ? atoi(e) != 0 : 1;
        atomic_store_explicit(&on, v, memory_order_relaxed);
    }
    return v != 0;
}

// The build-wait ceiling (wait_built_job): a draw that waits for its shader or pipeline longer than this is skipped
// instead of freezing the game on a hung driver compiler (Mali-G925 r49p1, #193). LARECOMP_BUILD_WAIT_MAX_MS=<ms>
// (default 10000; 0: wait without a limit).
static int64_t build_wait_max_ns(void) {
    static _Atomic int64_t max_ns = -1;
    int64_t v = atomic_load_explicit(&max_ns, memory_order_relaxed);
    if (v < 0) {
        const char *e = getenv("LARECOMP_BUILD_WAIT_MAX_MS");
        long ms = e ? atol(e) : 10000;
        v = ms > 0 ? (int64_t)ms * 1000000ll : 0;
        atomic_store_explicit(&max_ns, v, memory_order_relaxed);
    }
    return v;
}

// Whether the render thread may run a build inside the driver itself: a waited-on pipeline built right there
// (schedule_pipeline_build) and a queued job it takes over (wait_built_job). The ceiling above is only checked
// between waits, so a compile that hangs inside the driver on the render thread froze the game for good: Mali-G925
// r49p1 in 0.5.6 (#193), the watchdog still finding the render thread in its build wait at 10.5 s. Not on Arm's own
// driver (vendor 0x13B5, not PanVK): those builds run on a helper thread started for them (build_helper_start), at
// once as before - not behind the workers' queue, which on the Note 12 (Mali-G68, r32p1) took the waits from 0.16 to
// 2.5 s in 3.5 min of walking; on helpers 0.17-0.33 s against 0.20-0.50 s on the render thread, 2+2 runs of 300 s,
// 18/12/2026) - and the draw waits for it under the ceiling; a hung one keeps its helper, the game goes on without
// that draw. LARECOMP_INLINE_BUILDS=1 / 0: on the render thread / on a helper, on any GPU. With the
// ceiling off (LARECOMP_BUILD_WAIT_MAX_MS=0) they run on the render thread as before.
static bool inline_builds_ok(void) {
    static _Atomic int on = -1;
    int v = atomic_load_explicit(&on, memory_order_relaxed);
    if (v < 0) {
        extern bool vk_driver_is_panvk(void);
        const char *e = getenv("LARECOMP_INLINE_BUILDS");
        v = e ? atoi(e) != 0 : !build_wait_max_ns() || g_vk.props.vendorID != 0x13B5 || vk_driver_is_panvk();
        LOG("[vk] waited-on builds: %s\n", v ? "on the render thread when it waits for them"
                                              : "on a helper thread, the render thread waits under the ceiling (#193)");
        atomic_store_explicit(&on, v, memory_order_relaxed);
    }
    return v != 0;
}

static void build_done_wake(void);
static __thread bool g_helper_build;  // (a helper thread: build_helper_start)
static _Atomic int g_helpers_active;  // (jobs_all_idle counts them: a helper still building keeps a reset waiting)
typedef struct { void (*fn)(void *); void *arg; } HelperJob;
static void *build_helper(void *a) {
    HelperJob h = *(HelperJob *)a;
    free(a);
    vk_fp_thread("vk-build-wait");  // (made from the render thread: its FPCR - vk_fpenv.h)
    g_inline_steal = true;  // (the jobs it starts run here too, as they did on the render thread)
    g_helper_build = true;
    h.fn(h.arg);
    atomic_fetch_sub(&g_helpers_active, 1);
    build_done_wake();
    return NULL;
}
// A build a draw waits for, on a thread of its own (inline_builds_ok says no); false: none started, run it as before
static bool build_helper_start(void (*fn)(void *), void *arg) {
    HelperJob *h = malloc(sizeof *h);
    if (!h) return false;
    h->fn = fn, h->arg = arg;
    atomic_fetch_add(&g_helpers_active, 1);
    pthread_t t;
    if (pthread_create(&t, NULL, build_helper, h)) {
        atomic_fetch_sub(&g_helpers_active, 1);
        free(h);
        return false;
    }
    pthread_detach(t);
    return true;
}

static void build_done_wake(void) {
    pthread_mutex_lock(&build_done_lock);
    pthread_cond_broadcast(&build_done_cond);
    pthread_mutex_unlock(&build_done_lock);
}

// Shaders whose build ran past the ceiling (wait_built_job), by fragment or compute code address. The ceiling used to
// remember only the build that ran over: each new pipeline of the same shader - another blend state, another target
// format - waited its own 10 s (Mali-G925 r49p1, #193: one shader three times in 2 min, 30 s and more in a row at a
// cutscene). Now no draw waits for such a shader again: its pipelines build in the background and their draws are skipped
// until they are ready. At most two of them build at a time, on helper threads (schedule_pipeline_build): a compiler that
// hangs on all of them holds two threads, not one for each nor the workers, and a pipeline it can build still gets there. LARECOMP_BUILD_WAIT_PER_SHADER=0: each pipeline waits, as before.
typedef struct {
    uint64_t code, fp;             // the address and what was there (the game loads other shaders over unloaded ones)
    _Atomic int *running, *probe;  // the builds going on: the one that ran over, then any two (build_done_lock)
} StuckShader;
static StuckShader stuck_shaders[16];
static int nstuck_shaders;  // (added to by the render thread only; build_done_lock)
static uint64_t hmix(uint64_t h, const void *p, size_t n);  // (below)
static uint64_t stuck_fp(uint64_t code) {  // (the bytes the fragment shader's hash covers)
    return hmix(1469598103934665603ull, (const uint8_t *)(uintptr_t)code + 0x30, 0x200);
}
static bool stuck_per_shader(void) {
    static int on = -1;
    if (on < 0) on = !getenv("LARECOMP_BUILD_WAIT_PER_SHADER") || atoi(getenv("LARECOMP_BUILD_WAIT_PER_SHADER"));
    return on != 0;
}
static StuckShader *stuck_shader(uint64_t code) {  // (render thread)
    for (int i = 0; i < nstuck_shaders; i++)
        if (stuck_shaders[i].code == code && stuck_shaders[i].fp == stuck_fp(code)) return &stuck_shaders[i];
    return NULL;
}
static void stuck_add(uint64_t code, _Atomic int *state) {
    StuckShader s = {.code = code, .fp = stuck_fp(code), .running = state};
    pthread_mutex_lock(&build_done_lock);
    if (!atomic_load_explicit(state, memory_order_acquire)) {  // (done just now: nothing to remember)
        int i = nstuck_shaders;
        if (i < 16) nstuck_shaders++;
        else for (i = 0; i < 15 && stuck_shaders[i].running; i++) {}  // (full: one whose build has ended, else the last)
        stuck_shaders[i] = s;
    }
    pthread_mutex_unlock(&build_done_lock);
}

// (a build's last act: the state store, then the wake - the waiters re-check the state under build_done_lock)
static void signal_build_done(_Atomic int *state, int val) {
    atomic_store_explicit(state, val, memory_order_release);
    pthread_mutex_lock(&build_done_lock);
    for (int i = 0; i < nstuck_shaders; i++) {
        if (stuck_shaders[i].running == state) stuck_shaders[i].running = NULL;
        if (stuck_shaders[i].probe == state) stuck_shaders[i].probe = NULL;
    }
    pthread_cond_broadcast(&build_done_cond);
    pthread_mutex_unlock(&build_done_lock);
}

// Admission gate: how many compiles run at once (from Swap2-Native's vka_psogate.h / vka_pso.c gate_slots). A compile
// takes the driver hundreds of MB and, on Turnip, thousands of memory mappings (Swap2: three long ones took 58,619 of
// the 65,530 vm.max_map_count and a fourth lost the device), so with the workers all busy a phone low on memory, or
// near the mappings limit, could die in a burst of builds. The workers still number min(cores / 2, 4) (or
// LARECOMP_SHADER_WORKERS, which also switches the gate off, as does LARECOMP_COMPILE_GATE=0); the gate lets fewer
// of them run at once: 1 under 600 MB MemAvailable or from 75% of the mappings limit, 2 under 1.2 GB or from 60%.
// It is read at most every 250 ms by the worker that finds it stale, outside the lock (/proc/self/maps takes
// milliseconds). No driver is held to one beyond that: Swap2 serialises Turnip, but TOTK has no mappings history
// saying so, and the headroom clause already does it when the count climbs. A build the render thread waits for
// (wait_built: g_urgent) always starts - the gate never stands between a draw and its shader.
static int g_gate_workers = 1;     // (the worker count; the gate off when 1)
static bool g_gate_off = true;     // (set before the workers start)
static int g_gate_active;          // (jobs running; jobs_lock)
static _Atomic int g_gate_slots = 1 << 20;  // (compiles allowed at once)
static _Atomic int g_gate_maps_tight;       // (1 when /proc/self/maps is >= 60% of vm.max_map_count)
static _Atomic uint64_t g_gate_t;  // (when the limits were last read)
static _Atomic int g_urgent;       // (waited-on builds: wait_built)

#ifdef __ANDROID__
static uint64_t gate_mem_avail_mb(void) {
    char b[2048];
    FILE *f = fopen("/proc/meminfo", "re");
    if (!f) return 0;
    size_t n = fread(b, 1, sizeof b - 1, f);
    fclose(f);
    b[n] = 0;
    const char *p = strstr(b, "MemAvailable:");
    return p ? (uint64_t)(atoll(p + 13) / 1024) : 0;
}

// (the lines of /proc/self/maps, counted in a stack buffer; vm.max_map_count read once)
static long gate_maps(long *max) {
    static long mx;
    if (!mx) {
        char b[32] = {0};
        FILE *f = fopen("/proc/sys/vm/max_map_count", "re");
        if (f) { if (fread(b, 1, sizeof b - 1, f) == 0) b[0] = 0; fclose(f); }
        mx = atol(b) > 0 ? atol(b) : 65530;  // (the kernel's default when it can't be read)
    }
    *max = mx;
    // (every 2 s, not every refresh: reading tens of thousands of lines holds the process's mmap lock, which the page
    // write tracking's mprotects and every page fault also need)
    static uint64_t t_last;
    static long last_n = -1;
    uint64_t now = SDL_GetTicksNS();
    if (last_n >= 0 && now - t_last < 2000000000ull) return last_n;
    t_last = now;
    FILE *f = fopen("/proc/self/maps", "re");
    if (!f) return -1;
    char b[16384];
    size_t k;
    long n = 0;
    while ((k = fread(b, 1, sizeof b, f)) > 0)
        for (size_t i = 0; i < k; i++) n += b[i] == '\n';
    fclose(f);
    return last_n = n;
}

static void gate_refresh(void) {
    uint64_t now = SDL_GetTicksNS(), last = atomic_load(&g_gate_t);
    if (last && now - last < 250000000ull) return;
    if (!atomic_compare_exchange_strong(&g_gate_t, &last, now ? now : 1)) return;  // (another worker is reading them)
    long mx = 0, maps = gate_maps(&mx);
    uint64_t av = gate_mem_avail_mb();
    int n = g_gate_workers;
    // (Mali pipelines take ~0.4 MB vs Turnip's hundreds of MB; holding to 1 under 600 MB stalled all 3 other workers
    // behind a single cold shaderc compile in Lookout Landing while MemAvailable sat at ~500-580 MB on a 16 GB phone)
    uint64_t one_mb = g_vk.props.vendorID == 0x13B5 ? 300 : 600;
    if (av) n = av < one_mb ? 1 : av < 1200 && n > 2 ? 2 : n;
    bool maps_tight = mx > 0 && maps >= 0 && maps * 100 >= mx * 60;
    if (maps_tight) {
        if (maps * 100 >= mx * 75) n = 1;
        else if (n > 2) n = 2;
    }
    if (n < 1) n = 1;
    atomic_store(&g_gate_maps_tight, maps_tight);
    int was = atomic_exchange(&g_gate_slots, n);
    static int logged;  // (only this thread, one at a time: the exchange above)
    if (n != was && (n < g_gate_workers || logged) && logged++ < 12)
        LOG("[vk] compiles: %d at a time (MemAvailable %llu MB, maps %ld/%ld)\n", n, (unsigned long long)av, maps, mx);
}
#else
static void gate_refresh(void) {}
#endif

// At most one compile past LARECOMP_GATE_LONG_MS (Mali default 1000; 0: off) stops counting against the gate (active
// compiles <= g_gate_slots + 1), unless /proc/self/maps is >= 60% of vm.max_map_count. One lake shader (~10 s in
// Mali's isOnDiscardPath) held the sole slot at < 300 MB MemAvailable and blocked the rest: on a cold cache the water
// surface stayed missing for minutes. Cold route replay with the gate held to 1: backlog cleared in 18-28 s vs. still
// skipping at 88 s. g_job_t0: jobs_lock.
enum { GATE_MAX_WORKERS = 16 };
static uint64_t g_job_t0[GATE_MAX_WORKERS];  // (when each worker's running job began; 0: idle)
static int g_nworker_ids;
static int gate_counted(void) {
    static int64_t long_ns = -1;
    if (long_ns < 0) {
        const char *e = getenv("LARECOMP_GATE_LONG_MS");
        long_ns = (e ? atoll(e) : g_vk.props.vendorID == 0x13B5 ? 1000 : 0) * 1000000ll;
    }
    if (!long_ns || atomic_load(&g_gate_maps_tight)) return g_gate_active;
    uint64_t now = SDL_GetTicksNS();
    for (int i = 0; i < g_nworker_ids; i++)
        if (g_job_t0[i] && now - g_job_t0[i] >= (uint64_t)long_ns)
            return g_gate_active > 0 ? g_gate_active - 1 : 0;
    return g_gate_active;
}
static void *worker(void *a) {
    (void)a;
    vk_fp_thread("vk-compile");  // (made from a game thread: its FPCR - vk_fpenv.h)
    pthread_mutex_lock(&jobs_lock);
    int wid = g_nworker_ids < GATE_MAX_WORKERS ? g_nworker_ids++ : -1;
    pthread_mutex_unlock(&jobs_lock);
    for (;;) {
        pthread_mutex_lock(&jobs_lock);
        while (!jobs_head) pthread_cond_wait(&jobs_cond, &jobs_lock);
        if (!g_gate_off) {
            pthread_mutex_unlock(&jobs_lock);
            gate_refresh();  // (rate-limited; the /proc reads outside the lock)
            pthread_mutex_lock(&jobs_lock);
            if (!jobs_head) { pthread_mutex_unlock(&jobs_lock); continue; }  // (another worker took it)
            if (!atomic_load(&g_urgent) && !atomic_load_explicit(&jobs_abort, memory_order_acquire) &&
                gate_counted() >= atomic_load(&g_gate_slots)) {  // (a drain lets the queue run out: its jobs end at once)
                // (timed: memory freed elsewhere raises the slots without a job finishing)
                struct timespec ts;
                clock_gettime(CLOCK_REALTIME, &ts);
                ts.tv_nsec += 100000000;
                if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
                pthread_cond_timedwait(&jobs_cond, &jobs_lock, &ts);
                pthread_mutex_unlock(&jobs_lock);
                continue;
            }
        }
        Job *j = jobs_head;
        jobs_head = j->next;
        if (!jobs_head) jobs_tail = NULL;
        g_gate_active++;
        if (wid >= 0) g_job_t0[wid] = SDL_GetTicksNS();
        pthread_mutex_unlock(&jobs_lock);
        j->fn(j->arg);
        free(j);
        pthread_mutex_lock(&jobs_lock);
        g_gate_active--;
        if (wid >= 0) g_job_t0[wid] = 0;
        if (!g_gate_off) pthread_cond_broadcast(&jobs_cond);  // (gated workers: a slot is free)
        pthread_mutex_unlock(&jobs_lock);
        build_done_wake();  // (jobs_drain waits for the queues to run dry)
    }
    return NULL;
}

// Draws wait for their shader / pipeline (built on first use, blocking): LARECOMP_SYNC_SHADERS when set ("0": off,
// anything else on), else the "Wait for shaders" setting (Video tab, shader_wait). Read once, again after a reboot
// (vk_exec_reset: Quit > Return to start), so a change applies the next time the game starts.
static int g_sync_shaders = -1;
static bool sync_shaders(void) {
    int v = g_sync_shaders;
    if (v < 0) {
        const char *e = getenv("LARECOMP_SYNC_SHADERS");
        if (e) v = e[0] != '0';
#ifdef __ANDROID__
        else v = __atomic_load_n(&g_settings.shader_wait, __ATOMIC_RELAXED) ? 1 : 0;
#else
        else v = 0;
#endif
        g_sync_shaders = v;
    }
    return v != 0;
}

// Shader translation: one dedicated thread (the translator isn't re-entrant - translate.c's RSC2 string ring - and
// translating on the game thread cost up to ~90 ms per frame on entering an area). Compiles go on to the workers.
static pthread_mutex_t translate_lock = PTHREAD_MUTEX_INITIALIZER;  // graphics and compute share translator globals
static Job *tjobs_head, *tjobs_tail;
static pthread_mutex_t tjobs_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t tjobs_cond = PTHREAD_COND_INITIALIZER;
static int tjobs_active;  // (translating now; tjobs_lock)
static void *translator(void *a) {
    (void)a;
    vk_fp_thread("vk-translate");
    for (;;) {
        pthread_mutex_lock(&tjobs_lock);
        while (!tjobs_head) pthread_cond_wait(&tjobs_cond, &tjobs_lock);
        Job *j = tjobs_head;
        tjobs_head = j->next;
        if (!tjobs_head) tjobs_tail = NULL;
        tjobs_active++;
        pthread_mutex_unlock(&tjobs_lock);
        j->fn(j->arg);
        free(j);
        pthread_mutex_lock(&tjobs_lock);
        tjobs_active--;
        pthread_mutex_unlock(&tjobs_lock);
        build_done_wake();
    }
    return NULL;
}

// Both queues empty and nothing running (one snapshot: the locks nest in the documented order).
static bool jobs_all_idle(void) {
    pthread_mutex_lock(&jobs_lock);
    pthread_mutex_lock(&tjobs_lock);
    bool idle = !jobs_head && g_gate_active == 0 && !tjobs_head && tjobs_active == 0 && atomic_load(&g_helpers_active) == 0;
    pthread_mutex_unlock(&tjobs_lock);
    pthread_mutex_unlock(&jobs_lock);
    return idle;
}

// vk_exec_reset's: every queued job ends with state 2 at once (jobs_abort), the running ones finish; returns when no
// job is queued or running, so nothing reads the guest heap or touches a program / pipeline afterwards. Jobs only
// start more jobs from inside a job (translate -> compile), which keeps the count above 0 until the last is queued
// and has seen the flag. Not for a job's own thread (a worker would wait for itself).
static void jobs_drain(void) {
#ifdef __ANDROID__
    WdMark wm = vk_wd_enter(WD_R_BUILD_WAIT, 0);  // (freeze watchdog)
#endif
    atomic_store_explicit(&jobs_abort, true, memory_order_release);
    pthread_mutex_lock(&jobs_lock);
    pthread_cond_broadcast(&jobs_cond);  // (gated workers)
    pthread_mutex_unlock(&jobs_lock);
    pthread_mutex_lock(&build_done_lock);
    while (!jobs_all_idle()) {
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_nsec += 5000000;
        if (until.tv_nsec >= 1000000000L) { until.tv_sec++; until.tv_nsec -= 1000000000L; }
        pthread_cond_timedwait(&build_done_cond, &build_done_lock, &until);
    }
    pthread_mutex_unlock(&build_done_lock);
    atomic_store_explicit(&jobs_abort, false, memory_order_release);
#ifdef __ANDROID__
    vk_wd_leave(wm);
#endif
}

static bool sync_shaders(void);
static pthread_once_t translator_once = PTHREAD_ONCE_INIT;
static bool translator_started;
static void start_translator(void) {
    pthread_t t;
    if (pthread_create(&t, NULL, translator, NULL) == 0) {
        pthread_detach(t);
        translator_started = true;
    }
}
static void run_translate_ex(void (*fn)(void *), void *arg, bool urgent) {
    if (sync_shaders() || g_inline_steal) { fn(arg); return; }
    pthread_once(&translator_once, start_translator);
    if (!translator_started || !mw_job_push(&tjobs_lock, &tjobs_cond, &tjobs_head, &tjobs_tail, fn, arg, urgent)) {
        fn(arg);
        return;
    }
    if (urgent) build_done_wake();  // (a waiting draw takes it from the head)
}

static pthread_once_t workers_once = PTHREAD_ONCE_INIT;
static void start_workers(void) {
    // first entry into an area builds dozens of pipelines at once: use most of the CPU (draws wait for them)
    int cores = SDL_GetNumLogicalCPUCores();
    int n = cores - 4;
#ifdef __ANDROID__
    n = cores / 2;
    if (n > 4) n = 4;  // leave CPU capacity for the game and Vulkan translation
#endif
    const char *workers = getenv("LARECOMP_SHADER_WORKERS");
    if (workers) n = atoi(workers);
    if (n < 1) n = 1;
    if (n > 16) n = 16;
    g_gate_workers = n;
#ifdef __ANDROID__
    const char *gate = getenv("LARECOMP_COMPILE_GATE");  // (=0: off; an explicit worker count wins too)
    g_gate_off = n < 2 || workers || (gate && atoi(gate) == 0);
#endif
    for (int i = 0; i < n; i++) { pthread_t t; if (pthread_create(&t, NULL, worker, NULL) == 0) pthread_detach(t); }
}

static void run_job_ex(void (*fn)(void *), void *arg, bool urgent) {
    if (sync_shaders() || g_inline_steal) { fn(arg); return; }
    pthread_once(&workers_once, start_workers);
    if (!mw_job_push(&jobs_lock, &jobs_cond, &jobs_head, &jobs_tail, fn, arg, urgent)) { fn(arg); return; }
    if (urgent) build_done_wake();
}
static void run_job(void (*fn)(void *), void *arg) { run_job_ex(fn, arg, false); }

// A skipped draw is lost for good when its target is built once and kept: BOTW's terrain height array (1024x1024x8,
// each layer drawn once from the one before - the first draw of that shader skipped left layer 3 and all after it
// empty: no ground on the plateau). Draws into arrays, cubemaps, 3D textures and mipmapped targets wait for their
// shader and pipeline instead (LARECOMP_WAIT_PERSISTENT=0: skip them like the rest).
static uint64_t stat_build_wait_ns;
// Waits for state != 0. urgent_flag (a program's): marks it for the jobs it starts next (translate -> compile go to the
// head); steal_arg: the object whose still queued job this thread runs itself - the compile queue first, then (a
// program) the translate queue. A stolen job runs with the host FPCR like the workers' (vk_fpenv.h) and nothing of
// this thread's is held meanwhile. The gate is bypassed twice over: g_urgent for the workers, no slot taken here.
// A draw whose pipeline is still building is skipped - the object missing for that frame (causing one-frame missing objects when the camera turns or streams). Most of
// those builds come from the pipeline cache and take a millisecond or so: wait for them, within a budget per frame
// (LARECOMP_PIPE_WAIT_US, default 4000, 0: skip as before; never running a build here, so it stays bounded), and skip
// only past it. Pixel 9 Pro, walking through Lookout Landing, in-run A/B: draws skipped for a building pipeline 428 ->
// 18, frame time +0.3 ms (inside the noise). LARECOMP_AB=<n>:pipewait: side 0
// skips as before (a measurement).
static uint64_t stat_pipewait_ok, stat_pipewait_late;
static bool wait_built_budget(_Atomic int *state) {
    static int64_t budget = -1;
    if (budget < 0) budget = getenv("LARECOMP_PIPE_WAIT_US") ? atoll(getenv("LARECOMP_PIPE_WAIT_US")) * 1000 : (g_vk.props.vendorID == 0x13B5 ? 4000000 : 0);
    if (!budget) return false;
    static uint64_t frame = ~0ull;
    static int64_t spent;
    uint64_t f = renderer_present_count();
    if (f != frame) frame = f, spent = 0;
    if (spent >= budget) return false;
    uint64_t t0 = plat_now_ns();
    while (!atomic_load_explicit(state, memory_order_acquire) && (int64_t)(plat_now_ns() - t0) < budget - spent) {
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_nsec += 500000;
        if (until.tv_nsec >= 1000000000L) { until.tv_sec++; until.tv_nsec -= 1000000000L; }
        pthread_mutex_lock(&build_done_lock);
        if (!atomic_load_explicit(state, memory_order_acquire)) pthread_cond_timedwait(&build_done_cond, &build_done_lock, &until);
        pthread_mutex_unlock(&build_done_lock);
    }
    spent += (int64_t)(plat_now_ns() - t0);
    bool ok = atomic_load_explicit(state, memory_order_acquire) != 0;
    if (ok) stat_pipewait_ok++; else stat_pipewait_late++;
    if (!((stat_pipewait_ok + stat_pipewait_late) & 511))
        LOG("[vk] pipewait: %llu built in time, %llu skipped past the budget\n", (unsigned long long)stat_pipewait_ok,
            (unsigned long long)stat_pipewait_late);
    return ok;
}

static void wait_built_job(_Atomic int *state, _Atomic int *urgent_flag, void *steal_arg, uint64_t wd_arg) {
    if (atomic_load_explicit(state, memory_order_acquire)) return;
    // Safety ceiling so a hung driver compiler (e.g. Mali-G925 #193) skips that draw instead of freezing forever
    // (build_wait_max_ns; never inside the driver here where inline_builds_ok says no)
    const int64_t max_ns = build_wait_max_ns();
    const bool inl = inline_builds_ok();
    static _Atomic int *stuck[16];
    static int nstuck;
    if (max_ns > 0) {
        for (int i = 0; i < nstuck; i++)
            if (stuck[i] == state) return;  // (already timed out once while still building: caller skips until state != 0)
        if (wd_arg && stuck_per_shader() && stuck_shader(wd_arg)) return;  // (another build of that shader did)
    }
#ifdef __ANDROID__
    WdMark wm = vk_wd_enter(WD_R_BUILD_WAIT, wd_arg);  // (freeze watchdog; covers the stolen builds too)
#else
    (void)wd_arg;
#endif
    uint64_t t0 = plat_now_ns();
    bool urg = urgent_builds_on();
    if (urg && urgent_flag) atomic_store_explicit(urgent_flag, 1, memory_order_relaxed);
    atomic_fetch_add(&g_urgent, 1);  // (the compile gate lets every build start meanwhile)
    pthread_mutex_lock(&jobs_lock);
    pthread_cond_broadcast(&jobs_cond);
    pthread_mutex_unlock(&jobs_lock);
    bool helped = false;  // (a helper runs the job taken over, and what it starts: nothing more to take here)
    while (!atomic_load_explicit(state, memory_order_acquire)) {
        if (urg && steal_arg && !helped) {
            Job *j = mw_job_steal(&jobs_lock, &jobs_head, &jobs_tail, steal_arg);
            if (!j && urgent_flag) j = mw_job_steal(&tjobs_lock, &tjobs_head, &tjobs_tail, steal_arg);
            if (j && !inl && build_helper_start(j->fn, j->arg)) {  // (#193: never inside the driver here)
                atomic_fetch_add_explicit(&stat_stolen_jobs, 1, memory_order_relaxed);
                free(j);
                helped = true;
                continue;
            }
            if (j) {
                atomic_fetch_add_explicit(&stat_stolen_jobs, 1, memory_order_relaxed);
                bool prev = g_inline_steal, prev_rb = g_render_build;
                g_inline_steal = true;
                g_render_build = true;
                uint64_t fp = vk_fp_host("a stolen build");  // (FPCR 0 around it: vk_fpenv.h)
                j->fn(j->arg);
                vk_fp_put(fp);
                g_inline_steal = prev;
                g_render_build = prev_rb;
                free(j);
                continue;
            }
        }
        if (max_ns > 0 && (int64_t)(plat_now_ns() - t0) >= max_ns) {
            LOG("[vk] shader/pipeline build %llx still running after %lld ms: skipping draw instead of hanging (#193)\n",
                (unsigned long long)wd_arg, (long long)((plat_now_ns() - t0) / 1000000ll));
            if (wd_arg && stuck_per_shader()) stuck_add(wd_arg, state);
            else stuck[nstuck < 16 ? nstuck++ : 15] = state;
            break;
        }
        struct timespec until;  // (timed: a job another thread starts for it can be queued without a wake)
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_nsec += 1000000;
        if (until.tv_nsec >= 1000000000L) { until.tv_sec++; until.tv_nsec -= 1000000000L; }
        pthread_mutex_lock(&build_done_lock);
        if (!atomic_load_explicit(state, memory_order_acquire)) pthread_cond_timedwait(&build_done_cond, &build_done_lock, &until);
        pthread_mutex_unlock(&build_done_lock);
    }
    atomic_fetch_sub(&g_urgent, 1);
    stat_build_wait_ns += plat_now_ns() - t0;
#ifdef __ANDROID__
    vk_wd_leave(wm);
#endif
}
static bool rt_is_persistent(NvnTexture *t) {
    static int on = -1;
    if (on < 0) on = !getenv("LARECOMP_WAIT_PERSISTENT") || atoi(getenv("LARECOMP_WAIT_PERSISTENT"));
    return on && t && (t->levels > 1 || (t->target != 1 && t->target != 5 && t->target != 7));  // (not 2D / 2D MS / rect)
}
// So is a target drawn into now and then - not in the frame before: the pause menu's background, the world captured
// and blurred once as the menu opens (1280x720 -> 640x360 blur -> colour LUT -> 320x180), its shaders used for the
// first time in that very frame. Skipped, their draws left it black for as long as the menu stayed open. A target drawn
// into every frame redoes a skipped draw the next frame and keeps skipping (no hitch while shaders build). Only passes
// without a depth target wait so (draw_): the 3D scene's (G-buffer, with depth) are new on the world's first frame after
// a loading screen too, and all of their draws waiting there added ~0.4 s of shaders the first time - the menu's chain,
// the LUT and post-processing have no depth. LARECOMP_WAIT_ONE_OFF=0: skip there too (as before).
static bool rt_one_off(NvnTexture *t, uint64_t frame) {
    static int on = -1;
    if (on < 0) on = !getenv("LARECOMP_WAIT_ONE_OFF") || atoi(getenv("LARECOMP_WAIT_ONE_OFF"));
    TexBackend *b = t ? (TexBackend *)t->backend : NULL;
    if (!on || !t) return false;
    if (!b) return true;  // (never drawn into yet)
    if (b->rt_frame != frame + 1) {  // its first draw this frame: was it drawn into the frame before?
        b->rt_oneoff = b->rt_frame != frame;
        b->rt_frame = frame + 1;
    }
    return b->rt_oneoff;
}
// And every draw without a depth target, drawn into each frame or not: post-processing, the final composite and the HUD
// are a few full-screen passes, and one skipped there while its shader built showed the whole frame black - TOTK's
// flashes on new ground (2026-10-25; the first use of each such shader waits once, then the caches have it).
// LARECOMP_WAIT_NO_DEPTH=0: only the one-off ones, as before.
static bool wait_no_depth(void) {
    static int on = -1;
    if (on < 0) on = !getenv("LARECOMP_WAIT_NO_DEPTH") || atoi(getenv("LARECOMP_WAIT_NO_DEPTH"));
    return on;
}
// And a small 3D render of the game's own, with depth, not the scene's: the fused weapons' icons, drawn once and kept
// (#67 #76 #78: black or missing icons - draws lost while their shaders built). Only where every target is that small
// and outside the scaled groups. LARECOMP_WAIT_SMALL=<largest side> (512 by default; 0: skipped, as before)
static bool rt_small_offscreen(NvnTexture *t) {
    static int max = -1;
    if (max < 0) max = getenv("LARECOMP_WAIT_SMALL") ? atoi(getenv("LARECOMP_WAIT_SMALL")) : 512;
    return max && t && (int)t->width <= max && (int)t->height <= max && vk_texture_scale_group(t) == RS_NONE;
}

// ================================================================== state
typedef struct {
    NvnTexture *color[8];
    NvnTextureView cview[8];
    uint8_t has_cview[8];
    int ncolor;
    NvnTexture *depth;
    NvnTextureView dview;
    uint8_t has_dview;
} RtState;

typedef struct { uint64_t addr, size; } Range;

static struct {
    RtState rt;
    bool rt_dirty;
    NvnProgram *program;
    uint8_t blend[8][8];
    uint32_t channel_mask;
    uint8_t color_state[4], ds[8], ms[0x18], poly[4];
    float poly_offset[3];
    uint32_t attrib[16];
    int nattrib;
    uint32_t stream[16][2];
    int nstream;
    Range vbuf[16], ubuf[6][18], sbuf[6][16];
    uint64_t tex[6][32], img[6][8];
    NvnDescPool *tpool, *spool;
    float viewport[16][4];
    int32_t scissor[16][4];
    float depth_range[16][2];
    float blend_color[4];
    uint32_t stencil_ref[2], stencil_mask[2], stencil_vmask[2];
    bool prim_restart;
    bool depth_clamp;  // nvnCommandBufferSetDepthClamp: shadow casters in front of the near plane still cast (pancaking)
    uint32_t restart_index;
    uint64_t copy_row_stride, copy_image_stride;
} st;

static bool revz_on(void);
static bool revz_tex_is_revz(NvnTexture *t);
static void revz_clear_color_flag(NvnTexture *t);
static VkCompareOp revz_compare_op(VkCompareOp op);
static float revz_rows[4][4];     // (64 B VS push constant RevzPC.revz_view[0..3]: revz_rows_update)
static uint64_t revz_rows_gen;
static uint32_t revz_rows_nf_gen = ~0u;



static uint64_t det_key(void) {  // (a pass's targets, views and first fragment shader: det_tab)
    if (!det_on()) return 0;
    uint64_t h = 1469598103934665603ull;
    const uint8_t *p = (const uint8_t *)&st.rt;
    for (size_t i = 0; i < sizeof st.rt; i++) h = (h ^ p[i]) * 1099511628211ull;
    return (h ^ g_cur_fs_hash) * 0x9E3779B97F4A7C15ull | 1;
}

uint32_t nvn_window_origin(void);
uint32_t nvn_depth_mode(void);
bool renderer_origin_lower_left(void) { return nvn_window_origin() == 0; }

// (LARECOMP_VK_PROF) called once per presented frame: frames over 50 ms are logged with where their time went.
// present_ns: time in backend_present's acquire/blit/present.
void vk_prof_frame(uint64_t frame, uint64_t present_ns) {
    if (!prof) return;
    static uint64_t last_t, l_exec, l_wait, l_draws, l_subs;
    uint64_t now = SDL_GetTicksNS();
    if (last_t && now - last_t > 50000000) {
        uint64_t dt = now - last_t, ex = cum_exec - l_exec, wt = cum_wait - l_wait;
        LOG("[hitch] frame %llu: %.0f ms = backend exec %.1f (of which GPU waits %.1f) + present %.1f + other %.1f; %llu draws, "
            "%llu submits, compiles %d pending\n", (unsigned long long)frame, dt / 1e6, ex / 1e6, wt / 1e6, present_ns / 1e6,
            ((double)dt - ex - present_ns) / 1e6, (unsigned long long)(cum_draws - l_draws), (unsigned long long)(cum_submits - l_subs),
            atomic_load(&stat_compiles));
    }
    last_t = now; l_exec = cum_exec; l_wait = cum_wait; l_draws = cum_draws; l_subs = cum_submits;
}

const char *renderer_stats(void) {
    static int dumps;
    if (dumps++ < 3) {
        LOG("[vk] command counts:");
        for (int i = 0; i < CMD_COUNT; i++) if (op_counts[i]) LOG(" %d:%llu", i, (unsigned long long)op_counts[i]);
        LOG("\n");
    }
    snprintf(stats_text, sizeof stats_text,
             "%llu draws, %llu skipped, %llu passes, %llu dispatches (%llu chained), %llu flushes, wait %.0fms, compile %d (waited %.0fms), fbcopy %llu (read %llu, breaks %llu), upload %.1fMB, binds %llu pipe %llu sets",
             (unsigned long long)stat_draws, (unsigned long long)stat_skipped, (unsigned long long)stat_passes,
             (unsigned long long)stat_dispatches, (unsigned long long)stat_dchained, (unsigned long long)stat_flushes, (double)stat_wait_ns / 1e6,
             atomic_exchange(&stat_compiles, 0), (double)stat_build_wait_ns / 1e6, (unsigned long long)stat_feedback_copies, (unsigned long long)stat_feedback_reads, (unsigned long long)stat_inplace_breaks, (double)stat_upload_bytes / 1048576.0,
             (unsigned long long)stat_pipe_binds, (unsigned long long)stat_set_binds);
    stat_feedback_copies = stat_feedback_reads = stat_inplace_breaks = stat_upload_bytes = stat_build_wait_ns = stat_pipe_binds = stat_set_binds = 0;
    break_flush();
    up_log();
    {   // (vk_divisor.h) instance divisors above 1 since the start, when they change
        static uint64_t l_layouts, l_draws;
        if (div_layouts != l_layouts || div_draws != l_draws) {
            l_layouts = div_layouts, l_draws = div_draws;
            LOG("[vk] divisors (%s): %llu layouts asked above 1 (%llu approximated), %llu draws (%llu approximated, %llu from "
                "a firstInstance the driver may not offset, %llu streams expanded)\n", vk_divisor_path_name(g_vk.divisor_caps.path),
                (unsigned long long)div_layouts, (unsigned long long)div_layouts_approx, (unsigned long long)div_draws,
                (unsigned long long)div_draws_approx, (unsigned long long)div_draws_first, (unsigned long long)div_draws_expanded);
        }
    }
    extern void vk_texture_trace_tick(void);  // (LARECOMP_TEXTURE_TRACE: textures.c's tables, one window per [vk] line)
    vk_texture_trace_tick();
    {   // (BOTWRecomp b4e80e7) programs built from the .smeta cache (no translation, no shaderc) and those translated, this interval / since the start
        uint64_t mh = atomic_exchange_explicit(&stat_meta_hits, 0, memory_order_relaxed);
        uint64_t mm = atomic_exchange_explicit(&stat_meta_misses, 0, memory_order_relaxed);
        if (mh || mm) {
            atomic_fetch_add_explicit(&stat_meta_hits_all, mh, memory_order_relaxed);
            atomic_fetch_add_explicit(&stat_meta_misses_all, mm, memory_order_relaxed);
            LOG("[vk] shader-meta: %llu from .smeta / %llu translated (total %llu / %llu)\n", (unsigned long long)mh, (unsigned long long)mm,
                (unsigned long long)atomic_load_explicit(&stat_meta_hits_all, memory_order_relaxed),
                (unsigned long long)atomic_load_explicit(&stat_meta_misses_all, memory_order_relaxed));
        }
    }
    if (getenv("LARECOMP_LOG_CBUF_BYTES")) {
        LOG("[cbuf] fixed %llu x %.1f KB, dynamic %llu x %.1f KB; copied %.1f MB; in place, patched %llu\n",
            (unsigned long long)stat_cb_n[0], stat_cb_n[0] ? stat_cb_bytes[0] / 1024.0 / stat_cb_n[0] : 0,
            (unsigned long long)stat_cb_n[1], stat_cb_n[1] ? stat_cb_bytes[1] / 1024.0 / stat_cb_n[1] : 0,
            stat_cb_copied / 1048576.0, (unsigned long long)stat_cbwin);
        stat_cb_bytes[0] = stat_cb_bytes[1] = stat_cb_n[0] = stat_cb_n[1] = stat_cb_copied = stat_cbwin = 0;
    }
    {   // (GPU memory in use, every heap, and the game's textures with an image)
        VmaBudget bud[VK_MAX_MEMORY_HEAPS];
        vmaGetHeapBudgets(g_vk.vma, bud);
        const VkPhysicalDeviceMemoryProperties *mp;
        vmaGetMemoryProperties(g_vk.vma, &mp);
        uint64_t used = 0;
        for (uint32_t i = 0; i < mp->memoryHeapCount; i++) used += bud[i].usage;
        extern int vk_texture_count(void);
        size_t n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n, ", gpu mem %.0fMB, %d textures", (double)used / 1048576.0, vk_texture_count());
        if (vk_low_ram()) {  // (their guest bytes: in RAM or swap next to the images, unless discarded - textures.c)
            extern uint64_t vk_texture_guest_bytes(uint64_t *discarded);
            uint64_t disc = 0, g = vk_texture_guest_bytes(&disc);
            n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n, " (guest %.0fMB, discarded %.0fMB)", g / 1048576.0, disc / 1048576.0);
            static int calls;
            if (calls++ % 10 == 5) {  // (what the GPU memory holds, every ~20 s)
                extern int vk_live_counts(char *out, int cap);
                char vk[768] = "";
                vk_live_counts(vk, sizeof vk);
                LOG("[vk] low RAM: %s\n", vk);
            }
        }
    }
    {
        extern void vk_alias_stats(void);
        vk_alias_stats();
    }
    if (prof) {
        prof_up = prof_up_ns;
        prof_up_ns = 0;
        size_t n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n, " | gpu %.0f cpu exec %.0f draw %.0f (pre %.0f key %.0f dyn %.0f sets %.0f tex %.0f (upload %.0f) vtx %.0f) submit %.0f ms",
                 prof_gpu / 1e6, prof_exec / 1e6, prof_draw / 1e6, prof_pre / 1e6, prof_key / 1e6, prof_dyn / 1e6, prof_sets / 1e6,
                 prof_tex / 1e6, prof_up / 1e6, prof_vtx / 1e6, prof_submit / 1e6);
        n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n, " | sets: driver %.0f cbuf %.0f gmem tables %.0f vtex %.0f deferred %.0f hash %.0f ms (%llu reused), cache %llu hits %llu misses",
                 prof_dsw / 1e6, prof_cbuf / 1e6, prof_gcopy / 1e6, prof_set_tex / 1e6, prof_set_def / 1e6, prof_set_hash / 1e6, (unsigned long long)stat_gc_memo_hits, (unsigned long long)prof_set_hits,
                 (unsigned long long)prof_set_miss);
        prof_dsw = prof_cbuf = prof_gcopy = prof_set_hits = prof_set_miss = stat_gc_memo_hits = 0;
        prof_set_tex = prof_set_def = prof_set_hash = 0;
        extern uint64_t prof_tex_checks, prof_tex_samples, prof_tex_full, prof_tex_full_bytes, prof_tex_dyn, prof_tex_same_bytes,
            prof_tex_snap_bytes, prof_tex_calm_bytes;
        n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n, " | tex checks %llu samples %llu full %llu (%.1f MB, dynamic %llu; "
                 "%.1f MB of them unchanged; %.1f MB compared with a snapshot; %.1f MB calm, only sampled)",
                 (unsigned long long)prof_tex_checks, (unsigned long long)prof_tex_samples, (unsigned long long)prof_tex_full,
                 prof_tex_full_bytes / 1048576.0, (unsigned long long)prof_tex_dyn, prof_tex_same_bytes / 1048576.0,
                 prof_tex_snap_bytes / 1048576.0, prof_tex_calm_bytes / 1048576.0);
        prof_tex_same_bytes = prof_tex_snap_bytes = prof_tex_calm_bytes = 0;
        n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n, " | guest copies %.1f MB (constants %.1f, uniforms %.1f, vertices %.1f; heap %.1f, alias %.1f, other %.1f), %.1f MB served by one already made",
                 prof_gcopy_bytes / 1048576.0, prof_gcopy_kind[0] / 1048576.0, prof_gcopy_kind[1] / 1048576.0,
                 prof_gcopy_kind[2] / 1048576.0, prof_gcopy_where[0] / 1048576.0, prof_gcopy_where[1] / 1048576.0,
                 prof_gcopy_where[2] / 1048576.0, prof_gcopy_reused / 1048576.0);
        prof_gcopy_bytes = prof_gcopy_reused = 0;
        memset(prof_gcopy_kind, 0, sizeof prof_gcopy_kind);
        memset(prof_gcopy_where, 0, sizeof prof_gcopy_where);
        n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n, " | alias copies by 256 MB:");
        for (int i = 0; i < 16; i++)
            if (prof_gcopy_alias[i]) { n = strlen(stats_text); snprintf(stats_text + n, sizeof stats_text - n, " %d:%.0f", i, prof_gcopy_alias[i] / 1048576.0); }
        memset(prof_gcopy_alias, 0, sizeof prof_gcopy_alias);
        n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n, " | restarts: in-place %u feedback %u unbound %u targets %u",
                 prof_dirty[0], prof_dirty[1], prof_dirty[2], prof_dirty[3]);
        memset(prof_dirty, 0, sizeof prof_dirty);
        n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n, " | pass ends:");
        for (int l = 0; l < 4096; l++)
            if (prof_end_line[l] > 20) { n = strlen(stats_text); snprintf(stats_text + n, sizeof stats_text - n, " %d:%u", l, prof_end_line[l]); }
        memset(prof_end_line, 0, sizeof prof_end_line);
        n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n, " | views created %llu | counters gpu %llu | pace %s, %llu frames over", (unsigned long long)prof_views_created,
                 (unsigned long long)stat_counters_gpu, pace_slow ? "30" : "60", (unsigned long long)stat_pace_over);
        stat_counters_gpu = stat_pace_over = 0;
        {
            extern uint64_t prof_vc_hits, prof_vc_bypass, prof_vc_copied, prof_vc_queries, prof_vc_scan_pages, prof_vc_scan_ns,
                prof_gres_vtx, prof_vc_why[7];
            n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n,  " | vcache %llu hit %llu in place %.1f MB copied, %llu queries %.2f ms, %llu pages written, %.1f MB of vertices from the arena, turned away MB: big %.1f out %.1f pend %.1f slot %.1f budget %.1f alloc %.1f gpu %.1f",
                     (unsigned long long)prof_vc_hits, (unsigned long long)prof_vc_bypass, prof_vc_copied / 1048576.0,
                     (unsigned long long)prof_vc_queries, prof_vc_scan_ns / 1e6, (unsigned long long)prof_vc_scan_pages,
                     prof_gres_vtx / 1048576.0, prof_vc_why[0] / 1048576.0, prof_vc_why[1] / 1048576.0, prof_vc_why[2] / 1048576.0,
                     prof_vc_why[3] / 1048576.0, prof_vc_why[4] / 1048576.0, prof_vc_why[5] / 1048576.0, prof_vc_why[6] / 1048576.0);
            prof_vc_hits = prof_vc_bypass = prof_vc_copied = prof_vc_queries = prof_vc_scan_pages = prof_vc_scan_ns = 0;
            prof_gres_vtx = 0;
            memset(prof_vc_why, 0, sizeof prof_vc_why);
            extern uint64_t prof_tex_watch_skips;
            n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n, " | tex unwritten %llu", (unsigned long long)prof_tex_watch_skips);
            prof_tex_watch_skips = 0;
        }
        pthread_mutex_lock(&wait_tab_lock);
        for (int i = 0; i < 12 && wait_tab[i].why; i++) {
            n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n, "%s%s %llux %.0f ms", i ? "," : " | waits:", wait_tab[i].why,
                     (unsigned long long)wait_tab[i].n, wait_tab[i].ns / 1e6);
        }
        memset(wait_tab, 0, sizeof wait_tab);
        pthread_mutex_unlock(&wait_tab_lock);
        prof_views_created = 0;
        prof_tex_checks = prof_tex_samples = prof_tex_full = prof_tex_full_bytes = prof_tex_dyn = 0;
        prof_exec = prof_draw = prof_sets = prof_vtx = prof_submit = prof_pre = prof_key = prof_dyn = prof_tex = prof_up = prof_gpu = 0;
    }
    stat_draws = stat_skipped = stat_passes = stat_dispatches = stat_dchained = stat_flushes = stat_wait_ns = 0;
    return stats_text;
}

// Baked state changes and pass restarts invalidate the last pipeline; dynamic state does not.
static bool pipeline_dirty = true;
static uint64_t vi_gen = 1;  // bumped when the vertex attributes / streams may differ (dynamic vertex input, dyn_vi.h)
// (vk_divisor.h) a stream asking for an instance divisor above 1 (div_layouts, above): the first one and the first
// approximated one logged with their context
static void divisor_note(int s, uint32_t stride, uint32_t want, uint32_t got, const char *where) {
    static bool logged, logged_approx;
    div_layouts++;
    if (got != want) div_layouts_approx++;
    if (logged && (got == want || logged_approx)) return;
    logged = true;
    if (got != want) logged_approx = true;
    const VkDivisorCaps *c = &g_vk.divisor_caps;
    LOG("[vk] instance divisor %u: stream %d (stride %u, %s vertex input, fs %016llx, frame %llu) drawn with divisor %u - %s\n",
        want, s, stride, where, (unsigned long long)g_cur_fs_hash, (unsigned long long)renderer_present_count(), got,
        got == want ? vk_divisor_path_name(c->path)
        : c->path == VK_DIVISOR_NONE ? c->reason : "approximated: above maxVertexAttribDivisor");
}

static void st_defaults(void) {
    pipeline_dirty = true;
    vi_gen++;
    memset(&st, 0, sizeof st);
    for (int i = 0; i < 16; i++) {
        st.viewport[i][2] = 1280; st.viewport[i][3] = 720;
        st.scissor[i][2] = 16384; st.scissor[i][3] = 16384;
        st.depth_range[i][1] = 1.0f;
    }
    st.channel_mask = 0xFFFFFFFF;
    st.stencil_mask[0] = st.stencil_mask[1] = 0xFF;
    st.stencil_vmask[0] = st.stencil_vmask[1] = 0xFF;
    st.ds[1] = 1; st.ds[2] = 2;
    st.poly[1] = 1; st.poly[2] = 2;
    for (int i = 0; i < 8; i++) { st.blend[i][1] = 2; st.blend[i][2] = 1; st.blend[i][3] = 2; st.blend[i][4] = 1; st.blend[i][5] = 1; st.blend[i][6] = 1; }
}

void vk_exec_init(void) {
    prof = getenv("LARECOMP_VK_PROF") != NULL;
#ifdef __ANDROID__
    extern void vk_memfd_probe(void);
    vk_memfd_probe();  // (LARECOMP_MEMFD_PROBE=1: memfd_probe.c)
    gcopy_mode = !g_vk.host_import && !getenv("LARECOMP_VK_NO_GCOPY");
    if (gcopy_mode) LOG("[vk] no heap import: shader global memory through CPU copies\n");
    // (for good, without placed memory: the vertex cache and the texture checks fed by write tracking - vc_flush)
    // (nor with an exported file to map there: vk_heap_place turns it on if that fails)
    extern bool vk_heap_file_asked(void);
    if (gcopy_mode && !g_vk.map_placed && !vk_heap_file_asked()) plat_write_tracking_enable(VC_TRACK_LO, HEAP_BASE + HEAP_MAX);
#endif
    if (prof) {
        prof_up_ns = 0;
        VkQueryPoolCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = SUBS * 2};
        if (vkCreateQueryPool(g_vk.dev, &qi, NULL, &prof_qp) != VK_SUCCESS) prof_qp = VK_NULL_HANDLE;
    }
    st_defaults();
}

void renderer_texture_scale(NvnTexture *t, float *sx, float *sy);
bool renderer_texture_presented(NvnTexture *t);
bool renderer_texture_first_write(NvnTexture *t);
bool renderer_texture_level_fresh(NvnTexture *t);
bool renderer_texture_frame_fresh(NvnTexture *t);
void renderer_texture_mark_presented(NvnTexture *t);
uint64_t renderer_present_count(void);
void renderer_save_texture_tex(TexBackend *b, const char *path);
static float pass_sx = 1, pass_sy = 1;
static float vp_sx = 1, vp_sy = 1, vp_ox = 0, vp_oy = 0;
static float tex_sc[2][64][2];
static uint32_t tex_wh[2][64][2];

// ================================================================== render passes
static VkFormat pass_color[8], pass_depth, pass_stencil;
static VkImageView pass_cview_vk[8];  // (the open pass's colour views as its framebuffer has them, NULL where none: input attachments - stage_set)
static uint32_t pass_ncolor, pass_samples = 1, pass_w, pass_h;
static bool pass_noatt;
static int debug_pass_no;

// Depth the pass only reads (from Swap2-Native's DM_VK_DEPTH_NONE, after Erick's Ocarina fork): a pass that loads its
// depth and opens for a draw with depth writes off (a colour pass over a finished depth pre-pass, decals, transparents)
// stored the unchanged depth back at its end anyway - on a tiler (Mali) the whole attachment from tile memory to RAM.
// Such a pass ends its depth with storeOp NONE: the contents stay as they were. A later draw of the pass that writes
// depth, or a depth clear in it, ends it first (the next one begins with STORE). Depth-only formats only (no stencil),
// dynamic rendering on Vulkan 1.3. LARECOMP_DEPTH_NONE=1 / 0: on / off; by default on Mali (vendor 0x13B5) only - no
// gain was measured on an Adreno 830. draw_ / clear say what opens the pass (pass_open_dw: 1 a draw writing depth,
// 0 one that doesn't, -1 anything else).
static void rec_clear(int index), rec_pass(uint32_t ncleared), rec_dump(void), rec_copy(const NvnTexture *src, const NvnTexture *dst);  // (LARECOMP_REC: below debug_draw)
// The screen kept through its clear (#76, TOTK 1.4.3): the game draws its 3D scene onto the screen target with one opaque,
// full-screen draw a frame, after clearing it. Some frames that open a menu skip that draw (the world paused already)
// and still copy the screen for the menu's blurred background, which then came out black - with a player's touch,
// 1 to 6 openings in 11 (on the Switch never seen). The screen target is the one such a draw went to in the last two
// frames; its clear is skipped there (the draw covers all of it in a normal frame anyway), so a frame without the
// draw keeps the last world for the menu's copy. LARECOMP_KEEP_SCREEN=0: cleared, as before.
static NvnTexture *keep_screen_rt;
static uint64_t keep_screen_frame;
static uint64_t stat_keep_screen;
static bool keep_screen_on(void) {
    static int on = -1;
    if (on < 0) on = (!getenv("LARECOMP_KEEP_SCREEN") || atoi(getenv("LARECOMP_KEEP_SCREEN")) != 0);
    return on && g_game_version == GAME_V_143;
}
static bool keep_screen_active(const NvnTexture *t) {  // (t is the screen target, its scene draw recent)
    extern uint64_t renderer_present_count(void);
    return keep_screen_on() && t && t == keep_screen_rt && renderer_present_count() <= keep_screen_frame + 2;
}
static bool keep_screen_skip(const NvnTexture *t) {  // (a color clear of t, whole: skipped?)
    if (!keep_screen_active(t)) return false;
    if (stat_keep_screen++ == 0)
        LOG("[vk] screen target %ux%u at %llx: kept through its clears (#76)\n", t->width, t->height, (unsigned long long)t->addr);
    return true;
}
static int pass_open_dw = -1;
static bool pass_dnone;
// (depth targets a pass that wasn't storing them had to end for a depth write: stored from the start for the rest of
// that frame and the next - in TOTK ~1 in 3 such passes did, and on a tiler each split is a store and load of them all)
static struct { const NvnTexture *t; uint64_t frame; } dnone_split[32];
static bool dnone_recent_split(const NvnTexture *t) {
    uint64_t f = renderer_present_count();
    for (int i = 0; i < 32; i++)
        if (dnone_split[i].t == t && dnone_split[i].frame + 1 >= f) return true;
    return false;
}
static void dnone_note_split(const NvnTexture *t) {
    static unsigned next;
    dnone_split[next++ & 31] = (typeof(dnone_split[0])){t, renderer_present_count()};
}
static uint64_t stat_dnone, stat_dnone_split;
static bool depth_none_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("LARECOMP_DEPTH_NONE");
        // (classic render passes too: STORE_OP_NONE is core in 1.3 for a VkAttachmentDescription, and rpcompat.c keys
        // render passes on store ops)
        on = (e ? atoi(e) != 0 : g_vk.props.vendorID == 0x13B5) && g_vk.api >= VK_API_VERSION_1_3;
        LOG("[vk] depth the pass only reads, not stored: %s\n", on ? "on" : "off");
    }
    return on;
}

// Attachment-less render pass sizing (ported from valentderah/totk-pc-recomp commit 7ceda94):
// TotK draws a fragment shader that only writes a storage buffer into an offset 1x1 viewport; sizing the pass by
// the viewport's far corner (x + w, y + h) keeps the offset viewport inside the render area and scissor so cave
// rocks retain their interior ambient light.
static void noatt_dims(uint32_t *w, uint32_t *h) {
    int vw = (int)ceilf(st.viewport[0][0] + st.viewport[0][2]);
    int vh = (int)ceilf(st.viewport[0][1] + st.viewport[0][3]);
    int sw = st.scissor[0][0] + st.scissor[0][2];
    int sh = st.scissor[0][1] + st.scissor[0][3];
    int pw = vw > 0 ? vw : sw > 0 ? sw : 16;
    int ph = vh > 0 ? vh : sh > 0 ? sh : 16;
    *w = pw < 16 ? 16u : pw > 16384 ? 16384u : (uint32_t)pw;
    *h = ph < 16 ? 16u : ph > 16384 ? 16384u : (uint32_t)ph;
}

// Redundant-state filter: what draw() last set in the current command buffer, so unchanged pipeline binds, dynamic
// state and vertex / index buffer binds are not recorded again (a draw used to issue ~20 vkCmd* calls; most repeat the
// previous draw's). Forgotten (ss_forget) whenever something else may have recorded state: a new command buffer, a new
// render pass (present, ImGui, post-processing and copies all run between game passes) and the clear pipeline.
// Descriptor sets are not filtered: every draw writes new ones (sharing identical sets within a submission was tried:
// a third matched, but comparing them cost more than allocating and writing them on NVIDIA).
// LARECOMP_VK_STATE_FILTER=0: every draw sets everything, as before.
enum { SS_PIPE = 1 << 0, SS_DT = 1 << 1, SS_DW = 1 << 2, SS_DOP = 1 << 3, SS_STEN = 1 << 4, SS_SFACE0 = 1 << 5, SS_SFACE1 = 1 << 6,
       SS_BC = 1 << 7, SS_CULL = 1 << 8, SS_FF = 1 << 9, SS_TOPO = 1 << 10, SS_PRE = 1 << 11, SS_DBE = 1 << 12, SS_DB = 1 << 13,
       SS_VP = 1 << 14, SS_SC = 1 << 15, SS_IB = 1 << 16, SS_SETS = 1 << 17, SS_VI = 1 << 18 };
static struct {
    uint32_t known;  // SS_* bits: the value below is what the command buffer has
    uint32_t vb_known;  // per vertex binding
    VkPipeline pipe;
    VkBool32 dt, dw, sten, pre, dbe;
    VkCompareOp dop;
    uint32_t sface[2][7];  // fail, pass, depth fail, compare, compare mask, write mask, reference
    float bc[4], db[3];
    VkCullModeFlags cull;
    VkFrontFace ff;
    VkPrimitiveTopology topo;
    VkViewport vp;
    VkRect2D sc;
    VkBuffer ib; VkDeviceSize io; VkIndexType it;
    VkBuffer vb[17]; VkDeviceSize vo[17];
    VkPipelineLayout layout; VkDescriptorSet sets[2];  // (SS_SETS: the graphics sets bound and their layout,
    uint32_t ndyn, dyn[64];                             // and their dynamic uniform buffer offsets)
    uint64_t vi_gen;    // (SS_VI: the vertex input set - its generation and the program's attribute mask)
    uint32_t vi_mask;
    uint64_t revz_pc_gen;
    VkPipelineLayout revz_pc_layout;
} ss;
#define SS_REVZ_PC (1u << 20)
static int ss_on = -1;
static void ss_forget(void) { ss.known = 0; ss.vb_known = 0; }
static bool ss_enabled(void) {
    if (ss_on < 0) { const char *e = getenv("LARECOMP_VK_STATE_FILTER"); ss_on = !e || atoi(e) != 0; }
    return ss_on;
}
// true: the state must be recorded (and is remembered as known)
static inline bool ss_need(uint32_t bit, bool same) {
    if (ss_on && (ss.known & bit) && same) return false;
    ss.known |= bit;
    return true;
}

// ---- write-backs: GPU results the game's CPU reads from the texture's own memory
// On the Switch a render target's texels land in its memory, and BOTW reads some back on the CPU: the depth bounds
// it reduces on the GPU down to 3x3 (RGBA16F, view-space depth per screen region, read by f_10120fdc4 - shadow
// cascade fitting, most likely). We render into Vulkan images only, so the CPU read stale memory. Tiny color
// targets (one level, unscaled, up to WB_MAX bytes) are copied out at the end of their pass and swizzled into guest
// memory once the GPU is done (cq_resolve_done / each present). LARECOMP_NO_WRITEBACK=1: off;
// LARECOMP_LOG_WRITEBACK=1 (or =<width>): the targets.
static uint64_t wb_max(void) {  // (LARECOMP_WRITEBACK_MAX=<bytes>: a larger limit, for finding other read-backs)
    static uint64_t m;
    if (!m) { const char *e = getenv("LARECOMP_WRITEBACK_MAX"); m = e ? strtoull(e, NULL, 0) : 4096; }
    return m;
}
#define WB_MAX wb_max()
// Linear render targets (NVN flag 0x40, rows nvn_linear_rt_pitch apart; or 0x10, at the texture's stride) are
// written back whatever their size up to a slot: BOTW's terrain height tiles (8 levels of 256x256 R16) are drawn on
// the GPU and read by the CPU's height queries (f_100f841cc) - the feet's placement on the terrain (f_100d1a080) put
// Link and the NPCs into the ground without them. LARECOMP_WB_LINEAR=0: off. Up to 1 MB: in BOTW a 512x512 RGBA8
// linear target (1 MB) the CPU reads to place the ground's fallen leaves was left out at 512 KB - it read zeros, and
// leaf patches came and went around Link (BOTWRecompAndroid e38e692, #168).
#define WB_LINEAR_MAX (1024u * 1024)
#define WB_SLOT (WB_MAX > WB_LINEAR_MAX ? WB_MAX : WB_LINEAR_MAX)
// Two pools of slots: WB_SMALL of WB_MAX bytes for the small targets, WB_BIG of WB_SLOT for the linear ones (the terrain
// heights). A 1.9.0 frame queues ~30 write-backs (1x1 to 24x24: exposure, depth bounds, the feet's 1x1 targets) and 32
// slots of 512 KB each - all of them sized for a terrain tile - were full every frame once its previous one was still
// on the GPU: the CPU waited for the GPU ~12 times a second, and the game stuttered (2026-10-27, 8,700 waits in 20
// minutes). Now four frames of small ones fit, in about as much memory as before.
#define WB_SMALL 128
#define WB_BIG 32
#define WB_SLOTS (WB_SMALL + WB_BIG)
typedef struct { uint64_t seq, addr, pitch, off, order; uint32_t wb, hb, bpb, bh, fmt, size; bool busy; } WbEntry;  // (pitch: linear rows, 0: block-linear; off, size: its slot in wb_buf; order: when queued)
static WbEntry wb_ent[WB_SLOTS];
static int wb_next_small, wb_next_big;
static uint64_t wb_order;
static VkBuffer wb_buf;
static VmaAllocation wb_mem;
static uint8_t *wb_ptr;
static pthread_mutex_t wb_lock = PTHREAD_MUTEX_INITIALIZER;
static NvnTexture *wb_pass[8];
static uint32_t wb_pass_lv[8];  // (the level each pass target draws: wb_level_eligible)
static int wb_npass;
static uint64_t stat_wb, stat_wb_dropped;
// The submission of the latest write-back queued: the sync lag's wait covers it (objects.c nvnSyncWait) - the CPU reads
// these right after that wait (the terrain heights the feet stand on, the water's colour), so they must have landed
static _Atomic uint64_t g_wb_seq;
uint64_t vk_last_writeback_seq(void) { return atomic_load(&g_wb_seq); }
static _Atomic uint64_t g_wb_small_seq;
uint64_t vk_last_small_writeback_seq(void) { return atomic_load(&g_wb_small_seq); }

static bool wb_on(void) {
    static int on = -1;
    if (on < 0) on = getenv("LARECOMP_NO_WRITEBACK") == NULL;
    return on;
}

static bool wb_cpu_small_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("LARECOMP_WB_CPU_SMALL");
        on = !e || atoi(e) != 0;
    }
    return on;
}

static bool wb_eligible(NvnTexture *t, TexBackend *b, uint32_t lv) {
    if (!wb_on() || !t || !b || lv || t->depth > 1 || t->levels > 1 || t->layout.layers > 1 || b->samples > 1) return false;
    if (!(b->aspect & VK_IMAGE_ASPECT_COLOR_BIT) || b->width != t->width || b->height != t->height) return false;
    const FormatInfo *fi = t->layout.fmt;
    if (!fi || !fi->bpb || fi->bw != 1 || fi->bh != 1 || fi->bpb == 3) return false;
    static int only = -2;  // LARECOMP_WRITEBACK_FMT=<hex>: only targets of that format (bisecting)
    if (only == -2) only = getenv("LARECOMP_WRITEBACK_FMT") ? (int)strtol(getenv("LARECOMP_WRITEBACK_FMT"), NULL, 16) : -1;
    if (only >= 0 && t->format != (uint32_t)only && tegra_total_size(&t->layout) > 4096) return false;
    static int lin = -1;  // (linear targets too, up to a slot; LARECOMP_WB_LINEAR=0: not)
    if (lin < 0) lin = !getenv("LARECOMP_WB_LINEAR") || atoi(getenv("LARECOMP_WB_LINEAR"));
    return t->addr >= HEAP_BASE && wb_size_allowed(tegra_total_size(&t->layout), wb_cpu_small_on() && t->pool ? t->pool->flags : 0,
                                                  lin && (t->flags & 0x50), WB_MAX, WB_SLOT);
}

// Mipmapped targets in CPU-visible pools, every level drawn (each up to a slot): TOTK draws its terrain tiles' normal
// maps (260x260 RG8, 9 levels, MINIMAL_LAYOUT, in a CPU_CACHED | GPU_CACHED pool) on the GPU, then its resource
// defragmentation moves each tile with memcpy and makes the texture again at the new address - uploaded from memory
// that never got the drawn texels, the normals were zero: the grass has no length on a zero normal and the ground lost
// its lighting (Swap2-Native's docs/reference/nvn-objects.md, "Render passes into textures uploaded from their
// storage", MIT; the code is ours). LARECOMP_WB_LEVELS=0: off.
static bool wb_level_eligible(NvnTexture *t, TexBackend *b, uint32_t lv) {
    static int on = -1;
    if (on < 0) on = !getenv("LARECOMP_WB_LEVELS") || atoi(getenv("LARECOMP_WB_LEVELS"));
    if (!on || !wb_on() || !t || !b || !t->pool || !(t->pool->flags & 0x6u) || lv >= t->levels) return false;
    if (t->depth > 1 || t->layout.layers > 1 || b->samples > 1 || (t->flags & 0x50) || t->addr < HEAP_BASE) return false;
    if (!(b->aspect & VK_IMAGE_ASPECT_COLOR_BIT) || b->width != t->width || b->height != t->height) return false;
    const FormatInfo *fi = t->layout.fmt;
    if (!fi || !fi->bpb || fi->bw != 1 || fi->bh != 1 || fi->bpb == 3) return false;
    LevelLayout l = tegra_level(&t->layout, lv);
    return (uint64_t)l.wb * l.hb * fi->bpb <= WB_SLOT;
}

static void wb_queue(NvnTexture *t, uint32_t lv) {
    TexBackend *b = t->backend;
    pthread_mutex_lock(&wb_lock);
    if (!wb_buf) {
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                 .size = (VkDeviceSize)WB_MAX * WB_SMALL + (VkDeviceSize)WB_SLOT * WB_BIG,
                                 .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                      .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
        VmaAllocationInfo info;
        VK_CHECK(vmaCreateBuffer(g_vk.vma, &bi, &ai, &wb_buf, &wb_mem, &info));
        wb_ptr = info.pMappedData;
    }
    // (the slot by the copy's size: a small one when it fits WB_MAX, a big one else)
    const FormatInfo *qfi = t->layout.fmt;
    LevelLayout ql = tegra_level(&t->layout, lv);  // (wb_apply reads the level's padded blocks: the larger of the two)
    uint32_t lvw = t->width >> lv ? t->width >> lv : 1, lvh = t->height >> lv ? t->height >> lv : 1;
    uint64_t qbpb = qfi ? qfi->bpb : 16, need = (uint64_t)lvw * lvh * qbpb, padded = (uint64_t)ql.wb * ql.hb * qbpb;
    bool small = (need > padded ? need : padded) <= WB_MAX;
    int *next = small ? &wb_next_small : &wb_next_big;
    int base = small ? 0 : WB_SMALL, count = small ? WB_SMALL : WB_BIG;
    WbEntry *e = &wb_ent[base + *next];
    if (e->busy) {
        // Every slot still waits for the GPU. Dropped, the target's texels never reached memory: a tower's cutscene
        // draws the region's terrain height tiles (8 levels of 256x256 a tile) in a burst, the heights stayed stale and
        // the terrain sampled from that memory stood up in "curtains" until the area loaded again (2026-10-26). Now the
        // GPU is waited for up to the slot's submission and the slot's write-back lands first. LARECOMP_WB_DROP=1: dropped,
        // as before.
        static int drop = -1;
        if (drop < 0) drop = getenv("LARECOMP_WB_DROP") != NULL;
        stat_wb_dropped++;
        static int nlog;
        if (nlog++ < 40 || !(stat_wb_dropped & 255))
            LOG("[vk] write-back slots full (%llu so far): %s the GPU (submission %llu)\n", (unsigned long long)stat_wb_dropped,
                drop ? "dropped, not waiting for" : "waiting for", (unsigned long long)e->seq);
        if (drop) { pthread_mutex_unlock(&wb_lock); return; }
        uint64_t seq = e->seq;
        pthread_mutex_unlock(&wb_lock);
        if (seq >= vk_pending_seq()) renderer_submit();  // (its copy is in the work being recorded: send it)
        wait_why = "write-back slots full";
        vk_wait_seq(seq);  // (lands the finished write-backs: cq_resolve_done -> wb_apply)
        wb_apply(seq);
        pthread_mutex_lock(&wb_lock);
        e = &wb_ent[base + *next];
        if (e->busy) { pthread_mutex_unlock(&wb_lock); return; }  // (should not happen: still busy after the wait)
    }
    int slot = *next;
    *next = (*next + 1) % count;
    uint64_t off = small ? (uint64_t)slot * WB_MAX : (uint64_t)WB_MAX * WB_SMALL + (uint64_t)slot * WB_SLOT;
    const FormatInfo *fi = t->layout.fmt;
    LevelLayout l = tegra_level(&t->layout, lv);
    extern uint64_t nvn_linear_rt_pitch(uint64_t row_bytes);
    *e = (WbEntry){.seq = submit_seq + 1, .addr = t->addr + l.offset, .wb = l.wb, .hb = l.hb, .bpb = fi->bpb,
                   .pitch = (t->flags & 0x10) ? t->stride : (t->flags & 0x40) ? nvn_linear_rt_pitch((uint64_t)l.wb * fi->bpb) : 0,
                   .bh = l.block_height_log2, .fmt = t->format, .off = off, .size = small ? WB_MAX : WB_SLOT,
                   .order = ++wb_order, .busy = true};
    model_device_write(e->addr, e->pitch ? (l.hb - 1u) * e->pitch + (uint64_t)l.wb * fi->bpb : l.storage_size);
    atomic_store(&g_wb_seq, e->seq);
    if (wb_cpu_small_on() && t->pool && (t->pool->flags & 0x6u) && tegra_total_size(&t->layout) <= WB_CPU_SMALL_MAX)
        atomic_store(&g_wb_small_seq, e->seq);
    pthread_mutex_unlock(&wb_lock);
    {   // LARECOMP_LOG_WB_FRAME=<n>: every write-back of every n-th frame - size, format, flags, submission (the frame's
        // submissions: nvnSyncWait's [synclag-frame] line), to tell which ones the CPU needs before the next frame
        static int every = -1;
        if (every < 0) every = getenv("LARECOMP_LOG_WB_FRAME") ? atoi(getenv("LARECOMP_LOG_WB_FRAME")) : 0;
        if (every > 0 && renderer_present_count() % (uint64_t)every == 0)
            LOG("[wb-frame] %llu: %ux%u f%#x flags %#x at %llx, submission %llu\n", (unsigned long long)renderer_present_count(),
                t->width, t->height, t->format, t->flags, (unsigned long long)t->addr, (unsigned long long)e->seq);
    }
    VkCommandBuffer cb = vk_cmd_rp();  // (packets for the replay thread while rp_on, replay.h)
    rpFullBarrier(cb);
    VkBufferImageCopy c = {.bufferOffset = (VkDeviceSize)off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, lv, 0, 1},
                           .imageExtent = {lvw, lvh, 1}};
    rpCmdCopyImageToBuffer(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, wb_buf, &c);
    rpMemBarrier(cb, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_HOST_BIT,
                 VK_ACCESS_2_HOST_READ_BIT);
    stat_wb++;
    static int nlog;  // LARECOMP_LOG_WRITEBACK=1: the targets written back
    static int lw = -2;  // (=<w> > 1: only targets that wide)
    if (lw == -2) lw = getenv("LARECOMP_LOG_WRITEBACK") ? atoi(getenv("LARECOMP_LOG_WRITEBACK")) : -1;
    static uint64_t seen[256];  // (each target once: address and size)
    uint64_t key = t->addr ^ ((uint64_t)t->width << 48) ^ ((uint64_t)t->height << 36) ^ ((uint64_t)t->format << 58);
    bool fresh = true;
    for (int i = 0; i < nlog && i < 256; i++) if (seen[i] == key) { fresh = false; break; }
    if (lw >= 0 && fresh && (lw <= 1 || (int)t->width == lw) && nlog < 256 && (seen[nlog++] = key, 1))
        LOG("[vk] write-back %ux%u f%#x at %llx (submission %llu)\n", t->width, t->height, t->format,
            (unsigned long long)t->addr, (unsigned long long)e->seq);
}

// (objects.c nvnMemoryPoolFinalize) a memory pool the game gave back: the write-backs still queued into its storage
// don't land. wb_apply copied them to the address kept at wb_queue whenever their submission finished, and with the sync
// lag (or a slow GPU: Mali) that can be after the game has reused the memory for something else - a few KB of texels
// over its objects. From TotK Native (AurelioB/totk-android dcb0bb5d, MIT: a released pool's pending write-back refused at
// landing). Not covered: a write-back queued after the finalize by the render thread (a frame ahead) for commands recorded
// before it. LARECOMP_WB_KEEP_FREED=1: they land, as before.
void vk_wb_forget(uint64_t lo, uint64_t hi) {
    static int keep = -1;
    if (keep < 0) keep = getenv("LARECOMP_WB_KEEP_FREED") != NULL;
    if (keep || !wb_ptr || hi <= lo) return;
    static uint64_t forgot;
    int n = 0;
    pthread_mutex_lock(&wb_lock);
    for (int i = 0; i < WB_SLOTS; i++) {
        WbEntry *e = &wb_ent[i];
        uint64_t end = e->addr + (e->pitch ? e->pitch * e->hb : (uint64_t)e->wb * e->hb * e->bpb);
        if (e->busy && e->addr < hi && end > lo) e->busy = false, n++;
    }
    pthread_mutex_unlock(&wb_lock);
    if (!n) return;
    uint64_t k = __atomic_add_fetch(&forgot, (uint64_t)n, __ATOMIC_RELAXED);
    static int nlog;
    if (nlog++ < 20 || !(nlog & 255))
        LOG("[vk] write-backs into a finalized memory pool %#llx-%#llx: %d not landed (%llu so far)\n", (unsigned long long)lo,
            (unsigned long long)hi, n, (unsigned long long)k);
}

static void wb_apply(uint64_t done) {
    if (!wb_ptr) return;
    pthread_mutex_lock(&wb_lock);
    // In the order they were queued, not the slots': once the 128 small slots wrapped, a target written back twice
    // (a frame's and the next one's, both landed) took the older texels last - the water turned white and Link's feet
    // sank, with the sync lag off too (2026-10-27, 0.2.1 / issue #43: the 32-slot ring was full every frame, and its
    // wait kept them in order)
    int ready[WB_SLOTS], nready = 0;
    for (int i = 0; i < WB_SLOTS; i++) {
        if (!wb_ent[i].busy || wb_ent[i].seq > done) continue;
        int k = nready++;
        for (; k > 0 && wb_ent[ready[k - 1]].order > wb_ent[i].order; k--) ready[k] = ready[k - 1];
        ready[k] = i;
    }
    for (int r = 0; r < nready; r++) {
        WbEntry *e = &wb_ent[ready[r]];
        vmaInvalidateAllocation(g_vk.vma, wb_mem, (VkDeviceSize)e->off, e->size);
        if (e->pitch)
            for (uint32_t y = 0; y < e->hb; y++)
                memcpy((uint8_t *)(uintptr_t)(e->addr + y * e->pitch), wb_ptr + (size_t)e->off + (size_t)y * e->wb * e->bpb, (size_t)e->wb * e->bpb);
        else tegra_swizzle(wb_ptr + (size_t)e->off, (uint8_t *)(uintptr_t)e->addr, e->wb, e->hb, 1, e->bpb, e->bh, 0);
        {   // LARECOMP_LOG_WB_NAN=1: the auto exposure's small targets - inf / NaN in them, and a black frame (the
            // 2x2 luminance of the previous image near 0) with the 12x1 parameters and the 1x1 average at that point
            static int on = -1;
            if (on < 0) on = getenv("LARECOMP_LOG_WB_NAN") != NULL;
            static float p12[12][3], p1[3];
            const uint8_t *px = wb_ptr + (size_t)e->off;
            if (on && e->fmt == 0x3f && e->hb == 1 && (e->wb == 12 || e->wb == 1)) {  // R11G11B10F
                for (uint32_t k = 0; k < e->wb; k++) {
                    uint32_t v = ((const uint32_t *)px)[k];
                    uint32_t m[3] = {v & 63, (v >> 11) & 63, (v >> 22) & 31}, x[3] = {(v >> 6) & 31, (v >> 17) & 31, (v >> 27) & 31};
                    for (int ch = 0; ch < 3; ch++) {
                        float mb = ch == 2 ? 32.0f : 64.0f;
                        float f = x[ch] == 31 ? (m[ch] ? NAN : INFINITY) : x[ch] == 0 ? m[ch] / mb * 6.1035156e-05f
                                                                                   : ldexpf(1.0f + m[ch] / mb, (int)x[ch] - 15);
                        if (e->wb == 12) p12[k][ch] = f; else p1[ch] = f;
                        if (!isfinite(f)) {
                            static uint64_t last;
                            if (renderer_present_count() != last) {
                                last = renderer_present_count();
                                LOG("[wb] %ux1 texel %u ch %d not finite, frame %llu\n", e->wb, k, ch, (unsigned long long)last);
                            }
                        }
                    }
                }
            }
            if (on && e->fmt == 0x5 && e->wb == 2 && e->hb == 2) {  // R16F: the previous image's luminance
                const _Float16 *h = (const _Float16 *)px;
                float avg = ((float)h[0] + (float)h[1] + (float)h[2] + (float)h[3]) / 4;
                static uint64_t last;
                uint64_t fr = renderer_present_count();
                if (fr > 1500 && (avg < 0.02f || !isfinite(avg)) && fr - last > 30) {
                    last = fr;
                    LOG("[wb] dark frame %llu: lum2x2 %g %g %g %g | 1x1 %g %g %g\n", (unsigned long long)fr, (double)h[0], (double)h[1],
                        (double)h[2], (double)h[3], p1[0], p1[1], p1[2]);
                    for (int k = 0; k < 12; k++) LOG("[wb]   p12[%d] %g %g %g\n", k, p12[k][0], p12[k][1], p12[k][2]);
                }
            }
        }
        e->busy = false;
    }
    pthread_mutex_unlock(&wb_lock);
}

TexBackend *g_dump_sampled;  // (LARECOMP_DUMP_SAMPLED: the texture to dump after the pass)
NvnTexture *g_pass_t0;  // (the open pass's first color target and its layer: LARECOMP_DUMP_AFTER_LAYER)
int g_pass_layer;
static void dump_layers_raw(TexBackend *b) {  // every layer, level 0, as stored (R8 / R16 / RGBA8 / RGBA16F...)
    uint32_t bpp = b->format == VK_FORMAT_R16_UNORM || b->format == VK_FORMAT_R16_SFLOAT ? 2 : b->format == VK_FORMAT_R8_UNORM ? 1
                 : b->format == VK_FORMAT_R16G16B16A16_SFLOAT ? 8 : 4;
    uint32_t nl = b->layers ? b->layers : 1;
    uint32_t lvl = getenv("LARECOMP_DUMP_SAMPLED_LEVEL") ? (uint32_t)atoi(getenv("LARECOMP_DUMP_SAMPLED_LEVEL")) : 0;
    if (lvl >= b->levels) lvl = 0;
    uint32_t w = b->width >> lvl ? b->width >> lvl : 1, h = b->height >> lvl ? b->height >> lvl : 1;
    uint64_t one = (uint64_t)w * h * bpp;
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkSpan out = vk_readback(one * nl);
    for (uint32_t l = 0; l < nl; l++) {
        VkBufferImageCopy c = {.bufferOffset = out.off + one * l, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, lvl, l, 1},
                               .imageExtent = {w, h, 1}};
        vkCmdCopyImageToBuffer(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &c);
    }
    renderer_flush();
    vk_readback_ready(one * nl);
    const char *dir = getenv("LARECOMP_DEBUG_DIR") ? getenv("LARECOMP_DEBUG_DIR") : "build";  // (as the pass dumps: run-as reads there)
    for (uint32_t l = 0; l < nl; l++) {
        char p[1100];
        snprintf(p, sizeof p, "%s/sampled_%ux%u_L%u.raw", dir, b->width, b->height, l);
        FILE *f = fopen(p, "wb");
        if (f) { fwrite((const uint8_t *)out.ptr + one * l, 1, one, f); fclose(f); }
    }
    LOG("[vk] dumped %u layers of %ux%u vkformat %d (%u bytes a texel)\n", nl, b->width, b->height, (int)b->format, bpp);
}
// (diagnosis) LARECOMP_WATCH_TEXADDR's texture, every layer of every level, as stored: build/watch_L<layer>_lv<level>.raw,
// when the file dump_watch appears next to the data folder (adb can write there: touch files/dump_watch) - its contents
// at the moment something looks wrong on screen (the terrain height atlas after a tower's cutscene). Checked every 30
// frames; the file's change time, so each touch dumps once.
void vk_dump_watch_frame(void) {
    extern uint64_t nvn_watch_texaddr(void);
    extern NvnTexture *vk_texture_at(uint64_t addr);
    static uint64_t n;
    static time_t last;
    uint64_t wa = nvn_watch_texaddr();
    if (!wa || ++n % 30) return;
    struct stat sb;
    if (stat("../dump_watch", &sb) || sb.st_mtime == last) return;
    last = sb.st_mtime;
    NvnTexture *t = vk_texture_at(wa);
    TexBackend *b = t ? t->backend : NULL;
    if (!b || !b->image) { LOG("[vk] dump_watch: no texture at %llx\n", (unsigned long long)wa); return; }
    uint32_t bpp = b->format == VK_FORMAT_R16_UNORM || b->format == VK_FORMAT_R16_SFLOAT ? 2 : b->format == VK_FORMAT_R8_UNORM ? 1
                 : b->format == VK_FORMAT_R16G16B16A16_SFLOAT ? 8 : 4;
    uint32_t nl = b->layers ? b->layers : 1;
    for (uint32_t lv = 0; lv < b->levels; lv++) {
        uint32_t w = b->width >> lv ? b->width >> lv : 1, h = b->height >> lv ? b->height >> lv : 1;
        uint64_t one = (uint64_t)w * h * bpp;
        VkCommandBuffer cb = vk_cmd();
        vk_end_pass();
        vk_full_barrier(cb);
        VkSpan out = vk_readback(one * nl);
        for (uint32_t l = 0; l < nl; l++) {
            VkBufferImageCopy c = {.bufferOffset = out.off + one * l, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, lv, l, 1},
                                   .imageExtent = {w, h, 1}};
            vkCmdCopyImageToBuffer(vk_cmd(), b->image, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &c);
        }
        renderer_flush();
        vk_readback_ready(one * nl);
        for (uint32_t l = 0; l < nl; l++) {
            char p[128];
            snprintf(p, sizeof p, "build/watch_L%u_lv%u.raw", l, lv);
            FILE *f = fopen(p, "wb");
            if (f) { fwrite((const uint8_t *)out.ptr + one * l, 1, one, f); fclose(f); }
        }
    }
    LOG("[vk] dump_watch frame %llu: %ux%u, %u layers, %u levels, vkformat %d (%u bytes a texel)\n",
        (unsigned long long)renderer_present_count(), b->width, b->height, nl, b->levels, (int)b->format, bpp);
}
static void vk_end_pass_at(int line);
static void save_texture_raw(TexBackend *b, const char *path, uint32_t layer);
static TexBackend *pass_dump_b;  // (debug frame) the color target the open pass draws into
static uint32_t pass_dump_layer = ~0u;  // (a depth-only pass: its depth target's layer, dumped as red)
void vk_end_pass(void) { vk_end_pass_at(0); }
#define vk_end_pass() vk_end_pass_at(__LINE__)
static int nfg_composite;  // S2NFG: 1 the draw being recorded is the scene's composite, 2 it is in the open pass
static TexBackend *nfg_final;  // (2) the image it draws into
static void vk_end_pass_at(int line) {
    if (!in_pass) return;
    if (prof && line < 4096) prof_end_line[line]++;
    if (g_vk.dyn_render && rp_on) rpCmdEndRendering(vk_cmd_rp());  // (a packet for the replay thread, replay.h)
    else vk_end_rendering(vk_cmd());
    in_pass = false;
    det_note(pass_key, (uint8_t)(pass_written & 0xFF));  // (what it drew into or cleared: the next such pass, begin_pass)
    pass_key = 0;
    pass_detached = 0;
    if (nfg_composite == 2) nfg_composite = 0, vk_nfg_scene(nfg_final);
    {   extern TexBackend *g_dump_sampled;
        if (g_dump_sampled) { TexBackend *db = g_dump_sampled; g_dump_sampled = NULL; dump_layers_raw(db); }
    }
    {   // LARECOMP_DUMP_AFTER_LAYER=<n>: the watched texture's layers (level 0) right after the first pass into layer n
        extern NvnTexture *g_pass_t0; extern int g_pass_layer;
        extern uint64_t nvn_watch_texaddr(void);
        static int want = -2;
        if (want == -2) want = getenv("LARECOMP_DUMP_AFTER_LAYER") ? atoi(getenv("LARECOMP_DUMP_AFTER_LAYER")) : -1;
        uint64_t wa = want >= 0 ? nvn_watch_texaddr() : 0;
        if (wa && g_pass_t0 && g_pass_t0->addr == wa && g_pass_layer == want && g_pass_t0->backend) {
            LOG("[vk] after the first pass into layer %d (frame %llu):\n", want, (unsigned long long)renderer_present_count());
            want = -1;
            dump_layers_raw((TexBackend *)g_pass_t0->backend);
        }
    }
    for (int i = 0; i < wb_npass; i++) wb_queue(wb_pass[i], wb_pass_lv[i]);
    wb_npass = 0;
    {   // (diagnosis) LARECOMP_DEBUG_WAIT_PASSES=<first>-<last>: in debug frames, the GPU finishes the work so far
        // after each of those passes (numbered from 0 each frame) - what the pass dumps do, without the dumps
        static int wa = -2, wz;
        if (wa == -2) {
            wa = -1;
            const char *e = getenv("LARECOMP_DEBUG_WAIT_PASSES");
            if (e && sscanf(e, "%d-%d", &wa, &wz) != 2) wa = -1;
        }
        static uint64_t wframe = ~0ull;
        static int wno;
        if (g_debug_frame && wa >= 0) {
            if (wframe != renderer_present_count()) wframe = renderer_present_count(), wno = 0;
            if (wno >= wa && wno <= wz) renderer_flush();
            wno++;
        }
    }
    // (the pass's own first color target: by now st.rt may already name the next pass's)
    static int nodump = -1;  // LARECOMP_DEBUG_NO_PASSES=1: the draw log alone (each dump waits for the GPU: timing changes)
    if (nodump < 0) nodump = getenv("LARECOMP_DEBUG_NO_PASSES") != NULL;
    if (g_debug_frame && pass_dump_b && !nodump) {
        char path[256];
        static uint64_t debug_pass_frame = ~0ull;
        static int multi = -1;
        if (multi < 0) multi = getenv("LARECOMP_DEBUG_FRAMES") != NULL;
        if (multi && renderer_present_count() != debug_pass_frame) { debug_pass_frame = renderer_present_count(); debug_pass_no = 0; }
        // (LARECOMP_DEBUG_DIR=<folder>: there instead of build/ - Android: the app's internal files, which run-as reads;
        // its external folder is out of the shell's reach)
        const char *dir = getenv("LARECOMP_DEBUG_DIR") ? getenv("LARECOMP_DEBUG_DIR") : "build";
        extern int vk_debug_sweep_pass(void);
        int only = vk_debug_sweep_pass();  // (a draw sweep: only its pass)
        if (only != -2 && debug_pass_no != only) { debug_pass_no++; pass_dump_b = NULL; return; }
        if (multi) snprintf(path, sizeof path, "%s/pass_%llu_%03d.png", dir, (unsigned long long)debug_pass_frame, debug_pass_no++);
        else snprintf(path, sizeof path, "%s/pass_%03d.png", dir, debug_pass_no++);
        TexBackend *b = pass_dump_b;
        pass_dump_b = NULL;
        extern uint32_t vk_dump_depth_layer;
        vk_dump_depth_layer = pass_dump_layer;
        renderer_save_texture_tex(b, path);
        vk_dump_depth_layer = ~0u;
        static int raw = -1;
        if (raw < 0) raw = getenv("LARECOMP_DEBUG_RAW_PASSES") != NULL;
        if (raw && pass_dump_layer == ~0u) save_texture_raw(b, path, 0);
        else if (raw && b && (b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT)) save_texture_raw(b, path, pass_dump_layer);
    }
}

static uint32_t level_extent(uint32_t v, uint32_t lv) { v >>= lv; return v ? v : 1; }
#ifdef __ANDROID__
// A BC texture kept as blocks on a GPU without BC (BC1 / BC3 -> ASTC 4x4, BC4 / BC5 -> EAC, textures.c bc_keep_format):
// a compressed image, so never a blit destination or an attachment, and copied in whole 4x4 blocks
static bool tex_blocks(const TexBackend *b) {
    return b->bc_vf && b->format >= VK_FORMAT_EAC_R11_UNORM_BLOCK && b->format <= VK_FORMAT_ASTC_4x4_SRGB_BLOCK;
}
static int tex_blocks_kind(VkFormat f) {  // (EAC R11, EAC RG11, ASTC 4x4: copies only within one)
    return f <= VK_FORMAT_EAC_R11_SNORM_BLOCK ? 1 : f <= VK_FORMAT_EAC_R11G11_SNORM_BLOCK ? 2 : 3;
}
// One axis of a block copy: both offsets on a block edge, the extent whole blocks (rounded up inside both images) or
// reaching both images' edges
static bool tex_blocks_axis(int s0, int d0, int *e, int sl, int dl) {
    if ((s0 | d0) & 3) return false;
    int r = (*e + 3) & ~3;
    if (s0 + r <= sl && d0 + r <= dl) { *e = r; return true; }
    return s0 + *e == sl && d0 + *e == dl;
}
// A copy into a texture kept as blocks: from another of the same kind, unscaled, in whole blocks; anything else is
// left out (a blit would write into a compressed image)
static void tex_blocks_copy(VkCommandBuffer cb, const TexBackend *s, const TexBackend *d, uint32_t slv, uint32_t sly,
                            uint32_t dlv, uint32_t dly, int sx0, int sy0, int dx0, int dy0, int sw, int sh, int dw, int dh) {
    int ew = sw, eh = sh;
    if (tex_blocks(s) && sw == dw && sh == dh && tex_blocks_kind(s->format) == tex_blocks_kind(d->format) &&
        tex_blocks_axis(sx0, dx0, &ew, (int)level_extent(s->width, slv), (int)level_extent(d->width, dlv)) &&
        tex_blocks_axis(sy0, dy0, &eh, (int)level_extent(s->height, slv), (int)level_extent(d->height, dlv))) {
        VkImageCopy c = {.srcSubresource = {s->aspect, slv, sly, 1}, .srcOffset = {sx0, sy0, 0},
                         .dstSubresource = {d->aspect, dlv, dly, 1}, .dstOffset = {dx0, dy0, 0},
                         .extent = {(uint32_t)ew, (uint32_t)eh, 1}};
        vkCmdCopyImage(cb, s->image, VK_IMAGE_LAYOUT_GENERAL, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
        return;
    }
    static int nlog;
    if (nlog++ < 8)
        LOG("[copytex] copy into a BC texture kept as blocks left out: vk %d (%d,%d %dx%d) -> vk %d (%d,%d %dx%d)\n", s->format,
            sx0, sy0, sw, sh, d->format, dx0, dy0, dw, dh);
}
#endif
static int rt_kind(uint32_t f);

// The frame the 3D scene's G-buffer was last drawn in (a pass of 3+ scene-sized targets with depth): widescreen.c
// keeps the title screen and loading screens - no scene - at 16:9
static volatile uint64_t g_scene_frame;
uint64_t vk_scene_frame(void) { return g_scene_frame; }

static VkRect2D scissor_rect(void);
// No submissions in the middle of a frame (LARECOMP_VK_CHUNK_US, LARECOMP_VK_SPLIT_US) while a menu is up (inventory, map,
// pause: hle/framepace.c framepace_in_menu): each one has the vertex cache read the game's memory again (vc_flush), and
// by then the game was writing its next frame's text - the menus' letters were those of other words, a frame at a time
// (Galaxy Tab A9+, 2026-11-13: none in 640 frames without them; the map's flickering buttons, #304 too). In the world
// they keep the GPU busy while the frame is still being translated. LARECOMP_MENU_CHUNKS=1: kept in menus too.
static bool no_chunks_now(void) {
    static int keep = -1;
    if (keep < 0) keep = getenv("LARECOMP_MENU_CHUNKS") && atoi(getenv("LARECOMP_MENU_CHUNKS"));
    extern bool framepace_in_menu(void);
    return !keep && framepace_in_menu();
}
static NvnTexture *alias_peek(NvnTexture *t);
static bool pass_dirty_has_tex(const NvnTexture *t) {
    if (!t || !t->backend) return false;
    VkImage img = ((const TexBackend *)t->backend)->image;
    uint64_t addr = t->addr;
    for (int i = 0; i < pass_ndirty_tex; i++) {
        if ((img && pass_dirty_tex[i].img == img) || (addr && pass_dirty_tex[i].addr == addr)) return true;
    }
    return false;
}
static void pass_dirty_sub_info(const NvnTexture *t, const NvnTextureView *v, bool has_v, PassDirtySub *out) {
    out->img = ((const TexBackend *)t->backend)->image;
    out->addr = t->addr;
    out->layer = (uint16_t)((has_v && (v->setmask & 2)) ? v->min_layer : 0);
    out->level = (uint16_t)((has_v && (v->setmask & 1)) ? v->base_level : 0);
    bool ml = (has_v && (v->setmask & 2)) ? (v->num_layers != 1) : (t->layout.layers > 1);
    bool mv = (has_v && (v->setmask & 1)) ? (v->num_levels != 1) : (t->levels > 1);
    out->multi = (ml || mv) ? 1 : 0;
}
static bool pass_dirty_sub_conflicts(const PassDirtySub *s) {
    for (int i = 0; i < pass_ndirty_sub; i++) {
        const PassDirtySub *e = &pass_dirty_sub[i];
        if (e->img == s->img) {
            if (e->multi || s->multi || (e->layer == s->layer && e->level == s->level)) return true;
        } else if (s->addr && e->addr == s->addr) {
            return true;
        }
    }
    return false;
}
static bool pass_read_has(const NvnTexture *t) {
    VkImage img = ((const TexBackend *)t->backend)->image;
    for (int i = 0; i < pass_nread_tex; i++)
        if ((img && pass_read_tex[i].img == img) || (t->addr && pass_read_tex[i].addr == t->addr)) return true;
    return false;
}
static bool pass_dirty_overlaps_rt(uint8_t detached) {
    int count = 0;
    for (int i = 0; i < st.rt.ncolor && i < 8; i++)  // (write after read: a target an earlier draw sampled)
        if (!((detached >> i) & 1) && st.rt.color[i] && st.rt.color[i]->backend && pass_read_has(st.rt.color[i])) return true;
    if (st.rt.depth && st.rt.depth->backend && pass_read_has(st.rt.depth)) return true;
    for (int i = 0; i < st.rt.ncolor && i < 8; i++) {
        if ((detached >> i) & 1) continue;
        const NvnTexture *t = st.rt.color[i];
        if (!t) continue;
        if (!t->backend || !((const TexBackend *)t->backend)->image) return true;
        PassDirtySub s;
        pass_dirty_sub_info(t, &st.rt.cview[i], st.rt.has_cview[i] != 0, &s);
        if (pass_dirty_sub_conflicts(&s)) return true;
        count++;
    }
    if (st.rt.depth) {
        const NvnTexture *t = st.rt.depth;
        if (!t->backend || !((const TexBackend *)t->backend)->image) return true;
        PassDirtySub s;
        pass_dirty_sub_info(t, &st.rt.dview, st.rt.has_dview != 0, &s);
        if (pass_dirty_sub_conflicts(&s)) return true;
        count++;
    }
    return pass_ndirty_sub + count > PASS_DIRTY_MAX;
}
static void pass_dirty_push(const NvnTexture *t, const NvnTextureView *v, bool has_v) {
    if (!t || !t->backend || !((const TexBackend *)t->backend)->image) return;
    if (pass_ndirty_sub < PASS_DIRTY_MAX)
        pass_dirty_sub_info(t, v, has_v, &pass_dirty_sub[pass_ndirty_sub++]);
    if (!pass_dirty_has_tex(t) && pass_ndirty_tex < PASS_DIRTY_MAX)
        pass_dirty_tex[pass_ndirty_tex++] = (PassDirtyTex){((const TexBackend *)t->backend)->image, t->addr};
}
static void pass_dirty_record_current(const VkRenderingAttachmentInfo ca[8], bool has_d, bool has_s) {
    if (!pass_elide_on()) return;
    for (int i = 0; i < st.rt.ncolor && i < 8; i++) {
        if (ca[i].imageView != VK_NULL_HANDLE && st.rt.color[i])
            pass_dirty_push(st.rt.color[i], &st.rt.cview[i], st.rt.has_cview[i] != 0);
    }
    if ((has_d || has_s) && st.rt.depth)
        pass_dirty_push(st.rt.depth, &st.rt.dview, st.rt.has_dview != 0);
}
static void begin_pass(void) {
    if (in_pass && !st.rt_dirty) return;
    pipeline_dirty = true;
    uint64_t new_key = det_key();
    uint8_t present = 0;
    for (int i = 0; i < st.rt.ncolor && i < 8; i++) if (st.rt.color[i]) present |= (uint8_t)(1u << i);
    uint8_t new_detached = det_predict(new_key, present, st.rt.depth != NULL);
    det_clear_next = false;
    vk_end_pass();  // (notes what the pass that ends wrote under its own key)
    pass_key = new_key;
    pass_detached = new_detached;
    if (new_key) {
        stat_det_passes++;
        stat_det_slots += (uint64_t)__builtin_popcount(new_detached);
        static uint64_t next;
        uint64_t now = plat_now_ns();
        if (now >= next) {
            if (next) LOG("[vk] passes %llu, color targets left out %llu, wrong guesses %llu (10 s)\n",
                          (unsigned long long)stat_det_passes, (unsigned long long)stat_det_slots, (unsigned long long)stat_det_miss);
            next = now + 10000000000ull;
            stat_det_passes = stat_det_slots = stat_det_miss = 0;
        }
    }
    if (st.rt.depth && st.rt.ncolor >= 3 && st.rt.color[0] && vk_texture_scale_group(st.rt.color[0]) == RS_SCENE) {
        // (LARECOMP_LOG_SCENE=1: the game's dynamic resolution - the first such pass of each frame, its target's size,
        // when it differs from the last frame's; TOTK draws several of them a frame, at other sizes too)
        static uint32_t last_w, last_h;
        static int log_scene = -1;
        if (log_scene < 0) log_scene = getenv("LARECOMP_LOG_SCENE") ? atoi(getenv("LARECOMP_LOG_SCENE")) : 0;
        bool first = g_scene_frame != renderer_present_count();
        g_scene_frame = renderer_present_count();
        {   // (LARECOMP_LOG_SCENE=2: also the viewport the game draws its scene at, when it changes - its dynamic
            // resolution renders into part of its fixed targets)
            static float last_vw, last_vh;
            if (log_scene == 2 && first && (st.viewport[0][2] != last_vw || st.viewport[0][3] != last_vh)) {
                LOG("[scene] frame %llu: viewport %.0f x %.0f of %u x %u\n", (unsigned long long)g_scene_frame, st.viewport[0][2],
                    st.viewport[0][3], st.rt.color[0]->width, st.rt.color[0]->height);
                last_vw = st.viewport[0][2], last_vh = st.viewport[0][3];
            }
        }
        if (log_scene && first && (st.rt.color[0]->width != last_w || st.rt.color[0]->height != last_h)) {
            LOG("[scene] frame %llu: %u x %u (viewport %.0f x %.0f), was %u x %u\n", (unsigned long long)g_scene_frame,
                st.rt.color[0]->width, st.rt.color[0]->height, st.viewport[0][2], st.viewport[0][3], last_w, last_h);
            // (LARECOMP_DEBUG_SCENE_CHANGE=<n>[@<frame>]: the rest of the frame of each of the first n changes from that
            // frame on as a debug frame - its passes, as LARECOMP_DEBUG_FRAME's)
            static int dump_left = -1;
            static unsigned long long dump_from;
            if (dump_left < 0) {
                const char *e = getenv("LARECOMP_DEBUG_SCENE_CHANGE");
                dump_left = 0;
                if (e) sscanf(e, "%d@%llu", &dump_left, &dump_from);
            }
            if (last_w && dump_left > 0 && g_scene_frame >= dump_from) { dump_left--; g_debug_frame = true; LOG("===== debug frame %llu (scene size change) =====\n", (unsigned long long)g_scene_frame); }
            last_w = st.rt.color[0]->width, last_h = st.rt.color[0]->height;
        }
    }
#ifdef __ANDROID__
    {   // LARECOMP_VK_ASYNC: the GPU starts on a frame while the render thread still translates the rest of it - a
        // submission at a pass boundary (no pass split: on a tiler that would store and reload its tiles) once
        // LARECOMP_VK_CHUNK_US of translation has gone by. Translating a whole frame and then running it on the GPU
        // (~6 + ~11 ms) was the frame's critical path: the game waits on the previous frame's fence.
        extern bool vk_async_on(void);
        static long chunk = -1;
        if (chunk < 0) {
            // (not on Qualcomm's driver: its render thread is slow - ~12 ms a frame in the copy mode - so the GPU sat
            // idle between the chunks, and the game, timing its frames on the GPU from start to end, saw the gaps as
            // GPU time and stayed at 30 even indoors; a whole frame at once, it chose 60 there)
            extern bool vk_driver_is_qualcomm(void);
            const char *e = getenv("LARECOMP_VK_CHUNK_US");
            chunk = e ? atol(e) : vk_driver_is_qualcomm() ? 0 : 2000;
        }
        extern int vk_ab(const char *what);
        long ch = chunk > 0 && AB("chunk") == 1 ? 500 : chunk;
        if (ch > 0 && vk_async_on() && last_submit_ns && SDL_GetTicksNS() - last_submit_ns > (uint64_t)ch * 1000 && !no_chunks_now())
            renderer_submit();
    }
#endif
    if (dl_each()) renderer_flush();  // (LARECOMP_VK_DEVLOST_TRACE=2: each pass its own submission)
#ifdef __ANDROID__
    vk_bc_shadows_resolve(st.rt.color, st.rt.cview, st.rt.has_cview, st.rt.ncolor);  // (BC textures drawn into before: decoded, unless this pass draws on)
#endif
    st.rt_dirty = false;
    VkCommandBuffer cb = vk_cmd_rp();  // (the barrier and the begin: packets for the replay thread while rp_on, replay.h)
    static int no_barrier = -1;  // (LARECOMP_VK_NO_PASS_BARRIER=1: none - unsafe, a measurement of what it costs)
    if (no_barrier < 0) no_barrier = getenv("LARECOMP_VK_NO_PASS_BARRIER") != NULL;
    extern int vk_ab(const char *what);
    bool pred_vs = vs_haz_narrow_on() && det_predict_vs(pass_key);
    bool frag_only = frag_barrier_on() && !vtx_hazard && !pass_vs_reads_next && !pred_vs;
    bool elide_bar = pass_elide_on() && frag_only && pass_ndirty_sub > 0 &&
                     !pass_open_reads_dirty && !pass_force_barrier_next &&
                     det_known_no_dirty_read(pass_key) &&
                     !pass_dirty_overlaps_rt(pass_detached);
    pass_frag_only = frag_only;
    pass_elided_barrier = elide_bar;
    pass_vs_reads_next = false;
    pass_force_barrier_next = false;
    if (no_barrier || AB("nobarrier") == 1) {
        pass_dirty_clear();
    } else if (elide_bar) {
        stat_pass_bar_elided++;
    } else if (frag_only) {  // (only the fragment work waits: the vertex work may overlap the passes before - a tiler's)
        pass_dirty_clear();
        stat_frag_barriers++;
        rpMemBarrier(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT,
                     VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
                         VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                     VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT);
    } else {
        pass_dirty_clear();
        rpFullBarrier(cb);  // passes, copies and dispatches see each other's results
    }
    vtx_hazard = false;
    {
        static uint64_t next;
        uint64_t now = plat_now_ns();
        if (frag_barrier_on() && now >= next) {
            if (next) LOG("[vk] pass barriers: %llu held to fragment work, %llu elided, %llu passes restarted for a vertex stage's reads, %llu elide misses (10 s)\n",
                          (unsigned long long)stat_frag_barriers, (unsigned long long)stat_pass_bar_elided,
                          (unsigned long long)stat_frag_restarts, (unsigned long long)stat_pass_bar_miss);
            next = now + 10000000000ull;
            stat_frag_barriers = stat_frag_restarts = stat_pass_bar_elided = stat_pass_bar_miss = 0;
        }
    }
    {
        NvnTexture *t0n = st.rt.ncolor ? st.rt.color[0] : NULL;
        dl_note("pass %d color %ux%u fmt %#x depth %p", st.rt.ncolor, t0n ? t0n->width : 0, t0n ? t0n->height : 0, t0n ? t0n->format : 0,
                (void *)st.rt.depth);
    }
    if (g_gpuprof_frame) {
        NvnTexture *t0 = st.rt.ncolor ? st.rt.color[0] : NULL;
        gp_mark(cb, "pass: %d color %ux%u fmt %#x, depth %s", st.rt.ncolor, t0 ? t0->width : 0, t0 ? t0->height : 0,
                t0 ? t0->format : 0, st.rt.depth ? "yes" : "no");
    }
    {   // one scale for the pass: attachments the size of a scaled one are scaled too (BOTW's G-buffer mixes
        // targets the scaling rule takes and ones it does not; the unscaled ones got only part of the pass)
        NvnTexture *all[9];
        int n = 0;
        for (int i = 0; i < st.rt.ncolor && i < 8; i++) if (st.rt.color[i]) all[n++] = st.rt.color[i];
        if (st.rt.depth) all[n++] = st.rt.depth;
        for (int i = 0; i < n; i++) {
            if (!renderer_texture_scalable(all[i])) continue;
            for (int k = 0; k < n; k++)
                if (all[k]->width == all[i]->width && all[k]->height == all[i]->height) vk_make_scalable_like(all[k], all[i]);
            break;
        }
    }
    VkRenderingAttachmentInfo ca[8], da = {0}, sa = {0};
    uint32_t w = 0, minw = UINT32_MAX, minh = UINT32_MAX;  // w: first attachment seen
    pass_ncolor = (uint32_t)st.rt.ncolor;
    pass_samples = 1;
    {   extern NvnTexture *g_pass_t0; extern int g_pass_layer;
        g_pass_t0 = st.rt.ncolor ? st.rt.color[0] : NULL;
        g_pass_layer = st.rt.ncolor && st.rt.has_cview[0] && (st.rt.cview[0].setmask & 2) ? st.rt.cview[0].min_layer : 0;
        if (st.rt.ncolor && st.rt.has_cview[0] && (st.rt.cview[0].setmask & 1) && st.rt.cview[0].base_level) g_pass_layer = -1;  // (mips: not these)
    }
    wb_npass = 0;
    for (int i = 0; i < st.rt.ncolor; i++) {
        NvnTexture *t = st.rt.color[i];
        ca[i] = (VkRenderingAttachmentInfo){.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        pass_color[i] = VK_FORMAT_UNDEFINED;
        if (!t) continue;
        uint32_t lv = st.rt.has_cview[i] && (st.rt.cview[i].setmask & 1) ? st.rt.cview[i].base_level : 0;
        if (lv) vk_tex_upload_for_mips(t);
        renderer_mark_gpu_owned(t);
        VkFormat vf = VK_FORMAT_UNDEFINED;  // the attachment's format and extent
        uint32_t ew = 0, eh = 0;
        VkImageView v = VK_NULL_HANDLE;
#ifdef __ANDROID__
        if (st.rt.has_cview[i]) {  // (a decoded BC texture drawn into as blocks: its shadow image - BOTWRecompAndroid bdbe389)
            vk_tex(t, true);
            v = vk_bc_shadow_view(t, &st.rt.cview[i], &vf, &ew, &eh);
        }
#endif
        bool bc_shadow = v != VK_NULL_HANDLE;
        if (!v) v = vk_view(t, &st.rt.cview[i], st.rt.has_cview[i], true, TEXTYPE_2D);
        TexBackend *b = t->backend;
        if (!v) continue;
#ifdef __ANDROID__
        if (!bc_shadow && (tex_blocks(b) || (b->format >= VK_FORMAT_BC1_RGB_UNORM_BLOCK && b->format <= VK_FORMAT_BC7_SRGB_BLOCK))) {  // (kept as blocks and no shadow image: a compressed image is no attachment)
            static int nlog;
            if (nlog++ < 4) LOG("[vk] target %ux%u (nvn %#x) kept as blocks (vk %d), no shadow: not drawn\n", t->width, t->height,
                                t->format, b->format);
            continue;
        }
#endif
        if (!vf) {
            bool view_fmt = st.rt.has_cview[i] && (st.rt.cview[i].setmask & 4);
            if (view_fmt && vk_format(t->format) != b->format && rt_kind(st.rt.cview[i].format) != rt_kind(t->format)) {
                // Through a view of another output type (the draws' shaders follow it: rt_format) into an image made
                // in another format (ASTC / BC decoded, no shadow): outputs of the wrong type are undefined - not drawn.
                static int nlog;
                if (nlog++ < 4) LOG("[vk] target %ux%u (nvn %#x) drawn into as nvn %#x: not drawn (image format %d)\n",
                                    t->width, t->height, t->format, st.rt.cview[i].format, b->format);
                continue;
            }
            vf = view_fmt && vk_format(t->format) == b->format ? vk_view_format(t, vk_format(st.rt.cview[i].format))
                                                               : b->format;  // (as vk_view's)
            ew = level_extent(b->width, lv), eh = level_extent(b->height, lv);
        }
        ca[i].imageView = v;
        ca[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        ca[i].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        ca[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        bool fresh = (int)renderer_texture_level_fresh(t) | (int)renderer_texture_frame_fresh(t);  // both: each marks its state
        if ((renderer_texture_first_write(t) || fresh) && !bc_shadow) {  // (a shadow holds the blocks: bc_shadow_fill)
            ca[i].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            ca[i].clearValue.color.float32[3] = fresh ? 0.0f : 1.0f;
        }
        pass_color[i] = vf;
        bool wb_view_ok = !(st.rt.has_cview[i] && ((st.rt.cview[i].setmask & ~3u) || st.rt.cview[i].min_layer));
        if ((wb_eligible(t, b, lv) || wb_level_eligible(t, b, lv)) && wb_view_ok)
            wb_pass_lv[wb_npass] = lv, wb_pass[wb_npass++] = t;  // (a view of one level, layer 0)
        else if (t->pool && (t->pool->flags & 0x6u) && getenv("LARECOMP_LOG_WB_MISS")) {
            // (diagnosis) LARECOMP_LOG_WB_MISS=1: targets in CPU-visible pools whose texels are not written back to memory
            // (each shape once, with why) - the CPU may read them, or move them with memcpy as TOTK's terrain tiles
            static uint64_t seen[512];
            static int nseen;
            uint64_t key = ((uint64_t)t->width << 48) ^ ((uint64_t)t->height << 32) ^ ((uint64_t)t->format << 20) ^
                           ((uint64_t)t->levels << 12) ^ ((uint64_t)t->layout.layers << 4) ^ t->depth ^ ((uint64_t)t->flags << 56);
            bool fresh = true;
            for (int k = 0; k < nseen; k++) if (seen[k] == key) { fresh = false; break; }
            if (fresh && nseen < 512) {
                seen[nseen++] = key;
                const FormatInfo *fi = t->layout.fmt;
                LOG("[wb-miss] %ux%u x%u layers %u lv %u/%u fmt %#x (%s) flags %#x pool %#x at %llx: %s%s%s%s%s\n", t->width, t->height,
                    t->depth, t->layout.layers, lv, t->levels, t->format, fi && fi->bw > 1 ? "compressed" : "plain", t->flags,
                    t->pool->flags, (unsigned long long)t->addr, wb_view_ok ? "" : "view ", t->layout.layers > 1 || t->depth > 1 ? "layers/3d " : "",
                    (t->flags & 0x50) ? "linear " : "", b->width != t->width || b->height != t->height ? "scaled " : "",
                    bc_shadow ? "bc-shadow" : "");
            }
        }
        if (!w) { renderer_texture_scale(t, &pass_sx, &pass_sy); w = ew; }
        if (ew < minw) minw = ew;
        if (eh < minh) minh = eh;
        pass_samples = b->samples;
    }
    // The same image in two color slots: only the one the draws write stays bound. BOTW's G-buffer binds its albedo and
    // normals targets twice each (slots 1/2, 3/4), writing one slot of each pair (channel mask f0f0f0ff); a tiler keeps
    // a copy per slot and stores both at the end of the pass - on Qualcomm's driver the masked slot's stale copy landed
    // last: no albedo, Link a black silhouette, the scene only fog. (A later draw writing a dropped slot: a new pass.)
    pass_dup_null = 0;
    for (int i = 1; i < st.rt.ncolor; i++)
        for (int j = 0; j < i && ca[i].imageView; j++) {
            if (ca[j].imageView != ca[i].imageView) continue;
            bool wi = (st.channel_mask >> (i * 4)) & 0xF, wj = (st.channel_mask >> (j * 4)) & 0xF;
            int drop = wj || !wi ? i : j;
            ca[drop].imageView = VK_NULL_HANDLE;
            pass_color[drop] = VK_FORMAT_UNDEFINED;
            pass_dup_null |= 1u << drop;
        }
    for (int i = 0; i < st.rt.ncolor && i < 8; i++)  // (the color targets this pass is known not to draw into: det_tab)
        if (((pass_detached >> i) & 1) && ca[i].imageView) {
            ca[i].imageView = VK_NULL_HANDLE;
            pass_color[i] = VK_FORMAT_UNDEFINED;
            pass_dup_null |= 1u << i;
        }
    pass_depth = pass_stencil = VK_FORMAT_UNDEFINED;
    bool has_d = false, has_s = false;
    if (st.rt.depth) {
        renderer_mark_gpu_owned(st.rt.depth);
        VkImageView v = vk_view(st.rt.depth, &st.rt.dview, st.rt.has_dview, true, TEXTYPE_2D);
        TexBackend *b = st.rt.depth->backend;
        if (v && renderer_format_is_depth(st.rt.depth->format)) {
            VkRenderingAttachmentInfo a = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = v,
                                           .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
                                           .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
            if (b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) { da = a; has_d = true; pass_depth = b->format; }
            if (b->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) { sa = a; has_s = true; pass_stencil = b->format; }
            uint32_t lv = st.rt.has_dview && (st.rt.dview.setmask & 1) ? st.rt.dview.base_level : 0;
            uint32_t ew = level_extent(b->width, lv), eh = level_extent(b->height, lv);
            if (!w) { renderer_texture_scale(st.rt.depth, &pass_sx, &pass_sy); w = ew; }
            if (ew < minw) minw = ew;
            if (eh < minh) minh = eh;
            if (!pass_ncolor) pass_samples = b->samples;
        }
    }
    pass_dirty_record_current(ca, has_d, has_s);
    pass_noatt = !w;
    if (!w) { pass_sx = pass_sy = 1; noatt_dims(&minw, &minh); }
    pass_w = minw; pass_h = minh;
    {   // LARECOMP_LOG_PASS_SCALE=<frame>: that frame's passes - the first target's guest and real size, the scale
        static long at = -2;
        if (at == -2) at = getenv("LARECOMP_LOG_PASS_SCALE") ? atol(getenv("LARECOMP_LOG_PASS_SCALE")) : -1;
        NvnTexture *t0 = st.rt.ncolor ? st.rt.color[0] : st.rt.depth;
        static uint64_t seen[64];  // (and, all along, each large target left unscaled, once)
        static int nseen;
        if (at >= 0 && t0 && t0->width >= 1280 && vk_texture_scale_group(t0) == 0 && nseen < 64) {
            uint64_t key = (uint64_t)t0->width << 48 | (uint64_t)t0->height << 32 | (uint64_t)t0->format << 16 | t0->flags;
            bool found = false;
            for (int i = 0; i < nseen && !found; i++) found = seen[i] == key;
            if (!found) {
                seen[nseen++] = key;
                LOG("[pass-scale] frame %llu: %ux%u fmt %#x flags %#x target %u left unscaled\n",
                    (unsigned long long)renderer_present_count(), t0->width, t0->height, t0->format, t0->flags, t0->target);
            }
        }
        if (at >= 0 && (long)renderer_present_count() == at && t0 && t0->backend)
            LOG("[pass-scale] %ux%u flags %#x group %d -> %ux%u, scale %.3f x %.3f\n", t0->width, t0->height, t0->flags,
                vk_texture_scale_group(t0), ((TexBackend *)t0->backend)->width, ((TexBackend *)t0->backend)->height, pass_sx,
                pass_sy);
    }
    // A pass that begins with clears of whole attachments (TOTK's G-buffer and many of its ~145 passes a frame): their
    // load operations clear instead. Loaded and then cleared by vkCmdClearAttachments, a tiler read each attachment from
    // memory into every bin first, for nothing. Only the clears right at the start, one after another (the same
    // scissor), each over the whole render area with every channel. LARECOMP_AB=<frames>:clrload, side 0: as before;
    // LARECOMP_NO_CLEAR_LOAD=1: off.
    nlclear = 0;
    {
        static int off = -1;
        if (off < 0) off = getenv("LARECOMP_NO_CLEAR_LOAD") != NULL;
        const CmdRec *q = g_cur_rec;
        if (!off && AB("clrload") != 0 && q && (q->op == CMD_CLEAR_COLOR || q->op == CMD_CLEAR_DEPTH_STENCIL) && minw && minh &&
            minw != UINT32_MAX) {
            float s0 = vp_sx, s1 = vp_sy, s2 = vp_ox, s3 = vp_oy;
            vp_sx = pass_sx; vp_sy = pass_sy; vp_ox = 0; vp_oy = 0;
            VkRect2D rc = scissor_rect();
            vp_sx = s0; vp_sy = s1; vp_ox = s2; vp_oy = s3;
            bool whole = rc.offset.x == 0 && rc.offset.y == 0 && rc.extent.width >= minw && rc.extent.height >= minh;
            uint32_t done = 0;  // (colour slots bits 0-7, depth 8, stencil 9: one clear each)
            for (int k = 0; whole && k < 16 && q->size; k++) {
                uint32_t asp = 0;
                if (q->op == CMD_CLEAR_COLOR) {
                    int idx = (int)q->x[0];
                    if (idx < 0 || idx >= (int)pass_ncolor || !ca[idx].imageView || (q->x[2] & 0xF) != 0xF || (done >> idx & 1)) break;
                    if (keep_screen_active(st.rt.color[idx])) break;  // (kept: keep_screen_skip)
                    revz_clear_color_flag(st.rt.color[idx]);
                    ca[idx].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
                    memcpy(ca[idx].clearValue.color.float32, q->extra, 16);
                    done |= 1u << idx;
                    asp = 1;
                } else if (q->op == CMD_CLEAR_DEPTH_STENCIL) {
                    bool dz = q->x[0] != 0 && has_d && !(done >> 8 & 1);
                    bool sz = has_s && st.rt.depth && renderer_format_has_stencil(st.rt.depth->format) && q->x[2] != 0 &&
                              (q->x[2] & 0xFF) == 0xFF && !(done >> 9 & 1);
                    if (q->x[0] != 0 && !dz) break;  // (a depth clear it can't take: left to vkCmdClearAttachments, and the rest)
                    if (dz) {
                        float dval = q->f[0];
                        if (revz_tex_is_revz(st.rt.depth)) dval = 1.0f - dval;
                        da.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
                        da.clearValue.depthStencil.depth = dval;
                        done |= 1u << 8;
                        asp |= 1;
                    }
                    if (sz) { sa.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; sa.clearValue.depthStencil.stencil = (uint32_t)q->x[1]; done |= 1u << 9; asp |= 2; }
                    if (!asp) break;
                } else break;
                lclear[nlclear].rec = q, lclear[nlclear].aspects = asp, nlclear++;
                q = (const CmdRec *)((const uint8_t *)q + q->size);
            }
        }
    }
    rec_pass((uint32_t)nlclear);
    pass_dnone = false;
    if (has_d && !has_s && pass_open_dw == 0 && da.loadOp == VK_ATTACHMENT_LOAD_OP_LOAD && depth_none_on() &&
        !dnone_recent_split(st.rt.depth)) {
        da.storeOp = VK_ATTACHMENT_STORE_OP_NONE;  // (depth the pass only reads: depth_none_on)
        pass_dnone = true;
        stat_dnone++;
        static uint64_t next;
        uint64_t now = plat_now_ns();
        if (now >= next) {
            next = now + 10000000000ull;
            extern _Atomic uint64_t stat_fs_elided;
            LOG("[vk] depth not stored: %llu passes so far, %llu ended early by a depth write or clear; pipelines without "
                "their fragment shader: %llu\n", (unsigned long long)stat_dnone, (unsigned long long)stat_dnone_split,
                (unsigned long long)atomic_load(&stat_fs_elided));
        }
    }
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {minw, minh}}, .layerCount = 1,
                          .colorAttachmentCount = pass_ncolor, .pColorAttachments = ca,
                          .pDepthAttachment = has_d ? &da : NULL, .pStencilAttachment = has_s ? &sa : NULL};
    for (uint32_t i = 0; i < 8; i++) pass_cview_vk[i] = i < pass_ncolor && pass_color[i] != VK_FORMAT_UNDEFINED ? ca[i].imageView : VK_NULL_HANDLE;
    if (!g_vk.dyn_render || !rpCmdBeginRendering(cb, &ri))
        vk_begin_rendering_ex(cb, &ri, pass_color, pass_depth != VK_FORMAT_UNDEFINED ? pass_depth : pass_stencil,
                              (VkSampleCountFlagBits)pass_samples, true);
    if (g_debug_frame) {  // (LARECOMP_DEBUG_RT=<n>: the pass's color target n where it has one, else its first)
        static int rt_i = -1;
        if (rt_i < 0) rt_i = getenv("LARECOMP_DEBUG_RT") ? atoi(getenv("LARECOMP_DEBUG_RT")) & 7 : 0;
        int i = rt_i < st.rt.ncolor && st.rt.color[rt_i] ? rt_i : 0;
        pass_dump_b = st.rt.ncolor && st.rt.color[i] ? st.rt.color[i]->backend : NULL;
    }
    pass_dump_layer = ~0u;
    if (g_debug_frame && !pass_dump_b && st.rt.depth && st.rt.depth->backend) {  // depth only (shadow maps)
        pass_dump_b = st.rt.depth->backend;
        pass_dump_layer = st.rt.has_dview && (st.rt.dview.setmask & 2) ? st.rt.dview.min_layer : 0;
    }
    {   extern uint64_t nvn_watch_texaddr(void);
        uint64_t wa = nvn_watch_texaddr();
        for (int i = 0; wa && i < st.rt.ncolor; i++)
            if (st.rt.color[i] && st.rt.color[i]->addr <= wa && wa < st.rt.color[i]->addr + tegra_total_size(&st.rt.color[i]->layout))
                LOG("[watch] frame %llu: render target %d %ux%ux%u fmt %#x target %u at %llx (%p) view %d setmask %#x layer %u+%u level %u\n",
                    (unsigned long long)renderer_present_count(), i, st.rt.color[i]->width, st.rt.color[i]->height,
                    st.rt.color[i]->depth, st.rt.color[i]->format, st.rt.color[i]->target, (unsigned long long)st.rt.color[i]->addr,
                    (void *)st.rt.color[i], st.rt.has_cview[i], st.rt.cview[i].setmask, st.rt.cview[i].min_layer,
                    st.rt.cview[i].num_layers, st.rt.cview[i].base_level);
        // LARECOMP_WATCH_DEBUG=<n>: the rest of the frame where the watched texture becomes a render target is a debug
        // frame (its draws and what they sample, as LARECOMP_DEBUG_FRAME's), the first n times - #76's menu background
        // is drawn only when a menu opens, at a frame no one can name in advance
        static int dbg_left = -2;
        if (dbg_left == -2) dbg_left = getenv("LARECOMP_WATCH_DEBUG") ? atoi(getenv("LARECOMP_WATCH_DEBUG")) : 0;
        for (int i = 0; wa && dbg_left > 0 && !g_debug_frame && i < st.rt.ncolor; i++)
            if (st.rt.color[i] && st.rt.color[i]->addr <= wa && wa < st.rt.color[i]->addr + tegra_total_size(&st.rt.color[i]->layout)) {
                dbg_left--;
                g_debug_frame = true;
                rec_dump();
                LOG("===== debug frame %llu (the watched texture as render target) =====\n", (unsigned long long)renderer_present_count());
            }
    }
    ss_forget();  // (whatever ran between the passes may have set its own state)
    in_pass = true;
    pass_written = 0;
    pass_att_used = 0;
    vp_sx = pass_sx; vp_sy = pass_sy; vp_ox = 0; vp_oy = 0;
    stat_passes++;
}

static void pass_size(int *w, int *h) {
    *w = *h = 0;
    for (int i = 0; i < st.rt.ncolor && !*w; i++)
        if (st.rt.color[i]) { *w = (int)st.rt.color[i]->width; *h = (int)st.rt.color[i]->height; }
    if (!*w && st.rt.depth) { *w = (int)st.rt.depth->width; *h = (int)st.rt.depth->height; }
    *w = (int)lroundf(*w * pass_sx);
    *h = (int)lroundf(*h * pass_sy);
}

// TOTK's HUD pieces, by their panes' fragment shaders (LARECOMP_LOG_PANES): the minimap's disc (the minimap on screen:
// widescreen.c widescreen_world_play, widescreen_hud_top) and a talk's box; 0: not known yet
#define TOTK_MINIMAP_FS 0xe600a2a0b0efca20ull  // (2026-11-03, the 100% save on the Great Hyrule surface)
#define TOTK_HEART_FS 0x943c952a24af2f9dull  // (shared by many panes: told by its place and size)
#define TOTK_TALK_FS 0x0ull
#define TOTK_TEXT_SHADOW_FS 0x7234786660b77508ull  // a text's blurred shadow: its rectangle's matrix in cb3[2..5]
bool vk_minimap_known(void) { return TOTK_MINIMAP_FS != 0; }

static bool g_wide_backdrop;  // (this draw is a layout pane showing a target widened to the window: cbuf_info, scissor_rect)
static bool g_off_layout;  // (this draw is a menu layout's pane placed past the 16:9 screen's sides: scissor_rect)

static VkRect2D scissor_rect(void) {
    int w, h;
    pass_size(&w, &h);
    if (!w) { w = (int)pass_w; h = (int)pass_h; }
    int x = st.scissor[0][0], y = st.scissor[0][1], sw = st.scissor[0][2], sh = st.scissor[0][3];
    float sx = vp_sx, sy = vp_sy, ox = vp_ox, oy = vp_oy;
    {   // The minimap group up top (widescreen.c widescreen_hud_top): a scissor of it (the map's own) goes up with its panes
        // (TOTK's layouts: 1080 units high, centred)
        extern float widescreen_hud_top(float x, float y);
        NvnTexture *t0 = st.rt.ncolor ? st.rt.color[0] : NULL;
        if (g_game_version == 143 && t0 && vk_texture_scale_group(t0) == RS_OUT && sw < 16384 && sh < 16384 &&
            !(x <= 0 && y <= 0 && x + sw >= (int)t0->width && y + sh >= (int)t0->height)) {
            float k = t0->height / 1080.0f;  // (target pixels a layout unit)
            float ly = (t0->height * 0.5f - (y + sh * 0.5f)) / k;  // (its middle's y in layout units, up)
            float dy = widescreen_hud_top((x + sw * 0.5f - t0->width * 0.5f) / k, ly);
            // (a taller screen: up or down with its panes, widescreen_hud_shift_v_143 - cbuf_info tall_layout)
            extern float widescreen_hud_shift_v_143(float y);
            dy += widescreen_hud_shift_v_143(ly + dy);
            if (dy != 0) y -= (int)lroundf(dy * k);
            // (and out to the screen's edge with its panes: widescreen_hud_shift_143 - the minimap's own scissor stayed
            // in the middle 16:9 part, and only a sliver of the map showed in its moved disc)
            extern float widescreen_hud_shift_143(float x);
            float dx = widescreen_hud_shift_143((x + sw * 0.5f - t0->width * 0.5f) / k);
            if (dx != 0) x += (int)lroundf(dx * k);
        }
    }
    {   // Widescreen (1.8.2): the HUD's camera widens with the scene's (widescreen.c rt_persp_update), which puts the 16:9
        // layout in the centred 16:9 part of the wide final image - a scissor of part of that image (the minimap's) goes
        // there too: scaled straight across, it cut the minimap's left half off
        extern bool widescreen_ui_centred(void);
        NvnTexture *t0 = st.rt.ncolor ? st.rt.color[0] : NULL;
        if (t0 && !ox && !oy && fabsf(sx - sy) > 0.01f * sy && !(x <= 0 && y <= 0 && x + sw >= (int)t0->width && y + sh >= (int)t0->height) &&
            widescreen_ui_centred() && vk_texture_scale_group(t0) == RS_OUT) {
            // (and moves with the HUD's panes out to the edge: widescreen_hud_shift, in 1280-wide layout units)
            extern float widescreen_hud_shift(float x);
            float k = t0->width / 1280.0f;
            x += (int)lroundf(widescreen_hud_shift(((float)x + sw * 0.5f - t0->width * 0.5f) / k) * k);
            float u = fminf(sx, sy);
            ox = ((float)w - t0->width * u) * 0.5f, oy = ((float)h - t0->height * u) * 0.5f;
            sx = sy = u;
        }
    }
    if (sx != 1 || sy != 1 || ox != 0 || oy != 0) {
        double x0 = floor(x * (double)sx + ox), y0 = floor(y * (double)sy + oy);
        double x1 = ceil(((double)x + sw) * sx + ox), y1 = ceil(((double)y + sh) * sy + oy);
        if (sw >= 16384) x1 = 1e9;
        if (sh >= 16384) y1 = 1e9;
        if (x1 > 1e9) x1 = 1e9;
        if (y1 > 1e9) y1 = 1e9;
        x = (int)x0; y = (int)y0; sw = (int)(x1 - x0); sh = (int)(y1 - y0);
    }
    if (x < 0) { sw += x; x = 0; }
    if (y < 0) { sh += y; y = 0; }
    if (w > (int)pass_w) w = (int)pass_w;
    if (h > (int)pass_h) h = (int)pass_h;
    {   // ... and in the menus (pause, map) the panes placed past the 16:9 screen's sides stay in that part: pieces of
        // their layouts it never shows (a black box right of the inventory's item description). Panes placed inside it
        // may reach past it (the bars across the top and bottom)
        extern bool widescreen_ui_centred(void);
        extern bool framepace_in_menu(void);
        extern float widescreen_factor(void);
        NvnTexture *t0 = st.rt.ncolor ? st.rt.color[0] : NULL;
        float g = widescreen_factor();
        if (t0 && g_off_layout && g > 1.001f && widescreen_ui_centred() && framepace_in_menu() &&
            vk_texture_scale_group(t0) == RS_OUT) {
            int b0 = (int)floorf(w * (1 - 1 / g) * 0.5f), b1 = w - b0;
            if (x < b0) { sw -= b0 - x; x = b0; }
            if (x + sw > b1) sw = b1 - x;
        }
    }
    if (x >= w || y >= h) { x = y = 0; sw = sh = 0; }
    if (x + sw > w) sw = w - x;
    if (y + sh > h) sh = h - y;
    if (sw < 0) sw = 0;
    if (sh < 0) sh = 0;
    return (VkRect2D){{x, y}, {(uint32_t)sw, (uint32_t)sh}};
}

static void apply_scissor(void) {
    VkRect2D r = scissor_rect();
    if (!ss_need(SS_SC, !memcmp(&r, &ss.sc, sizeof r))) return;
    ss.sc = r;
    rpCmdSetScissor(vk_cmd_rp(), 0, 1, &r);
}

// Metal convention (y up in NDC, origin top-left) through a negative-height viewport.
static void set_viewport(float x, float y, float w, float h, float zn, float zf) {
    if (w <= 0) w = 1;
    if (h == 0) h = 1;
    VkViewport vp = {x, y + h, w, -h, fminf(fmaxf(zn, 0), 1), fminf(fmaxf(zf, 0), 1)};
    if (!ss_need(SS_VP, !memcmp(&vp, &ss.vp, sizeof vp))) return;
    ss.vp = vp;
    rpCmdSetViewport(vk_cmd_rp(), 0, 1, &vp);
}

// ================================================================== clears
static VkPipelineLayout pc_layout(void) {  // push constants only (clears)
    static VkPipelineLayout l;
    if (!l) {
        VkPushConstantRange r = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32};
        VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .pushConstantRangeCount = 1,
                                         .pPushConstantRanges = &r};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &l));
    }
    return l;
}

static const VkDynamicState DYN[] = {
    VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
    VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE,
    VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY,
    VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,
    VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP, VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE,
    VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE};
// (the last two are extended dynamic state 2's: without it, pipeline state - PipeKey.prim_restart, depth bias always on;
// without extended dynamic state at all, the eight before them too - PipeKey.fx, clear_pipeline)
#define NDYN_CORE 7  // (Vulkan 1.0's, the first ones above)
#define NDYN (!g_vk.eds ? NDYN_CORE : sizeof DYN / sizeof DYN[0] - (g_vk.eds2 ? 0 : 2))

// Fixed-function state that isn't part of a pipeline is set explicitly on every bind (it persists across pipelines).
static void dyn_defaults(VkCommandBuffer cb) {
    vkCmdSetDepthBias(cb, 0, 0, 0);
    if (g_vk.eds2) vkCmdSetDepthBiasEnable(cb, VK_FALSE);
    float bc[4] = {0, 0, 0, 0};
    vkCmdSetBlendConstants(cb, bc);
    vkCmdSetStencilCompareMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0xFF);
    vkCmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0xFF);
    vkCmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0);
    vkCmdSetCullMode(cb, VK_CULL_MODE_NONE);
    vkCmdSetFrontFace(cb, VK_FRONT_FACE_COUNTER_CLOCKWISE);
    vkCmdSetPrimitiveTopology(cb, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
    vkCmdSetDepthTestEnable(cb, VK_FALSE);
    vkCmdSetDepthWriteEnable(cb, VK_FALSE);
    vkCmdSetDepthCompareOp(cb, VK_COMPARE_OP_ALWAYS);
    vkCmdSetStencilTestEnable(cb, VK_FALSE);
    vkCmdSetStencilOp(cb, VK_STENCIL_FACE_FRONT_AND_BACK, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP,
                      VK_COMPARE_OP_ALWAYS);
    if (g_vk.eds2) vkCmdSetPrimitiveRestartEnable(cb, VK_FALSE);
}

typedef struct { uint64_t key; VkPipeline pipe; } PipeEnt;
#define CLEAR_TAB 256
static PipeEnt clear_tab[CLEAR_TAB];

static VkPipeline clear_pipeline(int index, int kind, uint32_t mask, bool depth, bool stencil) {
    uint64_t key = 0xcbf29ce484222325ull;
#define MIX(v) do { uint64_t v_ = (uint64_t)(v); for (int b_ = 0; b_ < 8; b_++) { key ^= (v_ >> (b_ * 8)) & 0xFF; key *= 0x100000001B3ull; } } while (0)
    MIX(index); MIX(kind); MIX(mask); MIX(depth); MIX(stencil); MIX(pass_ncolor); MIX(pass_depth); MIX(pass_stencil); MIX(pass_samples);
    for (uint32_t i = 0; i < pass_ncolor; i++) MIX(pass_color[i]);
    uint32_t slot = (uint32_t)key & (CLEAR_TAB - 1);
    for (int p = 0; p < CLEAR_TAB; p++, slot = (slot + 1) & (CLEAR_TAB - 1)) {
        if (clear_tab[slot].key == key) return clear_tab[slot].pipe;
        if (!clear_tab[slot].key) break;
    }
    char fsname[32];
    if (index >= 0) snprintf(fsname, sizeof fsname, "clear.frag.%c%d", kind == 1 ? 'i' : kind == 2 ? 'u' : 'f', index);
    else snprintf(fsname, sizeof fsname, "clear.frag.none");
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = vk_builtin_shader("clear.vert"), .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
         .module = vk_builtin_shader(fsname), .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = (VkSampleCountFlagBits)pass_samples};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState cba[8] = {0};
    for (uint32_t i = 0; i < pass_ncolor; i++)
        if ((int)i == index) cba[i].colorWriteMask = mask & 0xF;
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                              .attachmentCount = pass_ncolor, .pAttachments = cba};
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                           .dynamicStateCount = NDYN, .pDynamicStates = DYN};
    if (!g_vk.eds) {  // (no extended dynamic state: as clear() sets them)
        ds.depthTestEnable = ds.depthWriteEnable = depth;
        ds.depthCompareOp = VK_COMPARE_OP_ALWAYS;
        ds.stencilTestEnable = stencil;
        ds.front = ds.back = (VkStencilOpState){VK_STENCIL_OP_KEEP, VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_REPLACE, VK_COMPARE_OP_ALWAYS};
    }
    VkPipelineRenderingCreateInfo rinfo = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = pass_ncolor,
                                           .pColorAttachmentFormats = pass_color, .depthAttachmentFormat = pass_depth,
                                           .stencilAttachmentFormat = pass_stencil};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &rinfo, .stageCount = 2,
                                       .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vs,
                                       .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds,
                                       .pColorBlendState = &cb, .pDynamicState = &dy, .layout = pc_layout()};
    {   // (no dynamic rendering: against a compatible render pass, rpcompat.c)
        VkRenderPass crp = vk_rp_compat_ex(pass_ncolor, pass_color, pass_depth, pass_stencil, ms.rasterizationSamples, true);
        if (crp) pi.pNext = rinfo.pNext, pi.renderPass = crp;
    }
    VkPipeline p = VK_NULL_HANDLE;
    uint64_t fp = vk_fp_host("a pipeline");  // (FPCR 0 around the compile: vk_fpenv.h)
    if (vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, &p) != VK_SUCCESS) LOG("[vk] clear pipeline failed\n");
    vk_fp_put(fp);
    clear_tab[slot].key = key;
    clear_tab[slot].pipe = p;
    return p;
}

static void clear(int index, int kind, const void *color, uint32_t mask, bool depth, float dval, bool stencil, uint32_t sval,
                  uint32_t smask) {
    if (in_pass && pass_noatt) {
        uint32_t nw, nh;
        noatt_dims(&nw, &nh);
        if (nw > pass_w || nh > pass_h) st.rt_dirty = true;
    }
    if (in_pass && pass_dnone && depth) st.rt_dirty = true, stat_dnone_split++, dnone_note_split(st.rt.depth);  // (a depth clear: stored again)
    rec_clear(index);
    if (index >= 0 && index < st.rt.ncolor && (mask & 0xF) == 0xF && keep_screen_skip(st.rt.color[index])) return;  // (#76)
    if (index >= 0 && index < 8 && det_on()) {  // (a color target left out of the open pass: it ends, the next has it)
        if (in_pass && !st.rt_dirty && ((pass_detached >> index) & 1))
            det_note(pass_key, (uint8_t)(1u << index)), st.rt_dirty = true, stat_det_miss++;
        if (!in_pass || st.rt_dirty) det_clear_next = true;
    }
    begin_pass();
    if (index >= 0 && index < 8) det_note(pass_key, (uint8_t)(1u << index));
    for (int i = 0; i < nlclear; i++) {  // (done by the pass's load operations: begin_pass - each once)
        if (lclear[i].rec != g_cur_rec) continue;
        uint32_t asp = lclear[i].aspects;
        lclear[i].rec = NULL;
        if (index >= 0 && (asp & 1)) return;
        if (index < 0) {
            if (asp & 1) depth = false;
            if (asp & 2) stencil = false;
            if (!depth && !stencil) return;
        }
    }
    VkCommandBuffer cb = vk_cmd();
    vp_sx = pass_sx; vp_sy = pass_sy; vp_ox = 0; vp_oy = 0;
    VkRect2D rect = scissor_rect();
    if (!rect.extent.width || !rect.extent.height) return;
    if (index >= 0 && (index >= (int)pass_ncolor || pass_color[index] == VK_FORMAT_UNDEFINED)) return;
    if (index >= 0 && index < st.rt.ncolor && (mask & 0xF)) revz_clear_color_flag(st.rt.color[index]);
    if (depth && revz_tex_is_revz(st.rt.depth)) dval = 1.0f - dval;
    bool simple = (index < 0 || (mask & 0xF) == 0xF) && (!stencil || (smask & 0xFF) == 0xFF);
    if (simple) {
        VkClearAttachment a[2];
        uint32_t n = 0;
        if (index >= 0) {
            a[n] = (VkClearAttachment){.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .colorAttachment = (uint32_t)index};
            memcpy(a[n].clearValue.color.float32, color, 16);
            n++;
        }
        VkImageAspectFlags dsa = (depth && pass_depth ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) | (stencil && pass_stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
        if (dsa) a[n++] = (VkClearAttachment){.aspectMask = dsa, .clearValue.depthStencil = {dval, sval}};
        VkClearRect cr = {rect, 0, 1};
        if (n) vkCmdClearAttachments(cb, n, a, 1, &cr);
        return;
    }
    VkPipeline p = clear_pipeline(index, kind, mask, depth, stencil);
    if (!p) return;
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    ss_forget();  // (its own pipeline and state: the next draw sets everything again)
    dyn_defaults(cb);
    if (depth) { vkCmdSetDepthTestEnable(cb, VK_TRUE); vkCmdSetDepthWriteEnable(cb, VK_TRUE); }
    if (stencil) {
        vkCmdSetStencilTestEnable(cb, VK_TRUE);
        vkCmdSetStencilOp(cb, VK_STENCIL_FACE_FRONT_AND_BACK, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_REPLACE,
                          VK_COMPARE_OP_ALWAYS);
        vkCmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, smask);
        vkCmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_AND_BACK, sval);
    }
    int w, h;
    pass_size(&w, &h);
    VkViewport vp = {0, 0, (float)(w ? w : (int)pass_w), (float)(h ? h : (int)pass_h), 0, 1};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &rect);
    float pc[8] = {0};
    if (color) memcpy(pc, color, 16);
    pc[4] = dval;
    vkCmdPushConstants(cb, pc_layout(), VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32, pc);
    ss_forget();  // (static-VI pipeline and another layout: draws bind their state again; from BOTWRecomp 8146cfa)
    vkCmdDraw(cb, 3, 1, 0, 0);
}

// ================================================================== programs
#define MAX_BIND 96
#ifdef __ANDROID__
// Reflection is immutable once a program is published. Partition its bindings once, rather than scanning both
// stages twice per draw. Only metadata is reused: live buffers, texture views and UBO contents are still resolved.
typedef struct { uint8_t regular[MAX_BIND], deferred[MAX_BIND]; int nregular, ndeferred; } DescriptorPlan;
static void descriptor_plan(const VkBindingInfo *binds, int count, uint32_t set, DescriptorPlan *plan) {
    plan->nregular = plan->ndeferred = 0;
    for (int i = 0; i < count; i++) {
        const VkBindingInfo *b = &binds[i];
        if (b->set != set) continue;
        int ubo = b->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER || b->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
        if (((b->type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER || b->type == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT) && b->binding >= 32) ||
            (ubo && b->binding < 17) || b->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER)
            plan->regular[plan->nregular++] = (uint8_t)i;
        else if (ubo &&
                 (b->binding == 18 || b->binding == 19 || b->binding == GMAP_BUFFER_INDEX || b->binding == CBPATCH_BUFFER_INDEX))
            plan->deferred[plan->ndeferred++] = (uint8_t)i;
    }
}
#endif
#ifdef __ANDROID__
// Pipeline prewarming (pipeline_prewarm.inc; from BOTWRecomp 6454ccc1): a program's identity across runs, the hashes of
// its two SPIR-V modules and of the shader keys, set when the program is made (compile_program_from_spirv)
typedef struct { uint64_t vs_h, fs_h, key_h; uint32_t nv, nf; } PwProgId;
static _Atomic int pw_env = -2;  // -2 unread, -1 unset, 0 forced off, 1 forced on
static bool prewarm_enabled(void) {
    int e = atomic_load_explicit(&pw_env, memory_order_relaxed);
    if (e == -2) {
        const char *v = getenv("LARECOMP_PIPE_PREWARM");
        e = (v && *v) ? (atoi(v) != 0) : -1;
        atomic_store_explicit(&pw_env, e, memory_order_relaxed);
    }
    return e >= 0 ? e != 0 : __atomic_load_n(&g_settings.pipe_prewarm, __ATOMIC_RELAXED);
}
#endif
typedef struct {
    ShaderInfo *vi, *fi;
    uint64_t code[2], cmax[2];  // guest addresses retained for translation and diagnostics
    size_t const_bytes[2];
    ShaderKey vkey, fkey;
    VkShaderModule vs, fs;
    VkBindingInfo binds[MAX_BIND];
    int nbinds;
#ifdef __ANDROID__
    DescriptorPlan descriptor_plans[2];
    PwProgId pw_id;  // (pipeline prewarming; written once by the worker that makes the program, read after state 1)
#endif
    VkDescriptorSetLayout set_layout[2];
    VkPipelineLayout layout;
    bool vs_uses_vid;
    uint32_t fs_out_mask;  // fi->out_mask: the render targets the fragment shader writes (read by every draw; in
                           // ShaderInfo it sits 1.4 KB in, past the 64 textures - a cache miss each draw, ~7% of the
                           // render thread on the POCO F7 Ultra: draw_writes)
    uint8_t fs_gather;  // (up_fix) the fragment stage's first gathered texture: 0 not looked yet, 1 none, 2 + its slot
                        // (set when the program is made: from the GLSL, or from its .smeta file - which has no GLSL)
    _Atomic int state;  // 0 building, 1 ready, 2 failed
    _Atomic int urgent; // 1: a draw waits on this program (its jobs go to the head of the queues; BOTWRecomp e8fac0f)
    uint32_t bump_frame;   // (prog_bump) the frame its queued job last moved to the queue head
    uint64_t meta_h1[2], meta_h2[2];  // (.smeta keys of its stages: vertex, fragment; BOTWRecomp b4e80e7)
    bool meta_key_ok[2];
    uint8_t fetch_n, fetch_slot[4], fetch_att[4];  // (LARECOMP_FEEDBACK_INPUT_ATT: a variant that reads these fragment textures - slot
                                                   // numbers - as input attachments of these colour targets; fetch_n 0: a normal program)
    uint8_t evict;      // (prog_evict, vk_exec_reset) 1: to be freed, 2: kept - a pipeline of its still building
    uint32_t used_s;    // when a draw last used it (g_exec_s), and that submission (prog_evict)
    uint64_t used_seq;
} Prog;

static VkPipelineLayout make_layout(Prog *p, int nsets, VkShaderStageFlags s0, VkShaderStageFlags s1) {
#ifdef __ANDROID__
    for (int set = 0; set < nsets; set++) descriptor_plan(p->binds, p->nbinds, (uint32_t)set, &p->descriptor_plans[set]);
#endif
    p->set_layout[0] = vk_set_layout(p->binds, p->nbinds, 0, s0);
    if (nsets > 1) p->set_layout[1] = vk_set_layout(p->binds, p->nbinds, 1, s1);
    VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = (uint32_t)nsets,
                                     .pSetLayouts = p->set_layout};
    VkPushConstantRange pc = {VK_SHADER_STAGE_VERTEX_BIT, 0, 64};
    if (nsets == 2 && revz_on()) { ci.pushConstantRangeCount = 1; ci.pPushConstantRanges = &pc; }
    VkPipelineLayout l;
    VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &l));
    return l;
}

static void save_glsl(const char *src, uint64_t addr, const char *suffix) {
    if (!getenv("LARECOMP_SAVE_MSL")) return;
#ifdef __ANDROID__
    char path[1100];  // (in the data folder: <external files>/build/glsl - or LARECOMP_DEBUG_DIR/glsl, for phones whose
                      // shell can't read what the app writes there, HyperOS)
    const char *dbg = getenv("LARECOMP_DEBUG_DIR");
    if (dbg) snprintf(path, sizeof path, "%s/glsl", dbg);
    else {
        snprintf(path, sizeof path, "%s/build", rt_data_root());
        mkdir(path, 0755);
        snprintf(path, sizeof path, "%s/build/glsl", rt_data_root());
    }
    mkdir(path, 0755);
    size_t pl = strlen(path);
    snprintf(path + pl, sizeof path - pl, "/%llx_%s.glsl", (unsigned long long)addr, suffix);
#else
    mkdir("build/glsl", 0755);
    char path[256];
    snprintf(path, sizeof path, "build/glsl/%llx_%s.glsl", (unsigned long long)addr, suffix);
#endif
    FILE *f = fopen(path, "w");
    if (f) { fputs(src, f); fclose(f); }
}

#ifdef __ANDROID__
// LARECOMP_SHADER_SUBST=<folder>: a translated shader replaced by <folder>/<code address>_<vs|fs>.glsl when there is
// one (the names build/glsl uses), for measuring a hand-edited variant in the game (GPU times, LARECOMP_SHADER_STATS)
static void subst_glsl(ShaderInfo *si, uint64_t addr, const char *suffix) {
    const char *dir = getenv("LARECOMP_SHADER_SUBST");
    if (!dir || !si || !si->msl) return;
    char path[512];
    snprintf(path, sizeof path, "%s/%llx_%s.glsl", dir, (unsigned long long)addr, suffix);
    FILE *f = fopen(path, "rb");
    if (!f) return;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *s = n > 0 ? malloc((size_t)n + 1) : NULL;
    if (s && fread(s, 1, (size_t)n, f) == (size_t)n) {
        s[n] = 0;
        free(si->msl);
        si->msl = s;
        LOG("[shader] %s substituted\n", path);
    } else free(s);
    fclose(f);
}
#endif

static bool meta_cache_on(void);  // (.smeta: below)

// The program from its two SPIR-V modules (taken over): reflection, shader modules, layout. From compile_program (shaderc /
// the .spv cache after a translation) or from prog_fast_or_translate (from_meta: no translation at all; BOTWRecomp b4e80e7)
static void compile_program_from_spirv(Prog *p, uint32_t *sv, size_t nv, uint32_t *sf, size_t nf, bool from_meta) {
    if (!sv || !sf || atomic_load_explicit(&jobs_abort, memory_order_acquire)) { free(sv); free(sf); signal_build_done(&p->state, 2); return; }
#ifdef __ANDROID__
    if (prewarm_enabled()) {  // (the program's identity for the prewarm records: its SPIR-V and shader keys, the same from the .smeta cache or a translation)
        p->pw_id.nv = (uint32_t)nv;
        p->pw_id.nf = (uint32_t)nf;
        uint64_t vh = hash_words(0xcbf29ce484222325ull, sv, nv * sizeof *sv);
        p->pw_id.vs_h = vh ? vh : 1;
        p->pw_id.fs_h = hash_words(0xcbf29ce484222325ull, sf, nf * sizeof *sf);
        uint64_t kh = hash_words(0xcbf29ce484222325ull, &p->vkey, sizeof p->vkey);
        p->pw_id.key_h = hash_words(kh, &p->fkey, sizeof p->fkey);
    }
#endif
    p->nbinds = vk_reflect(sv, nv, p->binds, MAX_BIND);
    p->nbinds += vk_reflect(sf, nf, p->binds + p->nbinds, MAX_BIND - p->nbinds);
    p->vs = vk_module(sv, nv);
    p->fs = vk_module(sf, nf);
    free(sv);
    free(sf);
    if (!p->vs || !p->fs) {
        if (p->vs) vkDestroyShaderModule(g_vk.dev, p->vs, NULL);
        if (p->fs) vkDestroyShaderModule(g_vk.dev, p->fs, NULL);
        p->vs = p->fs = VK_NULL_HANDLE;
        signal_build_done(&p->state, 2);
        return;
    }
#ifdef __ANDROID__
    {   // Dynamic uniform buffers: every draw copies its constant buffers to a new place in transient memory, and with
        // the offsets inside the sets hardly any set matched the previous draw's - one allocated and written per stage
        // per draw (Qualcomm's driver: ~18% of the render thread). With the offsets given at bind time (stage_set),
        // draws of the same buffers and textures share their sets. The game's constant buffers first, then the
        // runtime's tables, up to the device's limit. LARECOMP_NO_DYN_UBO=1: off.
        static int off = -1;
        if (off < 0) off = getenv("LARECOMP_NO_DYN_UBO") != NULL;
        uint32_t lim = off ? 0 : g_vk.props.limits.maxDescriptorSetUniformBuffersDynamic, used = 0;
        if (lim > 64) lim = 64;  // (draw_'s offset arrays)
        for (int pass = 0; pass < 3; pass++)
            for (int i = 0; i < p->nbinds && used < lim; i++) {
                VkBindingInfo *b = &p->binds[i];
                if (b->type != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) continue;
                int pri = (b->binding >= 1 && b->binding < 17) ? 0
                        : (b->binding == 0 || b->binding == CBPATCH_BUFFER_INDEX) ? 1 : 2;
                if (pri != pass) continue;
                b->type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
                used++;
            }
    }
#endif
    p->layout = make_layout(p, 2, VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_FRAGMENT_BIT);
    atomic_fetch_add(&stat_compiles, 1);
    atomic_fetch_add(&live_programs, 1);
    if (from_meta) atomic_fetch_add_explicit(&stat_meta_hits, 1, memory_order_relaxed);
    signal_build_done(&p->state, p->vs && p->fs ? 1 : 2);
}

static void compile_program(void *arg) {
    Prog *p = arg;
    if (atomic_load_explicit(&jobs_abort, memory_order_acquire)) { signal_build_done(&p->state, 2); return; }  // (jobs_drain)
    size_t nv = 0, nf = 0;
    uint64_t vs_h = 0, fs_h = 0;
    uint32_t *sv = vk_glsl_to_spirv_ex(p->vi->msl, STAGE_VERTEX, "vs", &nv, &vs_h);
    uint32_t *sf = sv ? vk_glsl_to_spirv_ex(p->fi->msl, STAGE_FRAGMENT, "fs", &nf, &fs_h) : NULL;
    if (sv && sf && vs_h && fs_h && !atomic_load_explicit(&jobs_abort, memory_order_acquire) && meta_cache_on()) {
        // (BOTWRecomp b4e80e7) the stages' metadata beside their SPIR-V: the next run skips the translation (keys: translate_program)
        vk_shader_cache_ensure_dirs();
        if (p->meta_key_ok[0]) mw_meta_store("cache/spirv", p->meta_h1[0], p->meta_h2[0], STAGE_VERTEX, p->vi, vs_h, nv, p->vs_uses_vid, 1);
        if (p->meta_key_ok[1]) mw_meta_store("cache/spirv", p->meta_h1[1], p->meta_h2[1], STAGE_FRAGMENT, p->fi, fs_h, nf, false, p->fs_gather);
    }
    compile_program_from_spirv(p, sv, nv, sf, nf, false);
}

#ifdef __ANDROID__
static uint64_t hmix(uint64_t h, const void *p, size_t n);  // (below; LARECOMP_DUMP_FS)
#endif

#ifdef __ANDROID__
// The structured control flow (maxwell_structured) unless LARECOMP_NO_STRUCTURE - and not on Qualcomm's own driver,
// whose shader compiler crashed on it inside vkCreateGraphicsPipelines (libllvm-qgl, 2026-10-16: the overworld) -
// LARECOMP_STRUCTURE=1 there anyway
static bool structure_on(void) {
    static int on = -1;
    if (on < 0) {
        extern bool vk_driver_is_qualcomm(void);
        on = !getenv("LARECOMP_NO_STRUCTURE") && (!vk_driver_is_qualcomm() || getenv("LARECOMP_STRUCTURE"));
        if (!on && vk_driver_is_qualcomm()) LOG("[vk] Qualcomm's driver: shaders keep their branch state machine (its compiler)\n");
    }
    return on;
}
#endif

// Qualcomm's driver with the structured control flow (LARECOMP_STRUCTURE=1): its compiler crashed on a shader whose
// structured form has a GLSL switch (a jump table) - those keep their state machine there. LARECOMP_QCOM_SWITCH=1: not.
static bool qcom_no_switch(void) {
    static int on = -1;
    if (on < 0) {
        extern bool vk_driver_is_qualcomm(void);
        on = vk_driver_is_qualcomm() && !getenv("LARECOMP_QCOM_SWITCH");
    }
    return on;
}

#ifdef __ANDROID__
static bool cbwin_wanted(void);  // (below gmem_placed)
#endif

#ifdef __ANDROID__
// (BOTWRecomp b4e80e7) The translator's switches for one translation, gathered in one place: translate_program applies
// them to the maxwell_* globals and the .smeta keys hash them, so what a key covers is what the translation used.
// The most turns of a shader's structured loops, all together (translate.c): Mali by default, whose GPU hung in some
// sessions (#90 #119 #123: submissions that never finish). LARECOMP_LOOP_GUARD=<n> on any GPU (0: none)
extern unsigned maxwell_loop_guard;
static uint32_t loop_guard(void) {
    static long guard = -1;
    if (guard < 0) {
        const char *v = getenv("LARECOMP_LOOP_GUARD");
        long n = v ? atol(v) : g_vk.props.vendorID == 0x13B5 ? 100000 : 0;
        guard = n < 0 || n > 0xffffff ? 0 : n;
    }
    maxwell_loop_guard = (unsigned)guard;
    return (uint32_t)guard;
}
// (maxwell_cb1_opaque, shader.h) Arm's proprietary drivers r42-r47, whose compiler gets `(x << 2) >> 4` wrong (erratum
// 3787671): 17 of 1222 TOTK shaders have that pair, each in an indexed read of cbuf 1 (the jump tables').
// LARECOMP_CB1_OPAQUE=0 / 1: off / on any GPU
static bool cb1_opaque(void) {
    static int on = -1;
    if (on < 0) {
        extern int vk_driver_arm_major(void);
        const char *e = getenv("LARECOMP_CB1_OPAQUE");
        int r = vk_driver_arm_major();
        on = e ? atoi(e) != 0 : r >= 42 && r <= 47;
        if (on) LOG("[vk] shaders: constant tables' offsets hidden from the compiler (driver r%d)\n", r);
    }
    return on > 0;
}
// (maxwell_finite_position, shader.h) LARECOMP_FINITE_POSITION=1: on (any GPU). Off by default: a triangle with one
// such vertex and two good ones becomes a huge one across the view - with MaliSX2 0.6.2 on a Mali-G68 the world was a
// flat green; Arm's r32p1 showed no difference with it on or off (12/12).
static bool finite_position(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("LARECOMP_FINITE_POSITION");
        on = e ? atoi(e) != 0 : 0;
        if (on) LOG("[vk] shaders: vertex positions with a NaN moved out of the view\n");
    }
    return on > 0;
}
static void trans_cfg_get(MwTransCfg *c) {
    memset(c, 0, sizeof *c);
    uint32_t f = 0, e = 0;
    if (!g_vk.shader_int64 || g_settings.shader_int32 || getenv("LARECOMP_VK_INT32") != NULL) f |= MW_TF_NO_INT64;
    if (gcopy_mode || gwin_mode) f |= MW_TF_GMEM_MAP_ALL;
    if (gmem_bda != 0) f |= MW_TF_GMEM_BDA | MW_TF_GMEM_BDA_SAFE;
    if (gmem_bda != 0 && g_vk.host_import) f |= MW_TF_GMEM_BDA_COMPUTE;  // (Mali only: Turnip keeps the gfast_ copy)
    if (gmem_bda != 0 && hch_size) f |= MW_TF_GMEM_CHUNKS | (uint32_t)(__builtin_ctzll(hch_size) - 2) << 16;
    if (gcopy_mode && !getenv("LARECOMP_NO_GMISS")) f |= MW_TF_GMEM_MISS_LOG;
    if (!getenv("LARECOMP_BRX_ALL_LABELS")) f |= MW_TF_BRX_WINDOW;
    if (!getenv("LARECOMP_DYN_STACKS")) f |= MW_TF_STATIC_STACKS;
    if (structure_on()) f |= MW_TF_STRUCTURED;
    if (!getenv("LARECOMP_NO_STRUCT_SKIPS")) f |= MW_TF_STRUCT_SKIPS;
    if (!getenv("LARECOMP_NO_GFIND_CACHE")) f |= MW_TF_GFIND_CACHE;
    if (qcom_no_switch()) {
        f |= MW_TF_NO_SWITCH;
        if (!getenv("LARECOMP_QCOM_LOCAL")) f |= MW_TF_NO_LOCAL_STRUCT;
    }
    if (!getenv("LARECOMP_BITWISE_HALF")) f |= MW_TF_NATIVE_HALF;
    if (!getenv("LARECOMP_SAFE_MATH")) f |= MW_TF_FAST_MINMAX;
    if (cbwin_wanted()) f |= MW_TF_CB_WINDOW;
    if (cb1_opaque()) f |= MW_TF_CB1_OPAQUE;
    if (finite_position()) f |= MW_TF_FINITE_POS;
    {   // Mali r49p1 (Arm driver major 49: issue #193): state machines as if / else chains, long straight-line cases
        // split (its compiler never returned from a few 100 KB state-machine shaders of TOTK's heat scenes). Other
        // Arm drivers didn't stall; they keep `switch`. LARECOMP_STATE_IFCHAIN / _SPLIT=1 / 0: on / off any driver
        const char *e1 = getenv("LARECOMP_STATE_IFCHAIN"), *e2 = getenv("LARECOMP_STATE_SPLIT"),
                   *e3 = getenv("LARECOMP_STATE_IADD");  // (PR #215 review: each transform testable alone)
        extern int vk_driver_arm_major(void);
        int r49 = vk_driver_arm_major() == 49;
        // [measured on Redmi K Pad at Yunobo HQ cave, #193] IFCHAIN and SPLIT together get past the freeze;
        // SPLIT alone, IFCHAIN alone, SPLIT+IADD and IADD alone still hang the r49 compiler there -> on by default:
        // IFCHAIN + SPLIT; the plain IADD32I is not needed there and stays opt-in (=1) for testing.
        if (e1 ? atoi(e1) != 0 : r49) f |= MW_TF_STATE_IFCHAIN;
        if (e2 ? atoi(e2) != 0 : r49) f |= MW_TF_STATE_SPLIT;
        if (e3 ? atoi(e3) != 0 : 0) f |= MW_TF_IADD32_PLAIN;
    }
    if (getenv("LARECOMP_VK_OPT") != NULL) f |= MW_TF_VK_OPT;
    // (translate.c's own getenv switches)
    if (getenv("LARECOMP_NO_VS_SNAP")) e |= MW_TE_NO_VS_SNAP;
    if (getenv("LARECOMP_FS_SNAP")) e |= MW_TE_FS_SNAP;
    if (getenv("LARECOMP_NO_GATHER_SNAP")) e |= MW_TE_NO_GATHER_SNAP;
    if (getenv("LARECOMP_NO_GATHER_DREF_ROUND")) e |= MW_TE_NO_GATHER_DREF;
    if (getenv("LARECOMP_NO_TXD")) e |= MW_TE_NO_TXD;
    if (getenv("LARECOMP_NO_BANK2")) e |= MW_TE_NO_BANK2;
    if (getenv("LARECOMP_NO_DISCARD")) e |= MW_TE_NO_DISCARD;
    if (loop_guard()) e |= MW_TE_LOOP_GUARD | loop_guard() << 8;
    c->flags = f;
    c->env_flags = e;
    c->subgroup_stages = g_vk.subgroup_stages;
    c->miss_stages = getenv("LARECOMP_GMISS_STAGES") ? (uint32_t)strtoul(getenv("LARECOMP_GMISS_STAGES"), NULL, 0) : ~0u;  // (a test: which stages log misses - 1 vertex, 2 fragment, 32 compute)
    c->txd_order = getenv("LARECOMP_TXD_ORDER") ? (uint32_t)atoi(getenv("LARECOMP_TXD_ORDER")) : 0;
    c->vk_api = g_vk.api ? g_vk.api : VK_API_VERSION_1_3;
    c->gmem_base = HEAP_BASE;
    c->gmem_size = HEAP_MAX;
}

static void trans_cfg_apply(const MwTransCfg *c) {
    maxwell_gmem_base = c->gmem_base;
    maxwell_gmem_size = c->gmem_size;
    maxwell_no_int64 = (c->flags & MW_TF_NO_INT64) != 0;
    maxwell_subgroup_stages = c->subgroup_stages;
    maxwell_gmem_map_all = (c->flags & MW_TF_GMEM_MAP_ALL) != 0;
    maxwell_gmem_bda = (c->flags & MW_TF_GMEM_BDA) != 0;
    maxwell_gmem_bda_compute = (c->flags & MW_TF_GMEM_BDA_COMPUTE) != 0;
    maxwell_gmem_chunk_shift = c->flags & MW_TF_GMEM_CHUNKS ? (int)(c->flags >> 16 & 31) : 0;
    maxwell_gmem_miss_log = (c->flags & MW_TF_GMEM_MISS_LOG) != 0;
    maxwell_gmem_miss_stages = c->miss_stages;
    maxwell_brx_window = (c->flags & MW_TF_BRX_WINDOW) != 0;
    maxwell_static_stacks = (c->flags & MW_TF_STATIC_STACKS) != 0;
    maxwell_structured = (c->flags & MW_TF_STRUCTURED) != 0;
    maxwell_struct_skips = (c->flags & MW_TF_STRUCT_SKIPS) != 0;
    maxwell_gfind_cache = (c->flags & MW_TF_GFIND_CACHE) != 0;
    maxwell_no_switch = (c->flags & MW_TF_NO_SWITCH) != 0;
    maxwell_no_local_struct = (c->flags & MW_TF_NO_LOCAL_STRUCT) != 0;
    maxwell_native_half = (c->flags & MW_TF_NATIVE_HALF) != 0;
    maxwell_fast_minmax = (c->flags & MW_TF_FAST_MINMAX) != 0;
    maxwell_cb_window = (c->flags & MW_TF_CB_WINDOW) != 0;
    maxwell_cb1_opaque = (c->flags & MW_TF_CB1_OPAQUE) != 0;
    maxwell_finite_position = (c->flags & MW_TF_FINITE_POS) != 0;
    maxwell_state_ifchain = (c->flags & MW_TF_STATE_IFCHAIN) != 0;
    maxwell_state_split = (c->flags & MW_TF_STATE_SPLIT) != 0;
    maxwell_iadd32_plain = (c->flags & MW_TF_IADD32_PLAIN) != 0;
}
#endif

// Persist the translation's metadata (.smeta, shader_meta_cache.h) beside the SPIR-V: a warm run skips maxwell_translate
// and shaderc. LARECOMP_NO_SMETA=1: off. Off too where the GLSL text is itself wanted or edited (LARECOMP_SAVE_MSL,
// LARECOMP_DUMP_FS, LARECOMP_SHADER_SUBST), without the SPIR-V cache and with the translator's debug captures.
static bool meta_cache_on(void) {
#ifdef __ANDROID__
    static _Atomic int on = -1;
    int v = atomic_load_explicit(&on, memory_order_relaxed);
    if (v < 0) {
        const char *off = getenv("LARECOMP_NO_SMETA");
        v = !(off && atoi(off) != 0) && !getenv("LARECOMP_VK_NO_SPIRV_CACHE") && !getenv("LARECOMP_SAVE_MSL") &&
            !getenv("LARECOMP_DUMP_FS") && !getenv("LARECOMP_SHADER_SUBST");
        atomic_store_explicit(&on, v, memory_order_relaxed);
    }
    return v && !maxwell_dbg_code && !maxwell_dbg_vs;
#else
    return false;
#endif
}

static void translate_program(void *arg) {
    Prog *p = arg;
    if (atomic_load_explicit(&jobs_abort, memory_order_acquire)) { signal_build_done(&p->state, 2); return; }  // (jobs_drain)
    pthread_mutex_lock(&translate_lock);
    maxwell_gmem_base = HEAP_BASE;
    maxwell_gmem_size = HEAP_MAX;
#ifdef __ANDROID__
    MwTransCfg cfg;
    trans_cfg_get(&cfg);
    trans_cfg_apply(&cfg);
#endif
    p->vi = maxwell_translate_bounded((const uint8_t *)(uintptr_t)p->code[0], p->cmax[0], p->const_bytes[0], STAGE_VERTEX, &p->vkey);
    if (p->vi->msl) {
        p->fkey.vs_out_mask = p->vi->out_mask;
        p->fi = maxwell_translate_bounded((const uint8_t *)(uintptr_t)p->code[1], p->cmax[1], p->const_bytes[1], STAGE_FRAGMENT, &p->fkey);
        p->fs_out_mask = p->fi ? p->fi->out_mask : 0;
    }
    pthread_mutex_unlock(&translate_lock);
    if (!p->vi->msl) {
        LOG("[shader] VS translate failed: %s (code %llx)\n", p->vi->error, (unsigned long long)p->code[0]);
        signal_build_done(&p->state, 2);
        return;
    }
    if (!p->fi->msl) {
        LOG("[shader] FS translate failed: %s\n", p->fi->error);
        signal_build_done(&p->state, 2);
        return;
    }
    if (p->vkey.perf & MW_PERF_VSTRIM) maxwell_trim_outputs(p->vi, p->fi->attr_mask);  // (what the fragment shader reads)
#ifdef __ANDROID__
    {   // LARECOMP_DUMP_FS=<fs hash, as [gpuprof] / [fshash] / [wdraw] print it>[,...]: those fragment shaders' GLSL
        // (and their vertex shaders') to build/fs_<hash>.glsl (LARECOMP_DEBUG_DIR's folder if set), to look at
        const char *want = getenv("LARECOMP_DUMP_FS");
        uint64_t h = hmix(1469598103934665603ull, (const void *)(uintptr_t)(p->code[1] + 0x30), 0x200);
        // (=txd: every one with a TXD - textureGrad - in it)
        bool match = want && !strcmp(want, "txd") && strstr(p->fi->msl, "textureGrad");
        for (const char *e = want; e && *e && !match && strcmp(want, "txd");) {
            char *end;
            match = strtoull(e, &end, 16) == h;
            if (*end != ',') break;
            e = end + 1;
        }
        if (match) {
            char path[1100];
            snprintf(path, sizeof path, "%s/fs_%016llx_vs%llx.glsl",  // (one per vertex shader it goes with)
                     getenv("LARECOMP_DEBUG_DIR") ? getenv("LARECOMP_DEBUG_DIR") : "build", (unsigned long long)h,
                     (unsigned long long)p->code[0]);
            FILE *f = fopen(path, "wb");
            if (f) {
                fprintf(f, "// fragment shader %016llx (code %llx)\n%s\n// ---- vertex shader (code %llx)\n%s\n",
                        (unsigned long long)h, (unsigned long long)p->code[1], p->fi->msl, (unsigned long long)p->code[0], p->vi->msl);
                fclose(f);
                LOG("[shader] dumped %s\n", path);
            }
        }
    }
    subst_glsl(p->vi, p->code[0], "vs");
    subst_glsl(p->fi, p->code[1], "fs");
#endif
    p->vs_uses_vid = strstr(p->vi->msl, "gl_VertexIndex") != NULL;
    if (p->vi->writes_layer) {  // (diagnosis: a layered draw - into a 3D or array target - lands in one slice here)
        static int n;
        if (n++ < 20) LOG("[shader] vertex shader %llx writes the layer / viewport index: dropped\n", (unsigned long long)p->code[0]);
    }
    save_glsl(p->vi->msl, p->code[0], "vs");
    save_glsl(p->fi->msl, p->code[1], "fs");
    {   // the fragment stage's first gathered texture now (up_fix; was looked up at the first scaled draw): the .smeta file keeps it, the GLSL isn't there then
        const char *g = strstr(p->fi->msl, "textureGather(t");
        int slot = g ? atoi(g + 15) : -1;
        p->fs_gather = slot >= 0 && slot < p->fi->ntex && slot < 64 ? (uint8_t)(2 + slot) : 1;
    }
    if (p->fetch_n) {  // (LARECOMP_FEEDBACK_INPUT_ATT: the variant - those textures read as input attachments; refused: the draws keep the pass end)
        char why[200];
        char *g = glsl_input_att(p->fi->msl, p->fetch_slot, p->fetch_att, p->fetch_n, why, sizeof why);
        if (!g) {
            LOG("[shader] fs %llx: not readable as input attachments: %s\n", (unsigned long long)p->code[1], why);
            signal_build_done(&p->state, 2);
            return;
        }
        free(p->fi->msl);
        p->fi->msl = g;
    }
#ifdef __ANDROID__
    // (MW_PERF_VSTRIM: the vertex stage's text depends on the fragment stage it goes with - not under its own key)
    if (meta_cache_on() && !(p->vkey.perf & MW_PERF_VSTRIM) && !p->fetch_n) {  // (variants write no .smeta; the keys of what was just translated, by the same switches - cfg - and the shader bytes now)
        p->meta_key_ok[0] = mw_stage_key((const uint8_t *)(uintptr_t)p->code[0], p->cmax[0], p->const_bytes[0], STAGE_VERTEX, &p->vkey,
                                         &cfg, MW_TRANSLATOR_ID, &p->meta_h1[0], &p->meta_h2[0]);
        p->meta_key_ok[1] = mw_stage_key((const uint8_t *)(uintptr_t)p->code[1], p->cmax[1], p->const_bytes[1], STAGE_FRAGMENT, &p->fkey,
                                         &cfg, MW_TRANSLATOR_ID, &p->meta_h1[1], &p->meta_h2[1]);
        atomic_fetch_add_explicit(&stat_meta_misses, 1, memory_order_relaxed);
    }
#endif
    run_job_ex(compile_program, p, atomic_load_explicit(&p->urgent, memory_order_relaxed) != 0);
}

#ifdef __ANDROID__
// (BOTWRecomp b4e80e7) A warm program: both stages' metadata from their .smeta files and their SPIR-V from the cache, no
// translation, no shaderc; anything missing, short, corrupt or from another key - translate_program as before. The vertex
// stage's key is in p->meta_*[0] (get_program); the fragment stage's depends on the varyings the vertex stage writes.
static void prog_fast_or_translate(void *arg) {
    Prog *p = arg;
    if (atomic_load_explicit(&jobs_abort, memory_order_acquire)) { signal_build_done(&p->state, 2); return; }  // (jobs_drain)
    ShaderInfo *vi = NULL, *fi = NULL;
    uint32_t *sv = NULL, *sf = NULL;
    size_t nv = 0, nf = 0, vn = 0, fn = 0;
    uint64_t vs_h = 0, fs_h = 0;
    bool vid = false;
    uint8_t gather = 1;
    MwTransCfg cfg;
    trans_cfg_get(&cfg);
    if (!p->meta_key_ok[0])
        p->meta_key_ok[0] = mw_stage_key((const uint8_t *)(uintptr_t)p->code[0], p->cmax[0], p->const_bytes[0], STAGE_VERTEX, &p->vkey,
                                         &cfg, MW_TRANSLATOR_ID, &p->meta_h1[0], &p->meta_h2[0]);
    if (p->meta_key_ok[0]) vi = mw_meta_load("cache/spirv", p->meta_h1[0], p->meta_h2[0], STAGE_VERTEX, &vs_h, &vn, &vid, NULL);
    if (vi) {
        ShaderKey fkey = p->fkey;
        fkey.vs_out_mask = vi->out_mask;
        if (mw_stage_key((const uint8_t *)(uintptr_t)p->code[1], p->cmax[1], p->const_bytes[1], STAGE_FRAGMENT, &fkey, &cfg,
                         MW_TRANSLATOR_ID, &p->meta_h1[1], &p->meta_h2[1])) {
            p->meta_key_ok[1] = true;
            fi = mw_meta_load("cache/spirv", p->meta_h1[1], p->meta_h2[1], STAGE_FRAGMENT, &fs_h, &fn, NULL, &gather);
        }
    }
    if (vi && fi) {
        sv = vk_spirv_load_cached(vs_h, &nv);
        sf = sv ? vk_spirv_load_cached(fs_h, &nf) : NULL;
        if (sv && sf && nv == vn && nf == fn) {
            if (atomic_load_explicit(&jobs_abort, memory_order_acquire)) {
                free(sv); free(sf); maxwell_free(vi); maxwell_free(fi);
                signal_build_done(&p->state, 2);
                return;
            }
            p->vi = vi;
            p->fi = fi;
            p->fkey.vs_out_mask = vi->out_mask;
            p->fs_out_mask = fi->out_mask;
            p->vs_uses_vid = vid;
            p->fs_gather = gather;
            if (vi->writes_layer) {  // (as translate_program)
                static int n;
                if (n++ < 20) LOG("[shader] vertex shader %llx writes the layer / viewport index: dropped\n", (unsigned long long)p->code[0]);
            }
            compile_program_from_spirv(p, sv, nv, sf, nf, true);
            return;
        }
    }
    free(sv);
    free(sf);
    maxwell_free(vi);
    maxwell_free(fi);
    run_translate_ex(translate_program, p, atomic_load_explicit(&p->urgent, memory_order_relaxed) != 0);
}
#endif

// Growable (object_cache.h, from BOTWRecomp 848e08c): the fixed 4096-entry table's probe never ended once full.
static VkObjectCache prog_cache;
static Prog *last_prog;  // (get_program's: the previous draw's - file scope, cleared when programs are freed)

static Prog *prog_used(Prog *p) {
    p->used_s = g_exec_s, p->used_seq = vk_pending_seq();  // (prog_evict)
    return p;
}

static Prog *get_program(NvnProgram *np, ShaderKey *vkey, ShaderKey *fkey, bool urgent) {
    if (!(np->stage_mask & 1) || !(np->stage_mask & 2)) return NULL;
    // (the previous draw's program and keys again - most draws: no hashing; the code addresses are part of it, as
    // the program object can be reused for other code)
    static NvnProgram *last_np;
    static uint64_t last_code[2];
    static ShaderKey last_vkey, last_fkey;
    if (last_prog && np == last_np && last_code[0] == np->stages[0].code_addr && last_code[1] == np->stages[1].code_addr &&
        !memcmp(vkey, &last_vkey, sizeof *vkey) && !memcmp(fkey, &last_fkey, sizeof *fkey)) {
        if (urgent && !atomic_load_explicit(&last_prog->state, memory_order_acquire))
            atomic_store_explicit(&last_prog->urgent, 1, memory_order_relaxed);
        return prog_used(last_prog);
    }
    last_np = np, last_code[0] = np->stages[0].code_addr, last_code[1] = np->stages[1].code_addr;
    last_vkey = *vkey, last_fkey = *fkey;
    uint64_t h = 0xcbf29ce484222325ull;
    for (int i = 0; i < 2; i++) { uint64_t a = np->stages[i].code_addr; for (int k = 0; k < 8; k++) { h ^= (a >> (k * 8)) & 0xFF; h *= 0x100000001B3ull; } }
    h = hash_words(h, vkey, sizeof *vkey);  // (8 bytes a step: the table is in memory only)
    for (int i = 0; i < 8; i++) { h ^= fkey->rt_kind[i]; h *= 0x100000001B3ull; }
#ifdef __ANDROID__
    if (fkey->no_ds_write) { h ^= 0xE1; h *= 0x100000001B3ull; }  // (keys without it hash as before)
#endif
    if (!h) h = 1;
    VkObjectEntry *entry = vk_object_slot(&prog_cache, h);
    if (entry->object) {
        Prog *hit_p = entry->object;
        if (urgent && !atomic_load_explicit(&hit_p->state, memory_order_acquire))
            atomic_store_explicit(&hit_p->urgent, 1, memory_order_relaxed);
        return prog_used(last_prog = hit_p);
    }
    Prog *p = calloc(1, sizeof *p);
    if (urgent) atomic_store_explicit(&p->urgent, 1, memory_order_relaxed);
    last_prog = prog_used(p);
    entry->object = p;
    for (int i = 0; i < 2; i++) {
        p->code[i] = np->stages[i].code_addr;
        p->cmax[i] = np->stages[i].const_offset ? np->stages[i].const_offset : 0x10000;
        p->const_bytes[i] = np->stages[i].const_offset ? np->stages[i].const_size : 0;
    }
    p->vkey = *vkey;
    p->fkey = *fkey;
#ifdef __ANDROID__
    if (meta_cache_on() && !(vkey->perf & MW_PERF_VSTRIM)) {  // (a .smeta file for its vertex stage: a build job, not the translator's queue - the fast path, or the translation after it)
        MwTransCfg cfg;
        trans_cfg_get(&cfg);
        p->meta_key_ok[0] = mw_stage_key((const uint8_t *)(uintptr_t)p->code[0], p->cmax[0], p->const_bytes[0], STAGE_VERTEX, &p->vkey,
                                         &cfg, MW_TRANSLATOR_ID, &p->meta_h1[0], &p->meta_h2[0]);
        if (p->meta_key_ok[0] && mw_meta_exists("cache/spirv", p->meta_h1[0])) {
            run_job_ex(prog_fast_or_translate, p, urgent);
            return p;
        }
    }
#endif
    run_translate_ex(translate_program, p, urgent);
    return p;
}

// (LARECOMP_FEEDBACK_INPUT_ATT) base's variant that reads its fragment textures slot[0..n) as input attachments of the colour
// targets att[0..n): in prog_cache under a hash of its own, always translated (no .smeta: neither read nor written, the
// normal program's caches stay as they are), never urgent - the draw that wants it keeps ending its pass until it is
// ready (state 1). NULL: no room, or the hash met another program.
static Prog *get_program_fetch(Prog *base, const uint8_t slot[4], const uint8_t att[4], int n) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (int i = 0; i < 2; i++) { uint64_t a = base->code[i]; for (int k = 0; k < 8; k++) { h ^= (a >> (k * 8)) & 0xFF; h *= 0x100000001B3ull; } }
    h = hash_words(h, &base->vkey, sizeof base->vkey);
    for (int i = 0; i < 8; i++) { h ^= base->fkey.rt_kind[i]; h *= 0x100000001B3ull; }
#ifdef __ANDROID__
    if (base->fkey.no_ds_write) { h ^= 0xE1; h *= 0x100000001B3ull; }
#endif
    h = (h ^ 0x1F3D5B79A4C6E8F1ull) * 0x100000001B3ull;  // (a variant's)
    for (int i = 0; i < n; i++) h = (h ^ ((uint64_t)slot[i] | (uint64_t)att[i] << 8 | (uint64_t)(i + 1) << 16)) * 0x100000001B3ull;
    if (!h) h = 1;
    VkObjectEntry *entry = vk_object_slot(&prog_cache, h);
    if (entry->object) {
        Prog *hit = entry->object;
        if (hit->fetch_n != n || memcmp(hit->fetch_slot, slot, (size_t)n) || memcmp(hit->fetch_att, att, (size_t)n) ||
            hit->code[0] != base->code[0] || hit->code[1] != base->code[1])
            return NULL;
        return prog_used(hit);
    }
    Prog *p = calloc(1, sizeof *p);
    if (!p) return NULL;
    entry->object = p;
    prog_used(p);
    for (int i = 0; i < 2; i++) p->code[i] = base->code[i], p->cmax[i] = base->cmax[i], p->const_bytes[i] = base->const_bytes[i];
    p->vkey = base->vkey;
    p->fkey = base->fkey;
    p->fetch_n = (uint8_t)n;
    memcpy(p->fetch_slot, slot, (size_t)n);
    memcpy(p->fetch_att, att, (size_t)n);
    char pairs[64] = "";
    for (int i = 0, l = 0; i < n && l < (int)sizeof pairs; i++)
        l += snprintf(pairs + l, sizeof pairs - (size_t)l, "%s%u->%u", i ? ", " : "", slot[i], att[i]);
    LOG("[vk] fs %016llx (code %llx): a variant reading %d texture%s as input attachment%s (slot->colour: %s)\n",
        (unsigned long long)g_cur_fs_hash, (unsigned long long)p->code[1], n, n > 1 ? "s" : "", n > 1 ? "s" : "", pairs);
    run_translate_ex(translate_program, p, false);
    return p;
}

// ================================================================== vertex formats / fixed function tables
static int attr_kind(uint32_t fmt) {
    switch (fmt) {
    case 0x03: case 0x08: case 0x0B: case 0x0F: case 0x14: case 0x17: case 0x1B: case 0x20: case 0x23:
    case 0x27: case 0x2C: case 0x2F: case 0x3E:
        return 2;
    case 0x04: case 0x09: case 0x0C: case 0x10: case 0x15: case 0x18: case 0x1C: case 0x21: case 0x24:
    case 0x28: case 0x2D: case 0x30:
        return 1;
    default: return 0;
    }
}

static VkFormat vertex_format(uint32_t f) {
    switch (f) {
    case 0x01: return VK_FORMAT_R8_UNORM;
    case 0x02: return VK_FORMAT_R8_SNORM;
    case 0x03: return VK_FORMAT_R8_UINT;
    case 0x04: return VK_FORMAT_R8_SINT;
    case 0x05: return VK_FORMAT_R16_SFLOAT;
    case 0x06: return VK_FORMAT_R16_UNORM;
    case 0x07: return VK_FORMAT_R16_SNORM;
    case 0x08: return VK_FORMAT_R16_UINT;
    case 0x09: return VK_FORMAT_R16_SINT;
    case 0x0A: return VK_FORMAT_R32_SFLOAT;
    case 0x0B: return VK_FORMAT_R32_UINT;
    case 0x0C: return VK_FORMAT_R32_SINT;
    case 0x0D: return VK_FORMAT_R8G8_UNORM;
    case 0x0E: return VK_FORMAT_R8G8_SNORM;
    case 0x0F: return VK_FORMAT_R8G8_UINT;
    case 0x10: return VK_FORMAT_R8G8_SINT;
    case 0x11: return VK_FORMAT_R16G16_SFLOAT;
    case 0x12: return VK_FORMAT_R16G16_UNORM;
    case 0x13: return VK_FORMAT_R16G16_SNORM;
    case 0x14: return VK_FORMAT_R16G16_UINT;
    case 0x15: return VK_FORMAT_R16G16_SINT;
    case 0x16: return VK_FORMAT_R32G32_SFLOAT;
    case 0x17: return VK_FORMAT_R32G32_UINT;
    case 0x18: return VK_FORMAT_R32G32_SINT;
    case 0x19: return VK_FORMAT_R8G8B8_UNORM;
    case 0x1A: return VK_FORMAT_R8G8B8_SNORM;
    case 0x1B: return VK_FORMAT_R8G8B8_UINT;
    case 0x1C: return VK_FORMAT_R8G8B8_SINT;
    case 0x1D: return VK_FORMAT_R16G16B16_SFLOAT;
    case 0x1E: return VK_FORMAT_R16G16B16_UNORM;
    case 0x1F: return VK_FORMAT_R16G16B16_SNORM;
    case 0x20: return VK_FORMAT_R16G16B16_UINT;
    case 0x21: return VK_FORMAT_R16G16B16_SINT;
    case 0x22: return VK_FORMAT_R32G32B32_SFLOAT;
    case 0x23: return VK_FORMAT_R32G32B32_UINT;
    case 0x24: return VK_FORMAT_R32G32B32_SINT;
    case 0x25: return VK_FORMAT_R8G8B8A8_UNORM;
    case 0x26: return VK_FORMAT_R8G8B8A8_SNORM;
    case 0x27: return VK_FORMAT_R8G8B8A8_UINT;
    case 0x28: return VK_FORMAT_R8G8B8A8_SINT;
    case 0x29: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case 0x2A: return VK_FORMAT_R16G16B16A16_UNORM;
    case 0x2B: return VK_FORMAT_R16G16B16A16_SNORM;
    case 0x2C: return VK_FORMAT_R16G16B16A16_UINT;
    case 0x2D: return VK_FORMAT_R16G16B16A16_SINT;
    case 0x2E: return VK_FORMAT_R32G32B32A32_SFLOAT;
    case 0x2F: return VK_FORMAT_R32G32B32A32_UINT;
    case 0x30: return VK_FORMAT_R32G32B32A32_SINT;
    case 0x3D: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    case 0x69: return VK_FORMAT_A2B10G10R10_SNORM_PACK32;
    case 0x3F: return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
    case 0x40: return VK_FORMAT_E5B9G9R9_UFLOAT_PACK32;
    // integer-to-float (NVN *_UI2F / *_I2F: the integer's value as a float, the shader reads floats) - Vulkan's
    // USCALED / SSCALED; none at 32 bits there: those are read as the integer's bits (none seen in BOTW)
    case 0x51: return VK_FORMAT_R8_USCALED;
    case 0x52: return VK_FORMAT_R8_SSCALED;
    case 0x53: return VK_FORMAT_R16_USCALED;
    case 0x54: return VK_FORMAT_R16_SSCALED;
    case 0x55: return VK_FORMAT_R32_UINT;
    case 0x56: return VK_FORMAT_R32_SINT;
    case 0x57: return VK_FORMAT_R8G8_USCALED;
    case 0x58: return VK_FORMAT_R8G8_SSCALED;
    case 0x59: return VK_FORMAT_R16G16_USCALED;
    case 0x5A: return VK_FORMAT_R16G16_SSCALED;
    case 0x5B: return VK_FORMAT_R32G32_UINT;
    case 0x5C: return VK_FORMAT_R32G32_SINT;
    case 0x5D: return VK_FORMAT_R8G8B8_USCALED;
    case 0x5E: return VK_FORMAT_R8G8B8_SSCALED;
    case 0x5F: return VK_FORMAT_R16G16B16_USCALED;
    case 0x60: return VK_FORMAT_R16G16B16_SSCALED;
    case 0x61: return VK_FORMAT_R32G32B32_UINT;
    case 0x62: return VK_FORMAT_R32G32B32_SINT;
    case 0x63: return VK_FORMAT_R8G8B8A8_USCALED;
    case 0x64: return VK_FORMAT_R8G8B8A8_SSCALED;
    case 0x65: return VK_FORMAT_R16G16B16A16_USCALED;
    case 0x66: return VK_FORMAT_R16G16B16A16_SSCALED;
    case 0x67: return VK_FORMAT_R32G32B32A32_UINT;
    case 0x68: return VK_FORMAT_R32G32B32A32_SINT;
    default: {
        static uint8_t told[256];
        if (!told[f & 255]++) LOG("[vk] vertex format nvn %#x not mapped: read as RGBA32F\n", f);
        return VK_FORMAT_R32G32B32A32_SFLOAT;
    }
    }
}

// 3-component 8/16-bit vertex formats aren't universally supported: read 4 components instead.
static VkFormat vertex_format_supported(VkFormat f) {
    static uint8_t known[256];  // 1 ok, 2 not
    uint32_t i = f < 256 ? f : 0;
    if (!known[i]) {
        VkFormatProperties p;
        vkGetPhysicalDeviceFormatProperties(g_vk.phys, f, &p);
        known[i] = (p.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT) ? 1 : 2;
    }
    if (known[i] == 1) return f;
    { static uint8_t told[256]; if (!told[i]++) LOG("[vk] vertex format %d unsupported: read as 4 components\n", f); }
    switch (f) {
    case VK_FORMAT_R8G8B8_UNORM: return VK_FORMAT_R8G8B8A8_UNORM;
    case VK_FORMAT_R8G8B8_SNORM: return VK_FORMAT_R8G8B8A8_SNORM;
    case VK_FORMAT_R8G8B8_UINT: return VK_FORMAT_R8G8B8A8_UINT;
    case VK_FORMAT_R8G8B8_SINT: return VK_FORMAT_R8G8B8A8_SINT;
    case VK_FORMAT_R16G16B16_SFLOAT: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case VK_FORMAT_R16G16B16_UNORM: return VK_FORMAT_R16G16B16A16_UNORM;
    case VK_FORMAT_R16G16B16_SNORM: return VK_FORMAT_R16G16B16A16_SNORM;
    case VK_FORMAT_R16G16B16_UINT: return VK_FORMAT_R16G16B16A16_UINT;
    case VK_FORMAT_R16G16B16_SINT: return VK_FORMAT_R16G16B16A16_SINT;
    case VK_FORMAT_R8G8B8_USCALED: return VK_FORMAT_R8G8B8A8_USCALED;
    case VK_FORMAT_R8G8B8_SSCALED: return VK_FORMAT_R8G8B8A8_SSCALED;
    case VK_FORMAT_R16G16B16_USCALED: return VK_FORMAT_R16G16B16A16_USCALED;
    case VK_FORMAT_R16G16B16_SSCALED: return VK_FORMAT_R16G16B16A16_SSCALED;
    default: return VK_FORMAT_R32G32B32A32_SFLOAT;
    }
}

static VkFormat dyn_vi_fmt(uint32_t fmt) { return vertex_format_supported(vertex_format(fmt)); }  // (dyn_vi.h; from BOTWRecomp 8146cfa)

// (ZERO_BINDING, PipeKey; vk_zero_binding.h) the highest binding the constant stream may take. LARECOMP_VK_ZERO_BINDING=16:
// binding 16 on any driver, as before 15/12.
#include "vk_zero_binding.h"
static uint32_t zero_binding_max(void) {
    static int zb = -1;
    if (zb < 0) {
        const char *e = getenv("LARECOMP_VK_ZERO_BINDING");
        uint32_t lim = g_vk.props.limits.maxVertexInputBindings;
        zb = (int)vk_zero_binding_max(lim, e && atoi(e) == 16);
        LOG("[vk-cap] vertex input bindings %u: unbound attributes' constant stream at %s%s\n", lim,
            zb == 16 ? "binding 16" : "the highest binding a draw leaves free", e ? " (LARECOMP_VK_ZERO_BINDING)" : "");
    }
    return (uint32_t)zb;
}


static VkBlendFactor blend_factor(uint8_t f) {
    switch (f) {
    case 1: return VK_BLEND_FACTOR_ZERO;
    case 2: return VK_BLEND_FACTOR_ONE;
    case 3: return VK_BLEND_FACTOR_SRC_COLOR;
    case 4: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case 5: return VK_BLEND_FACTOR_SRC_ALPHA;
    case 6: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 7: return VK_BLEND_FACTOR_DST_ALPHA;
    case 8: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case 9: return VK_BLEND_FACTOR_DST_COLOR;
    case 10: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case 11: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    case 0x10: return VK_BLEND_FACTOR_SRC1_COLOR;
    case 0x11: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR;
    case 0x12: return VK_BLEND_FACTOR_SRC1_ALPHA;
    case 0x13: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA;
    case 0x61: return VK_BLEND_FACTOR_CONSTANT_COLOR;
    case 0x62: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    case 0x63: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
    case 0x64: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    default: {
        static uint8_t warned[256];
        if (!warned[f]++) LOG("[vk] unknown blend factor %#x\n", f);
        return VK_BLEND_FACTOR_ONE;
    }
    }
}

static VkBlendOp blend_op(uint8_t e) {
    switch (e) {
    case 2: return VK_BLEND_OP_SUBTRACT;
    case 3: return VK_BLEND_OP_REVERSE_SUBTRACT;
    case 4: return VK_BLEND_OP_MIN;
    case 5: return VK_BLEND_OP_MAX;
    default: return VK_BLEND_OP_ADD;
    }
}

static VkCompareOp compare_fn(uint8_t f) {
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

static VkStencilOp stencil_op(uint8_t o) {
    switch (o) {
    case 2: return VK_STENCIL_OP_ZERO;
    case 3: return VK_STENCIL_OP_REPLACE;
    case 4: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
    case 5: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
    case 6: return VK_STENCIL_OP_INVERT;
    case 7: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
    case 8: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
    default: return VK_STENCIL_OP_KEEP;
    }
}

static int rt_kind(uint32_t f) {
    switch (f) {
    case 0x03: case 0x08: case 0x0B: case 0x0F: case 0x14: case 0x17: case 0x27: case 0x2C: case 0x2F: case 0x3E: return 2;
    case 0x04: case 0x09: case 0x0C: case 0x10: case 0x15: case 0x18: case 0x28: case 0x2D: case 0x30: return 1;
    default: return 0;
    }
}

// Colour target i's format as the draws write it: its view's, when the view names one. BOTW draws its BC4 noise volume
// through a view as RGBA16_UINT (a texel a block), TOTK a 32x32 BC4 texture so too; typed by the texture's own format
// (BC: float), the fragment shader wrote floats to an integer target - zero blocks on Mali (BOTWRecompAndroid bdbe389)
static uint32_t rt_format(int i) {
    return st.rt.has_cview[i] && (st.rt.cview[i].setmask & 4) ? st.rt.cview[i].format : st.rt.color[i]->format;
}

// The shader key's kind for an output into format f: rt_kind's, and on a Mali 5 / 6 (unsigned) and 7 / 8 (signed) for
// 16 / 8-bit integer components, so the fragment shader writes the register's low bits (translate.c) as NVIDIA's
// hardware stores them. Mali saturates a wider value instead: the BC4 blocks drawn through an RGBA16_UINT view (above)
// with bits above 16 left over (SavageWindRecomp 9950b9e, BOTWRecomp 86ac04d). Other GPUs: as before (their shaders and
// pipeline keys unchanged). LARECOMP_RT_NARROW=0 / 1: off / on any GPU.
static int rt_kind_key(uint32_t f) {
    int k = rt_kind(f);
    if (!k) return 0;
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("LARECOMP_RT_NARROW");
        on = e ? atoi(e) != 0 : g_vk.props.vendorID == 0x13B5;
    }
    if (!on) return k;
    switch (vk_format(f)) {
    case VK_FORMAT_R16_UINT: case VK_FORMAT_R16G16_UINT: case VK_FORMAT_R16G16B16_UINT: case VK_FORMAT_R16G16B16A16_UINT: return 5;
    case VK_FORMAT_R8_UINT: case VK_FORMAT_R8G8_UINT: case VK_FORMAT_R8G8B8_UINT: case VK_FORMAT_R8G8B8A8_UINT: return 6;
    case VK_FORMAT_R16_SINT: case VK_FORMAT_R16G16_SINT: case VK_FORMAT_R16G16B16_SINT: case VK_FORMAT_R16G16B16A16_SINT: return 7;
    case VK_FORMAT_R8_SINT: case VK_FORMAT_R8G8_SINT: case VK_FORMAT_R8G8B8_SINT: case VK_FORMAT_R8G8B8A8_SINT: return 8;
    default: return k;
    }
}

// ================================================================== graphics pipelines
// The draw's states set dynamically with extended dynamic state, baked into the pipeline where the driver lacks it
// (g_vk.eds false: Mali's older drivers); all zero otherwise, so the keys stay as they were. (Depth bias and primitive
// restart: as without extended dynamic state 2, PipeKey.prim_restart.) From LAS Recomp for Android (exec.c PipeFx).
typedef struct {
    uint8_t on, cull, ff, topo, dt, dw, dop, sten;
    uint8_t sop[2][4];  // per face: fail, pass, depth fail, compare
} PipeFx;

// Everything a pipeline bakes in, captured by value so it can be built on a worker thread.
// ZERO_BINDING: the constant stream unbound attributes read ((0, 0, 0, 1)). Binding 16 is past the last binding of a
// driver that allows 16 (maxVertexInputBindings, Arm's): there the stream goes in the highest binding the draw's own
// streams leave free (zero_binding_max), and the key records it as divisor[ZERO_BINDING] = binding + 1 (stream 16 unused
// then). MaliSX2 0.7.0 (Arm r44p1) on the Note 12's Mali-G68 read another attribute of such a draw wrong with binding 16
// - TOTK's Steward Construct parts' bone index (R8_UINT at byte 6), the hands drawn as huge blades across the view
// (15/12; the data was right, a shader with the index from elsewhere drew them in place); Arm's r32p1 got it right.
#define ZERO_BINDING 16
typedef struct {
    Prog *prog;
    VkFormat color[8], depth, stencil;
    uint32_t ncolor, samples;
    uint32_t attr_fmt[32], attr_off[32], attr_bind[32];
    uint32_t attr_mask;
    uint32_t stride[17], divisor[17], used_streams;
    uint8_t blend[8][8];
    uint8_t blend_on, a2c, topo_class, poly_fill, depth_clamp;
    uint8_t prim_restart;  // (no extended dynamic state 2 only: primitive restart is pipeline state then)
    uint32_t write_mask[8];
    PipeFx fx;
    uint8_t revz_rt;
    uint64_t revz_vs_rm, revz_fs_rm;
} PipeKey;

typedef struct {
    PipeKey k;
    uint64_t hash;
    VkPipeline pipe;
    _Atomic int state;   // 0 building, 1 ready, 2 failed
    uint32_t used_s;     // when it was last bound (g_exec_s: no clock read per draw, BOTWRecomp fd7ec98)
    uint64_t seq;        // and that submission (pipe_evict)
    bool evicted;        // its VkPipeline destroyed by pipe_evict: built again at its next use
    uint32_t bump_frame; // (build_bump) the frame its queued build last moved to the queue head
    uint32_t retry_s;    // (failed for lack of memory) built again at its first use from then on (g_exec_s), 0: never
    bool waited;         // (schedule_pipeline_build) a draw waits for this build (LARECOMP_TEST_BUILD_HANG counts those)
#ifdef __ANDROID__
    bool prewarmed;      // built ahead by pipeline_prewarm.inc, no draw has used it yet
#endif
} Pipe;
#ifdef __ANDROID__
static Pipe *pw_pending;  // (the prewarmed pipeline being built now; cleared where a pipeline is freed)
#endif
// A pipeline that failed for lack of memory (build_pipeline): pipe_evict frees the unused ones at once, whatever
// pipe_keep says, and the failed one is built again at its first use 5 s later (BOTWRecomp 2d825023, #520: before, the
// failure was for good - its draws dropped for the rest of the session, until the game crashed a few seconds later).
static _Atomic int pipe_oom;
static VkObjectCache pipe_cache;  // (growable, BOTWRecomp 848e08c: the fixed 8192-entry table's probe never ended once full)
static Pipe *last_pipeline;  // (draw_'s: the previous draw's, reused when nothing changed)

// Pipelines kept: on a Mali (and on low RAM) at most this many, the ones unused longest destroyed. Its driver keeps
// ~0.4 MB of the process's memory and a GPU mapping for each, and BOTW makes thousands over a long session: 5500
// pipelines, 2.3 GB of malloc and 61k memory mappings when a Mali-G720 crashed after ~30 minutes (#310, #316; the
// "fps drops after a while" reports). One unused for 30 s goes; built again (from the pipeline cache) at its next
// use, its draws skipped meanwhile as for a new one. LARECOMP_PIPE_KEEP=<n> (0: never).
static int pipe_keep(void) {
    static int keep = -1;
    if (keep < 0) {
        extern bool vk_low_ram(void);
        const char *e = getenv("LARECOMP_PIPE_KEEP");
        // (every GPU but Adreno's, BOTWRecomp a3db759: an Xclipse 530 reached 8165 pipelines and 1.6 GB of malloc in an
        // hour, BOTW #327)
        // (Mali with RAM to spare: 3800 - TOTK's towns use more than 1500, so those were destroyed and built again as
        // the camera turned, their draws skipped meanwhile: Lookout Landing, 6 minutes walking, 34,678 skipped draws
        // and 10 eviction rounds at 1500 against 22,291 and none at 3800, for +9% memory mappings (12,755) and +234 MB,
        // Pixel 9 Pro, 2026-11-27)
        // (RAM saving chosen by hand on a phone with 8 GB or more: 3800 too - #224's G68 (7516 MB) and #88's (11240 MB)
        // stayed at 1500 and destroyed 8742 and 5229 pipelines in their first 20 rounds of this, one every 10 s, the
        // ground among what was skipped meanwhile)
        long total_mb = 0;
        vk_low_ram_auto(&total_mb);
        keep = e ? atoi(e) : g_vk.props.vendorID == 0x13B5 && (!vk_low_ram() || total_mb >= 7000) ? 3800
                           : (g_vk.props.vendorID != 0x5143 || vk_low_ram()) ? 1500 : 0;
        if (keep > 0) LOG("[vk] pipelines kept: at most %d (the least recently used ones destroyed)\n", keep);
    }
    return keep;
}

static void pipe_evict(void) {
    static uint32_t next;
    int keep = pipe_keep();
    bool oom = atomic_exchange(&pipe_oom, 0) != 0;  // (out of memory: now, and down to 3/4 of the live ones)
    if (!oom && (keep <= 0 || g_exec_s < next)) return;
    next = g_exec_s + 10;  // (every 10 s)
    int live = 0;
    for (size_t i = 0; i < pipe_cache.capacity; i++) {
        Pipe *p = pipe_cache.entries[i].object;
        if (p && !p->evicted && atomic_load(&p->state) == 1) live++;
    }
    if (!oom && live <= keep) return;
    uint64_t done = vk_completed_seq();
    int target = oom ? live * 3 / 4 : keep * 4 / 5, gone = 0;
    // oldest first: two passes, the unused for 2 minutes, then for 30 s
    static const uint32_t ages[2] = {120, 30};  // (s)
    for (int pass = 0; pass < 2 && live > target; pass++) {
        uint32_t age = ages[pass];
        for (size_t i = 0; i < pipe_cache.capacity && live > target; i++) {
            Pipe *p = pipe_cache.entries[i].object;
            if (!p || p->evicted || p == last_pipeline || atomic_load(&p->state) != 1) continue;
            if (g_exec_s - p->used_s < age || p->seq > done) continue;
            vkDestroyPipeline(g_vk.dev, p->pipe, NULL);
            p->pipe = VK_NULL_HANDLE;
            atomic_store(&p->state, 0);
            p->evicted = true;
            atomic_fetch_sub(&live_gpipes, 1);  // (built again: counted again)
            live--, gone++;
        }
    }
    static int nlog;
    if (gone && nlog++ < 20) LOG("[vk] pipelines: %d unused ones destroyed, %d kept\n", gone, live);
}

// ---- freeing programs and their pipelines (render thread; nothing building with them, the GPU done with them).
// From BOTWRecomp 0780cb6. No drain of the worker queues is needed: a program whose state is 0 (translating or
// compiling) or that has a pipeline still building is never freed here - those jobs hold the object - it stays
// allocated (vk_exec_reset) or is tried again at the next check (prog_evict). A job's last act is its state store.
static void pipe_free(Pipe *pp) {
    if (pp == last_pipeline) last_pipeline = NULL;
#ifdef __ANDROID__
    if (pp == pw_pending) pw_pending = NULL;
#endif
    if (pp->pipe) {
        vkDestroyPipeline(g_vk.dev, pp->pipe, NULL);
        if (!pp->evicted && atomic_load(&pp->state) == 1) atomic_fetch_sub(&live_gpipes, 1);
    }
    free(pp);
}

// (a graphics program; compute ones: cs_free)
static void prog_free(Prog *p) {
    if (p == last_prog) last_prog = NULL;
    if (p->vs) vkDestroyShaderModule(g_vk.dev, p->vs, NULL);
    if (p->fs) vkDestroyShaderModule(g_vk.dev, p->fs, NULL);
    if (p->layout) {
        vkDestroyPipelineLayout(g_vk.dev, p->layout, NULL);
        atomic_fetch_sub(&live_programs, 1);  // (counted where compile_program made it)
    }
    for (int i = 0; i < 2; i++)
        if (p->set_layout[i]) vkDestroyDescriptorSetLayout(g_vk.dev, p->set_layout[i], NULL);
    maxwell_free(p->vi);
    maxwell_free(p->fi);
    free(p);
}

// Drops the entries whose object gone() says goes (the index rebuilt: lookups only on the render thread)
static void cache_drop(VkObjectCache *c, bool (*gone)(void *)) {
    VkObjectCache n = {0};
    for (size_t i = 0; i < c->capacity; i++) {
        VkObjectEntry e = c->entries[i];
        if (!e.key || (e.object && gone(e.object))) continue;
        vk_object_slot(&n, e.key)->object = e.object;
    }
    free(c->entries);
    *c = n;
}
static bool pipe_gone(void *o) { Pipe *pp = o; if (pp->k.prog->evict != 1) return false; pipe_free(pp); return true; }
static bool prog_gone(void *o) { Prog *p = o; if (p->evict != 1) return false; prog_free(p); return true; }

// Programs kept: like the pipelines (pipe_keep), on a Mali and on low RAM the ones unused for minutes are freed once
// more than this many are alive - their shader modules, layouts, translation and every pipeline made from them - and
// built again at their next use (its draws skipped meanwhile, as for a new one). They were never freed: 1513 after
// 30 minutes when a Mali-G720 closed at Android's memory mappings limit (BOTW #450). Checked with the pipelines,
// every 10 s. LARECOMP_PROG_KEEP=<n> (0: never), LARECOMP_PROG_AGE=<s> (a test).
static int prog_keep(void) {
    static int keep = -1;
    if (keep < 0) {
        const char *e = getenv("LARECOMP_PROG_KEEP");
        keep = e ? atoi(e) : pipe_keep() > 0 ? 1000 : 0;
        if (keep > 0) LOG("[vk] programs kept: at most %d (the ones unused for minutes freed)\n", keep);
    }
    return keep;
}

static void prog_evict(void) {
    static uint32_t next;
    int keep = prog_keep(), live = atomic_load(&live_programs);
    if (keep <= 0 || g_exec_s < next || live <= keep) return;
    next = g_exec_s + 10;  // (every 10 s)
    uint64_t done = vk_completed_seq();
    int target = keep * 4 / 5, freed = 0, fpipes = 0;
    static uint32_t ages[2];  // (s: oldest first, the unused for 10 minutes, then for 3 - LARECOMP_PROG_AGE=<s>: the
                              // second, a test of freeing and building again)
    if (!ages[0]) {
        const char *e = getenv("LARECOMP_PROG_AGE");
        ages[1] = e && atoi(e) > 0 ? (uint32_t)atoi(e) : 180;
        ages[0] = ages[1] > 600 ? ages[1] : 600;
        if (e) ages[0] = ages[1];
    }
    for (int pass = 0; pass < 2 && live > target; pass++) {
        int want = live - target, marked = 0;
        for (size_t i = 0; i < prog_cache.capacity; i++) {
            Prog *p = prog_cache.entries[i].object;
            if (!p) continue;
            p->evict = atomic_load(&p->state) == 1 && p != last_prog && g_exec_s - p->used_s >= ages[pass] && p->used_seq <= done;
        }
        // (a pipeline of its still building, or still in the GPU's hands, keeps it)
        for (size_t i = 0; i < pipe_cache.capacity; i++) {
            Pipe *pp = pipe_cache.entries[i].object;
            if (!pp || !pp->k.prog->evict) continue;
            if ((atomic_load(&pp->state) == 0 && !pp->evicted) || pp->seq > done) pp->k.prog->evict = 0;
        }
        for (size_t i = 0; i < prog_cache.capacity; i++) {  // (no more than needed)
            Prog *p = prog_cache.entries[i].object;
            if (p && p->evict) { if (marked < want) marked++; else p->evict = 0; }
        }
        if (!marked) continue;
        size_t np = pipe_cache.count;
        cache_drop(&pipe_cache, pipe_gone);
        fpipes += (int)(np - pipe_cache.count);
        cache_drop(&prog_cache, prog_gone);
        freed += marked, live -= marked;
    }
    static int nlog;
    if (freed && nlog++ < 20) LOG("[vk] programs: %d unused ones freed with %d pipeline keys, %d kept\n", freed, fpipes, live);
}

// 8 bytes a step (PipeKey is ~700 bytes, hashed per draw); in-memory tables only - hmix values are compared with
// stored constants (fragment-shader hashes) and must not change.
static uint64_t hash_words(uint64_t h, const void *p, size_t n) {
    const uint8_t *b = p;
    for (; n >= 8; n -= 8, b += 8) { uint64_t w; memcpy(&w, b, 8); h = (h ^ w) * 0x9E3779B97F4A7C15ull; h ^= h >> 29; }
    for (; n; n--, b++) { h = (h ^ *b) * 0x100000001B3ull; }
    return h ^ (h >> 32);
}

static uint64_t hmix(uint64_t h, const void *p, size_t n) {
    const uint8_t *b = p;
    for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 0x100000001B3ull; }
    return h;
}

static VkPrimitiveTopology topo_class_base(uint8_t c) {
    return c == 0 ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST : c == 1 ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
}

// Fragment shaders with nothing to do (from Swap2-Native's DM_VK_FS_ELIDE, after Erick's Ocarina fork): a draw whose
// colour writes are all masked (or that has no colour target) and whose fragment shader has no other effect - no
// discard, no depth write, no memory store - gets a pipeline without it: depth-only passes, shadow maps and depth
// pre-passes, which NVN games draw with a fragment shader bound and the colour masked. Depth tests and writes and
// occlusion counts come from the rasterized depth alone, as with the shader; a tiler saves the shader's work. Not with
// alpha to coverage. LARECOMP_FS_ELIDE=1 / 0: on / off; by default on Mali (vendor 0x13B5) only.
_Atomic uint64_t stat_fs_elided;
static bool fs_elide(const PipeKey *k) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("LARECOMP_FS_ELIDE");
        on = e ? atoi(e) != 0 : g_vk.props.vendorID == 0x13B5;
    }
    const ShaderInfo *fi = k->prog->fi;
    if (!on || !fi || k->a2c || fi->writes_depth || fi->uses_discard || fi->uses_gmem_store) return false;
    for (uint32_t i = 0; i < k->ncolor; i++)
        if (k->write_mask[i]) return false;
    atomic_fetch_add(&stat_fs_elided, 1);
    return true;
}

// LARECOMP_TEST_BUILD_HANG=<n>[:<ms>] (test, #193): the n-th build of a pipeline a draw waits for sleeps <ms> (default
// 30000) before it starts, as a driver compile that hangs would - on the render thread the game stops for that long
// (LARECOMP_INLINE_BUILDS=1), on a helper thread the draw is skipped at the ceiling and the game goes on. With a fragment
// shader's address for <n> (0x24d329b00) every pipeline of that shader does: the ceiling's wait is once per shader.
static void test_build_hang(Pipe *pp) {
    static _Atomic long n = -1, ms;
    static _Atomic long seen;
    static _Atomic uint64_t fs;
    long want = atomic_load_explicit(&n, memory_order_relaxed);
    if (want < 0) {
        const char *e = getenv("LARECOMP_TEST_BUILD_HANG");
        long w = e ? atol(e) : 0;
        if (e && !strncmp(e, "0x", 2)) atomic_store_explicit(&fs, strtoull(e, NULL, 16), memory_order_relaxed), w = 1;
        const char *c = e ? strchr(e, ':') : NULL;
        atomic_store_explicit(&ms, c && atol(c + 1) > 0 ? atol(c + 1) : 30000, memory_order_relaxed);
        atomic_store_explicit(&n, want = w > 0 ? w : 0, memory_order_release);
    }
    if (!want) return;
    uint64_t f = atomic_load_explicit(&fs, memory_order_relaxed);
    if (f) {
        if (!pp->k.prog || pp->k.prog->code[1] != f) return;
        want = atomic_fetch_add_explicit(&seen, 1, memory_order_relaxed) + 1;
    } else if (!pp->waited || atomic_fetch_add_explicit(&seen, 1, memory_order_relaxed) + 1 != want) return;
    long t = atomic_load_explicit(&ms, memory_order_relaxed);
    LOG("[vk] LARECOMP_TEST_BUILD_HANG: pipeline build %ld (fs %llx) sleeps %ld ms on %s\n", want,
        (unsigned long long)(pp->k.prog ? pp->k.prog->code[1] : 0), t,
        g_render_build ? "the render thread" : g_helper_build ? "a helper thread" : "a worker");
    struct timespec ts = {t / 1000, (t % 1000) * 1000000L};
    while (nanosleep(&ts, &ts) && errno == EINTR) {}
}

static void build_pipeline(void *arg) {
    Pipe *pp = arg;
    if (atomic_load_explicit(&jobs_abort, memory_order_acquire)) { signal_build_done(&pp->state, 2); return; }  // (jobs_drain)
    test_build_hang(pp);
    PipeKey *k = &pp->k;
    VkSpecializationMapEntry vs_me[3], fs_me[3];
    uint32_t vs_d[3], fs_d[3];
    uint32_t vs_n = 0, fs_n = 0;
    if (k->revz_rt & 1u) {
        vs_me[vs_n] = (VkSpecializationMapEntry){3, vs_n * 4u, 4};
        vs_d[vs_n++] = 1u;
    }
    if (k->revz_vs_rm) {
        vs_me[vs_n] = (VkSpecializationMapEntry){4, vs_n * 4u, 4};
        vs_d[vs_n++] = (uint32_t)k->revz_vs_rm;
        vs_me[vs_n] = (VkSpecializationMapEntry){5, vs_n * 4u, 4};
        vs_d[vs_n++] = (uint32_t)(k->revz_vs_rm >> 32);
    }
    if (k->revz_rt & 2u) {
        fs_me[fs_n] = (VkSpecializationMapEntry){3, fs_n * 4u, 4};
        fs_d[fs_n++] = 1u;
    }
    if (k->revz_fs_rm) {
        fs_me[fs_n] = (VkSpecializationMapEntry){4, fs_n * 4u, 4};
        fs_d[fs_n++] = (uint32_t)k->revz_fs_rm;
        fs_me[fs_n] = (VkSpecializationMapEntry){5, fs_n * 4u, 4};
        fs_d[fs_n++] = (uint32_t)(k->revz_fs_rm >> 32);
    }
    VkSpecializationInfo vs_spec = {vs_n, vs_me, vs_n * 4u, vs_d};
    VkSpecializationInfo fs_spec = {fs_n, fs_me, fs_n * 4u, fs_d};
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = k->prog->vs, .pName = "main", .pSpecializationInfo = vs_n ? &vs_spec : NULL},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = k->prog->fs, .pName = "main", .pSpecializationInfo = fs_n ? &fs_spec : NULL}};
    VkVertexInputAttributeDescription va[32];
    VkVertexInputBindingDescription vb[17];
    VkVertexInputBindingDivisorDescriptionEXT vd[17];
    VkPipelineVertexInputDivisorStateCreateInfoEXT dvi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_EXT};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    if (!g_vk.dyn_vi) {  // (dynamic vertex input: no vertex input state here, vkCmdSetVertexInputEXT per draw) // (from BOTWRecomp 8146cfa)
        uint32_t na = 0, nb = 0, nd = 0;
        for (int i = 0; i < 32; i++)
            if (k->attr_mask & (1u << i)) va[na++] = (VkVertexInputAttributeDescription){(uint32_t)i, k->attr_bind[i], k->attr_fmt[i], k->attr_off[i]};
        for (uint32_t s = 0; s < 17; s++) {
            if (!(k->used_streams & (1u << s))) continue;
            bool inst = k->divisor[s] != 0;
            vb[nb++] = (VkVertexInputBindingDescription){s, k->stride[s], inst ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX};
            if (inst && k->divisor[s] > 1 && g_vk.divisor) vd[nd++] = (VkVertexInputBindingDivisorDescriptionEXT){s, k->divisor[s]};  // (KHR: the same structure)
        }
        dvi.vertexBindingDivisorCount = nd;
        dvi.pVertexBindingDivisors = vd;
        vi.pNext = nd ? &dvi : NULL;
        vi.vertexBindingDescriptionCount = nb;
        vi.pVertexBindingDescriptions = vb;
        vi.vertexAttributeDescriptionCount = na;
        vi.pVertexAttributeDescriptions = va;
    }
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = topo_class_base(k->topo_class), .primitiveRestartEnable = k->prim_restart};
    VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    // (no extended dynamic state 2: depth bias always on, "off" being a bias of zero - draw_ sets it either way)
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 .polygonMode = k->poly_fill ? VK_POLYGON_MODE_FILL : VK_POLYGON_MODE_LINE, .lineWidth = 1,
                                                 .depthClampEnable = k->depth_clamp, .depthBiasEnable = !g_vk.eds2};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = (VkSampleCountFlagBits)k->samples, .alphaToCoverageEnable = k->a2c};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState cba[8] = {0};
    for (uint32_t i = 0; i < k->ncolor; i++) {
        cba[i].colorWriteMask = k->write_mask[i];
        if ((k->blend_on >> i) & 1) {
            const uint8_t *b = k->blend[i];
            cba[i].blendEnable = VK_TRUE;
            cba[i].srcColorBlendFactor = blend_factor(b[1]);
            cba[i].dstColorBlendFactor = blend_factor(b[2]);
            cba[i].srcAlphaBlendFactor = blend_factor(b[3]);
            cba[i].dstAlphaBlendFactor = blend_factor(b[4]);
            cba[i].colorBlendOp = blend_op(b[5]);
            cba[i].alphaBlendOp = blend_op(b[6]);
        }
    }
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                              .attachmentCount = k->ncolor, .pAttachments = cba};
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                           .dynamicStateCount = NDYN, .pDynamicStates = DYN};
#ifdef __ANDROID__
    _Static_assert(sizeof DYN / sizeof DYN[0] < 20, "gdyn buffer too small for VK_DYNAMIC_STATE_VERTEX_INPUT_EXT");
    VkDynamicState gdyn[20];
    if (g_vk.dyn_vi) {  // (from BOTWRecomp 8146cfa)
        uint32_t ngdyn = NDYN;
        memcpy(gdyn, DYN, ngdyn * sizeof *gdyn);
        gdyn[ngdyn++] = VK_DYNAMIC_STATE_VERTEX_INPUT_EXT;
        dy.dynamicStateCount = ngdyn;
        dy.pDynamicStates = gdyn;
    }
#endif
    if (k->fx.on) {  // (no extended dynamic state: the draw's own, PipeFx)
        const PipeFx *x = &k->fx;
        ia.topology = (VkPrimitiveTopology)x->topo;
        rs.cullMode = x->cull;
        rs.frontFace = (VkFrontFace)x->ff;
        ds.depthTestEnable = x->dt;
        ds.depthWriteEnable = x->dw;
        ds.depthCompareOp = (VkCompareOp)x->dop;
        ds.stencilTestEnable = x->sten;
        ds.front = (VkStencilOpState){(VkStencilOp)x->sop[0][0], (VkStencilOp)x->sop[0][1], (VkStencilOp)x->sop[0][2], (VkCompareOp)x->sop[0][3]};
        ds.back = (VkStencilOpState){(VkStencilOp)x->sop[1][0], (VkStencilOp)x->sop[1][1], (VkStencilOp)x->sop[1][2], (VkCompareOp)x->sop[1][3]};
    }
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = k->ncolor,
                                        .pColorAttachmentFormats = k->color, .depthAttachmentFormat = k->depth,
                                        .stencilAttachmentFormat = k->stencil};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = fs_elide(k) ? 1u : 2u,
                                       .pStages = stages, .pVertexInputState = g_vk.dyn_vi ? NULL : &vi, .pInputAssemblyState = &ia,
                                       .pViewportState = &vs, .pRasterizationState = &rs, .pMultisampleState = &ms,
                                       .pDepthStencilState = &ds, .pColorBlendState = &cb, .pDynamicState = &dy,
                                       .layout = k->prog->layout};
    {   // (no dynamic rendering: against a compatible render pass, rpcompat.c)
        VkRenderPass crp = vk_rp_compat_ex(k->ncolor, k->color, k->depth, k->stencil, ms.rasterizationSamples, true);
        if (crp) pi.pNext = ri.pNext, pi.renderPass = crp;
    }
#ifdef __ANDROID__
    if (g_vk.exec_stats) pi.flags |= VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR;
    {   // LARECOMP_LOG_PIPE=1: each pipeline's shaders before the driver compiles them (a crash in its compiler: the
        // last line names the pair; their sources with LARECOMP_SAVE_MSL, build/glsl/<address>_vs|fs.glsl)
        static int logp = -1;
        if (logp < 0) logp = getenv("LARECOMP_LOG_PIPE") != NULL;
        if (logp) LOG("[pipe] compiling vs %llx fs %llx\n", (unsigned long long)k->prog->code[0], (unsigned long long)k->prog->code[1]);
    }
#endif
    uint64_t fp = vk_fp_host("a pipeline");  // (FPCR 0 around the compile: vk_fpenv.h)
    VkResult r = vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, &pp->pipe);
    vk_fp_put(fp);
    {   // LARECOMP_PIPE_FAIL_OOM=<n>: the n-th to (n+19)-th pipelines built fail once as out of device memory (a test of
        // the retry, BOTWRecomp 2d825023, #520; twenty, so some of them are drawn again)
        static long fail_at = -1;
        static _Atomic long built;
        if (fail_at < 0) fail_at = getenv("LARECOMP_PIPE_FAIL_OOM") ? atol(getenv("LARECOMP_PIPE_FAIL_OOM")) : 0;
        long nth = fail_at > 0 && r == VK_SUCCESS ? atomic_fetch_add(&built, 1) + 1 : 0;
        if (nth && nth >= fail_at && nth < fail_at + 20) {
            vkDestroyPipeline(g_vk.dev, pp->pipe, NULL);
            pp->pipe = VK_NULL_HANDLE;
            r = VK_ERROR_OUT_OF_DEVICE_MEMORY;
        }
    }
    if (r != VK_SUCCESS) {
        static int n;
        if (n++ < 10) LOG("[vk] pipeline creation failed: %d\n", r);
    }
#ifdef __ANDROID__
    if (r == VK_SUCCESS && g_vk.exec_stats) {  // (LARECOMP_SHADER_STATS) one line per compiled stage
        uint64_t fsh = hmix(1469598103934665603ull, (const void *)(uintptr_t)(k->prog->code[1] + 0x30), 0x200);
        VkPipelineInfoKHR pinfo = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INFO_KHR, .pipeline = pp->pipe};
        VkPipelineExecutablePropertiesKHR props[4];
        uint32_t ne = 4;
        for (uint32_t e = 0; e < 4; e++) props[e] = (VkPipelineExecutablePropertiesKHR){.sType = VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_PROPERTIES_KHR};
        if (vkGetPipelineExecutablePropertiesKHR(g_vk.dev, &pinfo, &ne, props) >= 0) {
            for (uint32_t e = 0; e < ne; e++) {
                VkPipelineExecutableInfoKHR ei = {.sType = VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_INFO_KHR, .pipeline = pp->pipe, .executableIndex = e};
                VkPipelineExecutableStatisticKHR sts[32];
                uint32_t ns = 32;
                for (uint32_t q = 0; q < 32; q++) sts[q] = (VkPipelineExecutableStatisticKHR){.sType = VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_STATISTIC_KHR};
                if (vkGetPipelineExecutableStatisticsKHR(g_vk.dev, &ei, &ns, sts) < 0) continue;
                char line[1024];
                int o = snprintf(line, sizeof line, "[stats] fs %016llx vs %llx fs %llx %s:", (unsigned long long)fsh,
                                 (unsigned long long)k->prog->code[0], (unsigned long long)k->prog->code[1], props[e].name);
                for (uint32_t q = 0; q < ns && o < (int)sizeof line - 64; q++) {
                    if (sts[q].format == VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_UINT64_KHR)
                        o += snprintf(line + o, sizeof line - o, " %s=%llu", sts[q].name, (unsigned long long)sts[q].value.u64);
                    else if (sts[q].format == VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_INT64_KHR)
                        o += snprintf(line + o, sizeof line - o, " %s=%lld", sts[q].name, (long long)sts[q].value.i64);
                }
                LOG("%s\n", line);
            }
        }
    }
#endif
    atomic_fetch_add(&stat_compiles, 1);
    if (r == VK_SUCCESS) atomic_fetch_add(&live_gpipes, 1);
    if (r != VK_SUCCESS) {  // (each failing key once: its draws are dropped - for lack of memory, until a retry)
        static int n;
        bool mem = r == VK_ERROR_OUT_OF_DEVICE_MEMORY || r == VK_ERROR_OUT_OF_HOST_MEMORY;
        if (n++ < 20) LOG("[vk] graphics pipeline failed (%d): vs %llx fs %llx%s\n", (int)r,
                          (unsigned long long)k->prog->code[0], (unsigned long long)k->prog->code[1],
                          mem ? " - out of memory: unused pipelines freed, built again in 5 s" : "");
        if (mem) {
            pp->retry_s = g_exec_s + 5;
            atomic_store(&pipe_oom, 1);
        }
    }
    signal_build_done(&pp->state, r == VK_SUCCESS ? 1 : 2);
}

// A draw skipped because its pipeline or program is still queued moves that job to the head of its queue (at most
// once every 15 frames per object; a program is also marked urgent, so its later stages queue at the head). The
// queues are FIFO otherwise: on a cold cache a burst of new pipelines (~540 walking off the Great Sky Island into the
// lake) left what is on screen now - the water surface - behind builds for things already passed. Builds no draw
// asks for again drift to the back. Mali by default (where measured); LARECOMP_BUILD_BUMP=1 / 0: on / off on any GPU;
// LARECOMP_AB=<n>:bump.
static bool build_bump_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("LARECOMP_BUILD_BUMP");
        on = e ? atoi(e) != 0 : g_vk.props.vendorID == 0x13B5;
    }
    int ab = AB("bump");
    return ab >= 0 ? ab == 1 : on;
}
static bool bump_due(uint32_t *bump_frame) {
    uint32_t f = (uint32_t)renderer_present_count();
    if (*bump_frame && f - *bump_frame < 15) return false;
    *bump_frame = f ? f : 1;
    return true;
}
static bool bump_queue(pthread_mutex_t *lock, pthread_cond_t *cond, Job **head, Job **tail, void *arg) {
    Job *j = mw_job_steal(lock, head, tail, arg);
    if (!j) return false;  // (running, done, or never queued)
    pthread_mutex_lock(lock);
    j->next = *head;
    *head = j;
    if (!*tail) *tail = j;
    pthread_cond_signal(cond);
    pthread_mutex_unlock(lock);
    return true;
}
static void build_bump(Pipe *pp) {
    if (!build_bump_on() || !bump_due(&pp->bump_frame)) return;
    bump_queue(&jobs_lock, &jobs_cond, &jobs_head, &jobs_tail, pp);
}
static void prog_bump(Prog *p) {
    if (!p || !build_bump_on() || !bump_due(&p->bump_frame)) return;
    atomic_store_explicit(&p->urgent, 1, memory_order_relaxed);
    if (!bump_queue(&jobs_lock, &jobs_cond, &jobs_head, &jobs_tail, p))
        bump_queue(&tjobs_lock, &tjobs_cond, &tjobs_head, &tjobs_tail, p);
}
// A pipeline a draw is about to wait for (keep): built right here, no queue, no gate (from BOTWRecomp e8fac0f).
static void schedule_pipeline_build(Pipe *pp, bool keep) {
    pp->waited = keep;
    StuckShader *s = pp->k.prog ? stuck_shader(pp->k.prog->code[1]) : NULL;
    if (s) {  // (a build of its ran past the ceiling: never waited for again, two at a time, off the workers)
        pthread_mutex_lock(&build_done_lock);
        _Atomic int **slot = !s->running ? &s->running : !s->probe ? &s->probe : NULL;
        if (slot) *slot = &pp->state;
        pthread_mutex_unlock(&build_done_lock);
        if (!slot) pp->evicted = true;  // (not started: asked for again at its next draw)
        else if (!build_helper_start(build_pipeline, pp)) run_job(build_pipeline, pp);
        return;
    }
    if (keep && !sync_shaders() && urgent_builds_on()) {
        if (!inline_builds_ok()) {  // (#193: on a helper thread, waited for under the ceiling - wait_built_job)
            if (!build_helper_start(build_pipeline, pp)) run_job_ex(build_pipeline, pp, true);
            return;
        }
#ifdef __ANDROID__
        WdMark wm = vk_wd_enter(WD_R_BUILD_WAIT, pp->k.prog ? pp->k.prog->code[1] : 0);
#endif
        uint64_t t0 = plat_now_ns();
        g_render_build = true;
        build_pipeline(pp);
        g_render_build = false;
        stat_build_wait_ns += plat_now_ns() - t0;
#ifdef __ANDROID__
        vk_wd_leave(wm);
#endif
        return;
    }
    run_job(build_pipeline, pp);
}

#ifdef __ANDROID__
#include "pipeline_prewarm.inc"
#endif

// ================================================================== feedback snapshots (renderer.m resolve_feedback)
static NvnTexture *feedback_tex[4];
static VkImageView feedback_view[4];
static TexBackend *feedback_snap[4];  // (the snapshot copy itself: array views of it are made at binding)
static int nfeedback;
static NvnTexture *inplace_tex[4];  // (targets this draw samples in place while writing them: resolve_feedback)
static int ninplace;
static int g_inplace_copy = -1;  // (those targets copied instead; -1: not decided yet this boot - vk_exec_reset)
static uint64_t g_cur_fs_hash;
static NvnTexture *snap_tex[8];
static bool snap_ok[8];
static bool snap_fb_dirty[8];
static const char *snap_why[8];
static const char *snap_reason = "?";
static bool snap_any;  // (some snap_ok set: the invalidations each draw makes for its targets look no further without one)
static void snapshots_invalidate(NvnTexture *t) {
    if (!snap_any) return;
    bool any = false;
    for (int i = 0; i < 8; i++) {
        if ((!t || snap_tex[i] == t) && snap_ok[i]) { snap_ok[i] = false; snap_fb_dirty[i] = false; snap_why[i] = snap_reason; }
        any |= snap_ok[i];
    }
    snap_any = any;
}
static void snapshots_mark_fb_dirty(NvnTexture *t) {
    for (int i = 0; i < 8; i++) if (snap_tex[i] == t && snap_ok[i]) snap_fb_dirty[i] = true;
}
static void snapshots_flush_fb_dirty(const char *why) {
    for (int i = 0; i < 8; i++)
        if (snap_fb_dirty[i]) { snap_fb_dirty[i] = false; if (snap_ok[i]) { snap_ok[i] = false; snap_why[i] = why; } }
}

typedef struct { NvnTexture *key; TexBackend copy; } Snap;
static Snap snaps[16];
static int nsnaps;

// A shader texture's handle: the bound texture's (64-bit handles from cbuf offset 0x20), or for a bindless access the
// 32-bit handle the shader reads from a constant buffer (translate.c: the cbuf load that defines the handle register)
static uint64_t shader_texture_handle(int stage, const ShaderTexture *st_) {
    if (st_->bindless) {
        const Range *u = st_->bindless_cbuf >= 3 && st_->bindless_cbuf < 21 ? &st.ubuf[stage][st_->bindless_cbuf - 3] : NULL;  // (cbuf_base 3)
        if (!u || !u->addr || (uint64_t)st_->bindless_offset + 4 > u->size) return 0;
        return *(const uint32_t *)(uintptr_t)(u->addr + st_->bindless_offset);
    }
    int slot = ((int)st_->handle_offset - 0x20) / 8;
    return (slot >= 0 && slot < 32) ? st.tex[stage][slot] : 0;
}

static NvnTexEntry *shader_texture_entry(int stage, ShaderTexture *st_) {
    uint64_t h = shader_texture_handle(stage, st_);
    uint32_t tic = h & 0xFFFFF;
    if (!h || !st.tpool || tic >= (uint32_t)st.tpool->count) return NULL;
    return &((NvnTexEntry *)st.tpool->entries)[tic];
}

// The 3D scene upscaled for this draw (scene_upscale): sampled instead of the scene texture, at its scale.
static struct { NvnTexture *t; TexBackend *img; VkImageView view; float sx, sy; } scene_up;

// A copy of the scene texture seen through the game's own swizzle for that texture (scene_up, and resolve_band's band
// copy: PR #222 review - the band view was always the identity swizzle, losing e.g. alpha forced to one). BOTW's quick
// menu (weapons, shields) draws its 1280x720 copy of the world full-screen like a scene composite, through a view
// forcing alpha to one; the copy's alpha is 0, so the plain view drew it transparent - a black background.
static VkImageView copy_view(const NvnTexEntry *e, TexBackend *b, VkImageView plain) {
    const uint8_t *s = e->has_view && (e->view.setmask & 8) ? e->view.swizzle : e->tex->swizzle;
    uint8_t c[4];
    for (int i = 0; i < 4; i++) c[i] = s[i] <= 5 ? s[i] : (uint8_t)(2 + i);
    if (!(c[0] || c[1] || c[2] || c[3])) c[0] = 2, c[1] = 3, c[2] = 4, c[3] = 5;  // (never set: identity)
    if (vk_format_alpha_one(e->tex->format))
        for (int i = 0; i < 4; i++) if (c[i] == 5) c[i] = 1;
    if (c[0] == 2 && c[1] == 3 && c[2] == 4 && c[3] == 5) return plain;
    // NVN swizzle 0 zero, 1 one, 2..5 r,g,b,a == VkComponentSwizzle - 1
    VkComponentMapping sw = {(VkComponentSwizzle)(c[0] + 1), (VkComponentSwizzle)(c[1] + 1), (VkComponentSwizzle)(c[2] + 1),
                             (VkComponentSwizzle)(c[3] + 1)};
    return vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D, b->format, 0, 1, 0, 1, sw, VK_IMAGE_ASPECT_COLOR_BIT);
}
static void scene_upscale(Prog *pr, CmdRec *r);

static NvnTexture *shader_texture_object(int stage, ShaderTexture *st_) {
    NvnTexEntry *e = shader_texture_entry(stage, st_);
    return e ? e->tex : NULL;
}

static bool view_overlaps_rt(const NvnTexEntry *e, const NvnTextureView *rv, bool has_rv) {
    uint32_t r_lv = has_rv && (rv->setmask & 1) ? rv->base_level : 0;
    uint32_t r_ly = has_rv && (rv->setmask & 2) ? rv->min_layer : 0;
    if (r_lv != 0 || r_ly != 0) return false;
    uint32_t lv0 = e->has_view && (e->view.setmask & 1) ? e->view.base_level : 0;
    uint32_t nlv = e->has_view && (e->view.setmask & 1) && e->view.num_levels ? e->view.num_levels : (e->tex->levels > lv0 ? e->tex->levels - lv0 : 1);
    uint32_t ly0 = e->has_view && (e->view.setmask & 2) ? e->view.min_layer : 0;
    uint32_t nly = e->has_view && (e->view.setmask & 2) && e->view.num_layers ? e->view.num_layers : 1;
    return r_lv >= lv0 && r_lv < lv0 + nlv && r_ly >= ly0 && r_ly < ly0 + nly;
}

static bool is_attachment_entry(const NvnTexEntry *e) {
    if (!e || !e->tex) return false;
    {   // LARECOMP_FEEDBACK_ANY_LAYER=1 (test): an array / mipmapped target sampled at any of its layers or levels
        static int any = -1;
        if (any < 0) any = getenv("LARECOMP_FEEDBACK_ANY_LAYER") != NULL;
        if (any && (e->tex->layout.layers > 1 || e->tex->levels > 1))
            for (int i = 0; i < st.rt.ncolor; i++) if (e->tex == st.rt.color[i]) return true;
    }
    if (e->tex == st.rt.depth && view_overlaps_rt(e, &st.rt.dview, st.rt.has_dview != 0)) return true;
    for (int i = 0; i < st.rt.ncolor; i++)
        if (e->tex == st.rt.color[i] && view_overlaps_rt(e, &st.rt.cview[i], st.rt.has_cview[i] != 0)) return true;
    return false;
}

static TexBackend *snapshot_image(NvnTexture *t, TexBackend *src) {
    Snap *s = NULL;
    for (int i = 0; i < nsnaps; i++) if (snaps[i].key == t) s = &snaps[i];
    if (!s) {
        if (nsnaps == 16) { static int rr; s = &snaps[rr++ & 15]; } else s = &snaps[nsnaps++];
        s->key = t;
    }
    TexBackend *d = &s->copy;
    // Every layer and level of a 2D / array texture. BOTW's terrain builds its height array (1024x1024x8 R16, 4 levels)
    // by sampling the array while it renders into it: each layer from the previous one (fs 91fe757c), each level from
    // the level above (fs 35da1c5a), both through a sampler2DArray. A one-layer copy can't be bound there - those
    // reads got an empty dummy, layers 3-7 and the mips stayed zero, and that ground was drawn flat and low
    // (forests floating below the plateau, Link sunk into the grass).
    uint32_t nl = src->depth > 1 ? 1 : (src->layers ? src->layers : 1), nm = src->levels ? src->levels : 1;
    if (d->image && (d->width != src->width || d->height != src->height || d->format != src->format || d->layers != nl ||
                     d->levels != nm)) {
        vk_views_forget(d);  // (resolution change)
        vk_defer_image(d->image, d->mem);
        d->image = VK_NULL_HANDLE;
        d->mem = VK_NULL_HANDLE;
    }
    if (!d->image) {
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = src->format,
                                .extent = {src->width, src->height, 1}, .mipLevels = nm, .arrayLayers = nl,
                                .samples = (VkSampleCountFlagBits)src->samples, .tiling = VK_IMAGE_TILING_OPTIMAL,
                                .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &d->image, &d->mem, NULL));
        d->format = src->format; d->width = src->width; d->height = src->height; d->depth = 1; d->layers = nl; d->levels = nm;
        d->samples = src->samples; d->aspect = src->aspect; d->base_type = nl > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
        vk_image_init_layout(vk_cmd(), d->image, d->aspect);
    }
    return d;
}

// (debug frames) a depth image's depth values as a greyscale PGM, stretched over its own min..max
static void debug_save_depth(TexBackend *b, const char *path) {
    if (!b || !b->image || !(b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) ||
        (b->format != VK_FORMAT_D32_SFLOAT_S8_UINT && b->format != VK_FORMAT_D32_SFLOAT)) return;
    uint64_t n = (uint64_t)b->width * b->height;
    VkSpan out = vk_readback(n * 4);
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkBufferImageCopy c = {.bufferOffset = out.off, .imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1},
                           .imageExtent = {b->width, b->height, 1}};
    vkCmdCopyImageToBuffer(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &c);
    renderer_flush();
    vk_readback_ready((uint64_t)n * 4);
    const float *d = out.ptr;
    float lo = 1e30f, hi = -1e30f;
    for (uint64_t i = 0; i < n; i++) { if (d[i] < lo) lo = d[i]; if (d[i] > hi) hi = d[i]; }
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P5 %u %u 255\n", b->width, b->height);
    for (uint64_t i = 0; i < n; i++) fputc(hi > lo ? (int)((d[i] - lo) / (hi - lo) * 255.0f) : 0, f);
    fclose(f);
    LOG("[vk] saved %s (%ux%u depth %.6f..%.6f)\n", path, b->width, b->height, lo, hi);
}

// (debug) LARECOMP_COPY_TRACE=<frame>: draws' attachments / sampled textures, copies and snapshots of that frame ("[ct]")
static bool ct_on(void) {
    static const char *e = (const char *)1;
    if (e == (const char *)1) e = getenv("LARECOMP_COPY_TRACE");
    if (!e) return false;
    static uint64_t memo_f = ~0ull;
    static bool memo;
    uint64_t f = renderer_present_count();
    if (f == memo_f) return memo;
    memo_f = f;
    memo = false;
    for (const char *p = e; *p;) {
        if ((uint64_t)strtoll(p, (char **)&p, 10) == f) { memo = true; break; }
        if (*p == ',') p++; else break;
    }
    if (memo) LOG("[ct] ===== frame %llu\n", (unsigned long long)f);
    return memo;
}
static void ct_draw(Prog *pr, const char *what) {
    LOG("[ct] %s fs %016llx rt", what, (unsigned long long)g_cur_fs_hash);
    for (int i = 0; i < st.rt.ncolor; i++) if (st.rt.color[i]) LOG(" c%d=%p/%#x", i, (void *)st.rt.color[i], st.rt.color[i]->format);
    if (st.rt.depth) LOG(" d=%p/%#x%s", (void *)st.rt.depth, st.rt.depth->format, st.ds[0] && st.ds[1] ? "W" : "");
    LOG(" cm %08x vp %.0f %.0f %.0f %.0f sc %d %d %d %d | tex", st.channel_mask, st.viewport[0][0], st.viewport[0][1], st.viewport[0][2],
        st.viewport[0][3], st.scissor[0][0], st.scissor[0][1], st.scissor[0][2], st.scissor[0][3]);
    ShaderInfo *infos[2] = {pr->vi, pr->fi};
    for (int sg = 0; sg < 2; sg++)
        for (int i = 0; i < (infos[sg] ? infos[sg]->ntex : 0); i++) {
            NvnTexture *t = shader_texture_object(sg, &infos[sg]->tex[i]);
            if (t) LOG(" %s%p/%#x", sg ? "" : "v:", (void *)t, t->format);
        }
    LOG("\n");
}

// ================================================================== copy elision (depth copies)
// The game copies its main depth buffer whole, every frame, into textures that are then only sampled while the
// source keeps its depth (the water / transparency depth input), or that get their depth cleared right away
// (stencil kept). At 3x internal resolution each such copy is ~0.15 ms of pure bandwidth. Instead of copying, the
// destination becomes an alias: sampling it (and copying from it) reads the source's image. The alias ends before
// anything changes either side:
//   - the source is about to be overwritten whole (both aspects cleared): the two images swap - the destination
//     keeps the contents without a copy, the source is cleared in the destination's old image;
//   - the destination is about to be overwritten in some aspects (its depth cleared): only the other aspects are
//     copied (stencil, a quarter of the bytes);
//   - anything else (a draw writing depth / stencil, a partial clear, a copy or upload into either, the
//     destination bound as an attachment, a texture freed or reallocated): the real copy is made first.
// Only same-size, same-format, single-level, single-sample depth/stencil images, whole-image copies.
// LARECOMP_VK_COPY_OPT=0: always copy (the old behaviour).
typedef struct { NvnTexture *src, *dst; VkImage simg, dimg; bool read; } CopyAlias;
// LARECOMP_VK_COPY_LAZY=1 (default): colour copies alias too (same format, or R11G11B10F -> RGBA16F: every value
// exact, alpha 1 either way), and a destination that went unread through two aliases in a row is not copied into
// when its source is next written: the game copies its HDR frame into an RGBA16F texture every frame that nothing
// reads on the Field (1.1 ms at 1.5x). Such a "stale" destination catches up (the copy is made, from the source's
// content at that moment) the first time it is read, partly written or bound, or when its source goes.
static int copy_lazy(void) {
    static int on = -1;
#ifdef __ANDROID__  // (from LASRecomp-Android-Plus, MIT: the desktop keeps copying, as before)
    if (on < 0) { const char *e = getenv("LARECOMP_VK_COPY_LAZY"); on = e && *e ? atoi(e) : 1; }
#else
    if (on < 0) { const char *e = getenv("LARECOMP_VK_COPY_LAZY"); on = e && *e ? atoi(e) : 0; }
#endif
    return on;
}
static CopyAlias stale[8];
static int nstale;
static struct { NvnTexture *t; VkImage img; int unread; } alias_hist[16];  // per destination: aliases dropped unread in a row
static int nhist;
static uint64_t stat_alias_skipped, stat_alias_late;

extern uint32_t vk_view_gen;
static CopyAlias aliases[8];
static int naliases;
static uint64_t stat_alias_made, stat_alias_renamed, stat_alias_partial, stat_alias_copied;
static int hist_find(NvnTexture *t) {
    VkImage img = t->backend ? ((TexBackend *)t->backend)->image : VK_NULL_HANDLE;
    for (int i = 0; i < nhist; i++)
        if (alias_hist[i].t == t) {
            if (alias_hist[i].img != img) { alias_hist[i].img = img; alias_hist[i].unread = 0; }
            return i;
        }
    int i = nhist < 16 ? nhist++ : (int)(stat_alias_made & 15);
    alias_hist[i].t = t; alias_hist[i].img = img; alias_hist[i].unread = 0;
    return i;
}
static bool is_ds(const TexBackend *b) { return b && (b->aspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)); }
static bool fmt_exact(VkFormat s, VkFormat d) {  // every value of s representable in d
    return s == d || (s == VK_FORMAT_B10G11R11_UFLOAT_PACK32 && d == VK_FORMAT_R16G16B16A16_SFLOAT);
}

static int copy_opt(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("LARECOMP_VK_COPY_OPT"); on = e && *e ? atoi(e) : 1; }
    return on;
}

// still valid: both textures keep the images the alias was made with (a resolution change reallocates them)
static bool alias_valid(const CopyAlias *a) {
    const TexBackend *s = a->src->backend, *d = a->dst->backend;
    return s && d && s->image == a->simg && d->image == a->dimg;
}

static void alias_drop(int i) {
    aliases[i] = aliases[--naliases];
    vk_view_gen++;  // (exec.c's per-frame view memo: the destination's views change)
}

// the real copy of the aspects asked for, into the destination's own image
static void alias_copy(CopyAlias *a, VkImageAspectFlags aspects, const char *why) {
    TexBackend *s = a->src->backend, *d = a->dst->backend;
    if (!s || !d || !s->image || !d->image) return;
    aspects &= d->aspect;
    if (!aspects) return;
    vk_end_pass();
    st.rt_dirty = true;
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    gp_mark(cb, "copy texture (deferred, %s%s) %ux%u", why, aspects == d->aspect ? "" : ", stencil only", a->dst->width, a->dst->height);
    VkImageCopy c = {.srcSubresource = {aspects, 0, 0, 1}, .dstSubresource = {aspects, 0, 0, 1}, .extent = {d->width, d->height, 1}};
    int w = (int)d->width, h = (int)d->height;
    // (plain transfer commands only: this runs from texture teardown and from draw setup, where a draw_copy's render
    // state switch is not safe; a 1:1 nearest blit converts R11G11B10F -> RGBA16F exactly)
    if (s->format == d->format) vkCmdCopyImage(cb, s->image, VK_IMAGE_LAYOUT_GENERAL, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    else {
        VkImageBlit bl = {.srcSubresource = {aspects, 0, 0, 1}, .srcOffsets = {{0, 0, 0}, {w, h, 1}},
                          .dstSubresource = {aspects, 0, 0, 1}, .dstOffsets = {{0, 0, 0}, {w, h, 1}}};
        vkCmdBlitImage(cb, s->image, VK_IMAGE_LAYOUT_GENERAL, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, VK_FILTER_NEAREST);
    }
    if (aspects == d->aspect) stat_alias_copied++; else stat_alias_partial++;
    if (ct_on()) LOG("[ct] alias copy %p -> %p aspects %#x (%s)\n", (void *)a->src, (void *)a->dst, aspects, why);
}

// t is about to be written; full: the aspects of it the write overwrites whole (0: unknown / partial)
static void alias_before_write(NvnTexture *t, VkImageAspectFlags full, const char *why) {
    if ((!naliases && !nstale) || !t) return;
    for (int i = nstale - 1; i >= 0; i--) {  // a stale destination written: whole - forgotten; partly - catches up first
        CopyAlias *a = &stale[i];
        if (a->dst != t) continue;
        if (t->backend && (((TexBackend *)t->backend)->aspect & ~full) && alias_valid(a)) { alias_copy(a, ((TexBackend *)t->backend)->aspect, why); stat_alias_late++; }
        stale[i] = stale[--nstale];
    }
    for (int i = naliases - 1; i >= 0; i--) {
        CopyAlias *a = &aliases[i];
        if (!alias_valid(a)) { alias_drop(i); continue; }
        if (a->dst != t) continue;
        // (LARECOMP_VK_COPY_OPT=2: all aspects even then - for comparing the stencil-only copy's cost)
        alias_copy(a, ((TexBackend *)t->backend)->aspect & (copy_opt() == 2 ? ~0u : ~full), why);
        alias_drop(i);
    }
    NvnTexture *heir = NULL;  // t overwritten whole: one destination can take its image instead of a copy (depth only)
    bool ds = is_ds(t->backend);
    if (ds && (((TexBackend *)t->backend)->aspect & ~full) == 0)
        for (int i = 0; i < naliases && !heir; i++) if (aliases[i].src == t) heir = aliases[i].dst;
    for (int i = naliases - 1; i >= 0; i--) {
        CopyAlias *a = &aliases[i];
        if (a->src != t || a->dst == heir) continue;
        if (!alias_valid(a)) { alias_drop(i); continue; }  // (either image gone: nothing to hand over)
        if (!ds && copy_lazy()) {  // colour: the destination's read history decides
            int h = hist_find(a->dst);
            alias_hist[h].unread = a->read ? 0 : alias_hist[h].unread + 1;
            if (!a->read && alias_hist[h].unread >= 2 && nstale < (int)(sizeof stale / sizeof stale[0])) {
                stale[nstale++] = *a;
                stat_alias_skipped++;
                if (ct_on()) LOG("[ct] alias skipped %p -> %p (%s)\n", (void *)a->src, (void *)a->dst, why);
                alias_drop(i);
                continue;
            }
        }
        alias_copy(a, ((TexBackend *)a->dst->backend)->aspect, why);
        alias_drop(i);
    }
    int rename = -1;
    for (int i = 0; i < naliases; i++) if (heir && aliases[i].src == t && aliases[i].dst == heir) rename = i;
    if (rename >= 0) {
        CopyAlias *a = &aliases[rename];
        TexBackend *s = a->src->backend, *d = a->dst->backend;
        vk_end_pass();
        st.rt_dirty = true;
        VkImage im = s->image; s->image = d->image; d->image = im;
        VmaAllocation m = s->mem; s->mem = d->mem; d->mem = m;
        vk_views_forget(s);
        vk_views_forget(d);
        stat_alias_renamed++;
        if (ct_on()) LOG("[ct] alias rename %p -> %p (%s)\n", (void *)a->src, (void *)a->dst, why);
        alias_drop(rename);
    }
}

// the texture whose image holds t's contents (t itself unless it is an alias)
static NvnTexture *alias_read(NvnTexture *t) {
    for (int i = 0; i < naliases; i++)
        if (aliases[i].dst == t) {
            if (alias_valid(&aliases[i])) { aliases[i].read = true; return aliases[i].src; }
            alias_drop(i);
            return t;
        }
    return t;
}

// the texture alias_read will give for t, without marking the alias read or dropping it (BARRIER_ELIDE's read checks)
static NvnTexture *alias_peek(NvnTexture *t) {
    if (!t) return t;
    for (int i = 0; i < naliases; i++)
        if (aliases[i].dst == t) return alias_valid(&aliases[i]) ? aliases[i].src : t;
    return t;
}

// a stale destination about to be read: its copy is made now (callers: where ending the pass is safe - before a draw's
// pass begins, a copy or a readback; not inside a draw's texture binding)
static void alias_catch_up(NvnTexture *t) {
    for (int i = 0; i < nstale; i++)
        if (stale[i].dst == t) {
            CopyAlias a = stale[i];
            stale[i] = stale[--nstale];
            alias_hist[hist_find(t)].unread = 0;
            if (alias_valid(&a)) { alias_copy(&a, ((TexBackend *)t->backend)->aspect, "late read"); stat_alias_late++; }
            return;
        }
}

// copy_texture: a whole-image copy that can be an alias instead (true: done)
static bool alias_make(NvnTexture *src, NvnTexture *dst, TexBackend *s, TexBackend *d) {
    if (!copy_opt() || src == dst) return false;
    bool ds = is_ds(s);
    if (!ds && (!copy_lazy() || !fmt_exact(s->format, d->format))) return false;
    if ((ds && s->format != d->format) || s->width != d->width || s->height != d->height || s->aspect != d->aspect || s->levels != 1 ||
        d->levels != 1 || s->layers != 1 || d->layers != 1 || s->depth != 1 || d->depth != 1 || s->samples != 1 || d->samples != 1 ||
        s->base_type != d->base_type || s->presented || d->presented || !s->image || !d->image || !s->gpu_owned || !d->gpu_owned)
        return false;
    if (revz_on() && ((dst->format == 0x32 && revz_tex_is_revz(src)) || (dst->format == 0x34 && !revz_tex_is_revz(src))))
        return false;
    // the destination's previous contents (or alias) are replaced whole; a destination that is itself the source of
    // aliases gets those resolved first
    alias_before_write(dst, d->aspect, "copy dst");
    src = alias_read(src);  // (a copy of an alias: of its source)
    s = src->backend;
    if (src == dst) return true;  // (copied back onto itself)
    if (naliases == (int)(sizeof aliases / sizeof aliases[0])) return false;
    if (revz_on()) d->is_revz = revz_tex_is_revz(src) || dst->format == 0x34;
    aliases[naliases++] = (CopyAlias){src, dst, s->image, d->image, false};
    vk_view_gen++;
    stat_alias_made++;
    return true;
}


static bool revz_on(void) {
    static int enabled = -1;
    if (enabled < 0) enabled = getenv("LARECOMP_REVZ") && atoi(getenv("LARECOMP_REVZ"));
    return enabled && g_game_version == 143;
}

// v85: every DEPTH32F (0x34) image holds reversed depth for its whole life - from its first use, whatever its size
// (v84 latched the small ones only when a draw looked like the camera's, after a downsample had already filled them
// with standard depth: clouds through islands). D16 (0x32: shadow maps, the material-id buffers TOTK EQUAL-tests)
// stays standard. A non-0x34 image holds reversed depth only when copied from one (is_revz set by copy_texture).
static bool revz_tex_is_revz(NvnTexture *t) {
    if (!revz_on() || !t) return false;
    NvnTexture *at = alias_read(t);
    TexBackend *b = at->backend;
    if (!b) return false;
    if (b->is_revz) return true;
    if (at->format == 0x34 || t->format == 0x34) {
        b->is_revz = true;
        static int nlog;
        if (nlog < 32) { nlog++; LOG("[revz] target %p %ux%u fmt=0x34 is_revz=1\n", (void *)at, at->width, at->height); }
        return true;
    }
    return false;
}

static void revz_clear_color_flag(NvnTexture *t) {
    if (!revz_on() || !t || t->format == 0x34) return;
    TexBackend *b = t->backend;
    if (b && b->is_revz) b->is_revz = false;
}

static VkCompareOp revz_compare_op(VkCompareOp op) {
    switch (op) {
    case VK_COMPARE_OP_LESS: return VK_COMPARE_OP_GREATER;
    case VK_COMPARE_OP_LESS_OR_EQUAL: return VK_COMPARE_OP_GREATER_OR_EQUAL;
    case VK_COMPARE_OP_GREATER: return VK_COMPARE_OP_LESS;
    case VK_COMPARE_OP_GREATER_OR_EQUAL: return VK_COMPARE_OP_LESS_OR_EQUAL;
    default: return op;
    }
}

// textures.c: t is being freed - an alias source hands its contents over first
void vk_alias_texture_destroyed(NvnTexture *t) {
    for (int i = nstale - 1; i >= 0; i--) if (stale[i].dst == t) stale[i] = stale[--nstale];
    if (naliases) alias_before_write(t, 0, "freed");  // (before the rest: it may leave a new stale destination of t's)
    for (int i = nstale - 1; i >= 0; i--)  // a stale destination goes: nothing to do; its source goes: it catches up now
        if (stale[i].dst == t) stale[i] = stale[--nstale];
        else if (stale[i].src == t) { if (alias_valid(&stale[i])) { alias_copy(&stale[i], ((TexBackend *)stale[i].dst->backend)->aspect, "src freed"); stat_alias_late++; } stale[i] = stale[--nstale]; }
}
void vk_alias_reset(void) { naliases = nstale = nhist = 0; }  // (reboot: every texture goes)

// (renderer_stats, once per stats interval) copies made aliases / renamed / partly or fully copied later
void vk_alias_stats(void) {
    static int n;
    if (!stat_alias_made || (n++ > 5 && n % 30)) return;
    LOG("[vk] copy alias: %llu made, %llu renamed, %llu stencil-only, %llu copied later, %llu skipped, %llu late (live %d, stale %d)\n",
        (unsigned long long)stat_alias_made, (unsigned long long)stat_alias_renamed, (unsigned long long)stat_alias_partial,
        (unsigned long long)stat_alias_copied, (unsigned long long)stat_alias_skipped, (unsigned long long)stat_alias_late, naliases, nstale);
    stat_alias_made = stat_alias_renamed = stat_alias_partial = stat_alias_copied = stat_alias_skipped = stat_alias_late = 0;
}

static bool stencil_writes(void) {
    if (!st.ds[3]) return false;
    uint32_t ops = st.ds[5] | (uint32_t)st.ds[6] << 8 | (uint32_t)st.ds[7] << 16;
    for (int f = 0; f < 2; f++) {
        if (!(st.stencil_mask[f] & 0xFF)) continue;
        uint32_t o = f ? ops >> 12 : ops;
        if ((o & 0xF) >= 2 || ((o >> 4) & 0xF) >= 2 || ((o >> 8) & 0xF) >= 2) return true;
    }
    return false;
}

// draws: attachments written (or a destination bound at all) end the aliases involved
static void alias_draw_check(Prog *pr) {
    if (!naliases && !nstale) return;
    if (nstale && pr) {  // sampled stale destinations catch up first
        ShaderInfo *infos[2] = {pr->vi, pr->fi};
        for (int sg = 0; sg < 2 && nstale; sg++)
            for (int i = 0; i < (infos[sg] ? infos[sg]->ntex : 0) && nstale; i++) {
                NvnTexture *t = shader_texture_object(sg, &infos[sg]->tex[i]);
                if (t) alias_catch_up(t);
            }
    }
    for (int i = 0; i < st.rt.ncolor; i++)
        if (st.rt.color[i]) alias_before_write(st.rt.color[i], 0, "color target");
    NvnTexture *d = st.rt.depth;
    if (!d) return;
    bool writes = (st.ds[0] && st.ds[1]) || stencil_writes();
    bool is_dst = false;
    for (int i = 0; i < naliases; i++) is_dst |= aliases[i].dst == d;
    if (writes || is_dst) alias_before_write(d, 0, writes ? "depth write" : "dst bound");
}

// The attachments a draw writes: bit i color target i (its shader outputs it and its channel mask lets it through),
// bit 8 depth / stencil.
static uint32_t draw_writes(const Prog *pr) {
    uint32_t w = 0;
    for (int i = 0; i < st.rt.ncolor; i++)
        if (st.rt.color[i] && ((pr->fs_out_mask >> (i * 4)) & 0xF) && ((st.channel_mask >> (i * 4)) & 0xF)) w |= 1u << i;
    if (st.rt.depth && ((st.ds[0] && st.ds[1]) || stencil_writes())) w |= 1u << 8;
    return w;
}

// LARECOMP_FEEDBACK_SNAP_LARGE (automatic on Turnip, off elsewhere; only where targets are read in place): a draw of 256 or
// more vertices or indices that writes depth and samples a colour target it writes itself reads a copy made before it,
// at most 8 such draws a frame, instead of the target in place. Its triangles then no longer read what the triangles
// beside them are writing, which a pass that runs in system memory (Turnip's in-place passes) lets through.
// SwitchUNative's TOTK (v1.0.1, 15/12/2026, Odin 3, Turnip): shrine floors (one draw blending itself into its three
// 1600x896 targets) flickered with dark triangles, 0.36% of their pixels; 0.001% with such copies, +0.9 ms of GPU there.
// The small decals at a shrine's entrance (157 of 12 indices) read their targets the same way; copying for them too cost
// 480 full-screen copies a frame, hence the size and the limit. Seen on TOTKDroid on 15/12/2026 (POCO F7 Ultra, Turnip
// V37, native BC, a player's shrine save): dark blocks on the floor in 6 of 6 screenshots, none in 6 with this option
// (~6 more copies a frame; candidate for #170).
// Automatic makes none while every frame reaches that limit (snap_large.h): the open world has such draws all over, 24
// copies a frame that took an Adreno 740 from 26-29 to 24-28 fps (#218); it reads them in place, as before 0.5.6.
// 1: always, up to the limit; 0: never. LARECOMP_AB=<frames>:snapl, side 0: always.
static uint32_t fb_draw_count;  // (draw_: the draw's vertex or index count, for the rule above)
static Prog *fetch_base;  // (the normal program of the variant this draw was given: draw falls back to it when the new pass lacks a view)

// *ppr: the draw's program - with LARECOMP_FEEDBACK_INPUT_ATT, swapped for its input attachment variant (get_program_fetch)
static void resolve_feedback(Prog **ppr, uint32_t draw_written) {
    Prog *pr = *ppr;
    nfeedback = 0;
    ninplace = 0;
    fetch_base = NULL;
    inplace_att_due = false;
    uint64_t fa_mask = 0;  // (the fragment textures - bit per slot - the variant reads as input attachments: no pass end for those)
    static int snap_large = -1;
    static bool snap_adapt;  // (no value set: snap_large.h decides by the frame)
    if (snap_large < 0) {
        const char *e = getenv("LARECOMP_FEEDBACK_SNAP_LARGE");
#ifdef __ANDROID__
        snap_large = e ? atoi(e) != 0 : g_vk.is_turnip;
#else
        snap_large = e && atoi(e) != 0;
#endif
        snap_adapt = !e;
        if (snap_large) LOG("[vk] large depth-writing draws that sample their own colour targets read copies (%s)\n",
                            e ? "LARECOMP_FEEDBACK_SNAP_LARGE" : "Turnip default: not while a frame has 8 or more");
    }
    static SnapLarge snap;
    bool large_cand = snap_large && fb_draw_count >= 256 && st.rt.depth && st.ds[0] && st.ds[1];
    bool large = false, large_counted = false;
    if (large_cand) {
        static int ntold;
        bool was = snap.busy;
        large = snap_large_may_copy(&snap, renderer_present_count(), snap_adapt && AB("snapl") != 0);
        if (snap_adapt && snap.busy != was && ntold < 20)
            ntold++, LOG("[vk] frame %llu: large draws read %s\n", (unsigned long long)renderer_present_count(),
                         snap.busy ? "their targets in place (8 or more a frame)" : "copies again");
    }
    static int off = -1;
    if (off < 0) off = getenv("LARECOMP_NO_FEEDBACK") != NULL;
    if (off) return;
    // An attachment only read - not written by this draw nor by an earlier one of its pass - is sampled as it is: the
    // memory holds what the pass loaded, and Vulkan allows that read (no feedback loop without a write). BOTW's decals,
    // light and terrain passes test depth without writing it, or sample a target they mask out: ~15 copies a frame of
    // 1600x900 targets (~2.5 ms of GPU) each time it changed. LARECOMP_FEEDBACK_ALWAYS=1: a copy whenever bound.
    static int always = -1;
    if (always < 0) always = getenv("LARECOMP_FEEDBACK_ALWAYS") != NULL;
    uint32_t written = draw_written | (in_pass && !st.rt_dirty ? pass_written : 0);
    ShaderInfo *infos[2] = {pr->vi, pr->fi};
    // LARECOMP_FEEDBACK_INPUT_ATT: where the loop below would end the pass for a colour target this pass wrote (the in-place
    // branch's break), a fragment shader that reads it at its own pixel gets its variant, reading the target as an input
    // attachment after a barrier per region (draw), when that is ready: every texture that would break the pass must be one
    // the variant takes (up to 4: fragment stage, plain 2D, one colour slot, still in the pass). Building or refused: the
    // pass ends as before, and the variant keeps building.
    if (!always && g_inplace_copy == 0 && in_pass && !st.rt_dirty && !pr->fetch_n && vk_feedback_input_att() &&
        AB("copy") != 1 && AB("fbnobreak") != 1 && AB("inatt") != 0) {  // (LARECOMP_AB=<frames>:inatt: side 0 ends the pass as before)
        uint8_t fa_slot[4], fa_att[4];
        int fa_n = 0;
        bool fa_ok = true;
        for (int sg = 0; sg < 2 && fa_ok; sg++)
            for (int i = 0; i < infos[sg]->ntex && fa_ok; i++) {
                NvnTexEntry *e = shader_texture_entry(sg, &infos[sg]->tex[i]);
                if (!is_attachment_entry(e)) continue;
                NvnTexture *t = e->tex;
                uint32_t bit = 0;
                if (t == st.rt.depth) bit |= 1u << 8;
                for (int k = 0; k < st.rt.ncolor; k++) if (st.rt.color[k] == t) bit |= 1u << k;
                if (!bit || !(pass_written & bit)) continue;  // (only read, or written by this draw alone: no pass end)
                // (a snapshot read too - since its last write the pass went on without ending, as the variant leaves it:
                // memory lacks this pass's writes, only the tile has them)
                const ShaderTexture *tx = &infos[sg]->tex[i];
                int k = __builtin_ctz(bit);
                const char *why = (bit & (1u << 8)) ? "depth" : sg != 1 ? "vertex stage" : (bit & (bit - 1)) ? "several targets" :
                                  fa_n == 4 ? "more than 4" : tx->type != TEXTYPE_2D || tx->shadow || tx->is_array || tx->is_image ? "not a plain 2D texture" :
                                  ((pass_detached >> k) & 1) || !pass_cview_vk[k] ? "target not in the pass" :
                                  (large && (draw_written & bit)) ? "SNAP_LARGE" : i >= 64 ? "slot" : NULL;
                if (why) {
                    fa_ok = false;
                    static uint64_t told[16];
                    static int ntold;
                    bool seen = false;
                    for (int q = 0; q < ntold; q++) seen |= told[q] == g_cur_fs_hash;
                    if (!seen && ntold < 16) {
                        told[ntold++] = g_cur_fs_hash;
                        LOG("[vk] fs %016llx: no input attachment variant (slot %d of %s %d: %s) - the pass ends\n",
                            (unsigned long long)g_cur_fs_hash, i, sg ? "fragment" : "vertex", k, why);
                    }
                    continue;
                }
                fa_slot[fa_n] = (uint8_t)i, fa_att[fa_n] = (uint8_t)k, fa_n++;
            }
        if (fa_ok && fa_n > 0) {
            Prog *v = get_program_fetch(pr, fa_slot, fa_att, fa_n);
            if (v && atomic_load_explicit(&v->state, memory_order_acquire) == 1) {
                for (int k = 0; k < fa_n; k++) fa_mask |= 1ull << fa_slot[k];
                fetch_base = pr;
                *ppr = v;
            }
        }
    }
    for (int sg = 0; sg < 2; sg++)
        for (int i = 0; i < infos[sg]->ntex; i++) {
            NvnTexEntry *e = shader_texture_entry(sg, &infos[sg]->tex[i]);
            if (!is_attachment_entry(e)) continue;
            NvnTexture *t = e->tex;
            bool fresh = false;  // (LARECOMP_FEEDBACK_SNAP_LARGE: a copy of its own, never an earlier snapshot)
            if (!always) {
                uint32_t bit = 0;
                if (t == st.rt.depth) bit |= 1u << 8;
                for (int k = 0; k < st.rt.ncolor; k++) if (st.rt.color[k] == t) bit |= 1u << k;
                if (bit && !(written & bit)) {
                    stat_feedback_reads++;
                    if (g_debug_frame && t == st.rt.depth) {  // (debug frames: the depth sampled in place, as it is now)
                        static int nd;
                        char path[128];
                        snprintf(path, sizeof path, "build/fbdepth_%03d_inplace.pgm", nd++);
                        vk_end_pass();
                        debug_save_depth(vk_tex(t, true), path);
                    }
                    continue;
                }
                // A color target the draw writes, sampled in place too (LARECOMP_FEEDBACK_COPY=1: copied, as before).
                // BOTW's terrain decals (fs f984e489, in the G-buffer pass) read and write two of its targets, a
                // barrier every one or two: 32 pairs of 1280x720 copies a frame on the Great Plateau, 11 of its 40 ms
                // of GPU. In place, where a copy was made the pass ends instead, if it wrote the target - begin_pass's
                // barrier makes those writes visible, as the copy had them - and the draws that would have shared the
                // copy (until a barrier, a change of targets or a write by a draw not reading it: the snapshot
                // bookkeeping) share that pass. Those passes of a few draws run in system memory on Turnip (~0.02 ms).
                // Only the writes before the game's last barrier (NVN's rule) left the ground dark: its draws don't
                // fence every write they then read. Sampling a target the pass writes is a feedback loop Vulkan leaves
                // undefined (without VK_EXT_attachment_feedback_loop_layout): checked frame by frame on Turnip on the
                // Adreno 830; Automatic keeps it to Turnip on the Adreno 7xx / 8xx and, since players ran it there
                // without a fault (#73: a Mali-G720 in a shrine from 3 to 10.6 fps), Mali (settings.h inplace_reads,
                // the start screen's Driver compatibility; On there or LARECOMP_FEEDBACK_INPLACE=1: any driver).
                if (g_inplace_copy < 0) {
                    extern bool vk_driver_is_turnip(void);
                    extern bool vk_inplace_auto(void);  // (Adreno 7xx / 8xx and Mali - device.c, #48 #73)
                    bool inplace = getenv("LARECOMP_FEEDBACK_INPLACE") || g_settings.inplace_reads > 0 ||
                                   (g_settings.inplace_reads < 0 && vk_inplace_auto() &&
                                    (vk_driver_is_turnip() || g_vk.props.vendorID == 0x13B5));
                    g_inplace_copy = getenv("LARECOMP_FEEDBACK_COPY") != NULL || !inplace;
                    LOG("[vk] targets a draw writes, sampled by it: %s (%s)\n", g_inplace_copy ? "copies" : "in place",
                        g_settings.inplace_reads < 0 ? "automatic" : "settings");
                }
                extern int vk_ab(const char *what);
                // Depth sampled without this draw writing depth/stencil, after an earlier draw in the same pass wrote it:
                // ending the pass flushes those depth writes behind begin_pass's barrier, and the new pass has no depth
                // writer (no feedback loop, and no full-screen D32S8 copy on tile GPUs). Mali only by default (Turnip's
                // in-place reads are measured without it); LARECOMP_FEEDBACK_DEPTH_COPY=1: off, LARECOMP_FEEDBACK_DEPTH_BREAK=1:
                // on any GPU.
                static int dcopy = -1;
                if (dcopy < 0)
                    dcopy = getenv("LARECOMP_FEEDBACK_DEPTH_COPY") != NULL ||
                            (g_vk.props.vendorID != 0x13B5 && !getenv("LARECOMP_FEEDBACK_DEPTH_BREAK"));
                if (!g_inplace_copy && !dcopy && bit == (1u << 8) && !(draw_written & bit) && AB("copy") != 1 && AB("dcopy") != 1) {
                    if (in_pass && !st.rt_dirty && (pass_written & bit) && AB("fbnobreak") != 1) st.rt_dirty = true, stat_inplace_breaks++, prof_dirty[0]++, break_note(bit, t, fb_draw_count, g_cur_fs_hash);
                    stat_feedback_reads++;
                    continue;
                }
                if (!g_inplace_copy && large_cand && bit && bit < 1u << 8 && (draw_written & bit)) {
                    fresh = large;
                    if (!large_counted) large_counted = true, snap_large_count(&snap);
                }
                if (!g_inplace_copy && !fresh && bit && bit < 1u << 8 && AB("copy") != 1) {
                    int si = -1;
                    for (int k = 0; k < 8; k++) if (snap_tex[k] == t) si = k;
                    if (sg == 1 && ((fa_mask >> i) & 1)) inplace_att_due = true;  // (the variant reads it in the pass)
                    else if (in_pass && !st.rt_dirty && (pass_written & bit) && (pass_att_used & bit) && si >= 0 && snap_ok[si] &&
                             AB("fbnobreak") != 1)
                        // (a read the snapshot would let through, after input attachment draws of this pass wrote the
                        // target without ending it: memory doesn't have their writes - the pass ends)
                        st.rt_dirty = true, stat_inplace_breaks++, prof_dirty[0]++, break_note(bit, t, fb_draw_count, g_cur_fs_hash);
                    if (si < 0 || !snap_ok[si]) {
                        // (LARECOMP_AB=<frames>:fbbar, a measurement: a barrier per region inside the pass - its
                        // self-dependency's - instead of ending it; the sampled read stays undefined, what the barrier
                        // costs a tile GPU is the point: the price of reading the target as an input attachment)
                        if (in_pass && !st.rt_dirty && (pass_written & bit) && AB("fbnobreak") != 1) {
                            if (sg == 1 && ((fa_mask >> i) & 1)) inplace_att_due = true;  // (the variant reads it in the pass)
                            else if (AB("fbbar") == 1) inplace_bar_due = true;
                            else st.rt_dirty = true, stat_inplace_breaks++, prof_dirty[0]++, break_note(bit, t, fb_draw_count, g_cur_fs_hash);
                        }
                        if (si < 0) { static int rr; si = rr++ & 7; snap_tex[si] = t; }
                        snap_ok[si] = true, snap_any = true;
                        snap_fb_dirty[si] = false;
                    }
                    if (ninplace < 4) inplace_tex[ninplace++] = t;
                    stat_feedback_reads++;
                    continue;
                }
            }
            bool have = false;
            for (int k = 0; k < nfeedback; k++) have |= feedback_tex[k] == t;
            if (have || nfeedback == 4) continue;
            static int nosnap = -1;
            if (nosnap < 0) nosnap = getenv("LARECOMP_NO_SNAPSHOT_REUSE") != NULL;
            int si = -1;
            for (int k = 0; k < 8; k++) if (snap_tex[k] == t) si = k;
            TexBackend *src = vk_tex(t, true);
            Snap *existing = NULL;
            for (int k = 0; k < nsnaps; k++) if (snaps[k].key == t && snaps[k].copy.image) existing = &snaps[k];
            VkImageAspectFlags sa = src->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : src->aspect;
            static const VkComponentMapping id = {0};
            if (!nosnap && !fresh && si >= 0 && snap_ok[si] && existing) {
                feedback_tex[nfeedback] = t;
                feedback_snap[nfeedback] = &existing->copy;
                feedback_view[nfeedback++] = vk_image_view(&existing->copy, VK_IMAGE_VIEW_TYPE_2D, src->format, 0, 1, 0, 1, id, sa);
                continue;
            }
            stat_feedback_copies++;
            {   // A frame with hundreds of these (a Mali-G615 in a shrine: ~4000 a frame, 1-2 fps, #65): once in 10 s, which
                // target and which draw - the depth or a colour target, written by this draw or by one before it in the pass
                static uint64_t fr, n, next_ns;
                uint64_t f = renderer_present_count();
                if (f != fr) fr = f, n = 0;
                if (++n == 300 && SDL_GetTicksNS() >= next_ns) {
                    next_ns = SDL_GetTicksNS() + 10000000000ull;
                    uint32_t bit = t == st.rt.depth ? 1u << 8 : 0;
                    for (int k = 0; k < st.rt.ncolor; k++) if (st.rt.color[k] == t) bit |= 1u << k;
                    LOG("[vk] 300 target copies in frame %llu: now %ux%u format %d (%s), fs %016llx, written by this draw %d, "
                        "earlier in the pass %d, in-place reads %s\n", (unsigned long long)f, src->width, src->height, src->format,
                        bit & (1u << 8) ? "depth" : bit ? "colour target" : "not bound", (unsigned long long)g_cur_fs_hash,
                        (draw_written & bit) != 0, (pass_written & bit) != 0, g_inplace_copy ? "off" : "on");
                }
            }
            if (ct_on()) LOG("[ct] snapshot %p %ux%u (was %s, si %d)\n", (void *)t, src->width, src->height, si >= 0 ? snap_why[si] : "new", si);
            vk_end_pass();
            TexBackend *dst = snapshot_image(t, src);
            VkCommandBuffer cb = vk_cmd();
            vk_full_barrier(cb);
            gp_mark(cb, "feedback snapshot %ux%u fmt %d", src->width, src->height, src->format);
            for (uint32_t lv = 0; lv < dst->levels; lv++) {
                uint32_t w = src->width >> lv, h = src->height >> lv;
                VkImageCopy rg = {.srcSubresource = {src->aspect, lv, 0, dst->layers}, .dstSubresource = {src->aspect, lv, 0, dst->layers},
                                  .extent = {w ? w : 1, h ? h : 1, 1}};
                vkCmdCopyImage(cb, src->image, VK_IMAGE_LAYOUT_GENERAL, dst->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
            }
            if (g_debug_frame && (src->aspect & VK_IMAGE_ASPECT_DEPTH_BIT)) {
                static int nd;
                char path[128];
                snprintf(path, sizeof path, "build/fbdepth_%03d_src.pgm", nd);
                debug_save_depth(src, path);
                snprintf(path, sizeof path, "build/fbdepth_%03d_snap.pgm", nd++);
                debug_save_depth(dst, path);
                cb = vk_cmd();
            }
            feedback_tex[nfeedback] = t;
            feedback_snap[nfeedback] = dst;
            feedback_view[nfeedback++] = vk_image_view(dst, VK_IMAGE_VIEW_TYPE_2D, src->format, 0, 1, 0, 1, id, sa);
            if (si < 0) { static int rr; si = rr++ & 7; snap_tex[si] = t; }
            snap_ok[si] = true, snap_any = true;
            snap_fb_dirty[si] = false;
            if (in_pass && !st.rt_dirty) prof_dirty[1]++;
            st.rt_dirty = true;
        }
}

// TOTK on a screen taller than 16:9 (cbuf_info tall_layout): the layouts draw in the final image's middle 16:9 band, but
// a draw that copies a piece of the final image into a texture of its own - nn::ui2d's captures (fs 541c3f6c: the save
// list's header band, the gauges' discs by the minimap), the piece given by its vertices - takes it where the 16:9
// image had it: the save list's header showed again, 44 px under itself (1920x1200, 2026-12-08). Such a draw, into a
// target of even scale (not the presented image, not a target widened to the window), samples a copy of that band
// stretched over the whole image instead: one blit a capture, only while the tall layout is on. Not on the map: its
// layout is spread over the whole height (tall_layout, its terrain drawn this frame or the one before), as the image
// is, and its captures (the info box's blue bars) take the image as it is - with the band they showed its texts twice.
// On a screen wider than 16:9 the same, across, outside the world: the save list's header showed a dark band under
// itself and its line squeezed to 1/g of its width (20:9, 2026-12-08). Not while playing (widescreen_world_play): the
// HUD's panes go out to the screen's edges (hud_dx_143) and its gauges' discs, with the middle band, turned purple.
// Not on the map either (cbuf_info: its layout spread across the whole width, wide_map_frame): with the band - in the
// middle, or moved with each pane - its info box's rows showed bright blue bars.
static NvnTexture *band_tex;  // (the final image this draw samples; texture_info binds band_view for it)
static VkImageView band_view;
static TexBackend band_img;
static uint64_t tall_map_frame;  // (tall_layout: the frame the map's terrain was last drawn in)
static uint64_t wide_map_frame;  // (cbuf_info, a screen wider than 16:9: the same)
static bool wide_map_on(void);
static void resolve_band(Prog *pr) {
    band_tex = NULL;
    if (g_game_version != 143 || !pr->fi || !pr->fi->ntex || !st.rt.ncolor || !st.rt.color[0]) return;
    if (tall_map_frame && renderer_present_count() - tall_map_frame <= 1) return;
    extern float widescreen_factor(void);
    extern bool widescreen_allowed(void);
    extern bool widescreen_tall_shape(double shape);
    extern bool widescreen_world_play(void);
    float g = widescreen_factor();
    bool tall = g < 0.999f && widescreen_tall_shape(g);
    if (!(tall || g > 1.001f) || !widescreen_allowed()) return;
    if (!tall && (widescreen_world_play() ||
                  (wide_map_frame && renderer_present_count() - wide_map_frame <= 1 && wide_map_on())))
        return;
    float rsx, rsy;
    renderer_texture_scale(st.rt.color[0], &rsx, &rsy);
    if (vk_texture_scale_group(st.rt.color[0]) == RS_OUT || fabsf(rsx - rsy) > 0.01f * rsy) return;
    for (int i = 0; i < pr->fi->ntex; i++) {
        NvnTexture *t = shader_texture_object(1, &pr->fi->tex[i]);
        if (!t || !t->backend || vk_texture_scale_group(t) != RS_OUT || t->levels > 1) continue;
        float sx, sy;
        renderer_texture_scale(t, &sx, &sy);
        if (fabsf(sx - sy) <= 0.01f * sy) continue;
        vk_end_pass();
        TexBackend *s = vk_tex(t, true);
        if (naliases || nstale) { alias_catch_up(t); s = alias_read(t)->backend; }
        if (!s || !s->image || s->samples > 1 || (s->aspect & VK_IMAGE_ASPECT_DEPTH_BIT)) return;
        TexBackend *d = &band_img;
        if (d->image && (d->width != s->width || d->height != s->height || d->format != s->format)) {
            vk_views_forget(d);  // (resolution change)
            vk_defer_image(d->image, d->mem);
            d->image = VK_NULL_HANDLE;
            d->mem = VK_NULL_HANDLE;
        }
        if (!d->image) {
            VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = s->format,
                                    .extent = {s->width, s->height, 1}, .mipLevels = 1, .arrayLayers = 1,
                                    .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                                    .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
            VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
            if (vmaCreateImage(g_vk.vma, &ci, &ai, &d->image, &d->mem, NULL) != VK_SUCCESS) { d->image = VK_NULL_HANDLE; return; }
            d->format = s->format; d->width = s->width; d->height = s->height; d->depth = 1; d->layers = 1; d->levels = 1;
            d->samples = 1; d->aspect = s->aspect; d->base_type = VK_IMAGE_VIEW_TYPE_2D;
            vk_image_init_layout(vk_cmd(), d->image, d->aspect);
        }
        // (the band: the 16:9 image at the smaller of the two scales, in the middle - as scissor_rect places it)
        float u = fminf(sx, sy);
        int bw = (int)lroundf(t->width * u), bh = (int)lroundf(t->height * u);
        if (bw > (int)s->width) bw = (int)s->width;
        if (bh > (int)s->height) bh = (int)s->height;
        int ox = ((int)s->width - bw) / 2, oy = ((int)s->height - bh) / 2;
        VkCommandBuffer cb = vk_cmd();
        vk_full_barrier(cb);
        gp_mark(cb, "%s capture band %dx%d of %ux%u", tall ? "tall" : "wide", bw, bh, s->width, s->height);
        VkImageBlit bl = {.srcSubresource = {s->aspect, 0, 0, 1}, .srcOffsets = {{ox, oy, 0}, {ox + bw, oy + bh, 1}},
                          .dstSubresource = {d->aspect, 0, 0, 1}, .dstOffsets = {{0, 0, 0}, {(int32_t)d->width, (int32_t)d->height, 1}}};
        vkCmdBlitImage(cb, s->image, VK_IMAGE_LAYOUT_GENERAL, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &bl,
                       rt_kind(t->format) ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);
        static const VkComponentMapping id = {0};
        band_view = vk_image_view(d, VK_IMAGE_VIEW_TYPE_2D, d->format, 0, 1, 0, 1, id, d->aspect);
        band_tex = t;
        if (ct_on())
            LOG("[ct] %s capture band %p %dx%d+%d+%d of %ux%u\n", tall ? "tall" : "wide", (void *)t, bw, bh, ox, oy, s->width, s->height);
        st.rt_dirty = true;
        return;
    }
}

// ================================================================== resource binding
static VkDescriptorBufferInfo ubo_span(VkSpan s, uint64_t size) {
    uint64_t max = g_vk.props.limits.maxUniformBufferRange;
    return (VkDescriptorBufferInfo){s.buf, s.off, size > max ? max : size};
}

#ifdef __ANDROID__
// Constant buffers read in place (LARECOMP_UBO_DIRECT=1): with the guest heap placed in GPU memory (vk_heap_place) a
// constant buffer there can be bound as it is, at its offset in the heap buffer, instead of copied for every draw
// (~3 ms of a 60 fps frame in BOTW 1.8.2's world, ~8000 copies). Not the ones the game rewrites inside a command list
// (nvnCommandBufferUpdateUniformBuffer, about one per draw: a draw before the update must not see it, which only a
// copy keeps): their 256-byte blocks are marked when the update is recorded (cmdbuf.c), before the render thread
// translates that list, and stay copied.
// (ubo_marks.h: the table, its stop at 3/4 and why)
#include "ubo_marks.h"
enum { UBO_INLINE_SLOTS = 1 << 16 };
static _Atomic uint64_t ubo_inline[UBO_INLINE_SLOTS];
static _Atomic uint32_t ubo_inline_span[UBO_INLINE_SLOTS];
static UboMarks ubo_marks = {.blk = ubo_inline, .span = ubo_inline_span, .slots = UBO_INLINE_SLOTS, .shift = 48};
#define ubo_inline_gen ubo_marks.gen
static int ubo_inline_slot(uint64_t blk) { return ubo_marks_slot(&ubo_marks, blk); }
static bool ubo_inline_has(uint64_t blk) { return ubo_marks_has(&ubo_marks, blk); }
void vk_ubo_inline_mark(uint64_t addr, uint64_t size) {
    bool filled = ubo_marks_add(&ubo_marks, addr, size);
    // (the table's use in the log: at 4096 blocks and each doubling, and when it stops taking new ones)
    static _Atomic uint32_t logged = 2048;
    uint32_t u = atomic_load_explicit(&ubo_marks.used, memory_order_relaxed), l = atomic_load_explicit(&logged, memory_order_relaxed);
    if (u >= l * 2 && atomic_compare_exchange_strong(&logged, &l, l * 2))
        LOG("[vk] uniform update marks: %u blocks of 256 bytes (of %u)\n", u, ubo_marks_cap(&ubo_marks));
    if (filled)
        LOG("[vk] uniform update marks: table full at %u blocks; from now on every constant buffer is copied per draw\n", u);
}
static bool ubo_direct(uint64_t addr, uint64_t size, VkDescriptorBufferInfo *out);  // (below gmem_buf)
static bool cbwin_bind(int stage, int k, uint64_t addr, uint64_t size, VkDescriptorBufferInfo *out);
static bool gmem_placed_(void);
static uint64_t cbwin_row_(uint64_t addr, uint64_t size);
#endif
// (cbwin) the patch buffers of the draw being bound, vertex and fragment: shader.h maxwell_cb_window
static struct { uint32_t m[4], rows[64][4]; } cbw_patch[2];

// Constant buffer k of a stage (renderer.m bind_cbufs), copied into transient memory.
// BOTW's half-size passes on a scaled scene (from SavageWindRecomp's up_fix, MIT): the draws that bring its half-size
// buffers (lighting, the sun's shadow mask, the clouds) back to the full image pick, per pixel, the half-size texel whose
// depth is nearest (the deferred lighting's fs 966dae9aeabc743a and its variants, the clouds' fs c233c59930c7a676:
// textureGather of the half-size depth, then the sample point moved toward the best texel). The gather reads the scaled
// image's texels; the move is in the game's: the vertex shader takes the texel grid from a constant row (c[3] row 18 =
// 1600, 900, 1/1600, 1/900), the clouds their step from a fragment constant (1/800, 1/450). Scaled - Video > Internal
// resolution above the game's 1600x900 (75% or 100% of a 3200x1440 screen) - each pixel's lighting came from texels off
// at every depth edge: a dark mesh of dotted lines over the ground and along edges, gone at 50% (players, 2026-10-28).
// In draws that gather from a texture at their target's scale, a vertex constant row (w, h, 1/w, 1/h) with (w, h) the
// target's size times 1/4 .. 4 becomes that size times the gathered texture's own scale, and a fragment constant pair
// (1/w, 1/h) of the gathered texture's size its allocated texel. At the game's own size nothing changes.
// LARECOMP_NO_UPSAMPLE_FIX=1: as before.
static struct { uint32_t gw, gh; float sx, sy; uint32_t tw, th, aw, ah; } up_fix;  // (the draw in progress; sx 0: not one)

static bool up_patch(uint64_t addr, uint64_t size, VkDescriptorBufferInfo *out) {  // the vertex stage's texel grid
    const float *g = (const float *)(uintptr_t)addr;
    static float buf[0x10000 / 4];
    static int nlog;
    bool found = false;
    uint64_t nw = (size < sizeof buf ? size : sizeof buf) / 4;
    for (uint64_t i = 0; i + 3 < nw; i += 4) {  // (a vec4: 16-byte aligned)
        float w = g[i], h = g[i + 1];
        if (!(w >= 16 && h >= 16) || fabsf(w * g[i + 2] - 1) > 1e-5f || fabsf(h * g[i + 3] - 1) > 1e-5f) continue;
        bool match = false;
        for (int k = -2; k <= 2 && !match; k++) {
            float f = k < 0 ? 1.0f / (float)(1 << -k) : (float)(1 << k);
            match = w == (float)up_fix.gw * f && h == (float)up_fix.gh * f;
        }
        if (!match) continue;
        if (!found) memcpy(buf, g, nw * 4);
        found = true;
        buf[i] = w * up_fix.sx, buf[i + 1] = h * up_fix.sy;
        buf[i + 2] = g[i + 2] / up_fix.sx, buf[i + 3] = g[i + 3] / up_fix.sy;
        if (nlog < 4) {
            nlog++;
            LOG("[upsample] %ux%u target at %.2fx%.2f: texel grid %gx%g -> %gx%g (vertex constant buffer row %llu)\n", up_fix.gw,
                up_fix.gh, up_fix.sx, up_fix.sy, w, h, buf[i], buf[i + 1], (unsigned long long)(i / 4));
        }
    }
    if (found) *out = ubo_span(vk_transient_copy(buf, nw * 4, 256), nw * 4);
    return found;
}

static bool up_patch_frag(uint64_t addr, uint64_t size, VkDescriptorBufferInfo *out) {  // the fragment stage's step
    if (!up_fix.tw || !up_fix.th || (up_fix.tw == up_fix.aw && up_fix.th == up_fix.ah)) return false;
    const float *g = (const float *)(uintptr_t)addr;
    float tx = 1.0f / (float)up_fix.tw, ty = 1.0f / (float)up_fix.th;
    static float buf[0x10000 / 4];
    static int nlog;
    bool found = false;
    uint64_t nw = (size < sizeof buf ? size : sizeof buf) / 4;
    for (uint64_t i = 0; i + 1 < nw; i += 2) {  // (a vec2: 8-byte aligned)
        if (fabsf(g[i] - tx) > tx * 1e-5f || fabsf(g[i + 1] - ty) > ty * 1e-5f) continue;
        if (!found) memcpy(buf, g, nw * 4);
        found = true;
        buf[i] = 1.0f / (float)up_fix.aw, buf[i + 1] = 1.0f / (float)up_fix.ah;
        if (nlog < 4) {
            nlog++;
            LOG("[upsample] %ux%u texture at %ux%u: fragment texel size %g %g -> %g %g (word %llu)\n", up_fix.tw, up_fix.th,
                up_fix.aw, up_fix.ah, tx, ty, buf[i], buf[i + 1], (unsigned long long)i);
        }
    }
    if (found) *out = ubo_span(vk_transient_copy(buf, nw * 4, 256), nw * 4);
    return found;
}

// nn::ui2d: a pane (its vertex constants f, cb3, at least 0x230 bytes) at the layout's middle in x whose rectangle is
// as wide as the 1280-unit layout, centred - at any height and y (a full screen's black, a band across it). The
// rectangle drawn: cb3[33] (size, then origin), in the textured panes' vertex shaders and the window panes' alike (a
// window's frame pieces each; cb3[11] is the whole window's size - by it, every piece of the menu's 4590-wide windows
// counted, the hearts and the rupee too, and moved out g times farther: they jumped when the menu's page turned).
// Off the middle too when it still covers the wide screen there (half its width past the offset by 960 units: a
// menu's dark bands, 4590 wide, slide with its pages - clipped as narrower panes, they left lighter strips each side).
// (#66) the map's layout spread out with its stretched terrain on the wide image (cbuf_info); LARECOMP_WIDE_MAP=0: off
static bool wide_map_on(void) {
    static int on = -1;
    if (on < 0) on = !getenv("LARECOMP_WIDE_MAP") || atoi(getenv("LARECOMP_WIDE_MAP")) != 0;
    return on;
}

static bool full_width_pane(const float *f) {
    float ax = fabsf(f[19]);
    return f[132] >= 1279.5f && fabsf(f[134] + f[132] * 0.5f) < 0.5f && (ax < 1.0f || f[132] * 0.5f - ax >= 960.0f);
}

// ... or a piece of a window that is (cb3[11]: the window's size): not clipped to the 16:9 part in the menus - the
// menu's dimming is such a window, drawn in pieces (clipped, the cutout at its sides came back). Not moved by it.
static bool full_width_window(const float *f) {
    float ax = fabsf(f[19]);
    return full_width_pane(f) || (f[44] >= 1279.5f && f[44] < 100000.0f && f[45] > 0 && f[46] == 0 && f[47] == 0 &&
                                  (ax < 1.0f || f[44] * 0.5f - ax >= 960.0f));
}

// LARECOMP_LOG_PANEFIX=1 (diagnosis): each layout draw cbuf_info changes for the wide screen, and why
static void panefix_log(const char *why, const float *f) {
    static int on = -1;
    if (on < 0) on = getenv("LARECOMP_LOG_PANEFIX") != NULL;
    if (!on) return;
    extern bool framepace_in_menu(void);
    extern bool widescreen_in_menu(void);
    LOG("[panefix] frame %llu fs %016llx %s x %.1f r33 %.0f %.0f r11 %.0f %.0f menu %d/%d\n", (unsigned long long)renderer_present_count(),
        (unsigned long long)g_cur_fs_hash, why, f[19], f[132], f[133], f[44], f[45], framepace_in_menu(), widescreen_in_menu());
}

// TOTK's HUD out to the screen's edges (widescreen.c widescreen_hud_shift_143), by rows: a pane drawn right after one of
// the same shader and near it (a row of hearts, 40 of them reaching almost to the middle in the 100% save) moves as the
// first of its row did - by its own place, the hearts nearer the middle moved less and the row came apart.
static float hud_dx_143(float x) {  // (per shader: a heart's fill and frame may be drawn by turns)
    extern float widescreen_hud_shift_143(float x);
    static struct { uint64_t fs, frame; float x, d; } row[8];
    static unsigned next;
    uint64_t pf = renderer_present_count();
    int i = 0;
    while (i < 8 && row[i].fs != g_cur_fs_hash) i++;
    float d;
    if (i < 8 && row[i].frame == pf && fabsf(x - row[i].x) < 150.0f) d = row[i].d;
    else d = widescreen_hud_shift_143(x);
    if (i == 8) i = (int)(next++ & 7);
    row[i].fs = g_cur_fs_hash, row[i].frame = pf, row[i].x = x, row[i].d = d;
    return d;
}

// TOTK's layouts on a screen taller than 16:9 (cbuf_info, its copy m of the pane's constants f; v: how much taller than
// the 16:9 band the screen is): each draws in the middle 16:9 band, in its own proportions (the projection's y row / v;
// text: its one matrix's y row), and a pane covering the whole layout - a screen's background, a menu's blurred world or
// dimming, the loading screens' black - still covers the whole height (its y row * v). The map (#66) spreads up and down
// with its terrain, as across on a wide screen. While playing in the world the HUD's top and bottom pieces move out to
// the screen's edges (widescreen.c widescreen_hud_shift_v_143), from where the minimap group's move up puts them (dy:
// widescreen_hud_top).
static void tall_layout(const float *f, float *m, uint64_t size, float v, float dy) {
    extern float widescreen_hud_shift_v_143(float y);
    uint64_t pf = renderer_present_count();
    bool pane = size >= 0x230;
    if (pane && fabsf(f[132] - 2250.0f) < 0.5f && fabsf(f[133] - 1080.0f) < 0.5f && fabsf(f[134] + 1125.0f) < 0.5f &&
        fabsf(f[19]) < 1.0f && wide_map_on())
        tall_map_frame = pf;  // (its terrain: resolve_band reads it too)
    bool map = tall_map_frame && pf - tall_map_frame <= 1;
    bool full = pane && f[132] >= 1919.5f && f[133] >= 1079.5f && fabsf(fabsf(f[135]) - f[133] * 0.5f) < 0.5f &&
                fabsf(f[23]) < 1.0f;
    for (int i = 4; i < 8; i++) m[i] /= v;
    if (full)
        for (int i = 20; i < 24; i++) m[i] *= v;
    else if (map && pane) {
        if (fabsf(f[23]) < 1.0f && f[133] > 1081.0f)  // (a piece reaching past the band's top and bottom: whole)
            for (int i = 20; i < 24; i++) m[i] *= v;
        else
            m[23] = fabsf(f[23]) <= 540.0f ? f[23] * v : f[23] + copysignf(540.0f * (v - 1), f[23]);
    } else if (map)
        m[7] = f[7];  // (text: its origin where the spread layout puts it)
    else if (pane)
        m[23] += widescreen_hud_shift_v_143(f[23] + dy);
    else
        m[7] += widescreen_hud_shift_v_143(f[7] * 540.0f + dy) / (540.0f * v);  // (text: its origin, in NDC)
    if (pane) m[23] += dy;
    else m[7] += dy / (540.0f * v);  // (#138: the clock up with the minimap group)
    if (pane && (full || m[23] != f[23] + dy)) panefix_log(full ? "tall full" : map ? "tall map" : "tall hud", f);
}

static VkDescriptorBufferInfo cbuf_info(int stage, ShaderInfo *si, int k, uint32_t gx, uint32_t gy, uint32_t gz) {
    static const uint8_t zeros[0x10000];
    if (k == 0) {
        uint32_t drv[0x800 / 4];
        uint64_t size = si->cbuf_size[0] > sizeof drv ? sizeof drv : (si->cbuf_size[0] ? si->cbuf_size[0] : 256);
        if (size < 0x500 && stage == 5) size = 0x500;
        static int enabled = -1;
        if (enabled < 0) {
            const char *e = getenv("LARECOMP_VK_DRIVER_CONSTANTS");
            enabled = !e || atoi(e) != 0;
        }
        int ab = AB("drvconst");
        bool compact = ab >= 0 ? ab == 1 : enabled;
        // Only bytes visible to this shader need initialization. Graphics shaders
        // whose cb0 ends before the storage-buffer table see an all-zero block.
        uint32_t base = 0x110 + 0x100 * (stage == 1 ? 4 : 0);
        if (compact && stage != 5 && size <= base)
            return ubo_span(copy_dedupe(stage == 1 ? DEDUPE_DRV_F : DEDUPE_DRV_V, zeros, size, 256), size);
        memset(drv, 0, compact ? size : sizeof drv);
        if (stage == 5) {
            drv[0x200 / 4] = gx; drv[0x204 / 4] = gy; drv[0x208 / 4] = gz;
            for (int i = 0; i < 16; i++) {
                uint32_t *u = &drv[(0x210 + 16 * i) / 4];
                u[0] = (uint32_t)st.ubuf[5][i].addr; u[1] = (uint32_t)(st.ubuf[5][i].addr >> 32); u[2] = (uint32_t)st.ubuf[5][i].size;
                uint32_t *e = &drv[(0x310 + 16 * i) / 4];
                e[0] = (uint32_t)st.sbuf[5][i].addr; e[1] = (uint32_t)(st.sbuf[5][i].addr >> 32); e[2] = (uint32_t)st.sbuf[5][i].size;
            }
        } else {
            for (int i = 0; i < 16 && (!compact || base + 16u * i < size); i++) {
                uint32_t *e = &drv[(base + 16 * i) / 4];
                e[0] = (uint32_t)st.sbuf[stage][i].addr;
                e[1] = (uint32_t)(st.sbuf[stage][i].addr >> 32);
                e[2] = (uint32_t)st.sbuf[stage][i].size;
            }
        }
        return ubo_span(copy_dedupe(stage == 5 ? DEDUPE_DRV_C : stage == 1 ? DEDUPE_DRV_F : DEDUPE_DRV_V, drv, size, 256), size);
    }
    if (k == 1) {  // compiler constants stored after the shader code
        NvnShaderStage *ss = &st.program->stages[stage];
        uint64_t size = ss->const_size ? ss->const_size : 16;
        if (size < si->cbuf_size[1]) size = si->cbuf_size[1];
        return ubo_span(guest_copy(ss->code_addr + ss->const_offset, size, GC_CONST), size);  // (constant: shared per submission)
    }
    int idx = k - 3;  // cbuf_base
    Range r = (idx >= 0 && idx < 18) ? st.ubuf[stage][idx] : (Range){0, 0};
    uint64_t size = si->cbuf_size[k] ? si->cbuf_size[k] : 256;
    if (!r.addr) return ubo_span(vk_transient_copy(zeros, size, 256), size);
    if ((si->cbuf_dynamic & (1u << k)) && r.size) size = r.size > 0x10000 ? 0x10000 : r.size;
    if (size > r.size && r.size) size = r.size;
    if (size < 16) size = 16;
#ifdef __ANDROID__
    if (submitted_model && stage == 0 && k == NVN_MODEL_SLOT + 3 && r.addr == submitted_model_addr &&
        size <= NVN_MODEL_BLOCK_BYTES && st.ubuf[0][1].size == 2368 &&
        !model_device_pages[(r.addr - HEAP_BASE) >> 12] && !ubo_inline_has(r.addr >> 8))
        return ubo_span(vk_transient_copy(submitted_model, size, 256), size);
#endif
    // An address outside the game's memory ended the game in the copy below after two hours (SavageWindRecomp #640,
    // 6e39721): read as an unbound buffer, and logged
    if (r.addr < GUEST_LO || r.addr >= GUEST_HI || size > GUEST_HI - r.addr) {
        static int nbad;
        if (nbad++ < 16)
            LOG("[vk] constant buffer %d of stage %d at %llx (%llu bytes) is outside the game's memory: read as zeros\n", k,
                stage, (unsigned long long)r.addr, (unsigned long long)size);
        return ubo_span(vk_transient_copy(zeros, size, 256), size);
    }
    if (g_debug_frame && getenv("LARECOMP_DUMP_CBUF_FS")) {
        // (diagnosis) LARECOMP_DUMP_CBUF_FS=<fs hash>+<fs hash>...: in debug frames, every constant buffer of those
        // fragment shaders' draws, as floats (the first 0x400 bytes)
        static uint64_t want[16];
        static int nwant = -1;
        if (nwant < 0) {
            nwant = 0;
            for (const char *e = getenv("LARECOMP_DUMP_CBUF_FS"); *e && nwant < 16;) {
                want[nwant++] = strtoull(e, (char **)&e, 16);
                while (*e == '+' || *e == ',') e++;
            }
        }
        bool hit = false;
        for (int i = 0; i < nwant; i++) hit |= want[i] == g_cur_fs_hash;
        if (hit) {
            const float *f = (const float *)(uintptr_t)r.addr;
            uint64_t n = size < 0x400 ? size / 4 : 0x100;
            LOG("[cbdump] frame %llu fs %016llx stage %d cb%d size %llx at %llx:", (unsigned long long)renderer_present_count(),
                (unsigned long long)g_cur_fs_hash, stage, k, (unsigned long long)size, (unsigned long long)r.addr);
            for (uint64_t i = 0; i < n; i++) LOG(" %g", f[i]);
            LOG("\n");
            static int nfile;  // (and, with LARECOMP_DEBUG_DIR, the whole buffer: <dir>/cb_<fs>_<frame>_s<stage>_cb<k>_<n>.bin)
            const char *dir = getenv("LARECOMP_DEBUG_DIR");
            if (dir && nfile < 64) {
                char path[1100];
                snprintf(path, sizeof path, "%s/cb_%016llx_%llu_s%d_cb%d_%d.bin", dir, (unsigned long long)g_cur_fs_hash,
                         (unsigned long long)renderer_present_count(), stage, k, nfile++);
                FILE *fp = fopen(path, "wb");
                if (fp) { fwrite(f, 1, size, fp); fclose(fp); }
            }
        }
    }
    {   // LARECOMP_LOG_FS_CB=<fs hash>:<stage 0 vs / 1 fs>:<cbuf>:<first row>:<rows> (diagnosis): that cbuf of the first
        // draw of that fragment shader each frame, as floats - a value that jumps for one frame shows here
        static uint64_t want = ~0ull, last_frame = ~0ull;
        static int wstage, wk, wrow, wrows;
        if (want == ~0ull) {
            const char *e = getenv("LARECOMP_LOG_FS_CB");
            want = 0;
            if (e) {
                unsigned long long h;
                if (sscanf(e, "%llx:%d:%d:%d:%d", &h, &wstage, &wk, &wrow, &wrows) == 5) want = h;
            }
        }
        if (want && g_cur_fs_hash == want && stage == wstage && k == wk && renderer_present_count() != last_frame) {
            last_frame = renderer_present_count();
            char line[2048];
            int n = 0;
            const float *f = (const float *)(uintptr_t)r.addr;
            for (int i = wrow * 4; i < (wrow + wrows) * 4 && (uint64_t)(i * 4) < size && n < (int)sizeof line - 32; i++)
                n += snprintf(line + n, sizeof line - n, "%s%g", i % 4 ? " " : " | ", f[i]);
            LOG("[fscb] frame %llu cb%d:%s\n", (unsigned long long)last_frame, k, line);
        }
    }
    {   // LARECOMP_LOG_CBUF=<fs hash>: the first floats of the draws of that fragment shader get in cb3 (its stage's
        // first game buffer), as copied - a race with the game's writes shows here without a debug frame's timing.
        // <fs hash>:<bank>[,<bank>...]: all of those banks (cb<bank> in the GLSL), row by row, for its first 16 draws
        static uint64_t want = ~0ull;
        static uint32_t want_k = 1u << 3;
        static int nbank;
        static uint64_t cbuf_from;
        if (want == ~0ull) {
            const char *e = getenv("LARECOMP_LOG_CBUF");
            cbuf_from = getenv("LARECOMP_LOG_CBUF_FROM") ? strtoull(getenv("LARECOMP_LOG_CBUF_FROM"), NULL, 10) : 0;
            char *end = NULL;
            want = e ? strtoull(e, &end, 16) : 0;
            if (end && *end == ':')
                for (want_k = 0; *end == ':' || *end == ',';) want_k |= 1u << (strtoul(end + 1, &end, 10) & 31);
        }
        if (want && g_cur_fs_hash == want && (want_k >> k & 1) && stage != 0) {
            const float *f = (const float *)(uintptr_t)r.addr;
            if (want_k == 1u << 3)
                LOG("[cbuf] %llx: %.3f %.3f %.3f %.3f + %.3f %.3f %.3f %.3f\n", (unsigned long long)r.addr, f[0], f[1], f[2],
                    f[3], f[4], f[5], f[6], f[7]);
            else if (renderer_present_count() >= cbuf_from && nbank++ < 16)  // (from frame LARECOMP_LOG_CBUF_FROM)
                for (uint64_t i = 0; i < size / 16 && i < 64; i++)
                    LOG("[cbuf] frame %llu cb%d[%llu] %g %g %g %g\n", (unsigned long long)renderer_present_count(), k,
                        (unsigned long long)i, f[4 * i], f[4 * i + 1], f[4 * i + 2], f[4 * i + 3]);
        }
        if (want && g_cur_fs_hash == want && k == 3 && stage == 0) {  // (and the vertex stage's, 40 floats)
            const float *f = (const float *)(uintptr_t)r.addr;
            char line[640];
            int n = 0;
            for (int i = 0; i < 40 && i * 4 < (int)size; i++) n += snprintf(line + n, sizeof line - n, "%s%.3f", i % 4 ? " " : " | ", f[i]);
            LOG("[cbuf] vs %llx size %llx:%s\n", (unsigned long long)r.addr, (unsigned long long)size, line);
        }
    }
    if (up_fix.sx > 0 && (stage == 0 || stage == 1)) {  // (a scaled scene's half-size upsample: up_fix - before the
        VkDescriptorBufferInfo d;                       //  in-place reads, which would bind the game's own values)
        if (stage == 0 ? up_patch(r.addr, size, &d) : up_patch_frag(r.addr, size, &d)) return d;
    }
#ifdef __ANDROID__
    {
        VkDescriptorBufferInfo d;
        if (ubo_direct(r.addr, size, &d)) return d;
    }
#endif
    // snapshot: later CPU writes must not leak in. Shared by the draws of one submission binding the same range:
    // within a command list nothing writes guest memory (no inline UpdateUniformBuffer: that writes through below
    // and drops the shared copies).
    if (stage == 0 && idx == 0 && size >= 64) {
        // Widescreen: what the HUD's layouts draw through the widened camera moves out towards the screen's edge
        // (widescreen.c widescreen_hud_shift), in its own copy. nn::ui2d's panes: the layout camera's projection in
        // cb3[0..3], the pane's matrix in cb3[4..6] (its x at [4][3]); its text: one matrix, projection times the pane's,
        // whose origin (the text's start) shows where it is - its rows 0 plus a share of row 3 move it on the screen.
        extern float widescreen_hud_shift(float x);
        extern float widescreen_factor(void);
        extern bool widescreen_ui_centred(void);
        const float *f = (const float *)(uintptr_t)r.addr;
        NvnTexture *t0 = st.rt.ncolor ? st.rt.color[0] : NULL;
        {   // LARECOMP_LOG_UIPANE=1 (diagnosis): each fragment shader drawing into the final image, once: its first
            // vertex constants (the layout's projection rows, the pane's x)
            static int on = -1;
            if (on < 0) on = getenv("LARECOMP_LOG_UIPANE") != NULL;
            static uint64_t seen[256];
            static int nseen;
            if (on && t0 && vk_texture_scale_group(t0) == RS_OUT && nseen < 256) {
                bool found = false;
                uint64_t key = g_cur_fs_hash ^ (uint64_t)(int64_t)(size >= 0x230 ? f[19] * 16 : 0);
                for (int i = 0; i < nseen && !found; i++) found = seen[i] == key;
                if (!found) {
                    seen[nseen++] = key;
                    bool pn = size >= 0x230;
                    LOG("[uipane] frame %llu fs %016llx size %#llx centred %d | 1/f0 %.2f 1/f5 %.2f f3 %.4f f7 %.4f | f12-15 %g %g %g %g "
                        "| x %.1f m %.3f %.3f | r33 %.1f %.1f %.1f %.1f | r11 %.1f %.1f\n", (unsigned long long)renderer_present_count(),
                        (unsigned long long)g_cur_fs_hash, (unsigned long long)size, widescreen_ui_centred(), f[0] ? 1 / f[0] : 0,
                        f[5] ? 1 / f[5] : 0, f[3], f[7], f[12], f[13], f[14], f[15], pn ? f[19] : 0, pn ? f[16] : 0, pn ? f[21] : 0,
                        pn ? f[132] : 0, pn ? f[133] : 0, pn ? f[134] : 0, pn ? f[135] : 0, pn ? f[44] : 0, pn ? f[45] : 0);
                }
            }
        }
        {   // LARECOMP_LOG_PANES=n (finding the HUD's pieces: widescreen.c widescreen_hud_top): every nth frame (1: 600th),
            // each draw into the final image - its fragment shader and first vertex constants (the projection's rows, the
            // pane's matrix at [4..11], its rectangle at [132..135])
            static int lp = -1;
            if (lp < 0) {
                const char *e = getenv("LARECOMP_LOG_PANES");
                lp = e ? atoi(e) > 1 ? atoi(e) : 600 : 0;
            }
            uint64_t pf = renderer_present_count();
            if (lp && pf % lp == 0 && t0 && vk_texture_scale_group(t0) == RS_OUT)
                LOG("[panes] frame %llu fs %016llx size %#llx proj %.5f %.5f %.4f %.4f | %g %g %g %g | m %.3f %.3f %.3f %.1f / %.3f %.3f %.3f %.1f"
                    " | rect %.1f %.1f %.1f %.1f\n", (unsigned long long)pf, (unsigned long long)g_cur_fs_hash, (unsigned long long)size,
                    f[0], f[5], f[3], f[7], f[12], f[13], f[14], f[15], size >= 0x60 ? f[16] : 0, size >= 0x60 ? f[17] : 0,
                    size >= 0x60 ? f[18] : 0, size >= 0x60 ? f[19] : 0, size >= 0x60 ? f[20] : 0, size >= 0x60 ? f[21] : 0,
                    size >= 0x60 ? f[22] : 0, size >= 0x60 ? f[23] : 0, size >= 0x230 ? f[132] : 0, size >= 0x230 ? f[133] : 0,
                    size >= 0x230 ? f[134] : 0, size >= 0x230 ? f[135] : 0);
        }
        // TOTK: its layouts are 1920x1080 units through an orthographic 16:9 camera (cb3[0..3] = 1/960 across, the last
        // row 0 0 0 1), not widened by the camera hooks. On the wide image each draws in the middle 16:9 part, in its
        // own proportions (the projection's x row / g; text: its one matrix's x row), and a pane as wide as the layout,
        // centred - a screen's background, a menu's blurred world - still covers the whole width (its x row * g).
        // Squeezed back into 16:9 by the present instead, the save list, the loading screens and the menus had bars.
        if (g_game_version == 143 && t0 && vk_texture_scale_group(t0) == RS_OUT && size >= 0x80 && f[0] > 0 && f[1] == 0 &&
            f[2] == 0 && f[4] == 0 && f[12] == 0 && f[13] == 0 && f[14] == 0 && f[15] == 1.0f &&
            fabsf(fabsf(f[5]) / f[0] - 16.0f / 9.0f) < 0.01f) {
            extern bool widescreen_allowed(void);
            // The HUD (its texts are panes too: the clock, the coordinates): the minimap's disc - 288 units across at
            // 765, -360 - tells the minimap is on screen (widescreen.c widescreen_world_play), and with the on-screen
            // controls up the minimap group goes up to the top right (widescreen_hud_top: a pane's y, f[23], y up). Only
            // while that disc is drawn: a talk hides it, and its answers in that corner stay (BOTW's #200).
            extern float widescreen_hud_top(float x, float y);
            extern void widescreen_minimap_seen(void), widescreen_hearts_seen(void);
            float dy = 0;
            if (size >= 0x230) {
                if (g_cur_fs_hash == TOTK_MINIMAP_FS && f[19] > 600.0f && f[23] < -200.0f && f[132] > 200.0f) widescreen_minimap_seen();
                // (the world's first heart, 32x28 at -861, 480: the inventory shows its hearts on the right)
                if (g_cur_fs_hash == TOTK_HEART_FS && fabsf(f[132] - 32.0f) < 0.5f && fabsf(f[133] - 28.0f) < 0.5f &&
                    fabsf(f[19] + 861.0f) < 10.0f && f[23] > 440.0f && f[23] < 500.0f) widescreen_hearts_seen();
                dy = widescreen_hud_top(f[19], f[23]);
            } else {
                // Text has the pane transform baked into its projection: its origin is in NDC.
                dy = widescreen_hud_top(f[3] * 960.0f, f[7] * 540.0f);
            }
            float g = widescreen_factor();
            // (a screen taller than 16:9 - widescreen.c widescreen_tall_shape: the same, up and down - below: tall)
            extern bool widescreen_tall_shape(double shape);
            bool tall = widescreen_allowed() && g < 0.999f && widescreen_tall_shape(g);
            if (tall) {
                float v = 1.0f / g;  // (how much taller than the 16:9 band the screen is)
                VkSpan c = vk_transient_copy(f, size, 256);
                float *m = (float *)c.ptr;
                tall_layout(f, m, size, v, dy);
                return ubo_span(c, size);
            }
            if ((widescreen_allowed() && g > 1.001f) || dy != 0) {
                // Stage matrix patches in L1-cached stack memory before one sequential write to Write-Combined
                // transient memory (avoids ARM64 WC read-modify-write stalls on memory type 0).
                float stack_buf[256];  // (1 KB, float-typed: no aliasing or alignment cast)
                VkSpan c = {0};
                float *m = NULL;
                if (size <= sizeof stack_buf) {
                    memcpy(stack_buf, f, (size_t)size);
                    m = stack_buf;
                } else {
                    c = vk_transient_copy(f, size, 256);
                    m = (float *)c.ptr;
                }
                if (!(widescreen_allowed() && g > 1.001f)) g = 1.0f;
                // The map (#66, BOTWRecomp c9fb160): its terrain, a 2250x1080 pane about the middle drawn first, is
                // stretched across the wide image as below, while its markers, names and frame stayed in the middle
                // 16:9 part - they drifted off their places as the map moved sideways. With it drawn this frame or the
                // one before, the layout spreads out with the terrain: each pane goes g times farther from the middle
                // keeping its shape (past the 16:9 side, 960: moved by the margin it gained), a piece reaching past
                // the sides (the frame's bands, -1125..1125) stretches whole, and text keeps its origin.
                uint64_t pf = renderer_present_count();
                if (size >= 0x230 && fabsf(f[132] - 2250.0f) < 0.5f && fabsf(f[133] - 1080.0f) < 0.5f &&
                    fabsf(f[134] + 1125.0f) < 0.5f && fabsf(f[19]) < 1.0f)
                    wide_map_frame = pf;  // (resolve_band reads it too)
                bool map = g > 1.001f && wide_map_frame && pf - wide_map_frame <= 1 && wide_map_on();
                bool full = size >= 0x230 && f[132] >= 1919.5f && fabsf(f[134] + f[132] * 0.5f) < 0.5f && fabsf(f[19]) < 1.0f;
                for (int i = 0; i < 4; i++) m[i] /= g;
                if (full)
                    for (int i = 16; i < 20; i++) m[i] *= g;
                else if (map && size >= 0x230) {
                    bool past = fabsf(f[19]) < 1.0f && (f[134] < -960.5f || f[134] + f[132] > 960.5f);
                    if (past) for (int i = 16; i < 20; i++) m[i] *= g;
                    else m[19] = fabsf(f[19]) <= 960.0f ? f[19] * g : f[19] + copysignf(960.0f * (g - 1), f[19]);
                } else if (map)
                    m[3] = f[3];  // (text: its origin where the spread layout puts it)
                else if (g > 1.001f) {  // (the HUD out to the screen's edges while playing: widescreen_hud_shift_143)
                    if (size >= 0x230) m[19] += hud_dx_143(f[19]);
                    else m[3] += hud_dx_143(f[3] * 960.0f) / (960.0f * g);  // (text: its origin, in NDC)
                }
                if (size >= 0x230) m[23] += dy;
                else m[7] += dy / 540.0f;
                if (!c.ptr) c = vk_transient_copy(stack_buf, size, 256);
                return ubo_span(c, size);
            }
        }
        // A text's blurred shadow goes with its text (above): the clock's stayed at the bottom when the clock went up with
        // the minimap (#138), and on the wide image each was beside its text
        if (g_game_version == 143 && size == 0x100 && g_cur_fs_hash == TOTK_TEXT_SHADOW_FS && t0 &&
            vk_texture_scale_group(t0) == RS_OUT && f[8] > 0 && f[9] == 0 && f[10] == 0 && f[12] == 0 && f[13] > 0 &&
            f[14] == 0 && f[20] == 0 && f[21] == 0 && f[22] == 0 && f[23] == 1.0f) {
            extern bool widescreen_allowed(void);
            extern float widescreen_hud_top(float x, float y);
            float dy = widescreen_hud_top(f[11] * 960.0f, f[15] * 540.0f), g = widescreen_factor();
            bool wide = widescreen_allowed() && g > 1.001f;
            // (a screen taller than 16:9: as its text in tall_layout - in the band, its y row / v, and to the top or bottom
            // edge with it)
            extern bool widescreen_tall_shape(double shape);
            extern float widescreen_hud_shift_v_143(float y);
            bool tall = widescreen_allowed() && g < 0.999f && widescreen_tall_shape(g);
            if (wide || tall || dy != 0) {
                float m[64];
                memcpy(m, f, sizeof m);
                if (wide) {
                    bool map = wide_map_frame && renderer_present_count() - wide_map_frame <= 1 && wide_map_on();
                    for (int i = 8; i < 12; i++) m[i] /= g;
                    if (map) m[11] = f[11];
                    else m[11] += hud_dx_143(f[11] * 960.0f) / (960.0f * g);
                }
                if (tall) {
                    float v = 1.0f / g;
                    bool map = tall_map_frame && renderer_present_count() - tall_map_frame <= 1;
                    for (int i = 12; i < 16; i++) m[i] /= v;
                    if (map) m[15] = f[15];
                    else m[15] += (widescreen_hud_shift_v_143(f[15] * 540.0f + dy) + dy) / (540.0f * v);
                } else
                    m[15] += dy / 540.0f;
                return ubo_span(vk_transient_copy(m, size, 256), size);
            }
        }
        if (widescreen_ui_centred() && t0 && vk_texture_scale_group(t0) == RS_OUT && f[12] == 0 && f[13] == 0 && f[14] == -1.0f &&
            f[1] == 0 && f[2] == 0) {
            float g = widescreen_factor();
            extern bool framepace_in_menu(void);
            if (g_debug_frame && size >= 0x230 && f[15] == 0)
                LOG("[pane] fs %016llx x %.1f y %.1f m %.3f %.3f proj %.3f %.3f wide %d\n", (unsigned long long)g_cur_fs_hash, f[19],
                    f[23], f[16], f[21], f[0], f[5], g_wide_backdrop);
            if (size >= 0x230 && f[15] == 0 && f[0] > 0 && fabsf(f[5] / f[0] - 16.0f / 9.0f * g) < 0.01f && g_wide_backdrop &&
                fabsf(f[19]) < 1.0f && (g_cur_fs_hash == 0xd4fa32dabc35066cull || g_cur_fs_hash == 0xc94630386244616eull)) {
                // (the blurred world: nn::ui2d's textured pane shader, centred; and the pause menu's layer over it that
                // holds the 3D Link and the menu's darkening, c9463038 - left in the middle 16:9 part, it darkened only
                // that part: an edge each side, 2026-10-28)
                VkSpan c = vk_transient_copy(f, size, 256);  // (the pane's x row, about the layout's middle)
                for (int i = 16; i < 20; i++) ((float *)c.ptr)[i] *= g;
                return ubo_span(c, size);
            } else if (size >= 0x230 && f[15] == 0 && f[0] > 0 && fabsf(f[5] / f[0] - 16.0f / 9.0f * g) < 0.01f &&
                       full_width_pane(f)) {
                panefix_log("full-width", f);
                // A pane as wide as the layout, about its middle (the Game Over screen's black, a menu's dimming, a
                // loading screen's band) covers the widened screen, not only its middle 16:9 part (the world showed at
                // the sides, 2026-10-28), at any scale (the Game Over fade animates it)
                VkSpan c = vk_transient_copy(f, size, 256);
                for (int i = 16; i < 20; i++) ((float *)c.ptr)[i] *= g;
                return ubo_span(c, size);
            } else if (size >= 0x230 && f[15] == 0 && f[0] > 0 && g > 1.001f && fabsf(f[5] / f[0] - 16.0f / 9.0f) < 0.01f) {
                // A layout drawn through a camera of its own left at 16:9 - the inventory's cursor, the loading
                // screens - would stretch across the wide image (the cursor g times farther from the middle than the
                // rest): its projection's x row as the widened camera's, so it lands in the middle 16:9 part like the
                // others. A pane that is the whole layout (the loading screens' black) still covers the screen. The
                // loading screens were drawn stretched and squeezed back into 16:9 with bars by the present - the
                // image shrank to load and stretched back to the world (2026-10-28).
                panefix_log(full_width_pane(f) ? "16:9-cam full-width" : "16:9-cam", f);
                VkSpan c = vk_transient_copy(f, size, 256);
                float *m = (float *)c.ptr;
                for (int i = 0; i < 4; i++) m[i] /= g;
                if (full_width_pane(f))
                    for (int i = 16; i < 20; i++) m[i] *= g;
                return ubo_span(c, size);
            } else if (size >= 0x230 && f[15] == 0 && f[0] > 0 && fabsf(f[5] / f[0] - 16.0f / 9.0f * g) < 0.01f) {
                float d = widescreen_hud_shift(f[19]);
                if (d != 0) {
                    panefix_log("hud-shift", f);
                    VkSpan c = vk_transient_copy(f, size, 256);
                    ((float *)c.ptr)[19] += d;
                    return ubo_span(c, size);
                }
            } else if (f[15] > 1.0f && g > 1.001f && f[0] > 0 && fabsf(f[5] / f[0] - 16.0f / 9.0f) < 0.01f) {
                // Text through a layout camera left at 16:9 (a loading screen's tip): its x row narrowed like the
                // panes' projection above, or it sat apart from its box (2026-10-28)
                VkSpan c = vk_transient_copy(f, size, 256);
                for (int i = 0; i < 4; i++) ((float *)c.ptr)[i] /= g;
                return ubo_span(c, size);
            } else if (f[15] > 1.0f) {
                float d = widescreen_hud_shift(f[3] / f[15] * g * 640.0f);  // (layout x of the origin: 640 g units a side)
                if (d != 0) {
                    VkSpan c = vk_transient_copy(f, size, 256);
                    float *m = (float *)c.ptr, k = d / (640.0f * g);  // (that many NDC units)
                    for (int i = 0; i < 4; i++) m[i] += k * m[12 + i];
                    return ubo_span(c, size);
                }
            }
        }
    }
#ifdef __ANDROID__
    if (si->cbwin_mask >> k & 1u) {
        VkDescriptorBufferInfo d;
        if (cbwin_bind(stage, k, r.addr, size, &d)) return d;
    }
    static int log_cbwin = -1;
    if (log_cbwin < 0) log_cbwin = getenv("LARECOMP_LOG_CBWIN") != NULL;
    if (log_cbwin && (si->cbuf_dynamic >> k & 1u)) {  // (the dynamic ones left copied: why)
        static int n;
        if (n < 40 && !(renderer_present_count() % 97)) {
            n++;
            LOG("[cbwin] stage %d cb%d %llx+%llx mask %x placed %d row %llx\n", stage, k, (unsigned long long)r.addr,
                (unsigned long long)size, si->cbwin_mask, gmem_placed_(), (unsigned long long)cbwin_row_(r.addr, size));
        }
    }
#endif
    int dk = (si->cbuf_dynamic >> k) & 1;
    stat_cb_n[dk]++, stat_cb_bytes[dk] += size;
    if (dk && ct_on()) LOG("[ct] dyncbuf stage %d k %d addr %llx size %llx (bound %llx) fs %016llx\n", stage, k, (unsigned long long)r.addr,
                           (unsigned long long)size, (unsigned long long)r.size, (unsigned long long)g_cur_fs_hash);
    return ubo_span(guest_copy(r.addr, size, GC_UBO), size);
}

// Global memory (shader LDG/STG, maxwell_gmem_base = HEAP_BASE): the guest heap imported as a GPU buffer
// (VK_EXT_external_memory_host), zero-copy like metal.m's g_guest_buffer, so compute results land in guest
// memory. The import pins its pages, so it covers only the heap the game set up (SetHeapSize), made on first use.
// LARECOMP_VK_NO_GMEM=1: no import, reads return zero.
static VkBuffer gmem_buf;
static VkDeviceMemory gmem_mem;
static uint64_t gmem_size;
static bool gmem_coherent;
#ifdef __ANDROID__
static bool gmem_file;    // (placed through a shared file / the driver's map moved: Driver compatibility's heap_file)
static bool gmem_placed;  // (gmem_buf is the guest heap itself, usable as a uniform buffer: vk_heap_place)
#endif

// Non-coherent host-imported heap (Mali: memory type 0xb is DEVICE_LOCAL | HOST_VISIBLE | HOST_CACHED without
// HOST_COHERENT, and VK_EXT_external_memory_host allocations have no vkMapMemory VA in Mali's driver so
// vkFlushMappedMemoryRanges / vkInvalidateMappedMemoryRanges cannot be used): clean CPU cache lines directly by
// host VA before GPU in-place reads, and clean+invalidate CPU cache lines after GPU writes complete.
#define GMEM_WORDS (((HEAP_MAX >> 16) + 63) / 64)
static uint64_t gmem_rblk[GMEM_WORDS];
static bool gmem_rdirty;
static pthread_mutex_t gmem_inv_lock = PTHREAD_MUTEX_INITIALIZER;
static struct { uint64_t lo, hi, seq; } gmem_winv[512];
static _Atomic uint32_t gmem_winv_n;

static inline void host_cache_clean(uint64_t addr, uint64_t size) {
#ifdef __aarch64__
    if (!size) return;
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    uint64_t step = 4ull << ((ctr >> 16) & 0xf);
    for (uint64_t p = addr & ~(step - 1); p < addr + size; p += step)
        __asm__ volatile("dc cvac, %0" :: "r"(p) : "memory");
#else
    (void)addr; (void)size;
#endif
}

static inline void host_cache_clean_inv(uint64_t addr, uint64_t size) {
#ifdef __aarch64__
    if (!size) return;
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    uint64_t step = 4ull << ((ctr >> 16) & 0xf);
    for (uint64_t p = addr & ~(step - 1); p < addr + size; p += step)
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
#else
    (void)addr; (void)size;
#endif
}

static inline void host_cache_barrier(void) {
#ifdef __aarch64__
    __asm__ volatile("dsb sy" ::: "memory");  // (to the GPU: outside the inner shareable domain)
#endif
}

static void gmem_note_read(uint64_t addr, uint64_t size) {
    if (gmem_coherent || !gmem_mem || !size || addr >= HEAP_BASE + gmem_size || addr + size <= HEAP_BASE) return;
    uint64_t lo = addr > HEAP_BASE ? addr - HEAP_BASE : 0;
    uint64_t hi = addr + size - HEAP_BASE;
    if (hi > gmem_size) hi = gmem_size;
    uint64_t b0 = lo >> 16, b1 = (hi - 1) >> 16;
    for (uint64_t b = b0; b <= b1 && (b >> 6) < GMEM_WORDS; b++)
        gmem_rblk[b >> 6] |= 1ull << (b & 63);
    gmem_rdirty = true;
}

static void gmem_note_sbuf_reads(int stage) {
    if (gmem_coherent || !gmem_mem) return;
    for (int i = 0; i < 16; i++) {
        uint64_t a = st.sbuf[stage][i].addr, sz = st.sbuf[stage][i].size;
        if (!a || !sz) continue;
        uint64_t lo = a > HEAP_BASE + 65536 ? a - 65536 : (a > HEAP_BASE ? HEAP_BASE : a);
        uint64_t hi = a + sz + 65536;
        gmem_note_read(lo, hi - lo);
    }
    int nb = stage == 5 ? 16 : 18;
    for (int b = 0; b < nb; b++) {
        uint64_t ua = st.ubuf[stage][b].addr, usz = st.ubuf[stage][b].size;
        if (!ua || usz < 8 || ua < GUEST_LO || ua + 64 > GUEST_HI) continue;
        uint64_t nw = (usz < 64 ? usz : 64) >> 3;
        for (uint64_t w = 0; w < nw; w++) {
            uint64_t p;
            memcpy(&p, (const uint8_t *)(uintptr_t)ua + w * 8, 8);
            if (p >= HEAP_BASE && p < HEAP_BASE + gmem_size)
                gmem_note_read(p > HEAP_BASE + 65536 ? p - 65536 : HEAP_BASE, 262144);
        }
    }
}

static void gmem_flush_pending(void) {
    if (!gmem_rdirty) return;
    gmem_rdirty = false;
    if (gmem_coherent || !gmem_mem) { memset(gmem_rblk, 0, sizeof gmem_rblk); return; }
    bool any = false;
    uint64_t run_lo = ~0ull, run_hi = 0;
    for (uint32_t w = 0; w < GMEM_WORDS; w++) {
        uint64_t m = gmem_rblk[w];
        if (!m) continue;
        gmem_rblk[w] = 0;
        while (m) {
            uint32_t bit = (uint32_t)__builtin_ctzll(m);
            m &= m - 1;
            uint64_t lo = ((uint64_t)w * 64 + bit) << 16;
            if (lo >= gmem_size) break;
            uint64_t hi = lo + (1ull << 16);
            if (hi > gmem_size) hi = gmem_size;
            if (run_lo != ~0ull && lo == run_hi) run_hi = hi;
            else {
                if (run_lo != ~0ull) { host_cache_clean(HEAP_BASE + run_lo, run_hi - run_lo); any = true; }
                run_lo = lo; run_hi = hi;
            }
        }
    }
    if (run_lo != ~0ull) { host_cache_clean(HEAP_BASE + run_lo, run_hi - run_lo); any = true; }
    if (any) host_cache_barrier();
}

static void gmem_note_write(uint64_t addr, uint64_t size) {
    if (gmem_coherent || !gmem_mem || !size || addr >= HEAP_BASE + gmem_size || addr + size <= HEAP_BASE) return;
    uint64_t al = 64;
    uint64_t lo = (addr > HEAP_BASE ? addr - HEAP_BASE : 0) / al * al;
    uint64_t hi = ((addr + size - HEAP_BASE) + al - 1) / al * al;
    if (hi > gmem_size) hi = gmem_size;
#ifdef __ANDROID__
    plat_write_prepare(HEAP_BASE + lo, hi - lo);
#endif
    uint64_t seq = vk_pending_seq();
    pthread_mutex_lock(&gmem_inv_lock);
    uint32_t n = atomic_load_explicit(&gmem_winv_n, memory_order_relaxed);
    if (n && gmem_winv[n - 1].seq == seq &&
        lo <= gmem_winv[n - 1].hi && hi >= gmem_winv[n - 1].lo) {
        if (lo < gmem_winv[n - 1].lo) gmem_winv[n - 1].lo = lo;
        if (hi > gmem_winv[n - 1].hi) gmem_winv[n - 1].hi = hi;
    } else {
        if (n == 512) {  // Full: the ranges sorted and merged (a merged range waits for the later of its writes - as the
            // whole heap did, which this used to fall back to: 45 GB of cache lines every 2 s in the Great Sky Island's
            // woods, where every dispatch notes the same storage buffers again)
            for (uint32_t i = 1; i < n; i++) {
                typeof(gmem_winv[0]) v = gmem_winv[i];
                uint32_t j = i;
                while (j && gmem_winv[j - 1].lo > v.lo) { gmem_winv[j] = gmem_winv[j - 1]; j--; }
                gmem_winv[j] = v;
            }
            uint32_t m = 0;
            for (uint32_t i = 1; i < n; i++) {
                if (gmem_winv[i].lo <= gmem_winv[m].hi) {
                    if (gmem_winv[i].hi > gmem_winv[m].hi) gmem_winv[m].hi = gmem_winv[i].hi;
                    if (gmem_winv[i].seq > gmem_winv[m].seq) gmem_winv[m].seq = gmem_winv[i].seq;
                } else gmem_winv[++m] = gmem_winv[i];
            }
            n = m + 1;
        }
        if (n < 512) gmem_winv[n++] = (typeof(gmem_winv[0])){lo, hi, seq};
        else gmem_winv[n - 1] = (typeof(gmem_winv[0])){0, gmem_size, seq};  // (512 disjoint ranges: the whole heap)
        atomic_store_explicit(&gmem_winv_n, n, memory_order_release);
    }
    pthread_mutex_unlock(&gmem_inv_lock);
}

static void gmem_invalidate_done_(uint64_t done);
static void gmem_invalidate_done(uint64_t done) {
    if (gmem_coherent || !gmem_mem) return;
    // (one at a time: the list is emptied before the lines are invalidated, and a second thread found it empty and
    // signalled its events before the first was through)
    static pthread_mutex_t run = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&run);
    if (atomic_load_explicit(&gmem_winv_n, memory_order_acquire)) gmem_invalidate_done_(done);
    pthread_mutex_unlock(&run);
}
static void gmem_invalidate_done_(uint64_t done) {
    struct { uint64_t lo, hi; } inv[512];
    uint32_t nr = 0;
    pthread_mutex_lock(&gmem_inv_lock);
    uint32_t n = atomic_load_explicit(&gmem_winv_n, memory_order_relaxed);
    uint32_t keep = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (gmem_winv[i].seq > done) { gmem_winv[keep++] = gmem_winv[i]; continue; }
        inv[nr++] = (typeof(inv[0])){gmem_winv[i].lo, gmem_winv[i].hi};
    }
    atomic_store_explicit(&gmem_winv_n, keep, memory_order_release);
    pthread_mutex_unlock(&gmem_inv_lock);
    // One pass over each byte: the ranges overlap - every storing draw and dispatch notes all its storage buffers whole
    // (note_gmem_store), the same few large ones again and again, and line by line each was 90% of the game thread in
    // the Great Sky Island's woods (Mali-G715, simpleperf 2026-11-27). Sorted and merged first.
    if (nr > 1) {
        for (uint32_t i = 1; i < nr; i++) {  // (insertion sort: a few dozen ranges, mostly in order)
            typeof(inv[0]) v = inv[i];
            uint32_t j = i;
            while (j && inv[j - 1].lo > v.lo) { inv[j] = inv[j - 1]; j--; }
            inv[j] = v;
        }
        uint32_t m = 0;
        for (uint32_t i = 1; i < nr; i++) {
            if (inv[i].lo <= inv[m].hi) { if (inv[i].hi > inv[m].hi) inv[m].hi = inv[i].hi; }
            else inv[++m] = inv[i];
        }
        nr = m + 1;
    }
    for (uint32_t k = 0; k < nr; k++) {
#ifdef __ANDROID__
        plat_write_prepare(HEAP_BASE + inv[k].lo, inv[k].hi - inv[k].lo);
#endif
        host_cache_clean_inv(HEAP_BASE + inv[k].lo, inv[k].hi - inv[k].lo);
    }
    if (nr) host_cache_barrier();
}

// The heap in blocks (vk_heap_place, LARECOMP_VK_MEMFD_AHB=3: an Android hardware buffer per block, as Swap2-Native's
// pools - the POCO's gralloc refused one 2 GB buffer, and a Mali's has never been asked): each block its own VkBuffer
// and memory, mapped at its place in the heap. Shaders reach them by pointer (translate.c maxwell_gmem_chunk_shift);
// whatever else bound the heap buffer at a heap offset asks heap_at for the block, and a range across two blocks goes
// the other way (a copy). gmem_buf is then block 0's. hch_size 0: one buffer, gmem_buf, as before.
#define HCH_MAX 16
static struct { VkBuffer buf; VkDeviceMemory mem; uint64_t size; } hch[HCH_MAX];
static int hch_n;
static uint64_t hch_size;
static bool heap_at(uint64_t off, uint64_t size, VkBuffer *b, VkDeviceSize *o) {
    if (!hch_size) { *b = gmem_buf, *o = off; return gmem_buf != VK_NULL_HANDLE; }
    uint64_t k = off / hch_size, lo = off - k * hch_size;
    if (k >= (uint64_t)hch_n || lo + size > hch[k].size) return false;
    *b = hch[k].buf, *o = lo;
    return true;
}
static void heap_copy(VkCommandBuffer cb, VkBuffer other, uint32_t n, const VkBufferCopy *cp, bool from_heap);  // (below copy_buffer)
static void vc_mark_gpu(uint64_t lo, uint64_t hi);  // (pages the GPU writes: below)
#ifdef __ANDROID__

// CopyBufferToBuffer within the heap's GPU buffer, done by the GPU in its place in the queue. The CPU copy waited for
// the GPU to finish everything before it (renderer_flush): TOTK copies 304 bytes a compute shader just wrote into one
// of two buffers every frame, and that wait stalled the render thread and left the GPU idle once a frame (~2.7 ms,
// 2026-10-30). Small copies only, both ends in the heap buffer, not overlapping, the source not itself a copy still to
// land; the destination is pending until its submission is done (bcopy_pending: a draw reading it binds the heap buffer
// itself, guest_copy). The game reads it on the CPU only after a fence, which waits for the GPU as before.
// LARECOMP_VK_GPU_BUFCOPY=0: the CPU copy.
static bool gpu_buffer_copy(uint64_t src, uint64_t dst, uint64_t size) {
    static int on = -1;
    if (on < 0) on = !getenv("LARECOMP_VK_GPU_BUFCOPY") || atoi(getenv("LARECOMP_VK_GPU_BUFCOPY"));
    bcopy_done_at = 0;  // (below: the GPU's progress asked afresh - an old answer would send the copy to the CPU's wait)
    if (bcopy_npend >= BCOPY_PEND) bcopy_pending(0, 0);  // (full: the done ones dropped first)
    if (!on || AB("bufcopy") == 0 || (!gmem_placed && !(gmem_buf && !gcopy_mode)) || !size || size > 4096 || bcopy_npend >= BCOPY_PEND) return false;
    if (src < HEAP_BASE || src + size > HEAP_BASE + gmem_size || dst < HEAP_BASE || dst + size > HEAP_BASE + gmem_size) return false;
    if (src < dst + size && dst < src + size) return false;
    if (bcopy_pending(src, src + size)) return false;
    VkBuffer sb, db;
    VkDeviceSize so, dof;
    if (!heap_at(src - HEAP_BASE, size, &sb, &so) || !heap_at(dst - HEAP_BASE, size, &db, &dof)) return false;  // (across blocks)
    vk_end_pass();
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkBufferCopy c = {so, dof, size};
    vkCmdCopyBuffer(cb, sb, db, 1, &c);
    vk_full_barrier(cb);
    gmem_note_read(src, size);
    gmem_note_write(dst, size);
    if (hch_size || g_vk.host_import) vc_mark_gpu(dst - HEAP_BASE, dst + size - HEAP_BASE);  // (write-tracked heap: no fault for GPU copy)
    bcopy_pend[bcopy_npend].lo = dst; bcopy_pend[bcopy_npend].hi = dst + size;
    bcopy_pend[bcopy_npend++].seq = vk_pending_seq();
    guest_copy_invalidate(dst, dst + size);
    return true;
}

static bool ubo_direct(uint64_t addr, uint64_t size, VkDescriptorBufferInfo *out) {
    static int on = -1;
    if (on < 0) on = getenv("LARECOMP_UBO_DIRECT") && atoi(getenv("LARECOMP_UBO_DIRECT"));
    extern int vk_ab(const char *what);
    if (!(on || AB("ubo") == 1) || !gmem_placed || addr < HEAP_BASE || addr + size > HEAP_BASE + gmem_size) return false;
    uint64_t off = addr - HEAP_BASE;
    if ((off & (g_vk.props.limits.minUniformBufferOffsetAlignment - 1)) || size > g_vk.props.limits.maxUniformBufferRange)
        return false;
    for (uint64_t blk = addr >> 8; blk <= (addr + size - 1) >> 8; blk++)
        if (ubo_inline_has(blk)) return false;
    VkBuffer hb;
    VkDeviceSize ho;
    if (!heap_at(off, size, &hb, &ho)) return false;
    gmem_note_read(addr, size);
    *out = (VkDescriptorBufferInfo){hb, ho, size};
    return true;
}

// Constant buffers patched per draw (shader.h maxwell_cb_window). BOTW binds a 64 KB constant buffer, always at the
// same address and read with register indices, and rewrites 16 bytes of its first 656 (UpdateUniformBuffer, one row
// or another of them) before nearly every draw. The updates keep it out of ubo_direct, and as each draw needs its own
// snapshot, every draw copied all 64 KB (~14 MB a frame). Instead it is bound in place in the placed heap, and the draw
// copies only the rows the updates write, as they are when it runs (the render thread wrote them through:
// CMD_UPDATE_UNIFORM_BUFFER), into its stage's patch buffer, which its shaders read those rows from. Only for a buffer
// whose updated rows fit in 64 in a row, one such buffer per stage; anything else is copied as before.
// LARECOMP_CB_WINDOW=1: on (off by default, below); LARECOMP_AB=<frames>:cbwin alternates it (the shaders keep the test).
// Off by default since 2026-10-27: in play (1.9.0) the water turned white and the terrain showed stretched "curtains",
// and objects far away grew spikes on a hit - the buffer read in place while the CPU already writes the next frame's
// rows there (the sync lag lets the CPU run a frame ahead). LARECOMP_CB_WINDOW=1: on (a test).
static bool cbwin_wanted(void) {
    static int on = -1;
    if (on < 0) on = getenv("LARECOMP_CB_WINDOW") && atoi(getenv("LARECOMP_CB_WINDOW"));
    return on && gmem_placed;
}
// (the update marks are guest addresses: a reboot's game puts other things there)
RT_ON_RESET(ubo_inline_reset) {
    memset((void *)ubo_inline, 0, sizeof ubo_inline);
    memset((void *)ubo_inline_span, 0, sizeof ubo_inline_span);
    atomic_store(&ubo_marks.used, 0);
    atomic_store(&ubo_marks.full, 0);
    atomic_fetch_add(&ubo_inline_gen, 1);
}

// The rows updates write inside [addr, addr + size): the first one's guest address | (the row count (1..64) - 1) << 48,
// 0 without any (or more than 64 rows apart)
static uint64_t cbwin_rows(uint64_t addr, uint64_t size) {
    static struct { uint64_t addr, size, rows; uint32_t gen; } memo[64];
    uint32_t gen = atomic_load_explicit(&ubo_inline_gen, memory_order_acquire);
    uint32_t h = (uint32_t)((addr ^ size * 31) * 0x9E3779B97F4A7C15ull >> 58);
    if (memo[h].addr == addr && memo[h].size == size && memo[h].gen == gen) return memo[h].rows;
    uint64_t lo = ~0ull, hi = 0;
    bool ok = true;
    for (uint64_t blk = addr >> 8; ok && blk <= (addr + size - 1) >> 8; blk++) {
        int i = ubo_inline_slot(blk);
        if (i == -1) continue;
        uint32_t s = i >= 0 ? atomic_load_explicit(&ubo_inline_span[i], memory_order_acquire) : 0;
        if (!s) ok = false;
        uint64_t l = (blk << 8) + (s & 0xFFFF), e = (blk << 8) + (s >> 16);
        if (l < lo) lo = l;
        if (e > hi) hi = e;
    }
    lo &= ~15ull, hi = (hi + 15) & ~15ull;
    uint64_t rows = ok && hi > lo && hi - lo <= 1024 && lo >= addr && hi <= addr + size ? lo | ((hi - lo) / 16 - 1) << 48 : 0;
    static int nlog;
    if (getenv("LARECOMP_LOG_CBWIN") && nlog < 30 && hi)
        nlog++, LOG("[cbwin] %llx+%llx: updated %llx..%llx%s\n", (unsigned long long)addr, (unsigned long long)size,
                    (unsigned long long)lo, (unsigned long long)hi, rows ? "" : " - copied");
    memo[h].addr = addr, memo[h].size = size, memo[h].rows = rows, memo[h].gen = gen;
    return rows;
}

static bool cbwin_bind(int stage, int k, uint64_t addr, uint64_t size, VkDescriptorBufferInfo *out) {
    if ((stage != 0 && stage != 1) || !gmem_placed || cbw_patch[stage].m[0] || AB("cbwin") == 1) return false;
    if (addr < HEAP_BASE || addr + size > HEAP_BASE + gmem_size) return false;
    uint64_t off = addr - HEAP_BASE;
    if ((off & (g_vk.props.limits.minUniformBufferOffsetAlignment - 1)) || size > g_vk.props.limits.maxUniformBufferRange ||
        off > 0xFFFFFFFFull)
        return false;
    VkBuffer hb;
    VkDeviceSize ho;
    if (!heap_at(off, size, &hb, &ho)) return false;  // (across two blocks of the heap: copied)
    uint64_t rows = cbwin_rows(addr, size), first = rows & ((1ull << 48) - 1), n = (rows >> 48) + 1;
    if (!rows) return false;
    memcpy(cbw_patch[stage].rows, (const void *)(uintptr_t)first, n * 16);
    cbw_patch[stage].m[0] = (uint32_t)k + 1;
    cbw_patch[stage].m[1] = (uint32_t)((first - addr) >> 4);
    cbw_patch[stage].m[2] = (uint32_t)n;
    stat_cbwin++;
    gmem_note_read(addr, size);
    *out = (VkDescriptorBufferInfo){hb, ho, size};
    return true;
}
static bool gmem_placed_(void) { return gmem_placed; }
static uint64_t cbwin_row_(uint64_t addr, uint64_t size) { return cbwin_rows(addr, size); }
#endif

#ifdef __ANDROID__
static bool gmem_bda_wanted(uint64_t size);
static bool gaddr_write(uint64_t a);
#endif

static bool gmem_import(uint64_t size) {
    PFN_vkGetMemoryHostPointerPropertiesEXT props =
        (PFN_vkGetMemoryHostPointerPropertiesEXT)vkGetDeviceProcAddr(g_vk.dev, "vkGetMemoryHostPointerPropertiesEXT");
#ifdef __ANDROID__
    plat_write_prepare(HEAP_BASE, size);
#endif
    VkMemoryHostPointerPropertiesEXT mp = {.sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    if (!props || props(g_vk.dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, (void *)(uintptr_t)HEAP_BASE, &mp) != VK_SUCCESS ||
        !mp.memoryTypeBits)
        return false;
    VkBufferUsageFlags base_usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                                    VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
                                    VK_BUFFER_USAGE_INDEX_BUFFER_BIT;
    bool want_bda = false;
#ifdef __ANDROID__
    want_bda = g_vk.bda && gmem_bda_wanted(size);
#endif
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    bool has_ubo = false, has_bda = false, chosen_coh = false;
    uint32_t chosen_type = 0;
    for (int attempt = 0; attempt < 3 && !buf; attempt++) {
        bool try_bda = want_bda && attempt == 0;
        bool try_ubo = attempt < 2;
        VkExternalMemoryBufferCreateInfo eb = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
                                               .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT};
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &eb, .size = size,
                                 .usage = base_usage | (try_ubo ? VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT : 0) |
                                          (try_bda ? VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT : 0)};
        if (vkCreateBuffer(g_vk.dev, &bi, NULL, &buf) != VK_SUCCESS) { buf = VK_NULL_HANDLE; continue; }
        VkMemoryRequirements mr;
        vkGetBufferMemoryRequirements(g_vk.dev, buf, &mr);
        uint32_t bits = mp.memoryTypeBits & mr.memoryTypeBits;
        if (!bits) { vkDestroyBuffer(g_vk.dev, buf, NULL); buf = VK_NULL_HANDLE; continue; }
        VkPhysicalDeviceMemoryProperties pmp;
        vkGetPhysicalDeviceMemoryProperties(g_vk.phys, &pmp);
        int type = -1;
        for (uint32_t j = 0; j < pmp.memoryTypeCount; j++) {
            if (!(bits & (1u << j))) continue;
            VkMemoryPropertyFlags f = pmp.memoryTypes[j].propertyFlags;
            if (type < 0 || (f & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) type = (int)j;
            if ((f & (VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT)) ==
                (VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT))
                break;
        }
        VkMemoryAllocateFlagsInfo af = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
                                        .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
        VkImportMemoryHostPointerInfoEXT imp = {.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
                                                .pNext = try_bda ? &af : NULL,
                                                .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
                                                .pHostPointer = (void *)(uintptr_t)HEAP_BASE};
        VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &imp, .allocationSize = size,
                                   .memoryTypeIndex = (uint32_t)type};
        if (vkAllocateMemory(g_vk.dev, &ai, NULL, &mem) != VK_SUCCESS || vkBindBufferMemory(g_vk.dev, buf, mem, 0) != VK_SUCCESS) {
            vkDestroyBuffer(g_vk.dev, buf, NULL);
            if (mem) vkFreeMemory(g_vk.dev, mem, NULL);
            buf = VK_NULL_HANDLE; mem = VK_NULL_HANDLE;
            continue;
        }
        has_ubo = try_ubo;
        has_bda = try_bda;
        chosen_type = (uint32_t)type;
        chosen_coh = (pmp.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
    }
    if (!buf) return false;
    if (gmem_buf) {  // the heap grew: the old import may still be in use by submitted work
        vk_rp_drain();  // (and by packets the replay thread hasn't recorded yet: replay.h)
        vk_wait_seq(submit_seq);
        vkDestroyBuffer(g_vk.dev, gmem_buf, NULL);
        vkFreeMemory(g_vk.dev, gmem_mem, NULL);
    }
    gmem_buf = buf;
    gmem_mem = mem;
    gmem_size = size;
    gmem_coherent = chosen_coh;
    if (!gmem_coherent) { host_cache_clean(HEAP_BASE, size); host_cache_barrier(); }
#ifdef __ANDROID__
    gmem_placed = has_ubo;
    gcopy_mode = false;
    if (has_bda) {
        VkBufferDeviceAddressInfo di = {.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = buf};
        uint64_t a = vkGetBufferDeviceAddress(g_vk.dev, &di);
        if (a && gaddr_write(a)) gmem_bda = a;
    }
#endif
    LOG("[vk] guest heap imported for shader global memory: %llu MB (type %u, coherent %d, ubo %d, bda %d)\n",
        (unsigned long long)(size >> 20), chosen_type, gmem_coherent, has_ubo,
#ifdef __ANDROID__
        gmem_bda != 0
#else
        0
#endif
    );
    return true;
}

static uint64_t gmem_tried;  // heap size the import was last attempted for (gmem_info imports / re-imports)

#ifdef __ANDROID__
static bool gmem_bda_wanted(uint64_t size);

// ---- the game's memory through a shared file (vk_heap_place, g_settings.heap_file): the kinds tried, in order - an
// opaque file, a dma-buf, then none: the driver's own map of the memory moved to the heap's address (heap_move_map)
static const char *heap_kind_name(bool memfd, VkExternalMemoryHandleTypeFlagBits ht) {  // (", ..." for the logs)
    return !memfd ? "" : !ht ? ", the driver's map moved" : ht == VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT ? ", a dma-buf"
                                                                                                                   : ", an exported file";
}

// LARECOMP_VK_MEMFD_MOVE=0: never the moved map; 2: only it (a test)
static bool heap_move_allowed(void) {
    const char *e = getenv("LARECOMP_VK_MEMFD_MOVE");
    return !e || atoi(e) != 0;
}

static VkExternalMemoryHandleTypeFlagBits next_heap_kind(VkExternalMemoryHandleTypeFlagBits ht, bool can_move) {
    (void)can_move;  // (0 - the moved map - when it is allowed; the caller checks)
    if (ht == VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT && g_vk.mem_dmabuf) return VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    return 0;
}

// Whether the driver exports this buffer's memory as ht at all (vkGetPhysicalDeviceExternalBufferProperties), and only
// as the buffer's own allocation (*dedicated: VkMemoryDedicatedAllocateInfo) - Mali and Samsung's drivers export dma-bufs
// that way; allocated without it the driver gave no file (#45). Said once per kind.
static bool heap_export_ok(const VkBufferCreateInfo *bi, VkExternalMemoryHandleTypeFlagBits ht, bool *dedicated) {
    VkPhysicalDeviceExternalBufferInfo q = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO, .flags = bi->flags,
                                            .usage = bi->usage, .handleType = ht};
    VkExternalBufferProperties ep = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES};
    vkGetPhysicalDeviceExternalBufferProperties(g_vk.phys, &q, &ep);
    VkExternalMemoryFeatureFlags f = ep.externalMemoryProperties.externalMemoryFeatures;
    *dedicated = (f & VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT) != 0;
    static int said;
    int bit = ht == VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT ? 2 : 1;
    if (!(said & bit)) {
        said |= bit;
        LOG("[vk] game memory through a shared file: %s - exportable %s, dedicated only %s (features 0x%x)\n",
            heap_kind_name(true, ht) + 2, f & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT ? "yes" : "no", *dedicated ? "yes" : "no",
            (unsigned)f);
    }
    return (f & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT) != 0;
}

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif
#ifndef MREMAP_FIXED
#define MREMAP_FIXED 2
#endif
// Without a file: the driver maps the memory where it likes (vkMapMemory), and that mapping is moved to the heap's address
// by mremap, as placed maps would put it there. The range the driver mapped is taken back at once by an inaccessible
// placeholder: the driver unmaps it when the memory is freed, and must not unmap what else lands there by then. The
// moved map stays as long as the heap (a reset remaps the whole window: runtime/main.c). Untried on a Mali yet; the log
// says how far it got. HEAP_BASE on success, else NULL.
static void *heap_move_map(VkDeviceMemory mem, uint64_t mapped, uint64_t size) {
    void *q = NULL;
    VkResult r = vkMapMemory(g_vk.dev, mem, 0, VK_WHOLE_SIZE, 0, &q);
    if (r != VK_SUCCESS || !q) {
        LOG("[vk] game memory through the driver's map: vkMapMemory failed (%d)\n", r);
        return NULL;
    }
    void *p = mremap(q, mapped, size, MREMAP_MAYMOVE | MREMAP_FIXED, (void *)(uintptr_t)HEAP_BASE);
    if (p != (void *)(uintptr_t)HEAP_BASE) {
        LOG("[vk] game memory through the driver's map: moving it to %llx failed (errno %d)\n", (unsigned long long)HEAP_BASE,
            errno);
        // (the window's pages back whatever happened: with MREMAP_FIXED the kernel unmaps the target before it finds the
        // map can't move - Turnip's EINVAL left the heap unmapped, and the game's first store there crashed, 2026-11-13)
        plat_reset_guest(HEAP_BASE, HEAP_BASE + size);
        vkUnmapMemory(g_vk.dev, mem);
        return NULL;
    }
    void *hold = mmap(q, mapped, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
    if (hold != q) LOG("[vk] game memory through the driver's map: its old range %p not held (errno %d)\n", q, errno);
    LOG("[vk] game memory through the driver's map: moved from %p to %llx\n", q, (unsigned long long)HEAP_BASE);
    return p;
}
static bool gaddr_write(uint64_t a);

// Turnip (VK_EXT_map_memory_placed): the guest heap *is* GPU memory. When the game sets its heap size (kernel.c
// SetHeapSize, before it writes there), host-visible device memory is mapped over the heap's range at HEAP_BASE itself
// (replacing the window's anonymous pages) and becomes the global memory buffer: shaders read and write the guest's
// own bytes, as with the desktop's import - no CPU copies (gcopy_prepare), and what a compute pass writes the next
// draw reads (the game's lighting: lights listed by compute, read by the fragment shaders). Freed on reset (vkFreeMemory
// unmaps it; runtime/main.c then remaps the whole window). LARECOMP_VK_NO_PLACED=1: off (CPU copies).
bool vk_heap_file_possible(void) {  // (the start screen's Driver compatibility)
    extern bool vk_driver_is_xclipse530(void);
    return g_vk.mem_fd && !vk_driver_is_xclipse530();
}

// The heap as an Android hardware buffer (memfd_probe.c: a gralloc BLOB, its dma-buf mapped at the heap's address by
// mmap and the buffer imported into Vulkan), after the driver's own memory: the Mali-G720's stock driver exports none
// of it ("not exportable" as an opaque file and as a dma-buf) and won't move its map (EINVAL), so the setting did
// nothing there (POCO X7 Pro, 2026-11-13). Taken only when the GPU and the CPU see each other's bytes through it.
// Opt-in for now (LARECOMP_VK_MEMFD_AHB=1: after the other ways; 2: only it): the POCO's gralloc refused the 2,144 MB
// BLOB, and asking it for such sizes again and again restarted its system_server (2026-11-14) - untried on a Mali yet.
#include <android/hardware_buffer.h>
int vk_ahb_alloc(uint64_t size, AHardwareBuffer **out, const char **why);
extern int g_ahb_cpu_rarely;  // (memfd_probe.c vk_ahb_alloc: the CPU use asked of gralloc)
bool vk_ahb_import(AHardwareBuffer *ahb, uint64_t size, VkBufferUsageFlags usage, bool bda, VkBuffer *pbuf,
                   VkDeviceMemory *pmem, int *ptype, const char **why);
bool vk_ahb_coherent(uint8_t *p, VkBuffer buf, VkDeviceMemory mem, uint64_t off, VkBufferUsageFlags usage, const char **why);
static int heap_ahb_mode(void) {
    const char *e = getenv("LARECOMP_VK_MEMFD_AHB");
    return e ? atoi(e) : 0;
}
static bool heap_ahb_place(uint64_t size, VkBufferUsageFlags usage, bool bda, VkBuffer *pbuf, VkDeviceMemory *pmem, int *ptype) {
    if (!g_vk.mem_ahb || !heap_ahb_mode()) return false;
    AHardwareBuffer *ahb = NULL;
    const char *why = NULL;
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    int type = -1;
    int fd = vk_ahb_alloc(size, &ahb, &why);
    if (fd >= 0) {
        void *p = mmap((void *)(uintptr_t)HEAP_BASE, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0);
        close(fd);
        const VkBufferUsageFlags check = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        if (p != (void *)(uintptr_t)HEAP_BASE) why = "mmap of its file at the heap's address";
        else if (!vk_ahb_import(ahb, size, usage, bda, &buf, &mem, &type, &why)) {}
        else if (!vk_ahb_coherent((uint8_t *)(uintptr_t)HEAP_BASE, buf, mem, 8u << 20, check, &why)) {
            vkDestroyBuffer(g_vk.dev, buf, NULL);
            vkFreeMemory(g_vk.dev, mem, NULL);
        } else {
            AHardwareBuffer_release(ahb);  // (the import and the map hold it)
            *pbuf = buf, *pmem = mem, *ptype = type;
            return true;
        }
        plat_reset_guest(HEAP_BASE, HEAP_BASE + size);  // (the window's own pages back)
        AHardwareBuffer_release(ahb);
    }
    LOG("[vk] game memory through an Android hardware buffer: failed at %s (errno %d)\n", why ? why : "?", errno);
    return false;
}

// The heap in blocks (LARECOMP_VK_MEMFD_AHB=3: hch above): one Android hardware buffer per block of
// LARECOMP_VK_AHB_BLOCK_MB (256 by default; 64-1024, a power of two), each mapped at its place in the heap and
// imported with a device address; the GPU and the CPU checked on block 0. All of them or none: a block refused frees
// the others and the heap goes back to CPU copies. LARECOMP_VK_AHB_BLOCKS_MAX=<n> (a test): stop after n blocks, as
// if the next were refused - one gralloc allocation at a time on a phone whose system_server once restarted.
static bool heap_ahb_blocks(uint64_t size, VkBufferUsageFlags usage) {
    const char *why = NULL;
    uint64_t mb = getenv("LARECOMP_VK_AHB_BLOCK_MB") ? strtoull(getenv("LARECOMP_VK_AHB_BLOCK_MB"), NULL, 10) : 256;
    if (mb < 64 || mb > 1024 || (mb & (mb - 1))) mb = 256;
    uint64_t bs = mb << 20;
    int n = (int)((size + bs - 1) / bs), maxn = getenv("LARECOMP_VK_AHB_BLOCKS_MAX") ? atoi(getenv("LARECOMP_VK_AHB_BLOCKS_MAX")) : HCH_MAX;
    uint64_t t0 = plat_now_ns();
    int k = 0;
    if (!g_vk.mem_ahb) why = "no VK_ANDROID_external_memory_android_hardware_buffer";
    else if (!g_vk.bda) why = "no buffer device address";
    else if (n > HCH_MAX) why = "more blocks than the shaders' table holds";
    for (; !why && k < n; k++) {
        uint64_t sz = size - (uint64_t)k * bs < bs ? size - (uint64_t)k * bs : bs;
        if (k >= maxn) { why = "LARECOMP_VK_AHB_BLOCKS_MAX"; break; }
        AHardwareBuffer *ahb = NULL;
        int fd = vk_ahb_alloc(sz, &ahb, &why);
        if (fd < 0) break;
        void *at = (void *)(uintptr_t)(HEAP_BASE + (uint64_t)k * bs);
        void *p = mmap(at, sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0);
        close(fd);
        VkBuffer buf = VK_NULL_HANDLE;
        VkDeviceMemory mem = VK_NULL_HANDLE;
        int type = -1;
        const VkBufferUsageFlags check = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        bool ok = false;
        if (p != at) why = "mmap of its file at its place in the heap";
        else if (!vk_ahb_import(ahb, sz, usage | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, true, &buf, &mem, &type, &why)) {}
        else if (k == 0 && !vk_ahb_coherent((uint8_t *)at, buf, mem, 8u << 20, check, &why)) {}
        else ok = true;
        AHardwareBuffer_release(ahb);  // (the import and the map hold it)
        if (!ok) {
            if (buf) vkDestroyBuffer(g_vk.dev, buf, NULL);
            if (mem) vkFreeMemory(g_vk.dev, mem, NULL);
            break;
        }
        hch[k].buf = buf, hch[k].mem = mem, hch[k].size = sz;
        if (k == 0) {
            VkPhysicalDeviceMemoryProperties mp;
            vkGetPhysicalDeviceMemoryProperties(g_vk.phys, &mp);
            // (and how fast the CPU reads and writes it: uncached memory - a CPU used rarely - makes the game's own code slower)
            volatile uint64_t *q = (volatile uint64_t *)at;
            uint64_t n8 = (sz < (16u << 20) ? sz : (16u << 20)) / 8, sum = 0, tw = plat_now_ns();
            for (uint64_t i = 0; i < n8; i++) q[i] = i;
            uint64_t tr = plat_now_ns();
            for (uint64_t i = 0; i < n8; i++) sum += q[i];
            uint64_t te = plat_now_ns();
            memset((void *)at, 0, n8 * 8);
            LOG("[vk] game memory in blocks of Android hardware buffers: block 0 coherent, memory type %d (flags 0x%x), CPU %s, "
                "writes %.1f GB/s, reads %.1f GB/s (%llu)\n", type, (unsigned)mp.memoryTypes[type].propertyFlags,
                g_ahb_cpu_rarely ? "used rarely" : "used often", n8 * 8 / ((tr - tw) + 1.0), n8 * 8 / ((te - tr) + 1.0),
                (unsigned long long)(sum & 1));
        }
    }
    if (!why) {
        hch_n = n, hch_size = bs;
        LOG("[vk] game memory in blocks of Android hardware buffers: %d of %llu MB in %.0f ms\n", n,
            (unsigned long long)mb, (plat_now_ns() - t0) / 1e6);
        return true;
    }
    LOG("[vk] game memory in blocks of Android hardware buffers: failed at block %d of %d (%s, errno %d) - CPU copies\n", k, n,
        why, errno);
    for (int j = 0; j < k && j < HCH_MAX; j++) {
        if (hch[j].buf) vkDestroyBuffer(g_vk.dev, hch[j].buf, NULL);
        if (hch[j].mem) vkFreeMemory(g_vk.dev, hch[j].mem, NULL);
        hch[j].buf = VK_NULL_HANDLE, hch[j].mem = VK_NULL_HANDLE;
    }
    plat_reset_guest(HEAP_BASE, HEAP_BASE + size);  // (the window's own pages back)
    // (A block the GPU didn't see the CPU's bytes in: gralloc gave cached memory - a MediaTek gralloc, POCO X7 Pro. Asking
    // it again for a CPU used rarely - uncached - restarted that phone as the game started, 2026-11-25: never automatic.
    // LARECOMP_VK_AHB_RARELY=1 asks for that from the start, a test only.)
    return false;
}

// A game start with the setting on that never got going turns it off (#217: the game closed at every start with it). The
// file is there from the heap's placement until the game has presented HEAP_FILE_FRAMES frames; found when the app starts
// (device.c, after the settings load), the last start died in between.
#define HEAP_FILE_MARK "cache/heap_file_start"
#define HEAP_FILE_FRAMES 300
static _Atomic bool heap_file_marked;
static uint64_t heap_file_from;  // (vk_wd_frames_done at the placement)
uint64_t vk_wd_frames_done(void);
static void heap_file_mark(void) {
    mkdir("cache", 0755);
    FILE *f = fopen(HEAP_FILE_MARK, "wb");
    if (!f) return;
    fclose(f);
    heap_file_from = vk_wd_frames_done();
    atomic_store(&heap_file_marked, true);
}
void vk_heap_file_frame(void) {  // (every present: device.c)
    if (!atomic_load_explicit(&heap_file_marked, memory_order_relaxed)) return;
    if (vk_wd_frames_done() - heap_file_from < HEAP_FILE_FRAMES) return;
    atomic_store(&heap_file_marked, false);
    remove(HEAP_FILE_MARK);
}
void vk_heap_file_clean_exit(void) {  // (closed from the menu or by the game: device.c quick_exit_handler)
    if (atomic_exchange(&heap_file_marked, false)) remove(HEAP_FILE_MARK);
}
void vk_heap_file_check_last_start(void) {
    if (remove(HEAP_FILE_MARK) != 0 || !g_settings.heap_file) return;
    // (closed by the player - Android's reasons 10, user requested, and 13, other: swiped away - says nothing about it)
    const char *last = getenv("LARECOMP_LAST_EXIT");
    if (last && (strstr(last, "(reason 10,") || strstr(last, "(reason 13,"))) return;
    g_settings.heap_file = false;
    settings_save();
    LOG("[vk] game memory through a shared file: turned off - the last start with it ended before the game got going\n");
}

// The heap through an exported file asked for (the setting, or LARECOMP_VK_MEMFD) and possible here (vk_heap_place)
// Not with RADV unless forced: on the Xclipse 530 / 540 its exported memory, mapped at the heap's address, took a SIGBUS
// at the game's first access (its first malloc, atomics on that memory: #234, #383, #387); the setting is ignored there
// and said so, and CPU copies run (as they did with RADV and the setting off, #393). Nor with Samsung's own driver on the
// Xclipse 530 (#61: the same SIGBUS through its map moved). Nor with PanVK (Mesa): exported opaque/dma-buf mappings are
// not CPU/GPU coherent on PanVK-FristOneRR-v4.0.1 (memfd_probe reports GPU does not see CPU bytes -> black screen).
bool vk_heap_file_asked(void) {
    const char *e = getenv("LARECOMP_VK_MEMFD");
    extern bool vk_driver_is_radv(void), vk_driver_is_xclipse530(void), vk_driver_is_panvk(void);
    if (!e && g_settings.heap_file && g_vk.mem_fd && vk_driver_is_radv()) {
        static int told;
        if (!told++) LOG("[vk] game memory through a shared file: on in the settings, but not with RADV (the game crashed at "
                         "its first access to it) - shader global memory through CPU copies\n");
        return false;
    }
    if (!e && g_settings.heap_file && g_vk.mem_fd && vk_driver_is_xclipse530()) {
        static int told;
        if (!told++) LOG("[vk] game memory through a shared file: on in the settings, but not with the Xclipse 530's driver (the "
                         "game crashed at its first atomic access to it) - shader global memory through CPU copies\n");
        return false;
    }
    if (!e && g_settings.heap_file && g_vk.mem_fd && vk_driver_is_panvk()) {
        static int told;
        if (!told++) LOG("[vk] game memory through a shared file: on in the settings, but not with PanVK (exported memory is "
                         "not coherent between CPU and GPU) - shader global memory through CPU copies\n");
        return false;
    }
    return g_vk.mem_fd && (e ? atoi(e) != 0 : g_settings.heap_file);
}

bool vk_heap_place(uint64_t size) {
#ifdef __ANDROID__
    extern void vk_async_drain(void);
    vk_async_drain();  // (the render thread idle: vulkan/async.c)
#endif
    if (!size) return false;
    vk_wait_ready();
    if (gmem_buf) return true;
    // Not placed: the heap stays CPU memory copied for the GPU, and the vertex cache and the texture checks need the
    // OS's write tracking - vk_exec_init turns it on only without placed memory at all, so a Turnip that has it but
    // isn't an Adreno 8xx (Automatic) had neither: every vertex and index buffer copied each frame, ~150 MB, 7-9 fps
    // on an Adreno 730 (issue #31). A page not tracked yet counts as written, so turning it on late is safe.
#define NOT_PLACED() (gcopy_mode ? plat_write_tracking_enable(VC_TRACK_LO, HEAP_BASE + HEAP_MAX) : (void)0, false)
    // Without placed maps, the same through an exported file (VK_KHR_external_memory_fd, a dma-buf) mapped at the heap's
    // address by mmap (BOTWRecompAndroid ed53b68, after legendszaonandroid's VULKAN_BACKEND.md, MIT; memfd_probe.c tests
    // it): Mali and Xclipse have neither the placed map nor the import, and their CPU copies with write tracking upload
    // hundreds of MB a frame (issues #13 #17 #19 #20). Off unless the start screen's Driver compatibility turns it on
    // (g_settings.heap_file); LARECOMP_VK_MEMFD=1 / 0: on / off whatever the setting. It wins over the placed map, and
    // LARECOMP_VK_NO_PLACED=1 then turns off only that one - with the alias region (alias_memory.c) and the pointer to
    // the heap (g_vk.bda, below) that come with it, as on a Mali.
    extern bool vk_heap_file_asked(void);
    bool memfd = vk_heap_file_asked(), no_placed = getenv("LARECOMP_VK_NO_PLACED") != NULL;
    if (memfd && !getenv("LARECOMP_VK_MEMFD")) heap_file_mark();  // (the setting's, not a test's)
    if (g_settings.heap_file && !g_vk.mem_fd)
        LOG("[vk] shared-file memory unavailable: driver has no VK_KHR_external_memory_fd; using CPU copies\n");
    if (!memfd && (!g_vk.map_placed || no_placed)) {
        if (g_vk.host_import && !getenv("LARECOMP_VK_NO_GMEM") &&
            (getenv("LARECOMP_VK_HOST_IMPORT") || g_settings.gpu_heap != 0)) {
            uint64_t want = (size + 0xFFFF) & ~0xFFFFull;
            if (want > HEAP_MAX) want = HEAP_MAX;
            gmem_tried = size;
            if (gmem_import(want)) {
                if (!getenv("LARECOMP_HOST_IMPORT_NO_WT"))
                    plat_write_tracking_enable(VC_TRACK_LO, HEAP_BASE + HEAP_MAX);
                return true;
            }
            gcopy_mode = !getenv("LARECOMP_VK_NO_GCOPY");
        }
        return NOT_PLACED();
    }
    extern bool vk_turnip_path_on(int setting);
    if (memfd ? g_settings.gpu_heap == 0 : !vk_turnip_path_on(g_settings.gpu_heap)) {
        // (the start screen's Driver compatibility: Automatic: Adreno 7xx and 8xx, device.c vk_heap_auto)
        LOG("[vk] guest heap as GPU memory: off (%s) - shader global memory through CPU copies\n",
            g_settings.gpu_heap < 0 ? "automatic: not an Adreno 7xx / 8xx" : "settings");
        return NOT_PLACED();
    }
    {   // The placed heap is committed at once (~3.1 GB for BOTW), where CPU copies commit only the pages the game
        // touches: on a 6 GB phone with it turned on by hand, Android killed the app as the world loaded (issue #83,
        // Adreno 640, 3.6 GB in use). Below ~7 GB of RAM (6 GB phones report ~5.5, 8 GB ones ~7.4): CPU copies whatever
        // the setting says. LARECOMP_HEAP_ANY_RAM=1: placed anyway.
        long total_kb = 0;
        FILE *f = fopen("/proc/meminfo", "r");
        if (f) {
            if (fscanf(f, "MemTotal: %ld kB", &total_kb) != 1) total_kb = 0;
            fclose(f);
        }
        if (total_kb && total_kb < 7L * 1024 * 1024 && !getenv("LARECOMP_HEAP_ANY_RAM")) {
            LOG("[vk] guest heap as GPU memory: off (%ld MB of RAM: it would take %llu MB at once) - shader global memory "
                "through CPU copies\n", total_kb >> 10, (unsigned long long)(size >> 20));
            return NOT_PLACED();
        }
    }
    uint64_t align = g_vk.placed_align > 65536 ? g_vk.placed_align : 65536;
    size = (size + align - 1) & ~(align - 1);
    if ((HEAP_BASE & (align - 1)) || size > HEAP_MAX) {
        LOG("[vk] heap placement: %llx / %llu MB doesn't fit (alignment %llu)\n", (unsigned long long)HEAP_BASE,
            (unsigned long long)(size >> 20), (unsigned long long)align);
        return NOT_PLACED();
    }
    const bool bda = g_vk.bda && !(memfd && no_placed);  // (by pointer: placed maps' Turnip)
    VkExternalMemoryBufferCreateInfo ebi = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
                                            .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT};
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = memfd ? &ebi : NULL, .size = size,
                             .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                      VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                      VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |  // (ubo_direct)
                                      (bda ? VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT : 0)};
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(g_vk.phys, &mp);
    // The exported file's kind: opaque first, a dma-buf where the opaque one takes no host-visible coherent memory (the
    // Xclipse 530's driver, #234) - or first with LARECOMP_VK_MEMFD_DMABUF=1 (a test). Last, no file at all (ht 0): the
    // driver's own map of the memory moved to the heap's address (heap_move_map) - the Mali-G615's driver refused the
    // opaque file's buffer and gave no file for a dma-buf (#45: "failed at no file for it"), and the setting did nothing.
    VkExternalMemoryHandleTypeFlagBits ht = memfd && g_vk.mem_dmabuf && getenv("LARECOMP_VK_MEMFD_DMABUF")
                                                ? VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT : VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
    const bool can_move = memfd && heap_move_allowed();
    if (memfd && getenv("LARECOMP_VK_MEMFD_MOVE") && atoi(getenv("LARECOMP_VK_MEMFD_MOVE")) == 2) ht = 0;  // (a test: only the move)
    VkBuffer buf;
    VkMemoryRequirements mr;
    int type;
    // (the driver's own memory refused every way: an Android hardware buffer, heap_ahb_place)
#define MEMFD_FAILED()                                                                                                  \
    do {                                                                                                               \
        if (memfd && heap_ahb_place(size, bi.usage, bda, &buf, &mem, &type)) goto placed_ahb;                         \
        return NOT_PLACED();                                                                                           \
    } while (0)
    VkDeviceMemory mem = VK_NULL_HANDLE;
    if (memfd && heap_ahb_mode() == 3) {  // (the heap in blocks of Android hardware buffers: heap_ahb_blocks)
        if (!heap_ahb_blocks(size, bi.usage & ~VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT)) return NOT_PLACED();
        gmem_buf = hch[0].buf;
        gmem_mem = hch[0].mem;
        gmem_size = size;
        gmem_placed = true;
        gmem_file = true;
        gcopy_mode = false;
        gwin_mode = false;
        VkBufferDeviceAddressInfo di = {.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = hch[0].buf};
        gmem_bda = vkGetBufferDeviceAddress(g_vk.dev, &di);
        if (!gmem_bda || !gaddr_write(gmem_bda)) {  // (no table for the shaders: none of it)
            LOG("[vk] game memory in blocks: no device address table - CPU copies\n");
            gmem_buf = VK_NULL_HANDLE, gmem_mem = VK_NULL_HANDLE, gmem_size = 0, gmem_placed = gmem_file = false, gmem_bda = 0;
            for (int k = 0; k < hch_n; k++) vkDestroyBuffer(g_vk.dev, hch[k].buf, NULL), vkFreeMemory(g_vk.dev, hch[k].mem, NULL);
            hch_n = 0, hch_size = 0;
            plat_reset_guest(HEAP_BASE, HEAP_BASE + size);
            gcopy_mode = true;
            return NOT_PLACED();
        }
        {   // Write tracking: the region below (vcache_lookup alias_fill) and the heap's blocks themselves (mprotect on their
            // maps), so textures over pages the CPU left alone skip their checks, as in copy mode; the GPU's writes there
            // (storing shaders, buffer copies) are marked GPU-written instead (vc_mark_gpu). LARECOMP_AHB_TRACK_HEAP=0: the
            // region below only (an A/B).
            const char *e = getenv("LARECOMP_AHB_TRACK_HEAP");
            uint64_t lo = vc_alias_on() ? VC_TRACK_LO : HEAP_BASE, hi = !e || atoi(e) ? HEAP_BASE + HEAP_MAX : HEAP_BASE;
            if (lo < hi) plat_write_tracking_enable(lo, hi);
        }
        LOG("[vk] guest heap %llu MB is GPU memory (%d blocks of %llu MB, Android hardware buffers mapped at %llx): shaders "
            "reach it by pointer\n", (unsigned long long)(size >> 20), hch_n, (unsigned long long)(hch_size >> 20),
            (unsigned long long)HEAP_BASE);
        return true;
    }
    if (memfd && heap_ahb_mode() == 2) MEMFD_FAILED();
    bool dedicated = false;  // (the driver exports this kind of memory only as a buffer's own allocation)
    const VkMemoryPropertyFlags need = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    for (;;) {
        ebi.handleTypes = ht;
        bi.pNext = memfd && ht ? &ebi : NULL;
        if (memfd && ht && !heap_export_ok(&bi, ht, &dedicated)) {  // (the driver says it can't export it: the next kind)
            ht = next_heap_kind(ht, can_move);
            if (ht || can_move) continue;
            MEMFD_FAILED();
        }
        VkResult cr = vkCreateBuffer(g_vk.dev, &bi, NULL, &buf);
        if (cr != VK_SUCCESS) {
            // Said, not silent: on the Mali-G720 / G78 / G68 the setting was on and the heap went back to CPU copies
            // with no line (#264 #277 #256 #268) - the buffer refused, the only quiet way out. The driver's limits
            // with it; an opaque file refused tries a dma-buf.
            VkPhysicalDeviceMaintenance4Properties m4 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_4_PROPERTIES};
            VkPhysicalDeviceMaintenance3Properties m3 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_3_PROPERTIES, .pNext = &m4};
            VkPhysicalDeviceProperties2 p2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &m3};
            vkGetPhysicalDeviceProperties2(g_vk.phys, &p2);
            LOG("[vk] heap placement: the %llu MB buffer refused (%d%s; the driver's largest buffer %llu MB, allocation "
                "%llu MB)\n", (unsigned long long)(size >> 20), cr, heap_kind_name(memfd, ht),
                (unsigned long long)(m4.maxBufferSize >> 20), (unsigned long long)(m3.maxMemoryAllocationSize >> 20));
            if (memfd && ht) {
                ht = next_heap_kind(ht, can_move);
                if (ht || can_move) continue;
            }
            MEMFD_FAILED();
        }
        vkGetBufferMemoryRequirements(g_vk.dev, buf, &mr);
        type = -1;  // host-visible and coherent (the CPU writes, the GPU reads and writes); cached when there is one
        for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
            VkMemoryPropertyFlags f = mp.memoryTypes[i].propertyFlags;
            if (!(mr.memoryTypeBits & (1u << i)) || (f & need) != need) continue;
            if (type < 0 || (f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT)) type = (int)i;
            if (f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) break;
        }
        if (type >= 0 || !memfd || !ht) break;
        VkExternalMemoryHandleTypeFlagBits next = next_heap_kind(ht, can_move);
        if (!next && !can_move) break;
        LOG("[vk] game memory through a shared file: %s takes memory types 0x%x, none the CPU can use - trying %s\n",
            heap_kind_name(memfd, ht) + 2, mr.memoryTypeBits, heap_kind_name(memfd, next) + 2);
        vkDestroyBuffer(g_vk.dev, buf, NULL);
        ht = next;
    }
    {   // LARECOMP_VK_MEMFD_TYPE=<n> (a test): the exported file's memory type - which one a driver gives a map the CPU
        // runs fast in and the GPU sees, memfd_probe.c tells
        const char *e = getenv("LARECOMP_VK_MEMFD_TYPE");
        if (memfd && e && atoi(e) >= 0 && (uint32_t)atoi(e) < mp.memoryTypeCount && (mr.memoryTypeBits & (1u << atoi(e)))) type = atoi(e);
    }
    mem = VK_NULL_HANDLE;
    VkMemoryAllocateFlagsInfo af = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
    VkMemoryDedicatedAllocateInfo ded = {.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, .pNext = bda ? &af : NULL,
                                         .buffer = buf};
    VkExportMemoryAllocateInfo exi = {.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO,
                                      .pNext = dedicated ? (void *)&ded : bda ? (void *)&af : NULL, .handleTypes = ht};
    VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                               .pNext = memfd && ht ? (void *)&exi : bda ? (void *)&af : NULL,
                               .allocationSize = mr.size, .memoryTypeIndex = (uint32_t)type};
    VkResult r = type < 0 ? VK_ERROR_FEATURE_NOT_PRESENT : vkAllocateMemory(g_vk.dev, &ai, NULL, &mem);
    if (r == VK_SUCCESS) r = vkBindBufferMemory(g_vk.dev, buf, mem, 0);
    void *p = NULL;
    if (r == VK_SUCCESS && memfd && ht) {  // (the file mapped over the heap's anonymous pages; the map keeps it open)
        int fd = -1;
        VkMemoryGetFdInfoKHR gi = {.sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR, .memory = mem, .handleType = ht};
        r = vkGetMemoryFdKHR(g_vk.dev, &gi, &fd);
        if (r != VK_SUCCESS || fd < 0) {
            LOG("[vk] game memory through a shared file: the driver gave no file for%s (%d%s)\n", heap_kind_name(memfd, ht) + 1,
                r, dedicated ? ", a dedicated allocation" : "");
            r = VK_ERROR_MEMORY_MAP_FAILED;
        } else {
            p = mmap((void *)(uintptr_t)HEAP_BASE, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0);
            if (p == MAP_FAILED) {
                LOG("[vk] game memory through a shared file: mmap of%s failed (errno %d)\n", heap_kind_name(memfd, ht) + 1, errno);
                p = NULL, r = VK_ERROR_MEMORY_MAP_FAILED;
            }
            close(fd);
        }
        if (!p && can_move) {  // (the same memory, through the driver's own map moved there)
            p = heap_move_map(mem, mr.size, size);
            r = p ? VK_SUCCESS : VK_ERROR_MEMORY_MAP_FAILED;
            if (p) ht = 0;
        }
    } else if (r == VK_SUCCESS && memfd) {  // (no file: the driver's own map moved there)
        p = heap_move_map(mem, mr.size, size);
        r = p ? VK_SUCCESS : VK_ERROR_MEMORY_MAP_FAILED;
    } else if (r == VK_SUCCESS) {
        VkMemoryMapPlacedInfoEXT pl = {.sType = VK_STRUCTURE_TYPE_MEMORY_MAP_PLACED_INFO_EXT, .pPlacedAddress = (void *)(uintptr_t)HEAP_BASE};
        VkMemoryMapInfoKHR mi = {.sType = VK_STRUCTURE_TYPE_MEMORY_MAP_INFO_KHR, .pNext = &pl, .flags = VK_MEMORY_MAP_PLACED_BIT_EXT,
                                 .memory = mem, .offset = 0, .size = VK_WHOLE_SIZE};
        r = vkMapMemory2KHR(g_vk.dev, &mi, &p);
    }
    if (r != VK_SUCCESS || p != (void *)(uintptr_t)HEAP_BASE) {
        // (memory types the buffer takes: with an exported file on an Xclipse 530 none of them was host-visible and
        // coherent, -8, #234)
        LOG("[vk] heap placement failed (%d, mapped at %p, type %d, the buffer's memory types 0x%x%s): shader global memory "
            "through CPU copies\n", r, p, type, mr.memoryTypeBits, heap_kind_name(memfd, ht));
        vkDestroyBuffer(g_vk.dev, buf, NULL);
        if (mem) vkFreeMemory(g_vk.dev, mem, NULL);  // destroy the bound buffer first; freeing a placed map unmaps it
        if (p == (void *)(uintptr_t)HEAP_BASE) plat_reset_guest(HEAP_BASE, HEAP_BASE + size);
        MEMFD_FAILED();
    }
    const char *how = !memfd ? "placed" : !ht ? "the driver's map moved" : ht == VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT ? "a dma-buf mapped" : "an exported file mapped";
    if (0) {
placed_ahb:  // (MEMFD_FAILED: the heap as an Android hardware buffer)
        how = "an Android hardware buffer mapped";
    }
    gmem_buf = buf;
    gmem_mem = mem;
    gmem_size = size;
    gmem_coherent = type >= 0 && (mp.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
    gmem_placed = true;
    gmem_file = memfd;
    gcopy_mode = false;
    gmem_bda = 0;
    if (bda && gmem_bda_wanted(size)) {
        VkBufferDeviceAddressInfo di = {.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = buf};
        uint64_t a = vkGetBufferDeviceAddress(g_vk.dev, &di);
        if (a && gaddr_write(a)) gmem_bda = a;
    }
    // (no pointer, and the heap past a storage buffer's reach: draws get windows of it, gwin_prepare - BOTW's way,
    // which reaches only the storage buffers bound to the draw; by pointer every access reaches the whole heap)
    gwin_mode = !gmem_bda && size > g_vk.props.limits.maxStorageBufferRange && !getenv("LARECOMP_VK_NO_GWIN");
    LOG("[vk] guest heap %llu MB is GPU memory (%s at %llx, memory type %d, flags 0x%x): shaders reach it %s "
        "(storage range %llu MB)\n", (unsigned long long)(size >> 20), how,
        (unsigned long long)HEAP_BASE, type,
        (unsigned)mp.memoryTypes[type].propertyFlags,
        gmem_bda ? "by pointer" : gwin_mode ? "through windows of a storage buffer" : "through a storage buffer",
        (unsigned long long)(g_vk.props.limits.maxStorageBufferRange >> 20));
    return true;
}
#undef NOT_PLACED
#undef MEMFD_FAILED

// The crash message after an out-of-memory error says what to change: with the heap in GPU memory, the option that
// put it there (an 8 GB Adreno 618 with it turned on by hand: vkEndCommandBuffer -2, #58 #60; Off ran).
const char *vk_fatal_hint(VkResult r) {
    if (r != VK_ERROR_OUT_OF_DEVICE_MEMORY && r != VK_ERROR_OUT_OF_HOST_MEMORY) return "";
    if (gmem_placed)
        return gmem_file ? "\n\nThe GPU ran out of memory. Turn off Settings > Driver compatibility > Game memory through "
                           "a shared file: the game's memory then stays out of the GPU's."
                         : "\n\nThe GPU ran out of memory. Set Settings > Driver compatibility > Game memory on the GPU "
                           "to Off (or Automatic): the game's memory then stays out of the GPU's.";
    return "\n\nThe GPU ran out of memory. Close other apps, or turn on Video > RAM saving.";
}

// Shaders reach the placed heap by pointer (translate.c maxwell_gmem_bda) where one storage buffer can't cover it: the
// descriptor reaches maxStorageBufferRange from the heap's start, and Turnip on Adreno 7xx caps that at 128 MB - the
// game's data further up read as zeros there (missing text, wrong colors: issue #3). LARECOMP_VK_GMEM_BDA=0 / 1: never /
// always.
static bool gmem_bda_wanted(uint64_t size) {
    const char *e = getenv("LARECOMP_VK_GMEM_BDA");
    if (!g_vk.bda) return false;
    if (e) return atoi(e) != 0;
    return size > g_vk.props.limits.maxStorageBufferRange;
}

// The heap's device address for the shaders (binding GMEM_BUFFER_INDEX: GHeapAddr { uvec2 a; }), in a small buffer of
// its own that lives as long as the device: a reset's new heap only rewrites it
static VkBuffer gaddr_buf;
static VmaAllocation gaddr_mem;
static bool gaddr_write(uint64_t a) {
    static uint32_t *ptr;
    if (!gaddr_buf) {
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 256, .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO,
                                      .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
        VmaAllocationInfo inf;
        if (vmaCreateBuffer(g_vk.vma, &bi, &ai, &gaddr_buf, &gaddr_mem, &inf) != VK_SUCCESS || !inf.pMappedData) {
            gaddr_buf = VK_NULL_HANDLE;
            return false;
        }
        ptr = inf.pMappedData;
    }
    uint64_t mapped = hch_size ? (uint64_t)hch_n * hch_size : gmem_size;
    if (mapped > gmem_size) mapped = gmem_size;
    uint32_t limit = mapped > 16 ? (uint32_t)(mapped - 16) : 0;  // (headroom for 16-byte LDG.128/STG.128)
    if (hch_size) {  // (the heap in blocks: each block holds its true base address; translate.c gheap_ptr)
        for (int k = 0; k < HCH_MAX; k++) {
            int j = k < hch_n ? k : hch_n - 1;
            VkBufferDeviceAddressInfo di = {.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = hch[j].buf};
            uint64_t b = vkGetBufferDeviceAddress(g_vk.dev, &di);
            if (!b) return false;
            ptr[k * 2] = (uint32_t)b;
            ptr[k * 2 + 1] = (uint32_t)(b >> 32);
        }
        ptr[HCH_MAX * 2] = limit;
        ptr[HCH_MAX * 2 + 1] = 0;
    } else {
        ptr[0] = (uint32_t)a;
        ptr[1] = (uint32_t)(a >> 32);
        ptr[2] = limit;
        ptr[3] = 0;
    }
    vmaFlushAllocation(g_vk.vma, gaddr_mem, 0, VK_WHOLE_SIZE);
    return true;
}

static VkDescriptorBufferInfo gaddr_info(void) { return (VkDescriptorBufferInfo){gaddr_buf, 0, hch_size ? 8 * HCH_MAX + 16 : 16}; }
#else
const char *vk_fatal_hint(VkResult r) { (void)r; return ""; }
#endif

static VkDescriptorBufferInfo gmem_info(void) {
    static int off = -1;
    if (off < 0) off = getenv("LARECOMP_VK_NO_GMEM") != NULL || !g_vk.host_import;
    uint64_t want = (kernel_heap_size() + 0xFFFF) & ~0xFFFFull;
    if (want > HEAP_MAX) want = HEAP_MAX;
    if (!off && want > gmem_size) {
        if (!gmem_import(want)) {
            LOG("[vk] guest heap import failed (%llu MB): shader global memory reads return zero\n", (unsigned long long)(want >> 20));
            off = 1;
        }
#ifdef __ANDROID__
        // (the import vk_heap_place didn't get to: the shared file was asked for and refused. Without write tracking the
        // vertex cache stays off - 1.3-3.3 GB of uploads every 2 s on a Mali-G1, #88. Does nothing once it is on)
        else if (!getenv("LARECOMP_HOST_IMPORT_NO_WT")) plat_write_tracking_enable(VC_TRACK_LO, HEAP_BASE + HEAP_MAX);
#endif
    }
#ifdef __ANDROID__
    if (gmem_buf) {  // (a storage buffer's range is limited: 2 GB on Adreno; the heap may be larger)
        uint64_t whole = hch_size ? hch[0].size : gmem_size;  // (in blocks: block 0, gmem_buf - shaders go by pointer)
        uint64_t range = whole < g_vk.props.limits.maxStorageBufferRange ? whole : g_vk.props.limits.maxStorageBufferRange & ~3ull;
        return (VkDescriptorBufferInfo){gmem_buf, 0, range};
    }
#endif
    if (gmem_buf) return (VkDescriptorBufferInfo){gmem_buf, 0, gmem_size};
    // No heap on the GPU (copy mode: Mali, Xclipse): a 4 KB stand-in of zeros. Shaders index it by the guest address
    // (gmem_.w[ga >> 2]: translate.c), out of its range for any real one - reads zero, stores dropped - so its bytes
    // are hardly ever touched, and one copy serves the whole submission: one a descriptor write was ~38k copies, 146 MB
    // every 2 s on the Great Sky Island in the Mali simulation, and each made the draw's descriptor set new as well
    // (2026-11-21). LARECOMP_GMEM_ZERO_EACH=1: one per write again.
    static uint32_t zero[1024];
    static int each = -1;
    if (each < 0) each = getenv("LARECOMP_GMEM_ZERO_EACH") && atoi(getenv("LARECOMP_GMEM_ZERO_EACH"));
    static uint64_t zseq = ~0ull;
    static VkSpan zs;
    uint64_t seq = vk_pending_seq();
    if (each || zseq != seq) { zs = vk_transient_copy(zero, sizeof zero, 256); zseq = seq; }
    return (VkDescriptorBufferInfo){zs.buf, zs.off, sizeof zero};
}

// Compute dispatches that use global memory: the imported heap is host memory across PCIe on a discrete GPU, and a
// shader storing to it in a loop crawls (the little chain chomps in Madam MeowMeow's house: ~8 ms a frame on a GTX 1660
// Super and on an RTX 3080 Ti alike, which the game then waits for on its fence - 49-53 fps there on the 1660). Before
// such a dispatch its bound storage buffers (sorted, merged) are copied into a device-local buffer, the address table
// (binding GMAP_BUFFER_INDEX) tells the shader (translate.c, GLSL compute) where each range sits, loads and stores
// inside them use that copy, and a shader that stores gets the ranges copied back to the heap right after it (the
// game alternates its buffer sets per frame: the CPU isn't writing them meanwhile). Accesses outside the table use
// the heap as before. LARECOMP_VK_GMEM_FAST=0: no copy (empty table: everything goes to the heap, the old behaviour).
#define GFAST_SIZE (32ull << 20)
static VkBuffer gfast_buf;
static VmaAllocation gfast_mem;
static uint32_t gmap_tab[(GMAP_MAX + 1) * 4];  // this dispatch's table (stage_set copies it into binding 20)
// (a region of zero bytes: not allowed, and one reached vkCmdCopyBuffer about once in six validation runs on Mali-G925,
// from where isn't known: dropped and named here)
#define copy_buffer(cb, src, dst, n, regions) copy_buffer_(cb, src, dst, n, regions, __LINE__)
static void copy_buffer_(VkCommandBuffer cb, VkBuffer src, VkBuffer dst, uint32_t n, const VkBufferCopy *regions, int line) {
    for (uint32_t i = 0; i < n; i++)
        if (!regions[i].size) {
            VkBufferCopy kept[n];
            uint32_t k = vk_copies_nonempty(regions, n, kept);
            static int told;
            if (told++ < 8) LOG("[vk] %u of %u buffer copy regions empty (exec.c:%d)\n", n - k, n, line);
            if (k) vkCmdCopyBuffer(cb, src, dst, k, kept);
            return;
        }
    vkCmdCopyBuffer(cb, src, dst, n, regions);
}

// Copies between the heap (its offsets: srcOffset from it, or dstOffset into it) and another buffer, by the heap's
// blocks when it is in blocks (hch): each region cut where a block ends, each block's own buffer
static void heap_copy(VkCommandBuffer cb, VkBuffer other, uint32_t n, const VkBufferCopy *cp, bool from_heap) {
    if (!hch_size) {
        if (from_heap) copy_buffer(cb, gmem_buf, other, n, cp);
        else copy_buffer(cb, other, gmem_buf, n, cp);
        return;
    }
    for (int k = 0; k < hch_n; k++) {
        VkBufferCopy part[64];
        uint32_t m = 0;
        uint64_t blo = (uint64_t)k * hch_size, bhi = blo + hch[k].size;
        for (uint32_t i = 0; i < n; i++) {
            uint64_t hlo = from_heap ? cp[i].srcOffset : cp[i].dstOffset, hhi = hlo + cp[i].size;
            uint64_t lo = hlo > blo ? hlo : blo, hi = hhi < bhi ? hhi : bhi;
            if (lo >= hi) continue;
            uint64_t ofs = (from_heap ? cp[i].dstOffset : cp[i].srcOffset) + (lo - hlo);
            part[m++] = from_heap ? (VkBufferCopy){lo - blo, ofs, hi - lo} : (VkBufferCopy){ofs, lo - blo, hi - lo};
            if (m == 64) {
                if (from_heap) copy_buffer(cb, hch[k].buf, other, m, part);
                else copy_buffer(cb, other, hch[k].buf, m, part);
                m = 0;
            }
        }
        if (m && from_heap) copy_buffer(cb, hch[k].buf, other, m, part);
        else if (m) copy_buffer(cb, other, hch[k].buf, m, part);
    }
}

static VkBufferCopy gfast_cp[GMAP_MAX];       // its copies heap -> gfast_buf (reversed after a storing dispatch)
static int gfast_n;

#ifdef __ANDROID__
static VkDescriptorBufferInfo gfast_win;  // (gfast_prepare, heap placed: a window of the heap instead of a copy)
#endif

static VkDescriptorBufferInfo gfast_info(void) {
#ifdef __ANDROID__
    if (gcopy_mode && gc_size) return (VkDescriptorBufferInfo){gc_span.buf, gc_span.off, gc_size};
    if (gfast_win.buffer) return gfast_win;
#endif
    if (!gfast_buf) {
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = GFAST_SIZE,
                                 .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                          VK_BUFFER_USAGE_TRANSFER_SRC_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VK_CHECK(vmaCreateBuffer(g_vk.vma, &bi, &ai, &gfast_buf, &gfast_mem, NULL));
    }
    return (VkDescriptorBufferInfo){gfast_buf, 0, GFAST_SIZE};
}

static void gfast_prepare(VkCommandBuffer cb) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("LARECOMP_VK_GMEM_FAST"); on = !e || atoi(e) != 0; }
    memset(gmap_tab, 0, sizeof gmap_tab);
    gfast_n = 0;
#ifdef __ANDROID__
    gfast_win = (VkDescriptorBufferInfo){0};
#endif
    gmem_info();  // (the heap import, made on first use)
    gfast_info();
    if (!on || !gmem_buf) return;
    struct { uint64_t lo, hi; } r[16];
    int n = 0;
    for (int i = 0; i < 16; i++) {  // heap offsets of the bound storage buffers, 256-aligned
        uint64_t a = st.sbuf[5][i].addr, sz = st.sbuf[5][i].size;
        if (!a || !sz || a < HEAP_BASE || a - HEAP_BASE + sz > gmem_size) continue;
        uint64_t lo = (a - HEAP_BASE) & ~255ull, hi = (a - HEAP_BASE + sz + 255) & ~255ull;
        if (hi > gmem_size) hi = gmem_size;
        int k = n++;
        while (k > 0 && r[k - 1].lo > lo) { r[k] = r[k - 1]; k--; }  // (insertion sort by start)
        r[k].lo = lo; r[k].hi = hi;
    }
    int m = 0;
    for (int i = 0; i < n; i++) {  // merge overlapping / nearby ranges (a small gap costs less than another table entry)
        if (m && r[i].lo <= r[m - 1].hi + 4096) { if (r[i].hi > r[m - 1].hi) r[m - 1].hi = r[i].hi; }
        else r[m++] = r[i];
    }
#ifdef __ANDROID__
    // The heap placed in GPU memory (vk_heap_place) is already where the GPU works best (one memory, no bus): a
    // copy of the ranges and back, with full barriers around each dispatch, only cost time (~3 ms a frame of the
    // overworld's light lists). Only its descriptor's reach is limited (maxStorageBufferRange, 2 GB on Adreno, the
    // heap is larger): the table points into a window of the heap that starts at the first range instead.
    // (the heap in blocks, or imported and reached by BDA - Mali, maxwell_gmem_bda_compute: no table - every access by
    // pointer; a window bound. Turnip's placed heap with gmem_bda keeps the table: its compute shaders use gfast_.)
    if (gmem_buf && (hch_size || (gmem_bda && g_vk.host_import))) {
        gmap_tab[GMAP_MAX * 4] = 0;
        uint64_t whole = hch_size ? hch[0].size : gmem_size;
        uint64_t reach = g_vk.props.limits.maxStorageBufferRange & ~3ull;
        gfast_win = (VkDescriptorBufferInfo){hch_size ? hch[0].buf : gmem_buf, 0, whole < reach ? whole : reach};
        return;
    }
    if (gmem_buf && !g_vk.host_import && m && m <= GMAP_MAX) {
        uint64_t al = g_vk.props.limits.minStorageBufferOffsetAlignment ? g_vk.props.limits.minStorageBufferOffsetAlignment : 256;
        uint64_t base = r[0].lo / al * al;
        uint64_t reach = g_vk.props.limits.maxStorageBufferRange & ~3ull;
        if (reach > gmem_size - base) reach = gmem_size - base;
        if (r[m - 1].hi - base <= reach) {
            for (int i = 0; i < m; i++) {
                gmap_tab[i * 4 + 0] = (uint32_t)r[i].lo;
                gmap_tab[i * 4 + 1] = (uint32_t)(r[i].hi - r[i].lo);
                gmap_tab[i * 4 + 2] = (uint32_t)((r[i].lo - base) >> 2);
            }
            gmap_tab[GMAP_MAX * 4] = (uint32_t)m;
            gfast_win = (VkDescriptorBufferInfo){gmem_buf, base, reach};
            return;  // (gfast_n 0: nothing to copy back)
        }
    }
#endif
    VkBufferCopy cp[16];
    uint64_t off = 0;
    for (int i = 0; i < m; i++) {
        uint64_t len = r[i].hi - r[i].lo;
        if (m > GMAP_MAX || off + len > GFAST_SIZE) return;  // (too much: the heap as before)
        cp[i] = (VkBufferCopy){r[i].lo, off, len};
        gmap_tab[i * 4 + 0] = (uint32_t)r[i].lo;
        gmap_tab[i * 4 + 1] = (uint32_t)len;
        gmap_tab[i * 4 + 2] = (uint32_t)(off >> 2);
        off += (len + 255) & ~255ull;
    }
    if (!m) return;
    if (getenv("LARECOMP_LOG_GFAST")) {  // (debug) =<shader code address hex>: that shader's first tables
        static int nlog;
        if (st.program->stages[5].code_addr == strtoull(getenv("LARECOMP_LOG_GFAST"), NULL, 16) && nlog++ < 40) {
            LOG("[gfast] cs %llx: %d ranges, %llu KB:", (unsigned long long)st.program->stages[5].code_addr, m, (unsigned long long)(off >> 10));
            for (int i = 0; i < m; i++) LOG(" %llx+%llx", (unsigned long long)(r[i].lo + HEAP_BASE), (unsigned long long)(r[i].hi - r[i].lo));
            LOG("\n");
        }
    }
    heap_copy(cb, gfast_buf, (uint32_t)m, cp, true);
    vk_full_barrier(cb);
    gmap_tab[GMAP_MAX * 4] = (uint32_t)m;
    memcpy(gfast_cp, cp, (size_t)m * sizeof cp[0]);
    gfast_n = m;
}

// Dispatches one after another with no barrier of the game's between them: NVN orders them only on
// nvnCommandBufferBarrier, so the game keeps them independent - and each full barrier around a small dispatch drained
// the GPU (TOTK: ~60 dispatches a frame, most 1x1x1 at ~45 us each, runs of 20+ of the same shader). Between such
// dispatches no barrier then; the one owed after a storing dispatch comes before the next thing that isn't a dispatch,
// a bind or state. LARECOMP_VK_DISPATCH_CHAIN=0: a barrier around every dispatch, as before.
static bool dchain_ok(void) {
    int ab = AB("dbar");
    if (ab >= 0) return ab == 1;
    static int on = -1;
    if (on < 0) on = !getenv("LARECOMP_VK_DISPATCH_CHAIN") || atoi(getenv("LARECOMP_VK_DISPATCH_CHAIN")) != 0;
    return on;
}
// Copy mode (no heap on the GPU, global memory through the arena): chained too, with one barrier owed after a dispatch
// that stores or writes an image, paid before the next thing that isn't a dispatch, a bind or state, a copy-in of the
// arena (gres_get) or the submission's end (from BOTWRecomp 7845d58). LARECOMP_VK_GCOPY_DCHAIN=0: a barrier around
// every dispatch, as before. Other modes (placed heap, import) are untouched.
static bool gcopy_dchain(void) {
#ifdef __ANDROID__
    static int on = -1;
    if (on < 0) on = !getenv("LARECOMP_VK_GCOPY_DCHAIN") || atoi(getenv("LARECOMP_VK_GCOPY_DCHAIN")) != 0;
    return on && gcopy_mode && !gmem_buf && dchain_ok();
#else
    return false;
#endif
}
static bool dchain_keeps(uint32_t op) {  // (records no GPU work: binds, state, the CPU's uniform updates, list jumps)
    return (op >= CMD_BIND_PROGRAM && op <= CMD_SET_RENDER_ENABLE) || op == CMD_END || op == CMD_JUMP || op == CMD_CALL ||
           op == CMD_UPDATE_UNIFORM_BUFFER || op == CMD_SET_COPY_STRIDES || op == CMD_SET_DEPTH_CLAMP ||
           op == CMD_BIND_TEXTURES_DEFERRED || op == CMD_SET_RENDER_ENABLE_COND;
}

// After a storing dispatch: its ranges back to the heap (before anything else reads them: draws, the CPU after the fence).
static void gfast_finish(VkCommandBuffer cb) {
#ifdef __ANDROID__
    if (gfast_win.buffer) {  // (stored into the heap itself: visible to what follows)
        if (dchain_ok()) dchain_after = true;
        else vk_full_barrier(cb);
        return;
    }
#endif
    if (!gfast_n) return;
    VkBufferCopy back[GMAP_MAX];
    for (int i = 0; i < gfast_n; i++) back[i] = (VkBufferCopy){gfast_cp[i].dstOffset, gfast_cp[i].srcOffset, gfast_cp[i].size};
    vk_full_barrier(cb);
    heap_copy(cb, gfast_buf, (uint32_t)gfast_n, back, false);
    vk_full_barrier(cb);
    gfast_n = 0;
}

#ifdef __ANDROID__
// ---- global memory without the heap import (Android: neither the Qualcomm driver nor Turnip has
// VK_EXT_external_memory_host). Every stage then reaches global memory through the GMap table (translate.c,
// maxwell_gmem_map_all): before a draw or dispatch whose shaders access it, the storage buffers bound to their stages
// are copied by the CPU into the transient ring (on Adreno the same memory as the CPU's) and the table points there.
// What a storing shader wrote goes back to guest memory once its submission is done (gcopy_retire: from vk_transient
// before the ring reuses a chunk, and after every wait). Without this, global loads read zero: the game's text is
// drawn by a vertex shader that reads its vertices that way (nothing of it showed).
// (shadow, bseq: the arena's; pre: outside it, the range as it was when copied for the GPU - gcopy_back_changed)
typedef struct { const uint8_t *src; uint64_t addr, len, seq; uint8_t *shadow; const uint64_t *bseq; uint8_t *pre; const uint32_t *wseq; } GcBack;
static GcBack *gc_back;
static int gc_nback, gc_back_capacity;

// Called with gc_lock held. Every queued entry owns a store that must reach guest memory.
static void append_writeback(GcBack entry) {
    if (gc_nback == gc_back_capacity) {
        if (gc_back_capacity > INT_MAX / 2) FATAL("too many pending GPU writebacks\n");
        int capacity = gc_back_capacity ? gc_back_capacity * 2 : 1024;
        GcBack *larger = realloc(gc_back, (size_t)capacity * sizeof *gc_back);
        if (!larger) FATAL("cannot allocate %d pending GPU writebacks\n", capacity);
        gc_back = larger;
        gc_back_capacity = capacity;
    }
    gc_back[gc_nback++] = entry;
}

// Partial overlaps stay ordered. All exact repeats in the same submission share
// the final contents of the same resident slot, even with other entries in between.
static void append_resident_writeback(GcBack entry) {
    for (int i = gc_nback - 1; i >= 0 && gc_back[i].seq == entry.seq; i--) {
        if (gc_back[i].src == entry.src && gc_back[i].addr == entry.addr &&
            gc_back[i].len == entry.len && gc_back[i].shadow == entry.shadow)
            return;
    }
    append_writeback(entry);
}
static pthread_mutex_t gc_lock = PTHREAD_MUTEX_INITIALIZER;

// One 256-byte block of the arena back into guest memory: only the 8-byte words the GPU changed (src against the
// shadow), each with a compare-and-swap that expects the shadow's value, so a word the game's threads wrote since -
// even while this runs - stays theirs. The check before (gcopy_retire: the CPU didn't write the block) and a plain
// memcpy after it left a window: a game thread writing the block in between lost that write. The ranges have a
// 4 KB margin before each bound buffer and gaps of up to 4 KB merged in (gcopy_ranges), where the game's heap keeps
// its block headers and free-list links (BOTWRecomp d36c06a1, #401: a Mali-G1 hung walking a heap free list that
// looped). LARECOMP_GA_BACK_WHOLE=1: the whole block, as before.
static void ga_back_block(uint8_t *g, const uint8_t *src, uint8_t *sh, uint64_t n) {
    static int whole = -1;
    if (whole < 0) whole = getenv("LARECOMP_GA_BACK_WHOLE") && atoi(getenv("LARECOMP_GA_BACK_WHOLE"));
    if (whole || ((uintptr_t)g & 7) || (n & 7)) {
        memcpy(g, src, n);
        return;
    }
    uint64_t *gw = (uint64_t *)g;
    const uint64_t *sw = (const uint64_t *)src, *hw = (const uint64_t *)sh;
    for (uint64_t w = 0; w < n / 8; w++) {
        uint64_t s = sw[w], expect = hw[w];
        if (s == expect) continue;  // (the GPU didn't change it: the game's, whatever it holds now)
        if (__atomic_compare_exchange_n(&gw[w], &expect, s, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) continue;
        // (the game wrote it since the check: kept. Before, this write was lost - logged, the evidence for #401)
        static int told;
        if (told < 20) {
            told++;
            LOG("[vk] arena copy-back: a word the game wrote meanwhile kept, at heap+%llx (GPU %016llx, game %016llx)\n",
                (unsigned long long)((uintptr_t)&gw[w] - HEAP_BASE), (unsigned long long)s, (unsigned long long)expect);
        }
    }
}

// Outside the arena (on a Mali whose driver offers the host import the arena is off): what a storing shader wrote
// went back as a whole-range memcpy of the copy it worked on, taken when the call was translated, so every word the
// game's threads wrote since - in the 4 KB margin before each bound buffer and the gaps merged in (gcopy_ranges), where
// the game's heap keeps its block headers and free-list links - went back to its old value (BOTWRecomp 97f14f22, #401).
// Now only the 8-byte words the GPU changed (src against pre, the range as it was copied) go back, each by
// compare-and-swap expecting pre's value: a word the game wrote meanwhile stays the game's (counted, the first ones
// logged). Unaligned ends byte by byte, the same rule. LARECOMP_GCOPY_WHOLE=1: the whole range, as before.
static void gcopy_back_changed(uint8_t *g, const uint8_t *src, const uint8_t *pre, uint64_t n) {
    static uint64_t kept, told;
    uint64_t k0 = kept, i = 0;
    for (; i < n && ((uintptr_t)(g + i) & 7); i++) {  // (the head, to 8-byte alignment)
        if (src[i] == pre[i]) continue;
        if (g[i] == pre[i]) g[i] = src[i]; else kept++;
    }
    for (; i + 8 <= n; i += 8) {
        uint64_t s, p;
        memcpy(&s, src + i, 8);
        memcpy(&p, pre + i, 8);
        if (s == p) continue;  // (the GPU didn't change it: the game's, whatever it holds now)
        uint64_t expect = p;
        if (__atomic_compare_exchange_n((uint64_t *)(g + i), &expect, s, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) continue;
        kept++;  // (the game wrote it since the copy: kept - the whole-range copy undid it)
        if (told < 20) {
            told++;
            LOG("[vk] copy-back: a word the game wrote meanwhile kept, at heap+%llx (GPU %016llx, game %016llx, before %016llx)\n",
                (unsigned long long)((uintptr_t)(g + i) - HEAP_BASE), (unsigned long long)s, (unsigned long long)expect,
                (unsigned long long)p);
        }
    }
    for (; i < n; i++) {  // (the tail)
        if (src[i] == pre[i]) continue;
        if (g[i] == pre[i]) g[i] = src[i]; else kept++;
    }
    static uint64_t next_log = 1;
    if (kept != k0 && kept >= next_log) {  // (1, 2, 4, 8... so far)
        next_log = kept * 2;
        LOG("[vk] copy-back: %llu game writes kept so far (the whole-range copy undid them)\n", (unsigned long long)kept);
    }
}

static uint64_t stat_gcopy_fb;  // (stores on the plain copies with the arena on)
// A 256-byte block the GPU stored into and the CPU wrote since: how many, the first ones and one each 10 s logged
static void gcopy_drop(uint64_t addr, const uint8_t *src, const uint8_t *sh, const uint8_t *g, uint64_t n) {
    static uint64_t total, told, next_ns;
    total++;
    uint64_t now = plat_now_ns();
    if (told >= 12 && now < next_ns) return;
    told++, next_ns = now + 10000000000ull;
    unsigned gw = 0, cw = 0, both = 0;
    for (uint64_t k = 0; k + 4 <= n; k += 4) {
        bool a = memcmp(src + k, sh + k, 4) != 0, c = memcmp(g + k, sh + k, 4) != 0;
        gw += a, cw += c, both += a && c;
    }
    LOG("[gcopy] a stored block the CPU wrote meanwhile, not taken: heap+%llx, %u words from the GPU, %u from the CPU, %u "
        "from both (%llu so far, %llu stores on plain copies)\n", (unsigned long long)(addr - HEAP_BASE), gw, cw, both,
        (unsigned long long)total, (unsigned long long)stat_gcopy_fb);
}

// What the GPU stored into an arena block goes back word by word (4 bytes), not only where the CPU wrote nothing in the
// block's 256 bytes: the game writes a few words of a block the GPU stores other words of, and all the GPU's were dropped
// (POCO in copy mode, 2026-11-30: 28,000 blocks in 130 s of the surface, ~42 words of the GPU's and ~3 of the CPU's in
// each, never the same ones) - more so the later a submission is done: after the CPU's next upload of the block (bseq)
// none of it was taken, which on a slow GPU is every time (#97 #101 #121 #123: Ultrahand's target late or never).
// LARECOMP_GA_BACK_WORDS=0: by blocks, as before
static bool ga_words(void) {
    static int on = -1;
    if (on < 0) on = !getenv("LARECOMP_GA_BACK_WORDS") || atoi(getenv("LARECOMP_GA_BACK_WORDS"));
    return on;
}
// One block: the words the GPU changed (now against the shadow) and the CPU didn't; not those an upload of the CPU's
// after the submission put in the shadow (wseq: each word's last upload). Both halves of 8 bytes together.
static void ga_back_words(uint8_t *g, const uint8_t *now, uint8_t *sh, uint64_t n, const uint32_t *wseq, uint64_t seq) {
    for (uint64_t w = 0; w < n / 4; w++) {
        uint32_t s, h;
        memcpy(&s, now + w * 4, 4);
        memcpy(&h, sh + w * 4, 4);
        if (s == h || wseq[w] > seq) continue;
        if (!((uintptr_t)(g + w * 4) & 7) && w + 1 < n / 4 && memcmp(now + w * 4 + 4, sh + w * 4 + 4, 4) && wseq[w + 1] <= seq) {
            uint64_t s8, h8;
            memcpy(&s8, now + w * 4, 8);
            memcpy(&h8, sh + w * 4, 8);
            if (__atomic_compare_exchange_n((uint64_t *)(g + w * 4), &h8, s8, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
                memcpy(sh + w * 4, &s8, 8);
                w++;
                continue;
            }
        }
        uint32_t expect = h;  // (the CPU wrote it since: the CPU's stays, gres_sync uploads it)
        if (__atomic_compare_exchange_n((uint32_t *)(g + w * 4), &expect, s, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            memcpy(sh + w * 4, &s, 4);
    }
}

static bool resident_lookup_cache_on(void) {
#ifdef __ANDROID__
    static atomic_int cached;
    int value = atomic_load_explicit(&cached, memory_order_relaxed);
    if (!value) {
        const char *option = getenv("LARECOMP_VK_RESIDENT_LOOKUP_CACHE");
        value = option && atoi(option) ? 1 : -1;
        atomic_store_explicit(&cached, value, memory_order_relaxed);
    }
    return value > 0;
#else
    return false;
#endif
}

static void gcopy_retire(uint64_t done) {
    uint64_t lagged;
    {   // LARECOMP_GC_LAG=<n> (test): stores land n submissions late, as on a slow GPU
        static int lag = -1;
        if (lag < 0) lag = getenv("LARECOMP_GC_LAG") ? atoi(getenv("LARECOMP_GC_LAG")) : 0;
        lagged = lag && done > (uint64_t)lag ? done - (uint64_t)lag : lag ? 0 : done;
    }
    pthread_mutex_lock(&gc_lock);
    int k = 0;
    for (int i = 0; i < gc_nback; i++) {
        if (gc_back[i].seq <= (gc_back[i].shadow ? lagged : done)) {  // (the plain copies' chunks are reused by done)
            if (!gc_back[i].shadow) {
                if (gc_back[i].pre) {
                    gcopy_back_changed((uint8_t *)(uintptr_t)gc_back[i].addr, gc_back[i].src, gc_back[i].pre, gc_back[i].len);
                    free(gc_back[i].pre);
                } else memcpy((void *)(uintptr_t)gc_back[i].addr, gc_back[i].src, gc_back[i].len);
                continue;
            }
            // (the arena: 256 bytes at a time, what the GPU changed since the last upload - the shadow - and the CPU
            // didn't: a block the CPU wrote meanwhile stays the CPU's (gres_sync uploads it); copying whole ranges
            // back undid the CPU's writes made since, for good - wrong shadows while moving)
            uint8_t *g = (uint8_t *)(uintptr_t)gc_back[i].addr, *sh = gc_back[i].shadow;
            const uint8_t *src = gc_back[i].src;
            ga_invalidate(src, gc_back[i].len);
            for (uint64_t b = 0; b < gc_back[i].len; b += 256) {
                // Most of a light or instance buffer is unchanged. Skip clean pages in one compare.
                if (resident_lookup_cache_on() && !(b & 4095) && gc_back[i].len - b >= 4096) {
                    int k = 0;
                    while (k < 16 && gc_back[i].bseq[b / 256 + k] <= gc_back[i].seq) k++;
                    if (k == 16 && !memcmp(src + b, sh + b, 4096)) {
                        b += 4096 - 256;
                        continue;
                    }
                }
                uint64_t n = gc_back[i].len - b < 256 ? gc_back[i].len - b : 256;
                // (a block the CPU's newer data was uploaded into after this submission: the shadow is that data
                // already while the slot may not have it yet - comparing them took the slot's older bytes for the
                // GPU's and wrote them over the CPU's: the game's allocator lists looped, the game hung)
                if (!ga_words() && gc_back[i].bseq[b / 256] > gc_back[i].seq) continue;
                _Alignas(8) uint8_t now[256];  // (read once: a later submission may be storing into the slot)
                memcpy(now, src + b, n);
                if (!memcmp(now, sh + b, n)) continue;  // (GPU unchanged)
                if (ga_words()) {
                    ga_back_words(g + b, now, sh + b, n, gc_back[i].wseq + b / 4, gc_back[i].seq);
                    continue;
                }
                if (memcmp(g + b, sh + b, n)) {  // (CPU wrote: what the GPU stored there is not taken - logged, #97 #101)
                    gcopy_drop(gc_back[i].addr + b, now, sh + b, g + b, n);
                    continue;
                }
                ga_back_block(g + b, now, sh + b, n);
                memcpy(sh + b, now, n);
            }
        } else gc_back[k++] = gc_back[i];
    }
    gc_nback = k;
    pthread_mutex_unlock(&gc_lock);
}


// ---- the arena: shader global memory that stays on the GPU (LARECOMP_VK_NO_GRES=1: off)
// The copies above are taken when a draw is translated, but a compute shader's output only reaches guest memory once
// its submission is done. The game's lighting is such a case: each frame a compute dispatch writes the light list
// (~34 KB) and then over a hundred draws' fragment shaders read it - from copies made before the dispatch had run:
// no lighting on Qualcomm's driver (Turnip reads the heap itself). So every draw and dispatch reaches global memory
// through one buffer, the arena: a range a shader stores to gets a slot there for good (resident), and everything
// after it that touches that range - the dispatch itself next frame, the draws - uses the slot, in GPU order; the
// other ranges are copied per draw into the arena's ring, as before. The CPU's writes to a resident range (the game
// clearing a counter each frame) are found by comparing the range with what was last uploaded, 256 bytes at a time,
// and copied into the slot by the GPU at the start of the submission. What a shader stored also goes back to guest
// memory once its submission is done (the game reads some of it as uniform buffers, vertices, textures), and to the
// range's last-uploaded copy, so that isn't taken for the CPU's write.
typedef struct { uint64_t lo, hi; bool store, learned; } GcRange;  // heap offsets, 256-aligned; learned: gres_learn
#define GA_SIZE (128ull << 20)  // (the minimum maxStorageBufferRange)
#define GA_RES (48ull << 20)    // [0, GA_RES): resident slots; the rest: the ring
#define GA_SEG (8ull << 20)
#define GA_NRES 512
typedef struct {
    uint64_t lo, hi, off, checked;
    uint8_t *shadow;
    bool live;
    uint64_t *bseq;  // (per 256 B: the submission of the CPU's last upload)
    uint32_t *wseq;  // (and per word: only the blocks uploaded to take memory)
    bool learned, stored;  // (made by gres_learn; a shader has stored into it: never let go)
    bool spare;            // (a learned window out of gl_learned: let go when the space runs out - ga_res_alloc)
    uint64_t dead_seq;     // (let go: its space reusable once that submission is done - ga_free)
} GaRes;
static GaRes ga_res[GA_NRES];
static int ga_nres;
static VkBuffer ga_buf;
static VmaAllocation ga_mem;
static uint8_t *ga_ptr;
static uint64_t ga_res_top, ga_head = GA_RES, ga_seg_seq[GA_SIZE / GA_SEG];
static int gres_state = -1;
static uint64_t gres_gen;  // (bumped when resident slots are made, merged, let go or reset: gcopy_prepare's memo)
static uint64_t stat_gres_res, stat_gres_sync;  // (resident ranges used, CPU-changed bytes uploaded)

// The arena's memory not coherent (Mali: its cached type 0xb; no type is both cached and coherent): what the CPU
// writes there is flushed before the next submission (ga_wrote, ga_flush_dirty), what the GPU stored is invalidated
// before the CPU reads it (ga_invalidate). Without them the GPU read copies still in the CPU's cache and the CPU took
// stale lines for the GPU's results - null pointers, doubled text (#71); 0.2.3 used the coherent type instead, which
// on Mali is uncached: the CPU's reads and writes there crawled, 2-9 fps in the world (#88, #89, #93).
#define GA_NDIRTY 64
static bool ga_noncoherent;
static struct { uint64_t lo, hi; } ga_dirty[GA_NDIRTY];
static int ga_ndirty;

static void ga_flush_dirty(void) {
    if (!ga_ndirty) return;
    VmaAllocation a[GA_NDIRTY];
    VkDeviceSize o[GA_NDIRTY], sz[GA_NDIRTY];
    for (int i = 0; i < ga_ndirty; i++) a[i] = ga_mem, o[i] = ga_dirty[i].lo, sz[i] = ga_dirty[i].hi - ga_dirty[i].lo;
    vmaFlushAllocations(g_vk.vma, (uint32_t)ga_ndirty, a, o, sz);
    ga_ndirty = 0;
}

// The CPU wrote [off, off + len) of the arena (render thread): flushed with the next submission. The ring's copies
// follow each other, so they mostly extend the last range.
static void ga_wrote(uint64_t off, uint64_t len) {
    if (!ga_noncoherent || !len) return;
    if (ga_ndirty && ga_dirty[ga_ndirty - 1].hi == off) { ga_dirty[ga_ndirty - 1].hi = off + len; return; }
    if (ga_ndirty == GA_NDIRTY) ga_flush_dirty();
    ga_dirty[ga_ndirty].lo = off, ga_dirty[ga_ndirty].hi = off + len;
    ga_ndirty++;
}

// The GPU's stores in the arena at p, once their submission is done, before the CPU reads them
static void ga_invalidate(const void *p, uint64_t len) {
    if (ga_noncoherent) vmaInvalidateAllocation(g_vk.vma, ga_mem, (VkDeviceSize)((const uint8_t *)p - ga_ptr), len);
}
static uint64_t stat_gres_fail[5];  // (fell back to the plain copies: 0 no entry/space, 1 table full, 2 ring, 3 too big;
                                     // 4 not a fall-back: a learned range left out for lack of table slots)

static bool gres_init(void) {
    if (gres_state >= 0) return gres_state;
    gres_state = 0;
    if (getenv("LARECOMP_VK_NO_GRES")) return false;
    if (g_vk.props.limits.maxStorageBufferRange < GA_SIZE) return false;
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = GA_SIZE,
                             .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                      VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
                                      VK_BUFFER_USAGE_INDEX_BUFFER_BIT};  // (gres_vertex: vertices, and indices through vcache_lookup)
    // (cached: the CPU reads the GPU's stores back. Adreno's Turnip has a cached coherent type; Mali's cached one
    // isn't coherent - flushed and invalidated by hand, ga_noncoherent)
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
                                  .flags = (getenv("LARECOMP_GA_UNCACHED") ? VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT
                                                                           : VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT) |
                                           VMA_ALLOCATION_CREATE_MAPPED_BIT};  // (LARECOMP_GA_UNCACHED=1, a test)
    if (getenv("LARECOMP_GA_NONCOHERENT")) {  // (a test: Mali's case on an Adreno - a cached type that isn't coherent)
        VkPhysicalDeviceMemoryProperties mp;
        vkGetPhysicalDeviceMemoryProperties(g_vk.phys, &mp);
        for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
            if ((mp.memoryTypes[i].propertyFlags & (VK_MEMORY_PROPERTY_HOST_CACHED_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) ==
                VK_MEMORY_PROPERTY_HOST_CACHED_BIT)
                ai.memoryTypeBits |= 1u << i;
    }
    VmaAllocationInfo inf;
    if (vmaCreateBuffer(g_vk.vma, &bi, &ai, &ga_buf, &ga_mem, &inf) != VK_SUCCESS || !inf.pMappedData) {
        LOG("[vk] global memory arena: not available\n");
        return false;
    }
    ga_ptr = inf.pMappedData;
    gres_state = 1;
    VkMemoryPropertyFlags mf;
    vmaGetMemoryTypeProperties(g_vk.vma, inf.memoryType, &mf);
    ga_noncoherent = !(mf & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    LOG("[vk] global memory arena: %llu MB (what shaders store stays on the GPU), memory type %u (flags 0x%x%s)\n",
        (unsigned long long)(GA_SIZE >> 20), inf.memoryType, (unsigned)mf, ga_noncoherent ? ": flushed and invalidated" : "");
    return true;
}

// A copy's place in the arena's ring (~0: none - too big, or the ring went round within one submission)
static uint64_t ga_ring(uint64_t size) {
    size = (size + 255) & ~255ull;
    if (size > GA_SEG) return ~0ull;
    if (ga_head / GA_SEG != (ga_head + size - 1) / GA_SEG || ga_head + size > GA_SIZE - 4096) {  // (the last 4 KB: GMISS)
        ga_head = (ga_head / GA_SEG + 1) * GA_SEG;
        if (ga_head >= GA_SIZE) ga_head = GA_RES;
        uint64_t q = ga_seg_seq[ga_head / GA_SEG];
        if (q >= vk_pending_seq()) return ~0ull;
        if (q) vk_wait_seq(q);  // (the segment's last readers done)
    }
    uint64_t off = ga_head;
    ga_head += size;
    ga_seg_seq[off / GA_SEG] = vk_pending_seq();
    return off;
}

// The CPU's writes to a resident range since its last upload, into its slot (by the GPU, first thing in the
// submission: once per frame - its first submission using the range - before any of its uses; once per submission
// compared the learned ranges, hundreds of KB, ~6 times a frame with the chunked submissions: memcmp was ~8% of
// the render thread)
static void gres_sync(GaRes *e) {
    uint64_t pend = vk_pending_seq(), frame = renderer_present_count() + 1;
    if (e->checked == frame) return;
    e->checked = frame;
    const uint8_t *g = (const uint8_t *)(uintptr_t)(HEAP_BASE + e->lo);
    uint64_t len = e->hi - e->lo;
    VkCommandBuffer barrier_cb = VK_NULL_HANDLE;
    for (uint64_t b = 0; b < len;) {
        // Learned ranges are usually unchanged. Compare a page at once while retaining
        // 256-byte copy and writeback ownership for pages with any differences.
        if (resident_lookup_cache_on() && !(b & 4095) && len - b >= 4096 && !memcmp(g + b, e->shadow + b, 4096)) {
            b += 4096;
            continue;
        }
        if (!memcmp(g + b, e->shadow + b, 256)) { b += 256; continue; }
        uint64_t s0 = b;
        while (b < len && memcmp(g + b, e->shadow + b, 256)) b += 256;
        uint64_t n = b - s0;
        VkSpan sp = vk_transient(n, 256);  // (before the lock: it retires too)
        VkCommandBuffer up = vk_upload_cmd();
        if (up != barrier_cb) { vk_full_barrier(up); barrier_cb = up; }  // once per upload command buffer
        // (a slot shaders store into gets only the words the CPU changed: the whole block put older values over what
        // submissions still running store in its other words)
        bool words = e->stored && ga_words();
        static VkBufferCopy *cps;
        static uint32_t ncap;
        uint32_t nc = 0;
        // (a write-back landing on another thread - an event poll, the present - moves guest memory and the shadow
        // together under the lock: blocks it has made equal meanwhile aren't the CPU's. The first run of different ones
        // now; the loop goes on from its end)
        pthread_mutex_lock(&gc_lock);
        uint64_t s1 = s0, e1 = s0 + n;
        while (s1 < e1 && !memcmp(g + s1, e->shadow + s1, 256)) s1 += 256;
        uint64_t e0 = s1;
        while (e0 < e1 && memcmp(g + e0, e->shadow + e0, 256)) e0 += 256;
        b = e0;
        if (s1 >= e0) { pthread_mutex_unlock(&gc_lock); continue; }
        s0 = s1, n = e0 - s1;
        if (words && ncap < n / 8 + 1) {  // (every other word at most)
            VkBufferCopy *nw = realloc(cps, (n / 8 + 1) * sizeof *cps);
            if (nw) cps = nw, ncap = (uint32_t)(n / 8 + 1); else words = false;
        }
        for (uint64_t k = s0; k < s0 + n; k += 256) {
            _Alignas(8) uint8_t now[256];  // (read once: the game's threads write it; the ring is slow to read back)
            memcpy(now, g + k, 256);
            memcpy((uint8_t *)sp.ptr + (k - s0), now, 256);
            uint32_t *ws = e->wseq + k / 4;
            if (!words) for (uint64_t w = 0; w < 64; w++) ws[w] = (uint32_t)pend;
            else {
                for (uint64_t w = 0; w < 64; w++) {
                    if (!memcmp(now + w * 4, e->shadow + k + w * 4, 4)) continue;
                    ws[w] = (uint32_t)pend;
                    uint64_t so = sp.off + (k - s0) + w * 4;
                    if (nc && cps[nc - 1].srcOffset + cps[nc - 1].size == so) cps[nc - 1].size += 4;
                    else cps[nc++] = (VkBufferCopy){so, e->off + k + w * 4, 4};
                }
            }
            memcpy(e->shadow + k, now, 256);
            e->bseq[k / 256] = pend;
        }
        pthread_mutex_unlock(&gc_lock);
        VkBufferCopy cp = {sp.off, e->off + s0, n};
        if (words && nc) copy_buffer(up, sp.buf, ga_buf, nc, cps);
        else if (!words) copy_buffer(up, sp.buf, ga_buf, 1, &cp);
        stat_gres_sync += n;
    }
}

// The resident part's space let go (merged slots, spare learned windows - gres_learn) and taken again: a slot only
// ever took new space, and a long session filled the 48 MB - every learned window stayed resident (114 in 6 minutes
// in Hateno, #89): new ranges no longer fit, the draws fell back to plain copies and the shaders' misses went
// unlearned, the frame rate falling until the game restarted. A dead slot's space and index come back once its
// submission is done and no write-back still points into it (gc_back).
static bool ga_backs_into(uint64_t off, uint64_t len) {  // (a write-back still to come reads arena [off, off + len))
    bool any = false;
    pthread_mutex_lock(&gc_lock);
    for (int i = 0; i < gc_nback && !any; i++) {
        uint64_t s = (uint64_t)(gc_back[i].src - ga_ptr);
        any = s < off + len && off < s + gc_back[i].len;
    }
    pthread_mutex_unlock(&gc_lock);
    return any;
}
static void gres_reclaim(void) {
    gres_gen++;
    uint64_t done = vk_completed_seq();
    for (int i = 0; i < ga_nres; i++) {
        GaRes *e = &ga_res[i];
        if (e->live || !e->shadow || e->dead_seq > done || ga_backs_into(e->off, e->hi - e->lo)) continue;
        free(e->shadow), free(e->bseq), free(e->wseq);
        e->shadow = NULL, e->bseq = NULL, e->wseq = NULL;  // (its index free: gres_get)
    }
    while (ga_nres && !ga_res[ga_nres - 1].live && !ga_res[ga_nres - 1].shadow) ga_nres--;
}

// Space for len bytes in the resident part: the top if it fits there, else the lowest gap between the slots in use
// (live, or dead but not reclaimed yet) - ~0 when none
static uint64_t ga_res_alloc(uint64_t len) {
    static uint64_t cap;  // (LARECOMP_GA_RES_MB=<n>, a test: a smaller resident part, to see it reused)
    if (!cap) { const char *e = getenv("LARECOMP_GA_RES_MB"); cap = e && atoi(e) > 0 && ((uint64_t)atoi(e) << 20) < GA_RES ? (uint64_t)atoi(e) << 20 : GA_RES; }
    len = (len + 255) & ~255ull;
    if (ga_res_top + len <= cap) { uint64_t off = ga_res_top; ga_res_top += len; return off; }
    for (int i = 0; i < ga_nres; i++)  // (out of room: the spare learned windows let go - a miss there learns it again)
        if (ga_res[i].live && ga_res[i].spare && !ga_res[i].stored) ga_res[i].live = false, ga_res[i].dead_seq = vk_pending_seq();
    gres_reclaim();
    uint64_t at = 0;
    for (;;) {  // (first fit: the slots in use sorted by place, a gap before each)
        uint64_t next = ~0ull, end = 0;
        for (int i = 0; i < ga_nres; i++) {
            GaRes *e = &ga_res[i];
            if (!e->live && !e->shadow) continue;
            uint64_t eo = e->off, ee = e->off + ((e->hi - e->lo + 255) & ~255ull);
            if (ee > at && eo < next) next = eo, end = ee;
        }
        if (next == ~0ull) {  // (nothing in use from here on: up to the resident part's end)
            if (at + len > cap) return ~0ull;
            if (at + len > ga_res_top) ga_res_top = at + len;
            return at;
        }
        if (next >= at + len) return at;
        at = end;
    }
}

// The live resident entry covering heap [lo, hi); create: else a new one for it (and any it overlaps). fresh: those hold
// only what the CPU wrote (gl_join's) - the new slot takes it from guest memory, no copy on the GPU
static GaRes *gres_get_(uint64_t lo, uint64_t hi, bool create, bool fresh) {
    for (int i = 0; i < ga_nres; i++)
        if (ga_res[i].live && ga_res[i].lo <= lo && hi <= ga_res[i].hi) return &ga_res[i];
    if (!create) return NULL;
    uint64_t ulo = lo, uhi = hi;
    int over[GA_NRES], no = 0;
    for (bool grew = true; grew;) {  // (the union of the range and the entries it overlaps)
        grew = false;
        no = 0;
        for (int i = 0; i < ga_nres; i++) {
            GaRes *e = &ga_res[i];
            if (!e->live || e->hi <= ulo || e->lo >= uhi) continue;
            over[no++] = i;
            if (e->lo < ulo) { ulo = e->lo; grew = true; }
            if (e->hi > uhi) { uhi = e->hi; grew = true; }
        }
    }
    if (no && in_pass && !fresh) return NULL;  // (merging copies slot to slot: not inside a render pass - the draw is recorded
                                     // in it right after, so it takes the plain copies this time)
    uint64_t len = uhi - ulo;
    int slot = -1;
    for (int pass = 0; pass < 2 && slot < 0; pass++) {
        if (pass) gres_reclaim();
        for (int i = 0; i < ga_nres; i++) if (!ga_res[i].live && !ga_res[i].shadow) { slot = i; break; }
        if (slot < 0 && ga_nres < GA_NRES) slot = ga_nres++;
    }
    uint64_t at = slot < 0 ? ~0ull : ga_res_alloc(len);
    if (at == ~0ull) {
        static int told;
        if (!told++) LOG("[vk] global memory arena: its resident part is full (%d slots, %.1f of %llu MB in use)\n", ga_nres,
                         ga_res_top / 1048576.0, (unsigned long long)(GA_RES >> 20));
        if (slot >= 0 && slot == ga_nres - 1 && !ga_res[slot].shadow) ga_nres--;  // (the index taken back)
        return NULL;
    }
    // (ga_res_alloc out of room reclaims, and that takes trailing free indexes back - this one too, still empty: the slot
    // was then filled past the count, where nothing looks)
    if (slot >= ga_nres) ga_nres = slot + 1;
    GaRes *n = &ga_res[slot];
    gres_gen++;
    uint8_t *shadow = malloc(len);
    uint64_t *bseq = calloc((len + 255) / 256, sizeof *bseq);
    uint32_t *wseq = calloc(len / 4 + 1, sizeof *wseq);
    if (!shadow || !bseq || !wseq) { free(shadow); free(bseq); free(wseq); if (slot == ga_nres - 1) ga_nres--; return NULL; }
    const uint8_t *g = (const uint8_t *)(uintptr_t)(HEAP_BASE + ulo);
    *n = (GaRes){ulo, uhi, at, renderer_present_count() + 1, shadow, true, bseq, wseq};  // (synced: this frame)
    memcpy(shadow, g, len);
    memcpy(ga_ptr + n->off, shadow, len);  // (a new slot: nothing on the GPU uses it yet; the same bytes as the shadow)
    ga_wrote(n->off, len);
    if (no && fresh) {
        for (int k = 0; k < no; k++) ga_res[over[k]].live = false, ga_res[over[k]].dead_seq = vk_pending_seq();
    } else if (no) {  // the overlapped slots may hold the GPU's results: into the new one, in GPU order
        VkCommandBuffer cb = vk_cmd();
        vk_full_barrier(cb);
        for (int k = 0; k < no; k++) {
            GaRes *e = &ga_res[over[k]];
            gres_sync(e);
            VkBufferCopy cp = {e->off, n->off + (e->lo - ulo), e->hi - e->lo};
            copy_buffer(cb, ga_buf, ga_buf, 1, &cp);
            n->stored |= e->stored;
            // (the write-backs still to land move to the new slot's shadow: on the old one, landing left the new slot's
            // range looking written by the CPU, and the next gres_sync put those bytes over newer stores)
            pthread_mutex_lock(&gc_lock);
            uint64_t el = e->hi - e->lo, at_n = e->lo - ulo;
            memcpy(shadow + at_n, e->shadow, el);
            memcpy(bseq + at_n / 256, e->bseq, (el + 255) / 256 * sizeof *bseq);
            memcpy(wseq + at_n / 4, e->wseq, el / 4 * sizeof *wseq);
            for (int q = 0; q < gc_nback; q++) {
                uintptr_t d = (uintptr_t)gc_back[q].shadow - (uintptr_t)e->shadow;
                if (!gc_back[q].shadow || gc_back[q].shadow < e->shadow || d >= el) continue;
                gc_back[q].shadow = shadow + at_n + d;
                gc_back[q].bseq = bseq + (at_n + d) / 256;
                gc_back[q].wseq = wseq + (at_n + d) / 4;
            }
            pthread_mutex_unlock(&gc_lock);
            e->live = false, e->dead_seq = vk_pending_seq();  // (its space and index back once that's done: gres_reclaim)
        }
        vk_full_barrier(cb);
        dchain_after = false;  // (this barrier covers what a chained dispatch owed: from BOTWRecomp 7845d58)
    }
    return n;
}
static GaRes *gres_get(uint64_t lo, uint64_t hi, bool create) { return gres_get_(lo, hi, create, false); }

// Vertices in a range a shader stores to (copy mode): bound in the arena's resident slot itself. The vertex cache never
// holds pages the GPU writes (vcache_lookup: e->gpu), so those draws copied the stream from guest memory per draw - where
// the GPU's results land only once their submission is done, so a draw after the dispatch in the same submission read
// the frame before's. On the Great Sky Island in the Mali simulation: ~1 GB of the ~1.35 GB upload every 2 s, ~10k
// copies of ~100 KB (2026-11-21). The slot is current in GPU order; the CPU's writes reach it at the start of the
// submission (gres_sync, the upload command buffer: allowed inside a pass). LARECOMP_VK_NO_GRES_VTX=1: copies again.
extern uint64_t prof_gres_vtx;  // (with the vertex cache's counters)
static bool gres_vertex(uint64_t addr, uint64_t size, VkBuffer *buf, VkDeviceSize *off) {
    static int on = -1;
    if (on < 0) on = !getenv("LARECOMP_VK_NO_GRES_VTX");
    if (!on || gres_state != 1 || !size || addr < HEAP_BASE || addr - HEAP_BASE + size > HEAP_MAX) return false;
    uint64_t lo = addr - HEAP_BASE;
    // (the draw's reach has 256 bytes of slack past its last vertex - draw_'s "need": a stream the size of the stored
    // buffer reached past its slot's end and was copied. The slack is read from the slot's neighbour, as from the heap)
    GaRes *e = NULL;
    for (int i = 0; i < ga_nres && !e; i++)
        if (ga_res[i].live && ga_res[i].lo <= lo && lo < ga_res[i].hi && lo + size <= ga_res[i].hi + 256 &&
            ga_res[i].off + (lo - ga_res[i].lo) + size <= GA_SIZE)
            e = &ga_res[i];
    if (!e) {
        static int nlog;
        if (nlog < 24 && size >= (16u << 10) && getenv("LARECOMP_LOG_GRES_VTX")) {  // (the large ones: the cost)
            nlog++;
            int near = -1;
            for (int i = 0; i < ga_nres; i++)
                if (ga_res[i].live && ga_res[i].lo < lo + size && lo < ga_res[i].hi) { near = i; break; }
            LOG("[gres] vertices at heap +%llx, %llu bytes: no resident range holds them%s", (unsigned long long)lo,
                (unsigned long long)size, near < 0 ? " (none overlaps)\n" : "");
            if (near >= 0) LOG(" (overlaps +%llx..+%llx)\n", (unsigned long long)ga_res[near].lo, (unsigned long long)ga_res[near].hi);
        }
        return false;
    }
    gres_sync(e);
    *buf = ga_buf;
    *off = e->off + (lo - e->lo);
    prof_gres_vtx += size;
    return true;
}

// This draw's / dispatch's ranges through the arena: false - not possible here, the plain copies instead
// Learned ranges: shaders also reach global memory through pointers, outside the storage buffers bound to them -
// the lighting's draws read the light count, next to a light list a compute dispatch writes, without having the list
// bound (~950k reads a frame, all zero: a dark scene). The shaders record such misses (gmiss, at the arena's end); a
// miss inside a resident range makes that range part of every table from then on, pointing at its slot.
// The list keeps the most recently missed (LASRecompAndroid 95dcc2a): with room for 16 the ranges pushed each other out,
// were missed - read as zeros - and learned again: in Mali players' logs of 30-45 minutes 1070-2189 learns of 142-206
// ranges (#121 #122 #125 #126; with 32, 201-391 by the same order). Not 48: each window is compared once a frame
// (gres_sync), ~9 MB in all with 32 and ~13 with 48. A miss in a learned range makes it the newest again.
#define GL_MAX 44
static GcRange gl_learned[GL_MAX];
static int gl_n;
// How many are kept: 40 (32 before) of the table's 48, the draw's own ranges first (gres_prepare leaves out what doesn't
// fit). The Depths go through ~50 areas in 15 minutes (#243, a Mali-G68): at 32, 223 of 414 learns were windows
// pushed out before; at 40, with GL_JOIN's 1 MB, 34 of 209 (its log replayed: tools/test_learned_ranges.py <log>).
// On a Mali-G68 (Depths, same walk): 84-92% fewer reads lost, no change in fps. LARECOMP_GL_MAX=<n>,
// LARECOMP_AB=<frames>:glmax (side 0: 32 windows, joined up to 640 KB, as before)
static int gl_max(void) {
    static int n = 0;
    if (!n) {
        const char *e = getenv("LARECOMP_GL_MAX");
        n = e ? atoi(e) : 40;
        if (n < 1) n = 1;
        if (n > GL_MAX) n = GL_MAX;
    }
    return AB("glmax") == 0 && n > 32 ? 32 : n;
}

// Learned windows side by side made one, up to GL_JOIN: each takes an entry of the list above and of every draw's table
// (GMAP_MAX, 48 with the draw's own), and the game's data runs on through many - in six players' logs 16-85% of the
// learns were windows pushed out and missed again, their loads zero meanwhile (#224: the ground of the Depths gone).
// Replayed with this at 640 KB: 4053 learns -> 358 (#201), 790 -> 235 (#122), 232 -> 75 (#224), for ~9 -> ~13 MB
// compared a frame; at 1 MB and 40 windows (#243) ~20 MB. Only windows no shader stores into: the CPU's bytes alone, so the
// joined slot is filled from guest memory.
// LARECOMP_GL_JOIN=<KB> (0: off), LARECOMP_AB=<frames>:gljoin
static GaRes *gl_join(GaRes *in) {
    static long cap = -1;
    if (cap < 0) { const char *e = getenv("LARECOMP_GL_JOIN"); cap = e ? atol(e) : 1024; }
    if (cap <= 0 || !in->learned || in->stored || AB("gljoin") == 0) return in;
    long most = AB("glmax") == 0 && cap > 640 ? 640 : cap;
    uint64_t lo = in->lo, hi = in->hi;
    for (bool grew = true; grew;) {
        grew = false;
        for (int i = 0; i < gl_n && !grew; i++) {
            const GcRange *g = &gl_learned[i];
            if (g->hi != lo && g->lo != hi) continue;
            uint64_t ulo = g->lo < lo ? g->lo : lo, uhi = g->hi > hi ? g->hi : hi;
            if (uhi - ulo > (uint64_t)most << 10) continue;
            for (int k = 0; k < ga_nres; k++) {  // (still the slot the list means)
                const GaRes *e = &ga_res[k];
                if (e->live && e->learned && !e->stored && e->lo == g->lo && e->hi == g->hi) { lo = ulo, hi = uhi, grew = true; break; }
            }
        }
    }
    if (lo == in->lo && hi == in->hi) return in;
    GaRes *n = gres_get_(lo, hi, true, true);
    if (!n) return in;  // (no room: as they were)
    n->learned = true;
    int m = 0;
    for (int i = 0; i < gl_n; i++)  // (their places in the list free: the joined one goes in as the newest)
        if (gl_learned[i].lo < n->lo || gl_learned[i].hi > n->hi) gl_learned[m++] = gl_learned[i];
    gl_n = m;
    return n;
}

static void gres_learn(uint32_t off) {
    for (int i = 0; i < gl_n; i++)
        if (gl_learned[i].lo <= off && off < gl_learned[i].hi) {
            GcRange g = gl_learned[i];
            memmove(gl_learned + i, gl_learned + i + 1, sizeof g * (size_t)(gl_n - 1 - i));
            gl_learned[gl_n - 1] = g;
            return;
        }
    GaRes *in = NULL;
    for (int i = 0; i < ga_nres && !in; i++)
        if (ga_res[i].live && ga_res[i].lo <= off && off < ga_res[i].hi) in = &ga_res[i];
    if (in) in->spare = false;
    if (!in) {  // (data the CPU writes, reached by pointer - the lights' parameters, objects' data: resident too, a
                // window around it between the ranges already resident - 64 KB before, 256 KB after: the objects'
                // data grows upward as the game allocates (walking around: a miss, and wrong shadows, for every
                // 16 KB until learned); gres_sync keeps it current)
        uint64_t base = off & ~0xFFFFull;
        uint64_t lo = base > 0x10000 ? base - 0x10000 : 0, hi = base + 0x40000;
        if (hi > HEAP_MAX) hi = HEAP_MAX;
        for (int i = 0; i < ga_nres; i++) {
            GaRes *e = &ga_res[i];
            if (!e->live) continue;
            if (e->hi <= off && e->hi > lo) lo = e->hi;
            if (e->lo > off && e->lo < hi) hi = e->lo;
        }
        if (hi <= lo || !(in = gres_get(lo, hi, true))) return;
        in->learned = true;
    }
    in = gl_join(in);
    while (gl_n >= gl_max()) {  // (the oldest out - its window a spare, if only learning made it: ga_res_alloc)
        for (int i = 0; i < ga_nres; i++) {
            GaRes *e = &ga_res[i];
            if (e->live && e->learned && !e->stored && e->lo == gl_learned[0].lo && e->hi == gl_learned[0].hi) e->spare = true;
        }
        memmove(gl_learned, gl_learned + 1, sizeof gl_learned[0] * --gl_n);
    }
    gl_learned[gl_n++] = (GcRange){in->lo, in->hi};
    LOG("[vk] global memory: shaders reach heap %x outside their tables - %llx+%llx goes in every table\n", off,
        (unsigned long long)in->lo, (unsigned long long)(in->hi - in->lo));
}

// Load-only arena copies are immutable until their submission retires. Compare against that exact copy;
// no assumption that guest memory remains unchanged between draws.
static uint64_t ga_load_copy(uint64_t at, uint64_t size) {
    static struct { uint64_t at, size, off, seq, gen; bool valid; } cache[64];
    static int reuse = -1;
    if (reuse < 0) { const char *e = getenv("LARECOMP_GCOPY_REUSE"); reuse = !e || atoi(e) != 0; }
    uint64_t seq = vk_pending_seq();
    unsigned slot = (unsigned)((at >> 8) ^ (size >> 8)) & 63;
    const uint8_t *src = (const uint8_t *)(uintptr_t)(HEAP_BASE + at);
    if (reuse && cache[slot].valid && cache[slot].seq == seq && cache[slot].gen == gcopy_gen &&
        cache[slot].at == at && cache[slot].size == size && !memcmp(ga_ptr + cache[slot].off, src, size))
        return cache[slot].off;
    uint64_t off = ga_ring(size);
    if (off == ~0ull) return off;
    memcpy(ga_ptr + off, src, size);
    ga_wrote(off, size);
    cache[slot].at = at; cache[slot].size = size; cache[slot].off = off;
    cache[slot].seq = seq; cache[slot].gen = gcopy_gen; cache[slot].valid = true;
    return off;
}

// The plan and its emission look up the same starts for thousands of draws. Both the containing
// slot and the end of a gap stay valid until a resident slot is created, merged or released.
typedef struct { uint64_t at, end, gen; GaRes *slot; } GaLookup;
static const GaLookup *gres_lookup(uint64_t at) {
    static GaLookup cache[256];
    GaLookup *hit = &cache[((at >> 8) ^ (at >> 18) ^ (at >> 28)) & 255];
    if (resident_lookup_cache_on() && hit->end && hit->gen == gres_gen && hit->at == at) return hit;
    *hit = (GaLookup){at, UINT64_MAX, gres_gen, NULL};
    for (int k = 0; k < ga_nres; k++) {
        GaRes *e = &ga_res[k];
        if (!e->live) continue;
        if (e->lo <= at && at < e->hi) {
            hit->slot = e;
            hit->end = e->hi;
            break;
        }
        if (e->lo > at && e->lo < hit->end) hit->end = e->lo;
    }
    return hit;
}

// The table entries a load range takes (gres_prepare: its resident parts and the gaps between them, one each)
static int gres_need(uint64_t lo, uint64_t hi) {
    int n = 0;
    for (uint64_t at = lo; at < hi; n++) {
        uint64_t end = gres_lookup(at)->end;
        at = end < hi ? end : hi;
    }
    return n;
}

static bool gres_prepare(const GcRange *r, int m, bool store) {
    if (!gres_init()) return false;
    {   // LARECOMP_GMISS: the arena's state every ~5 s
        static uint64_t last;
        if (getenv("LARECOMP_GMISS") && renderer_present_count() - last >= 300) {
            last = renderer_present_count();
            int live = 0;
            for (int i = 0; i < ga_nres; i++) live += ga_res[i].live;
            LOG("[gres] frame %llu: %d resident ranges (%d entries), %.1f of %llu MB, %d learned, %.1f KB synced; plain copies "
                "instead: %llu no entry/space, %llu table full, %llu ring, %llu too big; %llu learned ranges left out\n",
                (unsigned long long)last, live, ga_nres, ga_res_top / 1048576.0, (unsigned long long)(GA_RES >> 20), gl_n,
                stat_gres_sync / 1024.0, (unsigned long long)stat_gres_fail[0], (unsigned long long)stat_gres_fail[1],
                (unsigned long long)stat_gres_fail[2], (unsigned long long)stat_gres_fail[3], (unsigned long long)stat_gres_fail[4]);
            stat_gres_sync = 0;
            memset(stat_gres_fail, 0, sizeof stat_gres_fail);
        }
    }
    if (maxwell_gmem_miss_log) {  // the accesses outside the tables lately: learned (and logged with LARECOMP_GMISS)
        // Each 4 frames (30 before): the log holds the first 64 misses, nearly always of one place, so a look finds one
        // window (1 the median, 3 the most, of 312 looks in #243's log) - an area with ten of them missing took ten
        // looks, ~18 s at 17 fps, its ground gone meanwhile. LARECOMP_GMISS_EVERY=<frames>, LARECOMP_AB=<n>:gmiss (side 0: 30)
        static uint64_t calls, last_frame;
        static int every = 0;
        if (!every) { const char *e = getenv("LARECOMP_GMISS_EVERY"); every = e && atoi(e) > 0 ? atoi(e) : 4; }
        if (++calls % 256 == 0 && renderer_present_count() - last_frame >= (uint64_t)(AB("gmiss") == 0 ? 30 : every)) {
            last_frame = renderer_present_count();
            static int logit = -1;
            if (logit < 0) logit = getenv("LARECOMP_GMISS") != NULL;
            uint32_t *w = (uint32_t *)(ga_ptr + (uint64_t)GMISS_WORD * 4);
            ga_invalidate(w, 4096);
            uint32_t cnt = __atomic_load_n(&w[0], __ATOMIC_RELAXED);
            if (cnt) {
                char b[1024];
                int o = 0, ns = 0;
                uint32_t seen[64];
                for (uint32_t i = 0; i < cnt && i < 64; i++) {
                    uint32_t a = w[1 + i] & ~255u;
                    bool dup = false;
                    for (int k = 0; k < ns; k++) dup |= seen[k] == a;
                    if (dup) continue;
                    seen[ns++] = a;
                    if (o < 980) o += snprintf(b + o, sizeof b - o, " %x", w[1 + i]);
                    gres_learn(w[1 + i]);
                }
                if (logit) LOG("[gmiss] frame %llu: %u accesses outside the tables, at:%s\n", (unsigned long long)last_frame, cnt, b);
                w[0] = 0;
                ga_wrote((uint64_t)GMISS_WORD * 4, 4);
            }
        }
    }
    // Learned ranges take only the slots the draw's own ranges leave: a table they filled failed the whole draw over
    // to the plain copies - every range copied by the CPU, megabytes a draw. After loads (a teleport, out of a shrine)
    // the learned ranges fill up: 15 GB of copies every 2 s and 6 fps on a Mali-G925 until the game restarted (#89),
    // the same on a Mali-G720 before its crashes (#131). A learned range left out reads zero there, as before learning.
    int need[6 * 16 + GL_MAX], after[6 * 16 + GL_MAX + 1];  // (entries each range takes; the bound ones' from i on)
    after[m] = 0;
    for (int i = m - 1; i >= 0; i--) {
        need[i] = r[i].store ? 1 : gres_need(r[i].lo, r[i].hi);
        after[i] = after[i + 1] + (r[i].learned ? 0 : need[i]);
    }
    uint32_t tab[(GMAP_MAX + 1) * 4];
    memset(tab, 0, sizeof tab);
    int n = 0;
#define GRES_ADD(at, len, off)                                                                                        \
    do {                                                                                                               \
        if (n == GMAP_MAX) { stat_gres_fail[1]++; return false; }                                                      \
        tab[n * 4 + 0] = (uint32_t)(at);                                                                               \
        tab[n * 4 + 1] = (uint32_t)(len);                                                                              \
        tab[n * 4 + 2] = (uint32_t)((off) >> 2);                                                                       \
        n++;                                                                                                           \
    } while (0)
    for (int i = 0; i < m; i++) {
        uint64_t lo = r[i].lo, hi = r[i].hi;
        if (r[i].learned && n + need[i] + after[i + 1] > GMAP_MAX && AB("glskip") != 0) { stat_gres_fail[4]++; continue; }
        if (r[i].store) {  // a storing shader's bound ranges: resident from now on
            GaRes *e = gres_get(lo, hi, true);
            if (!e) { stat_gres_fail[0]++; return false; }
            e->stored = true;
            gres_sync(e);
            GRES_ADD(lo, hi - lo, e->off + (lo - e->lo));
            stat_gres_res++;
            // and back into guest memory once done, as on Turnip (where the GPU writes the heap itself): the game
            // also reads what its compute shaders wrote as uniform buffers, vertices and textures, which come from
            // guest memory (gcopy_retire, at the game's waits)
            pthread_mutex_lock(&gc_lock);
            const uint8_t *bs = ga_ptr + e->off + (lo - e->lo);
            append_resident_writeback((GcBack){.src = bs, .addr = HEAP_BASE + lo, .len = hi - lo, .seq = vk_pending_seq(),
                .shadow = e->shadow + (lo - e->lo), .bseq = e->bseq + (lo - e->lo) / 256, .wseq = e->wseq + (lo - e->lo) / 4});
            pthread_mutex_unlock(&gc_lock);
            continue;
        }
        for (uint64_t at = lo; at < hi;) {  // loads: resident parts from their slots, the rest copied
            const GaLookup *lookup = gres_lookup(at);
            GaRes *in = lookup->slot;
            uint64_t next = lookup->end < hi ? lookup->end : hi;
            if (in) {
                uint64_t end = next;
                if (end < hi && n == GMAP_MAX - 1) {  // (one table slot left: copy the whole tail rather than overflow)
                    uint64_t off = ga_load_copy(at, hi - at);
                    if (off == ~0ull) { stat_gres_fail[hi - at > GA_SEG ? 3 : 2]++; return false; }
                    GRES_ADD(at, hi - at, off);
                    break;
                }
                gres_sync(in);
                GRES_ADD(at, end - at, in->off + (at - in->lo));
                stat_gres_res++;
                at = end;
                continue;
            }
            if (next < hi && n == GMAP_MAX - 1) next = hi;
            uint64_t off = ga_load_copy(at, next - at);
            if (off == ~0ull) { stat_gres_fail[next - at > GA_SEG ? 3 : 2]++; return false; }
            GRES_ADD(at, next - at, off);
            at = next;
        }
    }
#undef GRES_ADD
    tab[GMAP_MAX * 4] = (uint32_t)n;
    memcpy(gmap_tab, tab, sizeof tab);
    gc_span = (VkSpan){.buf = ga_buf, .off = 0, .ptr = ga_ptr};
    gc_size = GA_SIZE;
    return true;
}

// The shaders' miss log (binding GMISS_BUFFER_INDEX): the arena's last 4 KB, else (no arena) a scratch buffer
static VkDescriptorBufferInfo gmiss_info(void) {
    if (gres_init()) return (VkDescriptorBufferInfo){ga_buf, (uint64_t)GMISS_WORD * 4, 4096};
    static const uint32_t zero[1024];
    VkSpan sp = vk_transient_copy(zero, sizeof zero, 256);
    return (VkDescriptorBufferInfo){sp.buf, sp.off, sizeof zero};
}

static void gres_reset(void) {
    gres_gen++;
    pthread_mutex_lock(&gc_lock);
    for (int i = 0; i < gc_nback; i++) free(gc_back[i].pre);
    free(gc_back);
    gc_back = NULL;
    gc_back_capacity = 0;
    gc_nback = 0;  // (their shadow / bseq pointers and guest addresses belong to the boot being torn down)
    pthread_mutex_unlock(&gc_lock);
    for (int i = 0; i < ga_nres; i++) { free(ga_res[i].shadow); free(ga_res[i].bseq); free(ga_res[i].wseq); }
    memset(ga_res, 0, sizeof ga_res);
    ga_nres = 0;
    ga_res_top = 0;
    ga_head = GA_RES;
    ga_ndirty = 0;
    gl_n = 0;
    memset(ga_seg_seq, 0, sizeof ga_seg_seq);
}

// The storage buffers of the stages in stage_mask (bit = st.sbuf index) into the ring; store: copied back later.
// The heap placed in GPU memory but larger than one storage buffer reaches (maxStorageBufferRange, 2 GB on Adreno;
// BOTW's heap is ~3 GB): a vertex or fragment shader's global loads past that read zero - BOTW's text, whose glyphs a
// vertex shader reads from a buffer ~2.7 GB into the heap, didn't show. Draws then work like gfast_prepare's window:
// the table (GMap) lists the storage buffers bound to the draw's stages (with gcopy_prepare's margin before each), all
// inside one window of the heap that starts at the first of them (GFast's descriptor: gmem_buf from that offset).
// Accesses outside the table go to the heap from its start, as before.
static void gwin_prepare(unsigned stage_mask) {
    memset(gmap_tab, 0, sizeof gmap_tab);
    gfast_n = 0;
    gc_size = 0;
    gmem_info();
    uint64_t reach = g_vk.props.limits.maxStorageBufferRange & ~3ull;
    gfast_win = (VkDescriptorBufferInfo){gmem_buf, 0, reach < gmem_size ? reach : gmem_size};
    if (!gmem_buf) return;
    GcRange r[6 * 16];
    int n = 0;
    for (int s = 0; s < 6; s++) {
        if (!(stage_mask & (1u << s))) continue;
        for (int i = 0; i < 16; i++) {  // heap offsets, 256-aligned, 4 KB of margin before (gcopy_prepare)
            uint64_t a = st.sbuf[s][i].addr, sz = st.sbuf[s][i].size;
            if (!a || !sz || a < HEAP_BASE || a - HEAP_BASE + sz > gmem_size) continue;
            uint64_t lo = (a - HEAP_BASE) & ~255ull, hi = (a - HEAP_BASE + sz + 255) & ~255ull;
            lo = lo > 4096 ? (lo - 4096) & ~255ull : 0;
            if (hi > gmem_size) hi = gmem_size;
            int k = n++;
            while (k > 0 && r[k - 1].lo > lo) { r[k] = r[k - 1]; k--; }
            r[k].lo = lo; r[k].hi = hi;
        }
    }
    int m = 0;
    for (int i = 0; i < n; i++) {  // merged
        if (m && r[i].lo <= r[m - 1].hi + 4096) { if (r[i].hi > r[m - 1].hi) r[m - 1].hi = r[i].hi; }
        else r[m++] = r[i];
    }
    if (!m) return;
    uint64_t al = g_vk.props.limits.minStorageBufferOffsetAlignment ? g_vk.props.limits.minStorageBufferOffsetAlignment : 256;
    uint64_t base = r[0].lo / al * al;
    if (reach > gmem_size - base) reach = gmem_size - base;
    int k = 0;
    for (int i = 0; i < m && k < GMAP_MAX; i++) {
        if (r[i].hi - base > reach) break;  // (out of the window's reach: the heap from its start, as before)
        gmap_tab[k * 4 + 0] = (uint32_t)r[i].lo;
        gmap_tab[k * 4 + 1] = (uint32_t)(r[i].hi - r[i].lo);
        gmap_tab[k * 4 + 2] = (uint32_t)((r[i].lo - base) >> 2);
        k++;
    }
    gmap_tab[GMAP_MAX * 4] = (uint32_t)k;
    gfast_win = (VkDescriptorBufferInfo){gmem_buf, base, reach};
}

// The bound storage buffers of the stages in stage_mask as heap ranges (with gcopy_prepare's margin), sorted and merged
static int gcopy_ranges(unsigned stage_mask, bool store, GcRange *r);

// A storing draw's ranges made resident before its render pass opens (copy mode, the arena). gres_get merges a new
// range with the resident ones it overlaps by copying slot to slot, which it can't do inside a render pass - so such a
// draw took the plain copies every time: what it stored reached the arena's slot only through guest memory, a frame
// late, and the readers alternated between this frame's data and the last one's. In TOTK ~95 draws a frame fell back
// (LARECOMP_GMISS: "no entry/space"), and the sun's light and shadows came and went every other frame - the Mali
// "flashing" (#17 #20 #27 #34 #38 #45; on Adreno with LARECOMP_VK_NO_PLACED=1). Now the pass is ended once for the
// merge; from then on the range is resident and needs nothing. LARECOMP_GRES_PREMERGE=0: off.
static void gres_premerge(unsigned stage_mask) {
    static int on = -1;
    if (on < 0) on = !getenv("LARECOMP_GRES_PREMERGE") || atoi(getenv("LARECOMP_GRES_PREMERGE"));
    if (!on || !gres_init()) return;
    GcRange r[6 * 16];
    int m = gcopy_ranges(stage_mask, true, r);
    for (int i = 0; i < m; i++) {
        if (gres_get(r[i].lo, r[i].hi, false)) continue;  // (covered already)
        bool overlaps = false;
        for (int k = 0; k < ga_nres && !overlaps; k++)
            overlaps = ga_res[k].live && ga_res[k].lo < r[i].hi && r[i].lo < ga_res[k].hi;
        if (!overlaps) continue;  // (a new slot needs no copies: gres_get makes it inside the pass too)
        if (in_pass) vk_end_pass();
        gres_get(r[i].lo, r[i].hi, true);
    }
}

static int gcopy_ranges(unsigned stage_mask, bool store, GcRange *r) {
    int n = 0;
    // a margin before each bound range (LARECOMP_GMARGIN bytes, 4 KB): the lighting's shaders read a header 0x100-0x200
    // bytes before the light list's bound address (the light count: ~950k reads a frame outside the tables - zero
    // lights, a dark scene - LARECOMP_GMISS); on Turnip the heap itself is there
    static long margin = -1;
    if (margin < 0) { const char *e = getenv("LARECOMP_GMARGIN"); margin = e ? atol(e) : 4096; }
    for (int s = 0; s < 6; s++) {
        if (!(stage_mask & (1u << s))) continue;
        for (int i = 0; i < 16; i++) {  // heap offsets, 256-aligned
            uint64_t a = st.sbuf[s][i].addr, sz = st.sbuf[s][i].size;
            if (!a || !sz || a < HEAP_BASE || a - HEAP_BASE + sz > HEAP_MAX) continue;
            uint64_t lo = (a - HEAP_BASE) & ~255ull, hi = (a - HEAP_BASE + sz + 255) & ~255ull;
            lo = lo > (uint64_t)margin ? (lo - (uint64_t)margin) & ~255ull : 0;
            int k = n++;
            while (k > 0 && r[k - 1].lo > lo) { r[k] = r[k - 1]; k--; }
            r[k] = (GcRange){lo, hi, store};
        }
    }
    int m = 0;
    for (int i = 0; i < n; i++) {  // merged (nearby bound ranges too: a table entry costs more than a small gap)
        if (m && r[i].lo <= r[m - 1].hi + 4096) { if (r[i].hi > r[m - 1].hi) r[m - 1].hi = r[i].hi; }
        else r[m++] = r[i];
    }
    if (m > GMAP_MAX) m = GMAP_MAX;
    return m;
}

// The last loading draw's table, and what it was made from: a draw that binds the same storage buffers in the same
// submission and frame, with the arena and the learned ranges as they were, reuses it - its loads were copied into
// the ring for this submission already. A lit pass draws many objects in a row over the same light list: gcopy_prepare
// ran whole for each, ~240 ms of the render thread every 2 s on the Great Sky Island in the Mali simulation
// (2026-11-21). Not for a storing draw (its write-backs are queued per draw). LARECOMP_GCOPY_MEMO=0: always made.
static struct {
    bool ok;
    unsigned mask;
    int gl_n;
    uint64_t seq, frame, gen, size;
    uint64_t sb[6][16][2];
    uint32_t tab[(GMAP_MAX + 1) * 4];
    VkSpan span;
} gc_memo;
static bool gc_memo_key(unsigned stage_mask, bool fill) {  // (fill: store this draw's key; else: does it match?)
    uint64_t seq = vk_pending_seq(), frame = renderer_present_count();
    if (!fill && (!gc_memo.ok || gc_memo.mask != stage_mask || gc_memo.seq != seq || gc_memo.frame != frame ||
                  gc_memo.gen != gres_gen || gc_memo.gl_n != gl_n)) return false;
    for (int st_ = 0; st_ < 6; st_++) {
        if (!(stage_mask & (1u << st_))) continue;
        for (int i = 0; i < 16; i++) {
            uint64_t ad = st.sbuf[st_][i].addr, sz = st.sbuf[st_][i].size;
            if (fill) gc_memo.sb[st_][i][0] = ad, gc_memo.sb[st_][i][1] = sz;
            else if (gc_memo.sb[st_][i][0] != ad || gc_memo.sb[st_][i][1] != sz) return false;
        }
    }
    if (fill) gc_memo.mask = stage_mask, gc_memo.seq = seq, gc_memo.frame = frame, gc_memo.gen = gres_gen, gc_memo.gl_n = gl_n;
    return true;
}
static void gcopy_prepare_(unsigned stage_mask, bool store);
static void gcopy_prepare(unsigned stage_mask, bool store) {
    static int on = -1;
    if (on < 0) on = !getenv("LARECOMP_GCOPY_MEMO") || atoi(getenv("LARECOMP_GCOPY_MEMO")) != 0;
    if (on && !store && gc_memo_key(stage_mask, false)) {
        memcpy(gmap_tab, gc_memo.tab, sizeof gmap_tab);
        gc_span = gc_memo.span, gc_size = gc_memo.size, gfast_n = 0;
        stat_gc_memo_hits++;
        return;
    }
    gcopy_prepare_(stage_mask, store);
    gc_memo.ok = false;
    if (on && !store) {  // (made after it: the arena's generation as it stands now)
        gc_memo_key(stage_mask, true);
        memcpy(gc_memo.tab, gmap_tab, sizeof gmap_tab);
        gc_memo.span = gc_span, gc_memo.size = gc_size;
        gc_memo.ok = true;
    }
}

static void gcopy_prepare_(unsigned stage_mask, bool store) {
    memset(gmap_tab, 0, sizeof gmap_tab);
    gfast_n = 0;
    gfast_win = (VkDescriptorBufferInfo){0};  // (from BOTWRecomp 7845d58)
    gc_size = 0;
    GcRange r[6 * 16];
    int m = gcopy_ranges(stage_mask, store, r);
    // The learned ranges (reached through pointers - gres_learn): newest first while table slots remain, never
    // expanding a storing range's write-back or collapsing unrelated heap regions into one multi-megabyte span.
    for (int i = gl_n - 1; i >= 0 && m < GMAP_MAX - 2; i--) {
        uint64_t lo = gl_learned[i].lo, hi = gl_learned[i].hi;
        bool covered = false;
        for (int k = 0; k < m && !covered; k++) {
            if (r[k].lo <= lo && hi <= r[k].hi) { covered = true; break; }
            if (!r[k].store && lo <= r[k].hi + 4096 && hi + 4096 >= r[k].lo) {
                if (lo < r[k].lo) r[k].lo = lo;
                if (hi > r[k].hi) r[k].hi = hi;
                covered = true;
            }
        }
        if (covered) continue;
        int k = m++;
        while (k > 0 && r[k - 1].lo > lo) { r[k] = r[k - 1]; k--; }
        r[k] = (GcRange){lo, hi, false, true};
    }
    uint64_t total = 0;
    for (int i = 0; i < m; i++) total += (r[i].hi - r[i].lo + 255) & ~255ull;
    {   // LARECOMP_LOG_GCOPY=n: every copy of one frame in n (which stages, storing or not, the ranges) - diagnostics
        static long logn = -1;
        if (logn < 0) { const char *e = getenv("LARECOMP_LOG_GCOPY"); logn = e ? atol(e) : 0; }
        if (logn > 0 && renderer_present_count() % (uint64_t)logn == 0) {
            char b[512];
            int o = 0;
            for (int i = 0; i < m && o < 440; i++)
                o += snprintf(b + o, sizeof b - o, " %llx+%llx", (unsigned long long)r[i].lo, (unsigned long long)(r[i].hi - r[i].lo));
            LOG("[gcopy] frame %llu stages %x %s %d ranges %.1f KB:%s%s\n", (unsigned long long)renderer_present_count(),
                stage_mask, store ? "STORE" : "load", m, total / 1024.0, b, total > (64ull << 20) ? " (TOO MUCH: skipped)" : "");
        }
    }
    if (m && gres_prepare(r, m, store)) return;  // (the arena: what shaders store stays on the GPU)
    memset(gmap_tab, 0, sizeof gmap_tab);
    gc_size = 0;
    if (!m || total > (64ull << 20)) return;  // (too much: those loads read zero, as without this)
    gc_span = vk_transient(total, 256);
    gc_size = total;
    uint64_t off = 0, seq = vk_pending_seq();
    for (int i = 0; i < m; i++) {
        uint64_t len = r[i].hi - r[i].lo;
        memcpy((uint8_t *)gc_span.ptr + off, (const void *)(uintptr_t)(HEAP_BASE + r[i].lo), len);
        gmap_tab[i * 4 + 0] = (uint32_t)r[i].lo;
        gmap_tab[i * 4 + 1] = (uint32_t)len;
        gmap_tab[i * 4 + 2] = (uint32_t)(off >> 2);
        // (with the arena on, a range that didn't get a slot never goes back: the store is lost, counted here.
        // LARECOMP_GCOPY_FALLBACK=1 (test): written back - the copy can be older than a slot over the same range)
        static int fb = -1;
        if (fb < 0) fb = getenv("LARECOMP_GCOPY_FALLBACK") && atoi(getenv("LARECOMP_GCOPY_FALLBACK"));
        if (r[i].store && gres_init() && !(++stat_gcopy_fb & (stat_gcopy_fb - 1)))  // (1, 2, 4, 8... so far)
            LOG("[gcopy] a store on the plain copies with the arena on, %s: heap+%llx, %llu bytes (%llu so far)\n",
                fb ? "written back" : "lost", (unsigned long long)r[i].lo, (unsigned long long)len, (unsigned long long)stat_gcopy_fb);
        if (r[i].store && (fb || !gres_init())) {
            // (the range as it is now, kept: gcopy_retire writes back only what the GPU changed from it - #401)
            static int whole = -1;
            if (whole < 0) whole = getenv("LARECOMP_GCOPY_WHOLE") && atoi(getenv("LARECOMP_GCOPY_WHOLE"));
            uint8_t *pre = whole ? NULL : malloc(len);
            if (pre) memcpy(pre, (const uint8_t *)gc_span.ptr + off, len);
            if (!whole && !pre) FATAL("cannot preserve original GPU writeback bytes\n");
            pthread_mutex_lock(&gc_lock);
            append_writeback((GcBack){.src = (const uint8_t *)gc_span.ptr + off, .addr = HEAP_BASE + r[i].lo,
                                      .len = len, .seq = seq, .pre = pre});
            pthread_mutex_unlock(&gc_lock);
        }
        off += (len + 255) & ~255ull;
    }
    gmap_tab[GMAP_MAX * 4] = (uint32_t)m;
}
#endif

// ---- vertex / index cache
// Reading vertex / index data in place from the imported heap crosses PCIe for every vertex fetched on a discrete GPU
// (outdoors at 3x internal resolution on an RTX 3080 Ti: ~0.7-1.9 ms of GPU a frame; more on PCIe 3.0), and copying it
// per draw instead moves about as much onto the CPU. So each range bound for drawing gets a device-local copy, refreshed
// only where the CPU wrote since (the OS's page write tracking, plat_written_pages, asked at submission: vc_flush): one
// sequential GPU copy of the written pages in the submission's upload buffer (which completes before its draws) instead
// of fetches across the bus. Overlapping ranges are separate entries; the per-page generation keeps them all current.
// Pages the GPU writes itself (a compute dispatch's copy-back, gfast_finish) are never cached: draws over them read the
// heap in place as before, and so does everything when the OS gives no write tracking. LARECOMP_VK_VCACHE=0: off.
#define VC_PAGE 4096ull
#define VC_TAB 8192                   // entries (open addressing)
#define VC_MAX_RANGE (64ull << 20)    // larger bound ranges: read in place
// Device-local bytes kept; the least recently used go first. 768 MB, or a twelfth of the RAM on low-RAM devices (~280 MB on a
// 4 GB phone: a Galaxy Tab A9+, 3.4 GB, ran out of memory loading the world with 928 MB of GPU memory, 2026-11-08).
// LARECOMP_VC_BUDGET_MB=<n>: that many.
static uint64_t vc_budget(void) {
    static uint64_t b;
    if (!b) {
        const char *e = getenv("LARECOMP_VC_BUDGET_MB");
        long total_kb = 0;
        FILE *f = fopen("/proc/meminfo", "r");
        if (f) {
            if (fscanf(f, "MemTotal: %ld kB", &total_kb) != 1) total_kb = 0;
            fclose(f);
        }
        b = g_vk.host_import ? (512ull << 20) : (768ull << 20);
        if (vk_low_ram() && total_kb > 0 && (uint64_t)total_kb * 1024 / 12 < b) b = (uint64_t)total_kb * 1024 / 12;
        if (e && atol(e) > 0) b = (uint64_t)atol(e) << 20;
        LOG("[vk] buffer cache: up to %llu MB on the GPU\n", (unsigned long long)(b >> 20));
    }
    return b;
}
#define VC_BUDGET vc_budget()
// (frame: the presented frame it was last drawn from. An entry drawn from in this frame or the last isn't evicted: with
// more ranges in use than the budget holds, the least recently used went every frame and came back copied whole - on a
// Dimensity 9500 in 0.3.1's copy mode, 5-8 GB a 2 s window, 2-3 fps. Those draws are copied per draw instead.)
typedef struct { uint64_t lo, hi, used_seq, frame; uint32_t gen, epoch; VkBuffer buf; VmaAllocation mem; bool gpu; } VcEnt;
#define VC_KEEP_FRAMES 2
static VcEnt vc_tab[VC_TAB];
static uint32_t vc_pend[VC_TAB];  // entries the pending submission draws from (vc_flush brings them up to date)
static int vc_npend;
static uint32_t *vc_page_gen;  // per heap page: the generation of its last CPU write seen (vc_gen when observed)
static uint8_t *vc_page_gpu;   // per heap page: written by the GPU
static uint32_t vc_gen = 1, vc_epoch = 1;  // (epoch: bumped when pages turn GPU-written: entries check again)
static uint64_t vc_bytes;
#define VC_DEAD 1024
static struct { VkBuffer b; VmaAllocation m; uint64_t seq; } vc_dead[VC_DEAD];
static int vc_ndead;
static int vc_on = -1;
// (profiler: draws served / read in place, bytes refreshed, write tracking queries, written pages seen, query time)
uint64_t prof_vc_hits, prof_vc_bypass, prof_vc_copied, prof_vc_queries, prof_vc_scan_pages, prof_vc_scan_ns;
uint64_t prof_gres_vtx;  // (vertices bound in the arena: gres_vertex, Android's copy mode)
// (bytes the cache turned away, by why: 0 over 64 MB, 1 outside the heap / region, 2 pending list full, 3 no table slot,
// 4 over budget with everything drawn in the last 2 frames, 5 buffer creation, 6 pages the GPU writes)
uint64_t prof_vc_why[7];

static void vc_free_dead(bool all) {
    uint64_t done = vk_completed_seq();
    int k = 0;
    for (int i = 0; i < vc_ndead; i++) {
        if (!all && vc_dead[i].seq > done) { vc_dead[k++] = vc_dead[i]; continue; }
        vmaDestroyBuffer(g_vk.vma, vc_dead[i].b, vc_dead[i].m);
    }
    vc_ndead = k;
}

static bool vc_drop(VcEnt *e) {  // (freed once the submissions that may read it are done)
    if (vc_ndead == VC_DEAD) { vk_wait_seq(vk_pending_seq() - 1); vc_free_dead(false); }
    if (vc_ndead == VC_DEAD) return false;  // (all read by the pending submission: keep it)
    vc_dead[vc_ndead].b = e->buf; vc_dead[vc_ndead].m = e->mem; vc_dead[vc_ndead++].seq = e->used_seq;
    vc_bytes -= e->hi - e->lo;
    memset(e, 0, sizeof *e);
    return true;
}

// The page tables (vc_page_gen / vc_page_gpu) exist whenever the OS gives write tracking: the vertex cache and the
// texture upload checks (vk_pages_changed) share them. Each write tracking query resets the OS bits, so every query
// stamps the pages it saw written with a new generation, and each user compares against the generation it last saw.
static int pt_state = -1;  // 1: tracking, 0: none
static bool pt_init(void) {
    if (pt_state >= 0) return pt_state;
    uint64_t pg = VC_PAGE, one;
    // (is there write tracking? the heap in blocks tracks only the region below the heap: asked there)
    uint64_t probe = hch_size && VC_TRACK_LO < HEAP_BASE ? VC_TRACK_LO : HEAP_BASE;
    int n = plat_written_pages(probe, VC_PAGE, &one, 1, &pg);
    pt_state = n >= 0 && pg == VC_PAGE;
    if (!pt_state) { LOG("[vk] no page write tracking (%d, page %llu)\n", n, (unsigned long long)pg); return false; }
    vc_page_gen = calloc(VC_SPAN / VC_PAGE, sizeof *vc_page_gen);
    vc_page_gpu = calloc(VC_SPAN / VC_PAGE, 1);
    vc_page_gen[(probe - VC_BASE) / VC_PAGE] = ++vc_gen;  // (the probe took that page's tracking)
    return true;
}

// Texture upload checks (textures.c): may guest memory [addr, addr + size) have changed since generation `since`?
// 0: no CPU write since, 1: written, -1: unknown (no tracking, outside the heap, or pages the GPU writes).
// *now: the generation to pass next time.
int vk_pages_changed(uint64_t addr, uint64_t size, uint32_t since, uint32_t *now) {
    if (!size || addr < HEAP_BASE || addr - HEAP_BASE + size > HEAP_MAX || !pt_init()) return -1;
    uint64_t lo = (addr - VC_BASE) & ~(VC_PAGE - 1), hi = (addr - VC_BASE + size + VC_PAGE - 1) & ~(VC_PAGE - 1);
    static uint64_t pages[4096];
    uint64_t pg = VC_PAGE;
    int n = plat_written_pages(VC_BASE + lo, hi - lo, pages, 4096, &pg);
    if (n < 0) return -1;
    uint32_t g = ++vc_gen;
    if (n >= 4096) for (uint64_t p = lo / VC_PAGE; p < hi / VC_PAGE; p++) vc_page_gen[p] = g;
    else for (int k = 0; k < n; k++) vc_page_gen[(pages[k] - VC_BASE) / VC_PAGE] = g;
    *now = g;
    int changed = 0;
    for (uint64_t p = lo / VC_PAGE; p < hi / VC_PAGE; p++) {
        if (vc_page_gpu[p]) return -1;
        if (vc_page_gen[p] > since) changed = 1;
    }
    return changed;
}

// Heap pages [lo, hi) (offsets) written by the GPU: never cached from now on.
static void vc_mark_gpu(uint64_t lo, uint64_t hi) {
    if (!pt_init()) {
        model_device_write(HEAP_BASE + lo, hi - lo);
        return;
    }
    static int logn = -1;  // (LARECOMP_LOG_VC_GPU=1: the first ranges newly taken as GPU-written, heap offsets)
    if (logn < 0) logn = getenv("LARECOMP_LOG_VC_GPU") ? 40 : 0;
    lo += VC_HEAP_OFF, hi += VC_HEAP_OFF;  // (heap offsets -> the page tables')
    uint64_t fresh = 0;
    for (uint64_t p = lo / VC_PAGE; p < (hi + VC_PAGE - 1) / VC_PAGE && p < VC_SPAN / VC_PAGE; p++) fresh += !vc_page_gpu[p], vc_page_gpu[p] = 1;
    if (fresh && logn > 0) {
        logn--;
        LOG("[vcache] heap +%llx..+%llx taken as GPU-written (%llu new pages) at frame %llu\n", (unsigned long long)(lo - VC_HEAP_OFF),
            (unsigned long long)(hi - VC_HEAP_OFF), (unsigned long long)fresh, (unsigned long long)renderer_present_count());
    }
    vc_epoch++;
}

// A storing shader (stage 0 / 1 / 5) may write any of its bound storage buffers.
// The last store's submission (sync lag), and LARECOMP_LOG_STORES=<frame>: that frame's storing draws and dispatches -
// the stage, its shader's code address, the submission and the storage buffers bound (where its stores may land)
static void note_gmem_store(int stage) {
    for (unsigned i = 0; i < 16; i++) model_device_write(st.sbuf[stage][i].addr, st.sbuf[stage][i].size);
    atomic_store(&g_gmem_store_seq, vk_pending_seq());
    vtx_hazard = true;  // (the next pass's vertex stage may read it: begin_pass's barrier)
    if (!gmem_coherent && gmem_mem)
        for (int i = 0; i < 16; i++)
            if (st.sbuf[stage][i].addr && st.sbuf[stage][i].size)
                gmem_note_write(st.sbuf[stage][i].addr, st.sbuf[stage][i].size);
    static long at = -2;
    if (at == -2) at = getenv("LARECOMP_LOG_STORES") ? atol(getenv("LARECOMP_LOG_STORES")) : -1;
    if (at < 0 || (long)renderer_present_count() != at || !st.program) return;
    char line[700];
    int o = snprintf(line, sizeof line, "[stores] frame %ld seq %llu stage %d code %llx:", at, (unsigned long long)vk_pending_seq(),
                     stage, (unsigned long long)st.program->stages[stage].code_addr);
    for (int i = 0; i < 16 && o < (int)sizeof line - 48; i++)
        if (st.sbuf[stage][i].addr)
            o += snprintf(line + o, sizeof line - o, " sb%d %llx+%llx", i, (unsigned long long)st.sbuf[stage][i].addr,
                          (unsigned long long)st.sbuf[stage][i].size);
    LOG("%s\n", line);
}

static void vc_mark_sbufs(int stage) {
    for (int i = 0; i < 16; i++) {
        uint64_t a = st.sbuf[stage][i].addr, sz = st.sbuf[stage][i].size;
        if (a >= HEAP_BASE && sz >= (64u << 10) && a - HEAP_BASE < HEAP_MAX) {  // (LARECOMP_LOG_VC_GPU: the large ones, whose)
            static int n = -1;
            if (n < 0) n = getenv("LARECOMP_LOG_VC_GPU") ? 30 : 0;
            if (n > 0 && vc_page_gpu && !vc_page_gpu[(a - VC_BASE) / VC_PAGE]) {
                n--;
                LOG("[vcache] stage %d storage buffer %d, heap +%llx + %llu, code %llx: taken as GPU-written\n", stage, i,
                    (unsigned long long)(a - HEAP_BASE), (unsigned long long)sz,
                    (unsigned long long)(st.program ? st.program->stages[stage].code_addr : 0));
            }
        }
        if (a >= HEAP_BASE && sz && a - HEAP_BASE < HEAP_MAX) vc_mark_gpu(a - HEAP_BASE, a - HEAP_BASE + sz);
    }
}

static bool vcache_lookup(uint64_t addr, uint64_t size, VkBuffer *buf, VkDeviceSize *off) {
    if (vc_on < 0) {
        const char *e = getenv("LARECOMP_VK_VCACHE");
        vc_on = !e || atoi(e) != 0;
        if (vc_on && !pt_init()) {
            LOG("[vk] vertex cache off: no page write tracking\n");
            vc_on = 0;
        }
    }
#ifdef __ANDROID__
    bool cpu_fill = !gmem_buf && gcopy_mode;  // (Qualcomm's driver: filled from the CPU - vc_flush)
    // (the heap in blocks or host-imported, no placed maps for the physical memory region: that region's ranges filled
    // from the CPU, by the write tracking turned on for it; the heap's as with any placed heap)
    bool alias_fill = gmem_buf && (hch_size || g_vk.host_import);
#else
    bool cpu_fill = false, alias_fill = false;
#endif
    if (!vc_on || (!gmem_buf && !cpu_fill)) return false;
    if (size > VC_MAX_RANGE) { prof_vc_why[0] += size; return false; }
    // (the heap; with CPU fills also the physical memory region, where TOTK keeps its vertices - VC_BASE)
    bool in_heap = addr >= HEAP_BASE && addr + size <= HEAP_BASE + (gmem_buf ? gmem_size : HEAP_MAX);
    bool in_alias = (cpu_fill || alias_fill) && vc_alias_on() && addr >= ALIAS_BASE && addr + size <= ALIAS_BASE + ALIAS_SIZE && ALIAS_BASE >= VC_BASE;
    if (!in_heap && !in_alias) { prof_vc_why[1] += size; return false; }
    uint64_t lo = (addr - VC_BASE) & ~(VC_PAGE - 1), hi = (addr - VC_BASE + size + VC_PAGE - 1) & ~(VC_PAGE - 1);
    uint64_t pend = vk_pending_seq(), frame = renderer_present_count();
    uint64_t h = (lo * 0x9E3779B97F4A7C15ull) ^ (hi * 0xC2B2AE3D27D4EB4Full);
    uint32_t slot = (uint32_t)(h ^ (h >> 32)) & (VC_TAB - 1), free_slot = ~0u, old_slot = ~0u;
    VcEnt *e = NULL;
    for (int probe = 0; probe < 16; probe++, slot = (slot + 1) & (VC_TAB - 1)) {
        VcEnt *c = &vc_tab[slot];
        if (c->buf && c->lo == lo && c->hi == hi) { e = c; break; }
        if (!c->buf && free_slot == ~0u) free_slot = slot;
        if (c->buf && c->used_seq < pend && c->frame + VC_KEEP_FRAMES <= frame &&
            (old_slot == ~0u || c->used_seq < vc_tab[old_slot].used_seq)) old_slot = slot;
    }
    if (!e) {  // a new range: its own device-local buffer (gen 0: copied whole at the submission)
        if (vc_npend == VC_TAB) { prof_vc_why[2] += size; return false; }
        if (vc_ndead) vc_free_dead(false);
        if (free_slot == ~0u) {
            if (old_slot == ~0u || !vc_drop(&vc_tab[old_slot])) { prof_vc_why[3] += size; return false; }
            free_slot = old_slot;
        }
        while (vc_bytes + (hi - lo) > VC_BUDGET) {  // over budget: the least recently used entry goes
            int lru = -1;
            for (int i = 0; i < VC_TAB; i++)
                if (vc_tab[i].buf && vc_tab[i].used_seq < pend && vc_tab[i].frame + VC_KEEP_FRAMES <= frame &&
                    (lru < 0 || vc_tab[i].used_seq < vc_tab[lru].used_seq)) lru = i;
            if (lru < 0 || !vc_drop(&vc_tab[lru])) { prof_vc_why[4] += size; return false; }
        }
        e = &vc_tab[free_slot];
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = hi - lo,
                                 .usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        if (vmaCreateBuffer(g_vk.vma, &bi, &ai, &e->buf, &e->mem, NULL) != VK_SUCCESS) { memset(e, 0, sizeof *e); prof_vc_why[5] += size; return false; }
        e->lo = lo; e->hi = hi;
        vc_bytes += hi - lo;
    }
    if (e->epoch != vc_epoch) {  // (pages turned GPU-written since: is this range one of them?)
        e->gpu = false;
        for (uint64_t p = lo / VC_PAGE; p < hi / VC_PAGE && !e->gpu; p++) e->gpu = vc_page_gpu[p];
        e->epoch = vc_epoch;
    }
    // Pages a shader stores to: with the heap on the GPU (gmem_buf) read in place there, where the stores land. In copy
    // mode (cpu_fill) there is no such place: the per-draw copy instead read the same guest memory this cache holds -
    // where the stores come back once their submission is done (gc_back), seen by the write tracking - only later. So
    // there: a range a shader stores to that the arena holds is bound in the arena's slot (current in GPU order), any
    // other served from here. Turned away, a stream over a pool with one such page anywhere in it was copied per draw:
    // on the Great Sky Island in the Mali simulation ~0.9-1 GB of vertices every 2 s, ~1.1 MB a draw (2026-11-21).
    // LARECOMP_VC_GPU_COPY=1: copied per draw again.
    if (e->gpu) {
#ifdef __ANDROID__
        static int keep_copy = -1;
        if (keep_copy < 0) keep_copy = getenv("LARECOMP_VC_GPU_COPY") && atoi(getenv("LARECOMP_VC_GPU_COPY"));
        if (cpu_fill && !keep_copy) {
            if (gres_vertex(addr, size, buf, off)) return true;
        } else
#endif
        { prof_vc_bypass++; prof_vc_why[6] += size; return false; }
    }
    if (e->used_seq != pend) {  // first use in this submission: brought up to date by vc_flush before it runs
        e->used_seq = pend;
        vc_pend[vc_npend++] = (uint32_t)(e - vc_tab);
    }
    e->frame = frame;
    prof_vc_hits++;
    *buf = e->buf;
    *off = addr - VC_BASE - lo;
    return true;
}

static int vc_pend_cmp(const void *a, const void *b) {
    uint64_t x = vc_tab[*(const uint32_t *)a].lo, y = vc_tab[*(const uint32_t *)b].lo;
    return x < y ? -1 : x > y;
}

// At submission (vk_submit_extra, before the upload buffer closes): the pages the CPU wrote in the ranges this
// submission draws from - one write tracking query per run of nearby ranges (a query costs about as much as scanning
// ~64 pages: ranges closer than that share one) - and their copies into the cache, ahead of the draws.
void vc_flush(void) {
    if (!vc_npend) return;
    qsort(vc_pend, (size_t)vc_npend, sizeof vc_pend[0], vc_pend_cmp);
    uint32_t g = ++vc_gen;
    static uint64_t pages[4096];
    uint64_t t0 = SDL_GetTicksNS();
    for (int i = 0; i < vc_npend;) {
        uint64_t lo = vc_tab[vc_pend[i]].lo, hi = vc_tab[vc_pend[i]].hi;
        int j = i + 1;
        for (; j < vc_npend && vc_tab[vc_pend[j]].lo <= hi + 64 * VC_PAGE; j++)
            if (vc_tab[vc_pend[j]].hi > hi) hi = vc_tab[vc_pend[j]].hi;
        uint64_t pg = VC_PAGE;
        int n = plat_written_pages(VC_BASE + lo, hi - lo, pages, 4096, &pg);
        prof_vc_queries++;
        if (n < 0 || n >= 4096) for (uint64_t p = lo / VC_PAGE; p < hi / VC_PAGE; p++) vc_page_gen[p] = g;  // (all)
        else for (int k = 0; k < n; k++) vc_page_gen[(pages[k] - VC_BASE) / VC_PAGE] = g;
        if (n > 0) prof_vc_scan_pages += (uint64_t)n;
        i = j;
    }
    prof_vc_scan_ns += SDL_GetTicksNS() - t0;
    VkCommandBuffer cb = vk_upload_cmd();
    for (int i = 0; i < vc_npend; i++) {
        VcEnt *e = &vc_tab[vc_pend[i]];
        VkBufferCopy cp[64];
        int nc = 0;
        for (uint64_t p = e->lo / VC_PAGE; p < e->hi / VC_PAGE; p++) {
            if (e->gen && vc_page_gen[p] <= e->gen) continue;
            uint64_t o = p * VC_PAGE;
            if (nc && cp[nc - 1].srcOffset + cp[nc - 1].size == o) { cp[nc - 1].size += VC_PAGE; continue; }
            if (nc == 64) { nc = 1; cp[0] = (VkBufferCopy){e->lo, 0, e->hi - e->lo}; break; }  // (scattered: the whole range)
            cp[nc++] = (VkBufferCopy){o, o - e->lo, VC_PAGE};
        }
        if (nc && gmem_buf && gmem_coherent && e->lo >= VC_HEAP_OFF) {  // (coherent heap entries only: else CPU upload ring)
            for (int k = 0; k < nc; k++) cp[k].srcOffset -= VC_HEAP_OFF;
            heap_copy(cb, e->buf, (uint32_t)nc, cp, true);
        }
        else if (nc) {  // (copy mode: no heap buffer - the written pages go through the upload ring)
            uint64_t tot = 0, o = 0;
            for (int k = 0; k < nc; k++) tot += cp[k].size;
            VkSpan sp = vk_transient(tot, 256);
            for (int k = 0; k < nc; k++) {
                memcpy((uint8_t *)sp.ptr + o, (const void *)(uintptr_t)(VC_BASE + cp[k].srcOffset), cp[k].size);
                cp[k].srcOffset = sp.off + o;
                o += cp[k].size;
            }
            copy_buffer(cb, sp.buf, e->buf, (uint32_t)nc, cp);
        }
        for (int k = 0; k < nc; k++) prof_vc_copied += cp[k].size;
        e->gen = g;
    }
    vc_npend = 0;
}

// Vertex / index data from the imported guest heap (renderer.m bind_guest reads g_guest_buffer the same way): the
// device-local cache above, else read in place - no per-draw copy, no index scan for the copy size. The game fences its
// CPU writes as on the Switch. Falls back to copies outside the heap or without the import; LARECOMP_VK_COPY_VERTICES=1
// forces copies.
static bool vc_any_gpu(uint64_t addr, uint64_t size) {
    if (!vc_page_gpu || addr < VC_BASE || !size) return false;
    uint64_t lo = (addr - VC_BASE) / VC_PAGE, hi = (addr - VC_BASE + size + VC_PAGE - 1) / VC_PAGE;
    if (hi > VC_SPAN / VC_PAGE) hi = VC_SPAN / VC_PAGE;
    for (uint64_t p = lo; p < hi; p++)
        if (vc_page_gpu[p]) return true;
    return false;
}

static bool guest_direct(uint64_t addr, uint64_t size, VkBuffer *buf, VkDeviceSize *off) {
    static int copy = -1;
    if (copy < 0) copy = getenv("LARECOMP_VK_COPY_VERTICES") != NULL;
#ifdef __ANDROID__
    if (!copy && vk_vamm_buffer(addr, size, buf, off)) return true;
#endif
    if (copy) return false;
#ifdef __ANDROID__
    if (gcopy_mode && !gmem_buf) return vcache_lookup(addr, size, buf, off);  // (heap or physical memory region; else copied)
    if ((hch_size || g_vk.host_import) && addr < HEAP_BASE) return vcache_lookup(addr, size, buf, off);
#endif
    if (addr < HEAP_BASE) return false;
    if (addr + size > HEAP_BASE + gmem_size && kernel_heap_size() != gmem_tried) { gmem_tried = kernel_heap_size(); gmem_info(); }
    if (!gmem_buf || addr + size > HEAP_BASE + gmem_size) return false;
    if (!hch_size && vcache_lookup(addr, size, buf, off)) return true;  // (in blocks: the heap read in place, untracked)
    if ((gmem_coherent || hch_size || vc_any_gpu(addr, size)) && heap_at(addr - HEAP_BASE, size, buf, off)) {
        gmem_note_read(addr, size);
        return true;
    }
    return false;
}

static VkObjectCache compute_cache;  // (compute programs below)

static int compute_reset(void);  // (below compute_program)

// In-place reboot (device.c backend_reset; GPU idle): drop what is keyed by guest addresses - programs by code
// address, their pipelines, compute programs, shared copies - and the heap import: its pages are replaced
// (re-imported on first use). The programs and pipelines are freed (from BOTWRecomp 0780cb6): only their index was,
// and each reboot leaked them all. The build queues are drained first (jobs_drain; from BOTWRecomp e8fac0f): queued jobs
// end with state 2, running ones finish, so no worker reads the guest heap or touches an object afterwards. What is
// still state 0 after that (nothing, short of a bug) stays allocated out of the index, as before: the rule below is
// the safety net, not the mechanism.
void vk_exec_reset(void) {
    jobs_drain();
    pthread_mutex_lock(&build_done_lock);
    nstuck_shaders = 0;  // (by guest address too)
    pthread_mutex_unlock(&build_done_lock);
    g_sync_shaders = -1;  // (LARECOMP_SYNC_SHADERS / "Wait for shaders": read again for the game that starts next)
#ifdef __ANDROID__
    submitted_model = NULL;
    memset(model_device_pages, 0, sizeof model_device_pages);
    prewarm_reset();
#endif
#ifdef __ANDROID__
    vk_vamm_reset();
#endif
    {
        int np = 0, ng = 0, kept = 0;
        for (size_t i = 0; i < prog_cache.capacity; i++) {
            Prog *p = prog_cache.entries[i].object;
            if (p) p->evict = atomic_load(&p->state) != 0;
        }
        for (size_t i = 0; i < pipe_cache.capacity; i++) {
            Pipe *pp = pipe_cache.entries[i].object;
            if (!pp) continue;
            if (atomic_load(&pp->state) == 0 && !pp->evicted) { pp->k.prog->evict = 2; kept++; continue; }  // (building)
            pipe_free(pp);
            ng++;
        }
        for (size_t i = 0; i < prog_cache.capacity; i++) {
            Prog *p = prog_cache.entries[i].object;
            if (!p) continue;
            if (p->evict == 1) { prog_free(p); np++; }
            else kept++;
        }
        last_prog = NULL, last_pipeline = NULL;
        ss_forget();  // (its cached pipeline / layout handles may name freed ones)
        free(prog_cache.entries);
        prog_cache = (VkObjectCache){0};
        free(pipe_cache.entries);
        pipe_cache = (VkObjectCache){0};
        int nc = compute_reset();
        LOG("[vk] reboot: %d programs, %d pipelines and %d compute programs freed (%d still building kept, %llu builds stolen so far)\n", np, ng, nc, kept,
            (unsigned long long)atomic_load(&stat_stolen_jobs));
    }
    gcopy_gen++;
    dchain = dchain_after = false;  // (from BOTWRecomp 7845d58)
    pass_dirty_clear();
    dchain_cb = VK_NULL_HANDLE;
    if (gmem_buf && hch_size) {  // (the heap in blocks: every block; runtime/main.c remaps the window after)
        for (int k = 0; k < hch_n; k++) {
            vkDestroyBuffer(g_vk.dev, hch[k].buf, NULL);
            vkFreeMemory(g_vk.dev, hch[k].mem, NULL);
        }
        hch_n = 0, hch_size = 0;
        gmem_buf = VK_NULL_HANDLE;
        gmem_mem = VK_NULL_HANDLE;
    }
    if (gmem_buf) {
        vkDestroyBuffer(g_vk.dev, gmem_buf, NULL);
        vkFreeMemory(g_vk.dev, gmem_mem, NULL);
        gmem_buf = VK_NULL_HANDLE;
        gmem_mem = VK_NULL_HANDLE;
    }
    gmem_size = gmem_tried = 0;
    gmem_coherent = false;
    gmem_rdirty = false;
    memset(gmem_rblk, 0, sizeof gmem_rblk);
    pthread_mutex_lock(&gmem_inv_lock);
    atomic_store_explicit(&gmem_winv_n, 0, memory_order_release);
    pthread_mutex_unlock(&gmem_inv_lock);
    g_inplace_copy = -1;  // (the next boot reads the setting again: resolve_feedback)
#ifdef __ANDROID__
    gmem_placed = gmem_file = false;
    gmem_bda = 0;
    gwin_mode = false;  // (from BOTWRecomp 7845d58)
    gfast_win = (VkDescriptorBufferInfo){0};
    gcopy_mode = !g_vk.host_import && !getenv("LARECOMP_VK_NO_GCOPY");  // (until the next heap is placed: vk_heap_place)
    gres_reset();  // (the arena's resident ranges: keyed by the old heap's addresses)
#endif
    for (int i = 0; i < VC_TAB; i++)  // (the vertex cache: copies of the old pages)
        if (vc_tab[i].buf) vmaDestroyBuffer(g_vk.vma, vc_tab[i].buf, vc_tab[i].mem);
    memset(vc_tab, 0, sizeof vc_tab);
    vc_npend = 0;
    vc_free_dead(true);
    vc_bytes = 0;
    if (vc_page_gpu) memset(vc_page_gpu, 0, VC_SPAN / VC_PAGE);
    vc_epoch++;
    st_defaults();
}

static void texture_info(int stage, ShaderInfo *si, int i, VkDescriptorImageInfo *out, float sc[2], uint32_t wh[2]) {
    ShaderTexture *st_ = &si->tex[i];
    uint64_t h = shader_texture_handle(stage, st_);
    VkImageView view = VK_NULL_HANDLE;
    VkSampler smp = VK_NULL_HANDLE;
    uint32_t tic = h & 0xFFFFF, tsc = (uint32_t)(h >> 20) & 0xFFF;
    sc[0] = sc[1] = 1;
    wh[0] = wh[1] = 0;
    VkFormat tfmt = VK_FORMAT_UNDEFINED;
    NvnTexture *bound = NULL;  // (the texture, for the sampler below)
    if (h && st.tpool && tic < (uint32_t)st.tpool->count) {
        NvnTexEntry *e = &((NvnTexEntry *)st.tpool->entries)[tic];
        bound = e->tex;
        if (e->tex) {
            // Per-frame memo: ~2400 lookups per overworld frame recomputed the view (format / range math, cache
            // probe). The first lookup of a frame still runs vk_view (upload check); a view that may have been
            // destroyed (eviction, image re-created) bumps vk_view_gen. LARECOMP_VK_NO_TEX_MEMO=1 disables.
            extern uint32_t vk_view_gen;
            extern uint64_t vk_frame_counter(void);
            static int nomemo = -1;
            if (nomemo < 0) nomemo = getenv("LARECOMP_VK_NO_TEX_MEMO") != NULL;
            static struct { NvnTexture *tex; uint64_t vh, frame; uint32_t gen; uint8_t type, has_view; VkImageView view; } memo[1024];
            uint64_t vh = e->has_view ? hash_words(0, &e->view, sizeof e->view) : 0, frame = vk_frame_counter();
            uint32_t ms = (uint32_t)((((uintptr_t)e->tex >> 4) ^ vh ^ (uint64_t)st_->type * 0x9E3779B97F4A7C15ull) & 1023);
            if (!nomemo && memo[ms].tex == e->tex && memo[ms].vh == vh && memo[ms].frame == frame && memo[ms].gen == vk_view_gen &&
                memo[ms].type == st_->type && memo[ms].has_view == e->has_view) {
                view = memo[ms].view;
            } else {
                view = vk_view(naliases || nstale ? alias_read(e->tex) : e->tex, &e->view, e->has_view, false, st_->type);
                memo[ms].tex = e->tex; memo[ms].vh = vh; memo[ms].frame = frame; memo[ms].gen = vk_view_gen;
                memo[ms].type = (uint8_t)st_->type; memo[ms].has_view = e->has_view; memo[ms].view = view;
            }
            renderer_texture_scale(e->tex, &sc[0], &sc[1]);
            if (e->tex == scene_up.t && stage == 1) { view = copy_view(e, scene_up.img, scene_up.view); sc[0] = scene_up.sx; sc[1] = scene_up.sy; }
            wh[0] = e->tex->width; wh[1] = e->tex->height;
            for (int k = 0; k < nfeedback; k++)
                if (e->tex == feedback_tex[k] && is_attachment_entry(e) && (st_->type == TEXTYPE_2D || st_->type == TEXTYPE_2D_ARRAY)) {
                    view = feedback_view[k];
                    TexBackend *sn = feedback_snap[k];
                    if (sn && (st_->type == TEXTYPE_2D_ARRAY || sn->layers > 1 || sn->levels > 1)) {
                        // (the entry's own levels / layers, as vk_view takes them, over the full copy)
                        const NvnTextureView *v = e->has_view ? &e->view : NULL;
                        uint32_t lv0 = v && (v->setmask & 1) ? v->base_level : 0, ly0 = v && (v->setmask & 2) ? v->min_layer : 0;
                        if (lv0 >= sn->levels) lv0 = sn->levels - 1;
                        if (ly0 >= sn->layers) ly0 = sn->layers - 1;
                        uint32_t nlv = v && (v->setmask & 1) && v->num_levels ? v->num_levels : sn->levels - lv0;
                        uint32_t nly = v && (v->setmask & 2) && v->num_layers ? v->num_layers : sn->layers - ly0;
                        if (lv0 + nlv > sn->levels) nlv = sn->levels - lv0;
                        if (ly0 + nly > sn->layers) nly = sn->layers - ly0;
                        static const VkComponentMapping idm = {0};
                        VkImageAspectFlags sa2 = sn->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : sn->aspect;
                        view = st_->type == TEXTYPE_2D_ARRAY
                             ? vk_image_view(sn, VK_IMAGE_VIEW_TYPE_2D_ARRAY, sn->format, lv0, nlv, ly0, nly, idm, sa2)
                             : vk_image_view(sn, VK_IMAGE_VIEW_TYPE_2D, sn->format, lv0, nlv, ly0, 1, idm, sa2);
                    } else if (st_->type == TEXTYPE_2D_ARRAY) view = vk_dummy_view(TEXTYPE_2D_ARRAY);
                }
            if (band_tex && e->tex == band_tex && stage == 1 && st_->type == TEXTYPE_2D) view = copy_view(e, &band_img, band_view);  // (resolve_band)
        }
    }
    if (h && st.tpool && tic < (uint32_t)st.tpool->count) {
        NvnTexEntry *te = &((NvnTexEntry *)st.tpool->entries)[tic];
        if (te->tex && te->tex->backend) tfmt = ((TexBackend *)te->tex->backend)->format;
    }
    if (h && st.spool && tsc < (uint32_t)st.spool->count) {
        NvnSamplerDesc *sd = &((NvnSamplerDesc *)st.spool->entries)[tsc];
        extern VkSampler vk_sampler_point(NvnSamplerDesc *d);
        extern bool renderer_format_is_depth(uint32_t f);
        smp = st_->shadow ? vk_sampler(sd)
            : bound && renderer_format_is_depth(bound->format) ? vk_sampler_point(sd)  // (a depth read: one texel)
            : vk_sampler_plain(sd);
    }
    {   // (diagnosis) LARECOMP_VS_NEAREST=1: the vertex stage's textures through a nearest, clamped sampler - the terrain
        // reads its heights there, and a seam between two tiles that closes with it comes from the filtering
        static int nearest = -1;
        static VkSampler ns;
        if (nearest < 0) nearest = getenv("LARECOMP_VS_NEAREST") != NULL;
        if (nearest && stage == 0 && !st_->shadow) {
            if (!ns) {
                VkSamplerCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_NEAREST,
                                          .minFilter = VK_FILTER_NEAREST, .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
                                          .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                          .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                          .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .maxLod = 16};
                vkCreateSampler(g_vk.dev, &ci, NULL, &ns);
            }
            smp = ns;
        }
    }
    if (smp && tfmt != VK_FORMAT_UNDEFINED && h && st.spool && tsc < (uint32_t)st.spool->count) {
        // (a format the GPU doesn't filter linearly: the sampler's nearest twin - textures.c vk_format_filters_linear)
        extern bool vk_format_filters_linear(VkFormat f);
        extern VkSampler vk_sampler_nearest(NvnSamplerDesc *d, bool compare);
        if (!vk_format_filters_linear(tfmt))
            smp = vk_sampler_nearest(&((NvnSamplerDesc *)st.spool->entries)[tsc], st_->shadow);
    }
    if (!view) view = vk_dummy_view(st_->type);
    if (!smp) smp = vk_default_sampler(true);
    *out = (VkDescriptorImageInfo){smp, view, VK_IMAGE_LAYOUT_GENERAL};
}

// Writes the descriptor set of one stage. gx..gz: compute group counts (driver constants).
// pre_ii: texture descriptors already resolved by the caller (draw: fragment textures, needed earlier for the
// viewport decision), or NULL.
static float g_mirror_w;  // mirror mode's composite: its render target width (rscale[65].x; 0 otherwise)

static bool is_ubo(VkDescriptorType t) { return t == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER || t == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC; }

#ifdef __ANDROID__
typedef union { VkDescriptorBufferInfo b; VkDescriptorImageInfo i; } StageVal;
static struct { uint64_t seq, h1, h2; VkDescriptorSet ds; } ds_set_cache[4096];

static inline bool ds_is_img(VkDescriptorType t) {
    return t == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER || t == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT;
}

__attribute__((noinline)) static VkDescriptorSet stage_set_miss(VkDescriptorSetLayout layout, const Prog *p,
                                                                const DescriptorPlan *plan, const StageVal *val, int n,
                                                                uint64_t seq, uint64_t h1, uint64_t h2, uint32_t slot) {
    prof_set_miss++;
    uint64_t tw_ = prof > 0 ? plat_now_ns() : 0;
    VkDescriptorSet ds = vk_alloc_set(layout);
    VkWriteDescriptorSet w[MAX_BIND];
    int k = 0;
    for (int i = 0; i < plan->nregular; i++, k++) {
        const VkBindingInfo *b = &p->binds[plan->regular[i]];
        w[k] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = b->binding,
                                      .descriptorCount = 1, .descriptorType = b->type};
        if (ds_is_img(b->type)) w[k].pImageInfo = &val[k].i;
        else w[k].pBufferInfo = &val[k].b;
    }
    for (int i = 0; i < plan->ndeferred; i++, k++) {
        const VkBindingInfo *b = &p->binds[plan->deferred[i]];
        w[k] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = b->binding,
                                      .descriptorCount = 1, .descriptorType = b->type, .pBufferInfo = &val[k].b};
    }
    if (n) vkUpdateDescriptorSets(g_vk.dev, (uint32_t)n, w, 0, NULL);
    if (prof > 0) prof_dsw += plat_now_ns() - tw_;
    ds_set_cache[slot].seq = seq, ds_set_cache[slot].h1 = h1, ds_set_cache[slot].h2 = h2, ds_set_cache[slot].ds = ds;
    return ds;
}

// Fast stage_set (default on Android; LARECOMP_VK_FAST_SET=0 disables, LARECOMP_AB=<frames>:fastset alternates): uses
// DescriptorPlan, hashes descriptors inline without filling the 6 KB VkWriteDescriptorSet[MAX_BIND] array on the ~88%
// cache-hit path, and builds VkWriteDescriptorSet only in the noinline stage_set_miss helper.
static VkDescriptorSet stage_set_fast(Prog *p, VkDescriptorSetLayout layout, uint32_t set, int stage, ShaderInfo *si,
                                      const float *rscale_row0, const float tint[8], uint32_t gx, uint32_t gy, uint32_t gz,
                                      const VkDescriptorImageInfo *pre_ii, uint32_t *dyn, uint32_t *ndyn) {
    static int cache_off = -1;
    if (cache_off < 0) cache_off = getenv("LARECOMP_NO_SET_CACHE") != NULL;
    const DescriptorPlan *plan = &p->descriptor_plans[set];
    StageVal val[MAX_BIND];
    uint32_t dyn_bind[MAX_BIND], nd = 0;
    int n = 0, sg = stage == 1 ? 1 : 0;
    uint64_t h1 = (uint64_t)(uintptr_t)layout * 0x9E3779B97F4A7C15ull;
    uint64_t h2 = (uint64_t)(uintptr_t)layout ^ 0xC2B2AE3D27D4EB4Full;
#define DS_MIX(v) do { uint64_t v_ = (uint64_t)(v); h1 = (h1 ^ v_) * 0x100000001B3ull; h1 ^= h1 >> 29; \
                       h2 = (h2 + v_) * 0xFF51AFD7ED558CCDull; h2 ^= h2 >> 33; } while (0)
    for (int i = 0; i < plan->nregular; i++) {
        const VkBindingInfo *b = &p->binds[plan->regular[i]];
        DS_MIX(b->binding | (uint64_t)b->type << 32);
        if (ds_is_img(b->type)) {
            int ti = (int)b->binding - 32;
            float sc[2]; uint32_t wh[2];
            if (ti < si->ntex && pre_ii && ti < 64) { val[n].i = pre_ii[ti]; sc[0] = tex_sc[sg][ti][0]; sc[1] = tex_sc[sg][ti][1]; wh[0] = tex_wh[sg][ti][0]; wh[1] = tex_wh[sg][ti][1]; }
            else if (ti < si->ntex) { uint64_t tt_ = prof > 0 ? plat_now_ns() : 0; texture_info(stage, si, ti, &val[n].i, sc, wh); if (prof > 0) prof_set_tex += plat_now_ns() - tt_; }
            else { val[n].i = (VkDescriptorImageInfo){vk_default_sampler(true), vk_dummy_view(TEXTYPE_2D), VK_IMAGE_LAYOUT_GENERAL}; sc[0] = sc[1] = 1; wh[0] = wh[1] = 0; }
            if (ti < 64) {
                tex_sc[sg][ti][0] = sc[0]; tex_sc[sg][ti][1] = sc[1];
                tex_wh[sg][ti][0] = wh[0]; tex_wh[sg][ti][1] = wh[1];
            }
            if (b->type == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT) {
                VkImageView iv = VK_NULL_HANDLE;
                for (int k = 0; k < p->fetch_n; k++) if (p->fetch_slot[k] == ti) iv = pass_cview_vk[p->fetch_att[k] & 7];
                val[n].i = (VkDescriptorImageInfo){VK_NULL_HANDLE, iv ? iv : vk_dummy_view(TEXTYPE_2D), VK_IMAGE_LAYOUT_GENERAL};
            }
            DS_MIX((uintptr_t)val[n].i.sampler); DS_MIX((uintptr_t)val[n].i.imageView); DS_MIX(val[n].i.imageLayout);
        } else if (is_ubo(b->type)) {
            uint64_t tc_ = prof > 0 ? plat_now_ns() : 0;
            val[n].b = cbuf_info(stage, si, (int)b->binding, gx, gy, gz);
            if (prof > 0) prof_cbuf += plat_now_ns() - tc_;
            if (b->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) {
                uint32_t k = nd++;
                while (k > 0 && dyn_bind[k - 1] > b->binding) { dyn_bind[k] = dyn_bind[k - 1]; if (dyn) dyn[k] = dyn[k - 1]; k--; }
                dyn_bind[k] = b->binding;
                if (dyn) dyn[k] = (uint32_t)val[n].b.offset;
                val[n].b.offset = 0;
            }
            DS_MIX((uintptr_t)val[n].b.buffer); DS_MIX(val[n].b.offset); DS_MIX(val[n].b.range);
        } else {
            if (b->binding == GMISS_BUFFER_INDEX) val[n].b = gmiss_info();
            else if (b->binding == GMEM_BUFFER_INDEX && si->gmem_bda) val[n].b = gaddr_info();
            else val[n].b = b->binding == GFAST_BUFFER_INDEX ? gfast_info() : gmem_info();
            DS_MIX((uintptr_t)val[n].b.buffer); DS_MIX(val[n].b.offset); DS_MIX(val[n].b.range);
        }
        n++;
    }
    uint64_t td_ = prof > 0 ? plat_now_ns() : 0;
    for (int i = 0; i < plan->ndeferred; i++) {
        const VkBindingInfo *b = &p->binds[plan->deferred[i]];
        DS_MIX(b->binding | (uint64_t)b->type << 32);
        if (b->binding == CBPATCH_BUFFER_INDEX) {
            val[n].b = ubo_span(copy_dedupe(sg ? DEDUPE_CBP_F : DEDUPE_CBP_V, &cbw_patch[sg], sizeof cbw_patch[sg], 256),
                                sizeof cbw_patch[sg]);
        } else if (b->binding == GMAP_BUFFER_INDEX) {
            val[n].b = ubo_span(gmap_copy(), sizeof gmap_tab);
        } else if (b->binding == 18) {
            static struct { uint64_t seq; int nt; float r0[4], mw; float sc[64][2]; VkSpan span; } rl[2];
            int nt = si->ntex < 64 ? si->ntex : 64;
            float r0[4] = {1, 1, 0, 0};
            if (rscale_row0) memcpy(r0, rscale_row0, 16);
            uint64_t rseq = vk_pending_seq();
            if (AB("rscache") != 0 && rl[sg].seq == rseq && rl[sg].nt == nt && rl[sg].mw == g_mirror_w &&
                !memcmp(rl[sg].r0, r0, sizeof r0) && !memcmp(rl[sg].sc, tex_sc[sg], (size_t)nt * sizeof rl[sg].sc[0])) {
                val[n].b = ubo_span(rl[sg].span, 66 * 16);
            } else {
                float rs[66][4];
                memset(rs, 0, sizeof rs);
                rs[0][0] = rs[0][1] = 1;
                if (rscale_row0) memcpy(rs[0], rscale_row0, 16);
                rs[65][0] = g_mirror_w;
                for (int t = 0; t < nt; t++) { rs[1 + t][0] = tex_sc[sg][t][0]; rs[1 + t][1] = tex_sc[sg][t][1]; }
                VkSpan rspan = copy_dedupe(sg ? DEDUPE_RSCALE_F : DEDUPE_RSCALE_V, rs, sizeof rs, 256);
                rl[sg].seq = rseq, rl[sg].nt = nt, rl[sg].mw = g_mirror_w, rl[sg].span = rspan;
                memcpy(rl[sg].r0, r0, sizeof r0);
                memcpy(rl[sg].sc, tex_sc[sg], (size_t)nt * sizeof rl[sg].sc[0]);
                val[n].b = ubo_span(rspan, sizeof rs);
            }
        } else {
            float zero[8] = {0};
            val[n].b = ubo_span(copy_dedupe(DEDUPE_TINT, tint ? tint : zero, 32, 256), 32);
        }
        if (b->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) {
            uint32_t k = nd++;
            while (k > 0 && dyn_bind[k - 1] > b->binding) { dyn_bind[k] = dyn_bind[k - 1]; if (dyn) dyn[k] = dyn[k - 1]; k--; }
            dyn_bind[k] = b->binding;
            if (dyn) dyn[k] = (uint32_t)val[n].b.offset;
            val[n].b.offset = 0;
        }
        DS_MIX((uintptr_t)val[n].b.buffer); DS_MIX(val[n].b.offset); DS_MIX(val[n].b.range);
        n++;
    }
#undef DS_MIX
    if (ndyn) *ndyn = nd;
    if (prof > 0) prof_set_def += plat_now_ns() - td_;
    uint64_t seq = vk_pending_seq();
    uint32_t slot = (uint32_t)(h1 ^ (h1 >> 32)) & 4095;
    if (!cache_off && ds_set_cache[slot].seq == seq && ds_set_cache[slot].h1 == h1 && ds_set_cache[slot].h2 == h2) {
        prof_set_hits++;
        return ds_set_cache[slot].ds;
    }
    return stage_set_miss(layout, p, plan, val, n, seq, h1, h2, slot);
}
#endif

// dyn / ndyn: the set's dynamic uniform buffer offsets, in binding order (its bindings of that type: compile_program)
static VkDescriptorSet stage_set(Prog *p, VkDescriptorSetLayout layout, uint32_t set, int stage, ShaderInfo *si, const float *rscale_row0,
                                 const float tint[8], uint32_t gx, uint32_t gy, uint32_t gz, const VkDescriptorImageInfo *pre_ii,
                                 uint32_t *dyn, uint32_t *ndyn) {
#ifdef __ANDROID__
    static int fast_set = -1;
    if (fast_set < 0) {
        const char *e = getenv("LARECOMP_VK_FAST_SET");
        fast_set = !e || atoi(e) != 0;
        if (!fast_set) LOG("[vk] stage_set fast path off (LARECOMP_VK_FAST_SET=0)\n");
        else if (e) LOG("[vk] stage_set fast path (plan + inline hash, deferred VkWriteDescriptorSet: LARECOMP_VK_FAST_SET)\n");
    }
    if (fast_set ? AB("fastset") != 0 : AB("fastset") == 1)
        return stage_set_fast(p, layout, set, stage, si, rscale_row0, tint, gx, gy, gz, pre_ii, dyn, ndyn);
    VkDescriptorSet ds = VK_NULL_HANDLE;  // (allocated at the end, unless this submission already wrote the same set)
#else
    VkDescriptorSet ds = vk_alloc_set(layout);
#endif
    VkWriteDescriptorSet w[MAX_BIND];
    VkDescriptorBufferInfo bi[MAX_BIND];
    VkDescriptorImageInfo ii[MAX_BIND];
    int n = 0;
    int sg = stage == 1 ? 1 : 0;
#ifdef __ANDROID__
    static int planned = -1;
    if (planned < 0) {
        const char *e = getenv("LARECOMP_VK_DESCRIPTOR_PLAN");
        planned = e && atoi(e) != 0;  // experimental: keep the measured stable path as the default
    }
    const DescriptorPlan *plan = &p->descriptor_plans[set];
#endif
#ifdef __ANDROID__
    float rs[66][4];  // (filled when the shader has the table: binding 18 below)
#else
    float rs[66][4] = {{1, 1, 0, 0}};  // ([65]: mirror mode, renderer.m)
    if (rscale_row0) memcpy(rs[0], rscale_row0, 16);
    rs[65][0] = g_mirror_w;
#endif
#ifdef __ANDROID__
    int regular_count = planned ? plan->nregular : p->nbinds;
    for (int i = 0; i < regular_count; i++) {
        VkBindingInfo *b = &p->binds[planned ? plan->regular[i] : i];
#else
    for (int i = 0; i < p->nbinds; i++) {
        VkBindingInfo *b = &p->binds[i];
#endif
        if (b->set != set) continue;
        w[n] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = b->binding,
                                      .descriptorCount = 1, .descriptorType = b->type};
        if ((b->type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER || b->type == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT) && b->binding >= 32) {
            int ti = (int)b->binding - 32;
            float sc[2]; uint32_t wh[2];
            if (ti < si->ntex && pre_ii && ti < 64) { ii[n] = pre_ii[ti]; sc[0] = tex_sc[sg][ti][0]; sc[1] = tex_sc[sg][ti][1]; wh[0] = tex_wh[sg][ti][0]; wh[1] = tex_wh[sg][ti][1]; }
            else if (ti < si->ntex) { uint64_t tt_ = prof > 0 ? plat_now_ns() : 0; texture_info(stage, si, ti, &ii[n], sc, wh); if (prof > 0) prof_set_tex += plat_now_ns() - tt_; }
            else { ii[n] = (VkDescriptorImageInfo){vk_default_sampler(true), vk_dummy_view(TEXTYPE_2D), VK_IMAGE_LAYOUT_GENERAL}; sc[0] = sc[1] = 1; wh[0] = wh[1] = 0; }
            if (ti < 64) {
                tex_sc[sg][ti][0] = sc[0]; tex_sc[sg][ti][1] = sc[1];
                tex_wh[sg][ti][0] = wh[0]; tex_wh[sg][ti][1] = wh[1];
            }
            if (b->type == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT) {  // (the variant's: the pass's own view of its colour target; the scale and size above are the texture's)
                VkImageView iv = VK_NULL_HANDLE;
                for (int k = 0; k < p->fetch_n; k++) if (p->fetch_slot[k] == ti) iv = pass_cview_vk[p->fetch_att[k] & 7];
                ii[n] = (VkDescriptorImageInfo){VK_NULL_HANDLE, iv ? iv : vk_dummy_view(TEXTYPE_2D), VK_IMAGE_LAYOUT_GENERAL};
            }
            w[n].pImageInfo = &ii[n];
        } else if (is_ubo(b->type) && b->binding < 17) {
            uint64_t tc_ = prof > 0 ? plat_now_ns() : 0;
            bi[n] = cbuf_info(stage, si, (int)b->binding, gx, gy, gz);
            if (prof > 0) prof_cbuf += plat_now_ns() - tc_;
            w[n].pBufferInfo = &bi[n];
        } else if (b->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) {
#ifdef __ANDROID__
            if (b->binding == GMISS_BUFFER_INDEX) bi[n] = gmiss_info();
            else if (b->binding == GMEM_BUFFER_INDEX && si->gmem_bda) bi[n] = gaddr_info();  // (the heap's address)
            else
#endif
            bi[n] = b->binding == GFAST_BUFFER_INDEX ? gfast_info() : gmem_info();
            w[n].pBufferInfo = &bi[n];
#ifdef __ANDROID__
            if (!gmem_buf && b->binding != GFAST_BUFFER_INDEX && b->binding != GMISS_BUFFER_INDEX) {  // (diagnostic: global memory without the heap import)
                static const void *seen[256];
                static int nseen;
                bool known = false;
                for (int k = 0; k < nseen && !known; k++) known = seen[k] == si;
                if (!known && nseen < 256) {
                    seen[nseen++] = si;
                    LOG("[vk] gmem off: stage %d shader %p %s (%d such shaders)\n", stage, (const void *)si,
                        si->uses_gmem_store ? "STORES" : "loads", nseen);
                }
            }
#endif
        } else {
            continue;  // rscale / tint: written below, once the textures (and their scales) are known
        }
        n++;
    }
    uint64_t td_ = prof > 0 ? plat_now_ns() : 0;
#ifdef __ANDROID__
    int deferred_count = planned ? plan->ndeferred : p->nbinds;
    for (int i = 0; i < deferred_count; i++) {
        VkBindingInfo *b = &p->binds[planned ? plan->deferred[i] : i];
#else
    for (int i = 0; i < p->nbinds; i++) {
        VkBindingInfo *b = &p->binds[i];
#endif
        if (b->set != set || !is_ubo(b->type) ||
            (b->binding != 18 && b->binding != 19 && b->binding != GMAP_BUFFER_INDEX && b->binding != CBPATCH_BUFFER_INDEX)) continue;
        w[n] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = b->binding,
                                      .descriptorCount = 1, .descriptorType = b->type};
        if (b->binding == CBPATCH_BUFFER_INDEX) {  // the rows cbwin_bind took for this stage (its cbuf_info calls: above)
            bi[n] = ubo_span(copy_dedupe(sg ? DEDUPE_CBP_F : DEDUPE_CBP_V, &cbw_patch[sg], sizeof cbw_patch[sg], 256),
                             sizeof cbw_patch[sg]);
        } else if (b->binding == GMAP_BUFFER_INDEX) {  // (compute) this dispatch's fast-copy table: gfast_prepare
#ifdef __ANDROID__
            bi[n] = ubo_span(gmap_copy(), sizeof gmap_tab);
#else
            bi[n] = ubo_span(vk_transient_copy(gmap_tab, sizeof gmap_tab, 256), sizeof gmap_tab);
#endif
        } else if (b->binding == 18) {
#ifdef __ANDROID__
            // The table as last uploaded for this stage, by what it holds - row 0, the shader's textures' scales, the
            // mirror width: the same ones reuse its copy, without clearing and comparing the whole 1 KB table (twice
            // for each of ~5000 draws a frame in TOTK's woods). LARECOMP_AB=<frames>:rscache, side 0: always built.
            static struct { uint64_t seq; int nt; float r0[4], mw; float sc[64][2]; VkSpan span; } rl[2];
            int nt = si->ntex < 64 ? si->ntex : 64;
            float r0[4] = {1, 1, 0, 0};
            if (rscale_row0) memcpy(r0, rscale_row0, 16);
            uint64_t rseq = vk_pending_seq();
            if (AB("rscache") != 0 && rl[sg].seq == rseq && rl[sg].nt == nt && rl[sg].mw == g_mirror_w &&
                !memcmp(rl[sg].r0, r0, sizeof r0) && !memcmp(rl[sg].sc, tex_sc[sg], (size_t)nt * sizeof rl[sg].sc[0])) {
                bi[n] = ubo_span(rl[sg].span, sizeof rs);
                w[n].pBufferInfo = &bi[n];
                n++;
                continue;
            }
            memset(rs, 0, sizeof rs);
            rs[0][0] = rs[0][1] = 1;  // ([65]: mirror mode, renderer.m)
            if (rscale_row0) memcpy(rs[0], rscale_row0, 16);
            rs[65][0] = g_mirror_w;
#endif
            for (int t = 0; t < si->ntex && t < 64; t++) { rs[1 + t][0] = tex_sc[sg][t][0]; rs[1 + t][1] = tex_sc[sg][t][1]; }
            VkSpan rspan = copy_dedupe(sg ? DEDUPE_RSCALE_F : DEDUPE_RSCALE_V, rs, sizeof rs, 256);
#ifdef __ANDROID__
            rl[sg].seq = rseq, rl[sg].nt = nt, rl[sg].mw = g_mirror_w, rl[sg].span = rspan;
            memcpy(rl[sg].r0, r0, sizeof r0);
            memcpy(rl[sg].sc, tex_sc[sg], (size_t)nt * sizeof rl[sg].sc[0]);
#endif
            bi[n] = ubo_span(rspan, sizeof rs);
        } else {
            float zero[8] = {0};
            bi[n] = ubo_span(copy_dedupe(DEDUPE_TINT, tint ? tint : zero, 32, 256), 32);
        }
        w[n].pBufferInfo = &bi[n];
        n++;
    }
    {   // dynamic uniform buffers: their offsets out of the set (in binding order), the descriptors at offset 0
        uint32_t nd = 0, bind[MAX_BIND];
        for (int i = 0; i < n; i++) {
            if (w[i].descriptorType != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) continue;
            uint32_t k = nd++;
            while (k > 0 && bind[k - 1] > w[i].dstBinding) { bind[k] = bind[k - 1]; if (dyn) dyn[k] = dyn[k - 1]; k--; }
            bind[k] = w[i].dstBinding;
            if (dyn) dyn[k] = (uint32_t)bi[i].offset;
            bi[i].offset = 0;
        }
        if (ndyn) *ndyn = nd;
    }
#ifdef __ANDROID__
    // Draws of one material in a row write the same set over and over (same buffers / offsets / views / samplers): a
    // set written this submission with the same contents (two independent 64-bit hashes of them) is bound again
    // instead of allocating and writing another - the descriptor writes were a good part of the driver's time per
    // draw. Sets live as long as the submission's pools. LARECOMP_NO_SET_CACHE=1: off.
    {
        static int off = -1;
        if (off < 0) off = getenv("LARECOMP_NO_SET_CACHE") != NULL;
        uint64_t th_ = prof > 0 ? plat_now_ns() : 0;
        if (prof > 0) prof_set_def += th_ - td_;
        uint64_t h1 = (uint64_t)(uintptr_t)layout * 0x9E3779B97F4A7C15ull, h2 = (uint64_t)(uintptr_t)layout ^ 0xC2B2AE3D27D4EB4Full;
#define DS_MIX(v) do { uint64_t v_ = (uint64_t)(v); h1 = (h1 ^ v_) * 0x100000001B3ull; h1 ^= h1 >> 29; \
                       h2 = (h2 + v_) * 0xFF51AFD7ED558CCDull; h2 ^= h2 >> 33; } while (0)
        for (int i = 0; i < n; i++) {
            DS_MIX(w[i].dstBinding | (uint64_t)w[i].descriptorType << 32);
            if (w[i].pImageInfo) { DS_MIX((uintptr_t)w[i].pImageInfo->sampler); DS_MIX((uintptr_t)w[i].pImageInfo->imageView); DS_MIX(w[i].pImageInfo->imageLayout); }
            else { DS_MIX((uintptr_t)w[i].pBufferInfo->buffer); DS_MIX(w[i].pBufferInfo->offset); DS_MIX(w[i].pBufferInfo->range); }
        }
#undef DS_MIX
        uint64_t seq = vk_pending_seq();
        uint32_t slot = (uint32_t)(h1 ^ (h1 >> 32)) & 4095;
        if (prof > 0) prof_set_hash += plat_now_ns() - th_;
        if (!off && ds_set_cache[slot].seq == seq && ds_set_cache[slot].h1 == h1 && ds_set_cache[slot].h2 == h2) {
            prof_set_hits++;
            return ds_set_cache[slot].ds;
        }
        prof_set_miss++;
        uint64_t tw_ = prof > 0 ? plat_now_ns() : 0;
        ds = vk_alloc_set(layout);
        for (int i = 0; i < n; i++) w[i].dstSet = ds;
        if (n) vkUpdateDescriptorSets(g_vk.dev, (uint32_t)n, w, 0, NULL);
        if (prof > 0) prof_dsw += plat_now_ns() - tw_;
        ds_set_cache[slot].seq = seq, ds_set_cache[slot].h1 = h1, ds_set_cache[slot].h2 = h2, ds_set_cache[slot].ds = ds;
        return ds;
    }
#else
    if (n) vkUpdateDescriptorSets(g_vk.dev, (uint32_t)n, w, 0, NULL);
    return ds;
#endif
}

// ================================================================== compute
typedef struct { Prog p; ShaderInfo *si; VkPipeline pipe; uint32_t local[3]; uint64_t code_addr, revz_rm; } CsProg;

static void build_compute(void *arg) {
    CsProg *cp = arg;
    if (atomic_load_explicit(&jobs_abort, memory_order_acquire)) { signal_build_done(&cp->p.state, 2); return; }  // (jobs_drain)
    size_t n = 0;
    uint32_t *spv = vk_glsl_to_spirv(cp->si->msl, STAGE_COMPUTE, "cs", &n);
    if (!spv) { signal_build_done(&cp->p.state, 2); return; }
    cp->p.nbinds = vk_reflect(spv, n, cp->p.binds, MAX_BIND);
    VkShaderModule m = vk_module(spv, n);
    if (!m) {
        free(spv);
        signal_build_done(&cp->p.state, 2);
        return;
    }
    cp->p.layout = make_layout(&cp->p, 1, VK_SHADER_STAGE_COMPUTE_BIT, 0);
    uint32_t spec_d[5] = {cp->local[0], cp->local[1], cp->local[2], (uint32_t)cp->revz_rm, (uint32_t)(cp->revz_rm >> 32)};
    static const VkSpecializationMapEntry me[5] = {{0, 0, 4}, {1, 4, 4}, {2, 8, 4}, {3, 12, 4}, {4, 16, 4}};
    uint32_t nme = cp->revz_rm ? 5u : 3u;
    VkSpecializationInfo spec = {nme, me, nme * 4u, spec_d};
    VkComputePipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                      .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main",
                                                .pSpecializationInfo = &spec},
                                      .layout = cp->p.layout};
    uint64_t fp = vk_fp_host("a pipeline");  // (FPCR 0 around the compile: vk_fpenv.h)
    VkResult r = vkCreateComputePipelines(g_vk.dev, g_vk.pcache, 1, &ci, NULL, &cp->pipe);
    vk_fp_put(fp);
    atomic_fetch_add(&stat_compiles, 1);
    if (r == VK_SUCCESS) atomic_fetch_add(&live_cpipes, 1);
    if (r != VK_SUCCESS || getenv("LARECOMP_LOG_CS_PIPELINES"))
        LOG("[compute] pipeline %llx: result %d, local %ux%ux%u, %zu SPIR-V words, %d bindings\n",
            (unsigned long long)cp->code_addr, r, cp->local[0], cp->local[1], cp->local[2], n, cp->p.nbinds);
    if (r != VK_SUCCESS && getenv("LARECOMP_SAVE_MSL")) {
        char path[1100];
        snprintf(path, sizeof path, "%s/build/glsl/%llx_cs.spv", rt_data_root(), (unsigned long long)cp->code_addr);
        FILE *f = fopen(path, "wb");
        if (f) { fwrite(spv, 4, n, f); fclose(f); }
    }
    vkDestroyShaderModule(g_vk.dev, m, NULL);
    free(spv);
    signal_build_done(&cp->p.state, r == VK_SUCCESS ? 1 : 2);  // (last: from here vk_exec_reset may free it; BOTWRecomp 0780cb6)
}

static void cs_free(CsProg *cp) {
    if (cp->pipe) {
        vkDestroyPipeline(g_vk.dev, cp->pipe, NULL);
        if (atomic_load(&cp->p.state) == 1) atomic_fetch_sub(&live_cpipes, 1);
    }
    if (cp->p.layout) vkDestroyPipelineLayout(g_vk.dev, cp->p.layout, NULL);
    if (cp->p.set_layout[0]) vkDestroyDescriptorSetLayout(g_vk.dev, cp->p.set_layout[0], NULL);
    maxwell_free(cp->si);  // (cp->p.vi: the same)
    free(cp);
}

// Growable by code address (BOTWRecomp 848e08c): the fixed 256 entries made every dispatch past them translate and
// compile its program again, and leak it.
static CsProg *compute_program(NvnProgram *np, uint64_t revz_rm) {
    NvnShaderStage *ss = &np->stages[5];
    if (!ss->code_addr) return NULL;
    VkObjectEntry *entry = vk_object_slot(&compute_cache, ss->code_addr);
    while (entry->object && (((CsProg *)entry->object)->revz_rm != revz_rm || ((CsProg *)entry->object)->code_addr != ss->code_addr))
        entry = vk_object_slot(&compute_cache, entry->key + 1);
    if (entry->object) return entry->object;
    CsProg *cp = calloc(1, sizeof *cp);
    cp->code_addr = ss->code_addr; cp->revz_rm = revz_rm;
    entry->object = cp;
    pthread_mutex_lock(&translate_lock);  // (the translator's globals too: the translator thread sets them for graphics)
    maxwell_gmem_base = HEAP_BASE;
    maxwell_gmem_size = HEAP_MAX;
#ifdef __ANDROID__
    maxwell_no_int64 = !g_vk.shader_int64 || g_settings.shader_int32 || getenv("LARECOMP_VK_INT32") != NULL;
    maxwell_subgroup_stages = g_vk.subgroup_stages;
    maxwell_gmem_map_all = gcopy_mode || gwin_mode;
    maxwell_gmem_bda = gmem_bda != 0;
    maxwell_gmem_bda_compute = gmem_bda != 0 && g_vk.host_import;
    maxwell_gmem_chunk_shift = gmem_bda && hch_size ? __builtin_ctzll(hch_size) - 2 : 0;
    maxwell_gmem_miss_log = gcopy_mode && !getenv("LARECOMP_NO_GMISS");
    if (getenv("LARECOMP_GMISS_STAGES"))  // (a test: which stages log misses - 1 vertex, 2 fragment, 32 compute)
        maxwell_gmem_miss_stages = (unsigned)strtoul(getenv("LARECOMP_GMISS_STAGES"), NULL, 0);
    maxwell_brx_window = !getenv("LARECOMP_BRX_ALL_LABELS");
    maxwell_static_stacks = !getenv("LARECOMP_DYN_STACKS");
    maxwell_structured = structure_on();
    maxwell_struct_skips = !getenv("LARECOMP_NO_STRUCT_SKIPS");
    maxwell_gfind_cache = !getenv("LARECOMP_NO_GFIND_CACHE");
    maxwell_no_switch = qcom_no_switch();
    maxwell_no_local_struct = qcom_no_switch() && !getenv("LARECOMP_QCOM_LOCAL");
    maxwell_native_half = !getenv("LARECOMP_BITWISE_HALF");
    maxwell_fast_minmax = !getenv("LARECOMP_SAFE_MATH");
    maxwell_cb1_opaque = cb1_opaque();
    maxwell_finite_position = finite_position();
    {   // (as trans_cfg_get: Mali r49p1 state machines - compute shaders keep structured output anyway)
        const char *e1 = getenv("LARECOMP_STATE_IFCHAIN"), *e2 = getenv("LARECOMP_STATE_SPLIT"),
                   *e3 = getenv("LARECOMP_STATE_IADD");
        extern int vk_driver_arm_major(void);
        int r49 = vk_driver_arm_major() == 49;
        maxwell_state_ifchain = e1 ? atoi(e1) != 0 : r49;
        maxwell_state_split = e2 ? atoi(e2) != 0 : r49;
        maxwell_iadd32_plain = e3 ? atoi(e3) != 0 : 0;
    }
    loop_guard();
#endif
    ShaderKey k = {0};
    k.glsl = 1;
    k.revz = revz_on();
#ifdef __ANDROID__
    {   // Keep the cached binary lookup for graphics and Turnip; Qualcomm rejects it in large compute shaders.
        extern bool vk_driver_is_qualcomm(void);
        k.gmem_linear_lookup = vk_driver_is_qualcomm();
    }
#endif
    cp->si = maxwell_translate((const uint8_t *)(uintptr_t)(ss->code_addr + ss->code_skip),
                               (ss->const_offset ? ss->const_offset : 0x10000) - ss->code_skip, STAGE_COMPUTE, &k);
    pthread_mutex_unlock(&translate_lock);
    cp->p.vi = cp->si;
    if (!cp->si->msl) {
        LOG("[compute] translate failed: %s (code %llx)\n", cp->si->error, (unsigned long long)ss->code_addr);
        atomic_store(&cp->p.state, 2);
        return cp;
    }
    for (int i = 0; i < 3; i++) {
        cp->local[i] = ss->control ? *(const uint32_t *)(ss->control + 0x748 + 4 * i) : 1;
        if (!cp->local[i]) cp->local[i] = 1;
    }
    save_glsl(cp->si->msl, ss->code_addr, "cs");
    run_job(build_compute, cp);
    return cp;
}

// (vk_exec_reset) every compute program not still building freed, the index emptied
static int compute_reset(void) {
    revz_rows_nf_gen = ~0u;
    revz_rows_gen++;
    int n = 0;
    for (size_t i = 0; i < compute_cache.capacity; i++) {
        CsProg *cp = compute_cache.entries[i].object;
        if (cp && atomic_load(&cp->p.state) != 0) { cs_free(cp); n++; }
    }
    free(compute_cache.entries);
    compute_cache = (VkObjectCache){0};
    return n;
}

#ifdef __ANDROID__
static bool cs_writes_image(const ShaderInfo *si) {  // (from BOTWRecomp 7845d58)
    for (int i = 0; si && i < si->ntex; i++)
        if (si->tex[i].is_image) return true;
    return false;
}
#endif

static void revz_rows_update(void) {
    extern uint32_t rt_totk_revz_nf_gen(void);
    extern int rt_totk_revz_active_nf(float *near_out, float *far_out, int max_n);
    uint32_t g = rt_totk_revz_nf_gen();
    if (g == revz_rows_nf_gen) return;
    revz_rows_nf_gen = g;
    float nn[4] = {0}, ff[4] = {0};
    int k = rt_totk_revz_active_nf(nn, ff, 4);
    float r[4][4] = {{0}};
    for (int i = 0; i < k; i++) {
        double n = nn[i], f = ff[i];
        if (!(n > 0.0 && f > n)) continue;
        float A = (float)((f + n) / (f - n));
        float B = (float)(-2.0 * f * n / (f - n));
        float C = (float)(f * n / (f - n));
        float D = (float)(n / (f - n));
        if (fmaf(-D, (float)f, C) < 0.0f) D = nextafterf(D, 0.0f);
        r[i][0] = A;
        r[i][1] = B;
        r[i][2] = C;
        r[i][3] = D;
    }
    if (memcmp(r, revz_rows, sizeof r)) { memcpy(revz_rows, r, sizeof r); revz_rows_gen++; }
}

static uint64_t revz_read_mask(int stage, ShaderInfo *info) {
    uint64_t bits = 0;
    for (int i = 0; i < info->ntex && i < 64; i++) {
        if (!info->tex[i].sampled || info->tex[i].is_image || info->tex[i].shadow) continue;
        if (revz_tex_is_revz(shader_texture_object(stage, &info->tex[i]))) bits |= 1ull << i;
    }
    return bits;
}

static void dispatch_compute(uint32_t gx, uint32_t gy, uint32_t gz) {
    snap_reason = "compute"; snapshots_invalidate(NULL);
    if (!st.program || !gx || !gy || !gz) return;
    {   extern uint64_t nvn_watch_texaddr(void);
        uint64_t wa = nvn_watch_texaddr();
        for (int i = 0; wa && i < 16; i++)
            if (st.sbuf[5][i].addr <= wa && wa < st.sbuf[5][i].addr + st.sbuf[5][i].size)
                LOG("[watch] frame %llu: dispatch %ux%ux%u cs %llx, storage buffer %d %llx+%llx\n", (unsigned long long)renderer_present_count(),
                    gx, gy, gz, (unsigned long long)st.program->stages[5].code_addr, i, (unsigned long long)st.sbuf[5][i].addr,
                    (unsigned long long)st.sbuf[5][i].size);
    }
    CsProg *cp = compute_program(st.program, 0);
    {   // LARECOMP_WAIT_CS=1 (test, #67): wait for it instead of dropping the dispatch
        static int wait_cs = -1;
        if (wait_cs < 0) wait_cs = getenv("LARECOMP_WAIT_CS") && atoi(getenv("LARECOMP_WAIT_CS"));
        if (cp && wait_cs) wait_built_job(&cp->p.state, NULL, cp, cp->code_addr);
    }
    if (!cp || atomic_load(&cp->p.state) != 1) { stat_skipped++; return; }
    if (revz_on()) {
        uint64_t mask = revz_read_mask(5, cp->si);
        if (mask) {
            cp = compute_program(st.program, mask);
            if (cp) wait_built_job(&cp->p.state, NULL, cp, cp->code_addr);
            if (!cp || atomic_load(&cp->p.state) != 1) { stat_skipped++; return; }
        }
    }
    {   extern uint64_t nvn_watch_texaddr(void);  // (and the images it stores to)
        uint64_t wa = nvn_watch_texaddr();
        for (int i = 0; wa && i < cp->si->ntex; i++) {
            NvnTexture *t = cp->si->tex[i].is_image ? shader_texture_object(5, &cp->si->tex[i]) : NULL;
            if (t && t->addr <= wa && wa < t->addr + tegra_total_size(&t->layout))
                LOG("[watch] frame %llu: dispatch %ux%ux%u cs %llx, image %d %ux%ux%u f%#x at %llx\n",
                    (unsigned long long)renderer_present_count(), gx, gy, gz, (unsigned long long)st.program->stages[5].code_addr,
                    i, t->width, t->height, t->depth, t->format, (unsigned long long)t->addr);
        }
    }
    {   // LARECOMP_SKIP_CS=<code address hex>[,...] (debug): skip those compute shaders' dispatches, to see what they do;
        // "store": every one that stores to global memory
        static uint64_t skip[16];
        static int nskip = -1, skip_store;
        if (nskip < 0) {
            nskip = 0;
            const char *e = getenv("LARECOMP_SKIP_CS");
            if (e && !strcmp(e, "store")) skip_store = 1;
            else
                for (; e && *e && nskip < 16; e += *e == ',') skip[nskip++] = strtoull(e, (char **)&e, 16);
        }
        if (skip_store && cp->si->uses_gmem_store) { stat_skipped++; return; }
        for (int i = 0; i < nskip; i++)
            if (st.program->stages[5].code_addr == skip[i]) { stat_skipped++; return; }
    }
    if (cp->si->uses_gmem && getenv("LARECOMP_LOG_CS_SBUF")) {  // (debug) the storage buffers bound to gmem dispatches
        static uint64_t seen_cs[16];
        static int seen_n[16];
        int k = 0;
        while (k < 15 && seen_cs[k] && seen_cs[k] != st.program->stages[5].code_addr) k++;
        seen_cs[k] = st.program->stages[5].code_addr;
        if (seen_n[k]++ < 24) {
            LOG("[cs] %llx %ux%ux%u:", (unsigned long long)st.program->stages[5].code_addr, gx, gy, gz);
            for (int i = 0; i < 16; i++)
                if (st.sbuf[5][i].addr) LOG(" sb%d %llx+%llx", i, (unsigned long long)st.sbuf[5][i].addr, (unsigned long long)st.sbuf[5][i].size);
            LOG("\n");
        }
    }
    vk_end_pass();
    pass_dirty_clear();
#ifdef __ANDROID__
    vk_bc_shadows_resolve(NULL, NULL, NULL, 0);  // (BC textures drawn into: decoded before anything outside a pass reads them)
#endif
    VkCommandBuffer cb = vk_cmd_rp();  // (the barrier, binds and dispatch: packets for the replay thread while rp_on)
    bool gc = gcopy_dchain();  // (copy mode: the barrier owed by a chained dispatch is carried on, from BOTWRecomp 7845d58)
    bool chained = dchain && cb == dchain_cb && dchain_ok();
    bool owe_after = gc && chained && dchain_after;
    if (chained) stat_dchained++;
    else rpFullBarrier(cb);
    dchain = false;
    dchain_after = owe_after;
    gp_mark(cb, "dispatch %ux%ux%u (local %ux%ux%u) cs %llx gmem %d", gx, gy, gz, cp->local[0], cp->local[1], cp->local[2],
            (unsigned long long)st.program->stages[5].code_addr, cp->si->uses_gmem);
    dl_note("dispatch %ux%ux%u cs %llx gmem %d", gx, gy, gz, (unsigned long long)st.program->stages[5].code_addr, cp->si->uses_gmem);
    nfeedback = 0;
    if (ct_on()) {
        LOG("[ct] dispatch cs %llx %ux%ux%u | tex", (unsigned long long)st.program->stages[5].code_addr, gx, gy, gz);
        for (int i = 0; i < cp->si->ntex; i++) {
            NvnTexture *t = shader_texture_object(5, &cp->si->tex[i]);
            if (t) LOG(" %s%p/%#x", cp->si->tex[i].is_image ? "I:" : "", (void *)t, t->format);
        }
        LOG("\n");
    }
#ifdef __ANDROID__
    if (gcopy_mode && cp->si->uses_gmem_map) gcopy_prepare(1u << 5, cp->si->uses_gmem_store);
    else
#endif
    if (cp->si->uses_gmem_map) gfast_prepare(cb);
    if (cp->si->uses_gmem) gmem_note_sbuf_reads(5);
    VkDescriptorSet ds = stage_set(&cp->p, cp->p.set_layout[0], 0, 5, cp->si, NULL, NULL, gx, gy, gz, NULL, NULL, NULL);
    rpCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, cp->pipe);
    rpCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, cp->p.layout, 0, 1, &ds, 0, NULL);
    rpCmdDispatch(cb, gx, gy, gz);
    vtx_hazard = true;  // (a later pass's vertex stage may read what it wrote: begin_pass)
    if (cp->si->uses_gmem_map && cp->si->uses_gmem_store) gfast_finish(cb);
    else if (cp->si->uses_gmem_store && g_vk.host_import) {  // (the imported heap, by BDA: no gfast_finish's barrier)
        if (dchain_ok()) dchain_after = true;
        else vk_full_barrier(cb);
    }
#ifdef __ANDROID__
    if (gc && (cp->si->uses_gmem_store || cs_writes_image(cp->si))) {  // (owes one barrier after it; at once if the buffer changed)
        if (vk_cmd_rp() == cb) dchain_after = true;
        else rpFullBarrier(vk_cmd_rp());
    }
#endif
    if (cp->si->uses_gmem_store) vc_mark_sbufs(5), note_gmem_store(5);
    stat_dispatches++;
#ifdef __ANDROID__
    dchain = gc ? !gfast_n && vk_cmd_rp() == cb : !gcopy_mode && !gfast_n;  // (else a copy mode's ranges keep their barriers)
#endif
    dchain_cb = cb;
}

// ================================================================== draws
static void debug_draw(Prog *pr, CmdRec *r, bool indexed);
static void rec_draw(Prog *pr);  // (LARECOMP_REC)

// Quads / fans / polygons as a 32-bit triangle index list.
static uint32_t *expand_indices(uint32_t mode, uint32_t count, const void *indices, int itype, uint32_t first, uint32_t *out_count) {
    uint32_t tris = mode == 7 ? count / 4 * 2 : count >= 3 ? count - 2 : 0;
    uint32_t *out = malloc(tris * 3 * 4 + 4);
    uint32_t n = 0;
#define IDX(i) (indices ? (itype == 0 ? ((const uint8_t *)indices)[i] : itype == 1 ? ((const uint16_t *)indices)[i] : ((const uint32_t *)indices)[i]) : first + (i))
    if (mode == 7) {
        for (uint32_t q = 0; q + 3 < count; q += 4) {
            out[n++] = IDX(q); out[n++] = IDX(q + 1); out[n++] = IDX(q + 2);
            out[n++] = IDX(q); out[n++] = IDX(q + 2); out[n++] = IDX(q + 3);
        }
    } else {
        for (uint32_t i = 1; i + 1 < count; i++) { out[n++] = IDX(0); out[n++] = IDX(i); out[n++] = IDX(i + 1); }
    }
#undef IDX
    *out_count = n;
    return out;
}

// Primitive restart where Vulkan has none: in a list (Vulkan restarts strips only), or at an index other than the type's
// all-ones. NVN's GPU starts a new primitive at the restart index in any topology, a list dropping the one it was
// assembling. Taken as a vertex instead (65535: past the stream, out in the heap), it pulled long spikes out of TOTK's
// characters. The indices are rewritten: a strip's restarts become all-ones, a list loses them and the primitive cut
// short before each. isz 2 or 4; the largest real index into *max_index. (Points, lines, triangles, their strips.)
static VkSpan restart_rewrite(const void *src, uint32_t isz, uint32_t count, uint32_t mode, uint32_t restart,
                              uint32_t *out_count, uint32_t *max_index) {
    VkSpan out = vk_transient((uint64_t)count * isz + 4, 4);
    uint32_t per = mode == 0 ? 1 : mode == 1 ? 2 : mode == 4 ? 3 : 0;  // (0: a strip)
    uint32_t ones = isz == 2 ? 0xFFFFu : 0xFFFFFFFFu, n = 0, held = 0, m = *max_index;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t v = isz == 2 ? ((const uint16_t *)src)[i] : ((const uint32_t *)src)[i];
        if (v == restart) {
            if (per) n -= held, held = 0;  // (the partial primitive goes)
            else v = ones;
        } else if (v > m) m = v;
        if (per && v == restart) continue;
        if (isz == 2) ((uint16_t *)out.ptr)[n++] = (uint16_t)v;
        else ((uint32_t *)out.ptr)[n++] = v;
        if (per && ++held == per) held = 0;
    }
    if (per) n -= held;  // (a primitive the indices end in the middle of)
    *out_count = n;
    *max_index = m;
    return out;
}

static bool topology(uint32_t mode, VkPrimitiveTopology *t, uint8_t *cls) {
    switch (mode) {
    case 0: *t = VK_PRIMITIVE_TOPOLOGY_POINT_LIST; *cls = 0; return true;
    case 1: *t = VK_PRIMITIVE_TOPOLOGY_LINE_LIST; *cls = 1; return true;
    case 3: *t = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP; *cls = 1; return true;
    case 4: *t = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; *cls = 2; return true;
    case 5: *t = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP; *cls = 2; return true;
    default: *t = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; *cls = 2; return false;
    }
}

static void draw_(CmdRec *r, bool indexed);
// (diagnosis: dark frames) the first skipped draws into a large target - which passes still skip while their shaders
// build: their target's size and whether it has depth
static void skip_note(const char *what) {
    static int n, nsmall;  // (small colour targets too, on their own count: an icon's draws, lost for good)
    NvnTexture *t = st.rt.ncolor ? st.rt.color[0] : st.rt.depth;
    if (!t || (t->width < 640 && !st.rt.ncolor)) return;
    if ((*(t->width < 640 ? &nsmall : &n))++ >= 40) return;
    LOG("[vk] frame %llu: a draw into %ux%u%s skipped (%s still building)\n", (unsigned long long)renderer_present_count(),
        t->width, t->height, st.rt.depth ? " with depth" : "", what);
}

// LARECOMP_DEBUG_SWEEP=<fs hash> (with LARECOMP_DEBUG_FRAMES=<n>): which draw of a pass breaks it - the pass whose
// first draw is that fragment shader's (its number changes from frame to frame). The n debug frames dump that pass
// alone, the first whole, then each without one of its draws in turn (draw f - 1 in frame f, "[sweep]").
static uint64_t sweep_want(void) {
    static int init;
    static uint64_t h;
    if (!init) init = 1, h = getenv("LARECOMP_DEBUG_SWEEP") ? strtoull(getenv("LARECOMP_DEBUG_SWEEP"), NULL, 16) : 0;
    return h;
}
static int sweep_pass = -1;  // (that pass's number in this debug frame)
int vk_debug_sweep_pass(void) { return sweep_want() ? sweep_pass : -2; }

// (debugging, from SavageWindRecomp's SAVAGEWIND_DEBUG_PICK, MIT) LARECOMP_DEBUG_PICK=<x>,<y>[;<x>,<y>...] (up to 4
// points, in the scene's 1600x896 coordinates - TOTK's; BOTW's 1600x900): in a debug frame each draw copies those pixels of its target afterwards
// (ending its pass), and vk_pick_report logs per point the draws that changed it ("[pick]": the last one is what the
// frame shows there). LARECOMP_DEBUG_PICK_RT=<i>: each pass's target i instead of the first (a G-buffer's other ones).
typedef struct { uint64_t vs, fs, hash; void *img; uint32_t w, h, fmt, no; } PickRec;
static struct { VkBuffer buf; VmaAllocation mem; uint8_t *ptr; int n, npt, on, rt; int pt[4][2]; uint32_t draws; PickRec rec[4096]; } pick = {.on = -1};

static void pick_after_draw(void) {
    char file_pts[256] = "";
    if (pick.draws == 0) {  // (each debug frame: build/pick.txt, when there, in place of the variable - points picked
        FILE *f = fopen("build/pick.txt", "rb");  //  from a screenshot without starting again; adb can write build/)
        if (f) {
            file_pts[fread(file_pts, 1, sizeof file_pts - 1, f)] = 0;
            fclose(f);
            pick.on = -1, pick.npt = 0;
        }
    }
    if (pick.on < 0) {
        pick.on = 0;
        for (const char *e = file_pts[0] ? file_pts : getenv("LARECOMP_DEBUG_PICK"); e && *e && pick.npt < 4;) {
            if (sscanf(e, "%d,%d", &pick.pt[pick.npt][0], &pick.pt[pick.npt][1]) != 2) break;
            pick.npt++;
            e = strchr(e, ';');
            if (e) e++;
        }
        pick.on = pick.npt > 0;
        const char *rt = file_pts[0] ? strstr(file_pts, "rt=") : NULL;  // (pick.txt: "rt=<i>" anywhere after the points)
        rt = rt ? rt + 3 : getenv("LARECOMP_DEBUG_PICK_RT");
        pick.rt = rt ? atoi(rt) : 0;
        if (pick.rt < 0 || pick.rt > 7) pick.rt = 0;
    }
    pick.draws++;
    const int t = pick.rt;
    if (!pick.on || st.rt.ncolor <= t || !st.rt.color[t] || !st.rt.color[t]->backend || pick.n >= 4096) return;
    TexBackend *b = st.rt.color[t]->backend;
    if ((b->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT) || b->samples > 1 || b->width < 64) return;
    if (!pick.buf) {
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 4096 * 4 * 16, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                      .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                                      .requiredFlags = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT};
        VmaAllocationInfo info;
        VK_CHECK(vmaCreateBuffer(g_vk.vma, &bi, &ai, &pick.buf, &pick.mem, &info));
        pick.ptr = info.pMappedData;
    }
    uint32_t layer = st.rt.has_cview[t] && (st.rt.cview[t].setmask & 2) ? st.rt.cview[t].min_layer : 0;
    uint32_t level = st.rt.has_cview[t] && (st.rt.cview[t].setmask & 1) ? st.rt.cview[t].base_level : 0;
    if (level >= b->levels || layer >= b->layers) return;
    vk_end_pass();
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    for (int k = 0; k < pick.npt; k++) {
        uint32_t x = (uint32_t)pick.pt[k][0] * b->width / 1600 >> level, y = (uint32_t)pick.pt[k][1] * b->height / 896 >> level;
        memset(pick.ptr + ((size_t)pick.n * 4 + k) * 16, 0, 16);
        if (x >= level_extent(b->width, level) || y >= level_extent(b->height, level)) continue;
        VkBufferImageCopy c = {.bufferOffset = ((VkDeviceSize)pick.n * 4 + k) * 16,
                               .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, layer, 1},
                               .imageOffset = {(int32_t)x, (int32_t)y, 0}, .imageExtent = {1, 1, 1}};
        vkCmdCopyImageToBuffer(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, pick.buf, 1, &c);
    }
    PickRec *pr = &pick.rec[pick.n++];
    pr->vs = st.program->stages[0].code_addr;
    pr->fs = st.program->stages[1].code_addr;
    pr->hash = g_cur_fs_hash;
    pr->img = (void *)b->image;
    pr->w = b->width; pr->h = b->height; pr->fmt = st.rt.color[t]->format; pr->no = pick.draws;
}

void vk_pick_report(void) {
    if (!pick.n) return;
    renderer_flush();
    for (int k = 0; k < pick.npt; k++) {
        LOG("[pick] point %d (%d,%d of 1600x896): draws that changed it\n", k, pick.pt[k][0], pick.pt[k][1]);
        for (int i = 0; i < pick.n; i++) {
            const uint8_t *v = pick.ptr + ((size_t)i * 4 + k) * 16;
            int j = i - 1;  // the previous draw into the same image
            while (j >= 0 && pick.rec[j].img != pick.rec[i].img) j--;
            if (j >= 0 && !memcmp(v, pick.ptr + ((size_t)j * 4 + k) * 16, 16)) continue;
            const uint32_t *u = (const uint32_t *)v;
            LOG("[pick]   draw %u fs %llx hash %016llx vs %llx | target %ux%u f%#x [%p] | %08x %08x %08x %08x\n", pick.rec[i].no,
                (unsigned long long)pick.rec[i].fs, (unsigned long long)pick.rec[i].hash, (unsigned long long)pick.rec[i].vs,
                pick.rec[i].w, pick.rec[i].h, pick.rec[i].fmt, pick.rec[i].img, u[0], u[1], u[2], u[3]);
        }
    }
    pick.n = 0;
    pick.draws = 0;
}

static void draw(CmdRec *r, bool indexed) {
    PROF_T0();
    draw_(r, indexed);
    PROF_ADD(prof_draw);
}
static uint64_t prof_tp_;
// LARECOMP_TRSW=<MW_PERF_* mask> (shader.h: 1 NMINMAX, 2 IPA, 4 VSTRIM - MHGU gu-native's translator switches): the
// programs drawn translated with them (ShaderKey.perf: programs of their own). LARECOMP_AB=<frames>:trsw alternates
// them in one run - side 1 the mask, side 0 none (each side's programs built the first time it draws them).
// By default IPA + VSTRIM on Mali (vendor 0x13B5): +4.9% world fps on the Note 12's r32p1 (12/12 A/B), picture
// unchanged; NMINMAX gave nothing there (MW_TF_FAST_MINMAX already does it). Off elsewhere; LARECOMP_TRSW=0 turns it off.
static uint8_t trsw_perf(void) {
    static int m = -1;
    if (m < 0) {
        const char *e = getenv("LARECOMP_TRSW");
        m = e ? (int)(strtol(e, NULL, 0) & 7) : g_vk.props.vendorID == 0x13B5 ? (MW_PERF_IPA | MW_PERF_VSTRIM) : 0;
        if (m) LOG("[vk] shaders: translator switches %d (NMINMAX %d, IPA %d, VSTRIM %d)%s\n", m, m & 1, m >> 1 & 1, m >> 2 & 1,
                   vk_ab("trsw") >= 0 ? ", alternated (LARECOMP_AB)" : "");
    }
    if (!m) return 0;
    return AB("trsw") == 0 ? 0 : (uint8_t)m;
}
static void draw_(CmdRec *r, bool indexed) {
    if (prof) prof_tp_ = SDL_GetTicksNS();
    if (!st.program) { stat_skipped++; return; }
    ShaderKey vkey = {0}, fkey = {0};
    vkey.glsl = fkey.glsl = 1;
    vkey.revz = fkey.revz = revz_on();
    vkey.perf = fkey.perf = trsw_perf();
    vkey.flip_y = fkey.flip_y = nvn_window_origin() == 0;
    vkey.depth_minus_one = nvn_depth_mode() == 0;
    for (int i = 0; i < st.nattrib; i++) vkey.attr_kind[i] = (uint8_t)attr_kind(st.attrib[i] & 0xFF);
    for (int i = 0; i < st.rt.ncolor; i++) if (st.rt.color[i]) fkey.rt_kind[i] = (uint8_t)rt_kind_key(rt_format(i));
#ifdef __ANDROID__
    if (maxwell_gmem_miss_log)  // (copy mode: early depth tests for the shaders that log misses - ShaderKey)
        fkey.no_ds_write = !st.rt.depth || !((st.ds[0] && st.ds[1]) || (st.ds[3] && ((st.stencil_mask[0] | st.stencil_mask[1]) & 0xFF)));
#endif
    {   // The fragment shader's NVN control byte +0x718, in the 0x880-byte sections (TOTK's; the size word at +0x20 says
        // 0x7cc..0x87f in BOTW's shorter ones): its early-Z-force flag - the Switch tests depth before such a shader runs.
        // Without it the material shaders, which store a per-tile flag, test depth late, and an EQUAL test after the
        // depth prepass can miss by an ulp (MacNativeGames' docs/how-it-works.md, "Early fragment tests"). LARECOMP_NO_EARLY_Z=1: off
        static int off = -1;
        if (off < 0) off = getenv("LARECOMP_NO_EARLY_Z") != NULL;
        const uint8_t *ctl = st.program->stages[1].control;
        if (ctl && !off) {
            uint32_t size;
            memcpy(&size, ctl + 0x20, 4);
            fkey.early_z = !(size >= 0x7cc && size < 0x880) && (ctl[0x718] & 1);
        }
    }
    bool keep = false;  // (a target built once and kept: wait for the shader and pipeline - wait_built)
    {   // (the same targets as the previous draw, same frame: their answer again - reading 6 texture objects a draw
        // showed up)
        static NvnTexture *kc[8], *kd;
        static int kn = -1;
        static bool kkeep;
        static uint64_t kframe = ~0ull;
        uint64_t frame = renderer_present_count();
        if (kn != st.rt.ncolor || memcmp(kc, st.rt.color, sizeof kc) || kd != st.rt.depth || kframe != frame) {
            kn = st.rt.ncolor;
            memcpy(kc, st.rt.color, sizeof kc);
            kd = st.rt.depth;
            kframe = frame;
            kkeep = !st.rt.depth && st.rt.ncolor && wait_no_depth();
            for (int i = 0; i < st.rt.ncolor; i++) {  // (every target: rt_one_off records each one's frame)
                bool once = rt_one_off(st.rt.color[i], frame);
                kkeep |= rt_is_persistent(st.rt.color[i]) | (once && !st.rt.depth);
                kkeep |= st.rt.depth && rt_small_offscreen(st.rt.color[i]);
            }
        }
        keep = kkeep;
        // A draw with neither depth nor stencil test is a screen pass even with the depth buffer still bound - TOTK's
        // final composite (scene + bloom into a second target, then copied back) is one: skipped while its pipeline
        // built, the copy-back pasted that target's stale contents (an earlier frame's, or an aliased target's) over the
        // frame - a dark slab across the sky for a frame (Mali, 2026-11-26).
        if (!keep && st.rt.depth && st.rt.ncolor && !st.ds[0] && !st.ds[3] && wait_no_depth()) keep = true;
    }
    Prog *pr = get_program(st.program, &vkey, &fkey, keep && urgent_builds_on());  // (after keep: a waited-on program's jobs go first)
    if (pr && keep) wait_built_job(&pr->state, &pr->urgent, pr, pr->code[1]);
    if (!pr || atomic_load(&pr->state) != 1) {
        stat_skipped++;
        skip_note("shader");
        if (pr && !atomic_load(&pr->state)) prog_bump(pr);
        return;
    }
    {   // fragment-shader hash: interior backdrop detection (widescreen), skip lists, item twinkle (renderer.m)
        static uint64_t last_fs, last_hash;
        uint64_t fs = st.program->stages[1].code_addr;
        if (fs != last_fs) {
            last_fs = fs;
#ifdef __ANDROID__
            // (memoized per shader address, checked against a copy of its bytes: the byte-serial hash on every
            // fragment-shader change was ~40% of draw_)
            // (1024 slots: BOTW draws a few hundred fragment shaders a frame, and 64 kept colliding)
            static struct { uint64_t addr, hash; uint8_t code[0x200]; } fsh[1024];
            const void *code = (const void *)(uintptr_t)(fs + 0x30);
            unsigned i = (unsigned)((fs * 0x9E3779B97F4A7C15ull) >> 54);
            if (!fs) last_hash = 0;
            else if (fsh[i].addr == fs && !memcmp(fsh[i].code, code, 0x200)) last_hash = fsh[i].hash;
            else {
                last_hash = hmix(1469598103934665603ull, code, 0x200);
                fsh[i].addr = fs, fsh[i].hash = last_hash;
                memcpy(fsh[i].code, code, 0x200);
            }
#else
            last_hash = fs ? hmix(1469598103934665603ull, (const void *)(uintptr_t)(fs + 0x30), 0x200) : 0;
#endif
        }
        static uint64_t skip[128];  // (bisecting a frame's shaders: many at once)
        static int nskip = -1;
        if (nskip < 0) {
            nskip = 0;
            for (const char *p = getenv("LARECOMP_SKIP_FSHASH"); p && *p && nskip < 128;) {
                skip[nskip++] = strtoull(p, (char **)&p, 16);
                while (*p == ',' || *p == '+') p++;
            }
        }
        for (int i = 0; i < nskip; i++) if (last_hash == skip[i]) { stat_skipped++; return; }
        {   // Video > Shadows off (g_settings.shadows; LARECOMP_SHADOWS=0 / 1 over it), from BOTWRecomp 0de85d3: the draws
            // of a depth-only pass into a target outside the 3D scene's skipped - the shadow maps (the sun's cascades and
            // the point lights'). No shader hash, so not tied to one game version. LARECOMP_AB=<n>:shadow draws them on
            // side B; LARECOMP_LOG_SHADOW=1 names each target the first time its draws are skipped. On the Great Sky
            // Island (TOTK 1.4.3) five targets: 192x192, 848x848 and 800x800 with 4 layers (the sun's cascades), 1440x1440
            // and 720x720 with 2; the picture is shadowless and clean. A/B in one run on the POCO F7 Ultra (Turnip) at a
            // forced 60: 52.4 -> 54.4 fps.
            static int env = -2;
            if (env == -2) env = getenv("LARECOMP_SHADOWS") ? atoi(getenv("LARECOMP_SHADOWS")) != 0 : -1;
            if (!(env >= 0 ? env : g_settings.shadows) && AB("shadow") != 1 &&
                st.rt.ncolor == 0 && st.rt.depth && vk_texture_scale_group(st.rt.depth) != RS_SCENE) {
                static int logon = -1;
                if (logon < 0) logon = getenv("LARECOMP_LOG_SHADOW") && atoi(getenv("LARECOMP_LOG_SHADOW"));
                if (logon) {
                    static NvnTexture *seen[64];
                    static int nseen;
                    int k = 0;
                    while (k < nseen && seen[k] != st.rt.depth) k++;
                    if (k == nseen && nseen < 64) {
                        seen[nseen++] = st.rt.depth;
                        LOG("[shadow] skipped: depth target %p %ux%u depth %u target %u fmt %u group %d '%s'\n",
                            (void *)st.rt.depth, st.rt.depth->width, st.rt.depth->height, st.rt.depth->depth,
                            st.rt.depth->target, st.rt.depth->format, vk_texture_scale_group(st.rt.depth),
                            st.rt.depth->label);
                    }
                }
                stat_skipped++;
                return;
            }
        }
        if (g_debug_frame && getenv("LARECOMP_LOG_FSHASH")) LOG("[fshash] fs=%llx hash %016llx\n", (unsigned long long)fs, (unsigned long long)last_hash);
        g_cur_fs_hash = last_hash;
#ifdef __ANDROID__
        {   // LARECOMP_LOG_FSSEEN=1: each fragment shader the first time it draws, and again when it comes back after
            // 3 s without - the shaders only some scenes use (a cutscene's), against a recording
            static int on = -1;
            if (on < 0) on = getenv("LARECOMP_LOG_FSSEEN") && atoi(getenv("LARECOMP_LOG_FSSEEN"));
            static uint64_t seen_h[8192], seen_t[8192];
            if (on && last_hash) {
                uint64_t now = plat_now_ns();
                uint32_t i = (uint32_t)(last_hash ^ last_hash >> 29) & 8191;
                while (seen_h[i] && seen_h[i] != last_hash) i = (i + 1) & 8191;
                if (!seen_h[i] || now - seen_t[i] > 3000000000ull)
                    LOG("[fsseen] fs %016llx %s\n", (unsigned long long)last_hash, seen_h[i] ? "back" : "new");
                seen_h[i] = last_hash, seen_t[i] = now;
            }
        }
#endif
        {   // Widescreen: a menu's layout pane that shows a picture of the world (the blurred world behind the pause
            // menu: a copy of the scene, a target widened to the window's shape) widens with it - drawn in the middle
            // 16:9 part, its sides were black
            extern bool widescreen_ui_centred(void);
            g_wide_backdrop = false;
            NvnTexture *rt = st.rt.ncolor ? st.rt.color[0] : NULL, *t;
            float sx, sy;
            if (widescreen_ui_centred() && rt && vk_texture_scale_group(rt) == RS_OUT && pr->fi && pr->fi->ntex &&
                (t = shader_texture_object(1, &pr->fi->tex[0])) && t->target == 1) {
                renderer_texture_scale(t, &sx, &sy);
                g_wide_backdrop = sx > sy * 1.01f;
            }
            g_off_layout = false;  // (nn::ui2d's pane: its x at cb3[19], in layout units from the middle)
            const Range *u = &st.ubuf[0][0];
            if (widescreen_ui_centred() && rt && vk_texture_scale_group(rt) == RS_OUT && u->addr && u->size >= 0x230) {
                const float *f = (const float *)(uintptr_t)u->addr;
                g_off_layout = f[12] == 0 && f[13] == 0 && f[14] == -1.0f && f[15] == 0 && fabsf(f[19]) > 640.0f;
            }
        }
        {   // LARECOMP_LOG_FSHASH_FROM=<frame>: each fragment shader drawn from that frame on, once (with its target)
            static long from = -2;
            if (from == -2) from = getenv("LARECOMP_LOG_FSHASH_FROM") ? atol(getenv("LARECOMP_LOG_FSHASH_FROM")) : -1;
            if (from >= 0 && (long)renderer_present_count() >= from) {
                static uint64_t seen[512];
                static int nseen;
                bool f = false;
                for (int i = 0; i < nseen; i++) f |= seen[i] == last_hash;
                if (!f && nseen < 512) {
                    seen[nseen++] = last_hash;
                    NvnTexture *t0 = st.rt.ncolor ? st.rt.color[0] : NULL;
                    LOG("[fsnew] frame %llu fs %016llx code %llx vs %llx rt %d %ux%u depth %d poly %02x%02x\n",
                        (unsigned long long)renderer_present_count(), (unsigned long long)last_hash, (unsigned long long)fs,
                        (unsigned long long)st.program->stages[0].code_addr, st.rt.ncolor, t0 ? t0->width : 0, t0 ? t0->height : 0,
                        st.rt.depth != NULL, st.poly[0], st.poly[1]);
                }
            }
        }
        {   // (LARECOMP_WATCH_TEXADDR + LARECOMP_WATCH_DRAWS=1) each draw into that memory: its vertex constants (bank 3),
            // vertices, view and scissor - where its quad lands
            extern uint64_t nvn_watch_texaddr(void);
            static int wd = -1;
            if (wd < 0) wd = getenv("LARECOMP_WATCH_DRAWS") != NULL;
            NvnTexture *w0 = st.rt.ncolor ? st.rt.color[0] : NULL;
            uint64_t wa = wd ? nvn_watch_texaddr() : 0;
            if (wa && w0 && w0->addr <= wa && wa < w0->addr + tegra_total_size(&w0->layout)) {
                static int nw;
                bool lv0 = !(st.rt.has_cview[0] && st.rt.cview[0].base_level);
                if ((lv0 || getenv("LARECOMP_WATCH_DRAWS_ALL")) && nw++ < 3000) {
                    const float *u = st.ubuf[0][0].addr ? (const float *)(uintptr_t)st.ubuf[0][0].addr : NULL;
                    const float *v = st.vbuf[0].addr ? (const float *)(uintptr_t)st.vbuf[0].addr : NULL;
                    LOG("[wdraw] frame %llu layer %u level %u fs %016llx vp %.0f %.0f %.0f %.0f sc %d %d %d %d | cb3:",
                        (unsigned long long)renderer_present_count(), st.rt.has_cview[0] ? st.rt.cview[0].min_layer : 0,
                        st.rt.has_cview[0] ? st.rt.cview[0].base_level : 0, (unsigned long long)last_hash, st.viewport[0][0],
                        st.viewport[0][1], st.viewport[0][2], st.viewport[0][3], st.scissor[0][0], st.scissor[0][1], st.scissor[0][2],
                        st.scissor[0][3]);
                    LOG(" | ds %02x%02x%02x blend %#x chmask %08x poly %02x%02x depth %s", st.ds[0], st.ds[1], st.ds[2], st.color_state[0],
                        st.channel_mask, st.poly[0], st.poly[1], st.rt.depth ? "yes" : "no");
                    for (int k = 0; u && k < 20; k++) LOG(" %.5g", u[k]);
                    LOG(" | vb:");
                    for (int k = 0; v && k < 16; k++) LOG(" %.4g", v[k]);
                    for (int k = 0; k < pr->fi->ntex && k < 4; k++) {
                        NvnTexture *tt = shader_texture_object(1, &pr->fi->tex[k]);
                        if (tt) LOG(" | ftex%d %ux%ux%u f%#x lv %u @%llx%s", k, tt->width, tt->height, tt->layout.layers, tt->format, tt->levels,
                                    (unsigned long long)tt->addr, tt == w0 ? " (the target)" : "");
                        uint64_t sh = shader_texture_handle(1, &pr->fi->tex[k]);
                        uint32_t tsc = (uint32_t)(sh >> 20) & 0xFFF;
                        if (st.spool && tsc < (uint32_t)st.spool->count) {
                            const NvnSamplerDesc *sd = &((const NvnSamplerDesc *)st.spool->entries)[tsc];
                            LOG(" smp %u wrap %u %u min %u lod %.1f..%.1f", tsc, sd->wrap[0], sd->wrap[1], sd->min_filter, sd->lod_min, sd->lod_max);
                        }
                    }
                    LOG("\n");
                }
            }
        }
        extern void widescreen_backdrop_seen(uint64_t hash);
        if (last_hash) widescreen_backdrop_seen(last_hash);
        extern void widescreen_scene_ubo(const float *u, uint64_t size);  // (the camera's view-projection)
        if (st.ubuf[0][5].addr) widescreen_scene_ubo((const float *)(uintptr_t)st.ubuf[0][5].addr, st.ubuf[0][5].size);
    }
    // S2NFG, S2NSR: the scene's camera, from the first G-buffer draw of the frame that has it (s2nfg.c)
    if (st.rt.depth && st.rt.ncolor >= 3 && st.rt.color[0] && s2_scene_wanted() && !s2_scene_done() &&
        vk_texture_scale_group(st.rt.color[0]) == RS_SCENE)
        for (int b = 0; b < 6 && !s2_scene_done(); b++)
            s2_scene_draw((const void *)(uintptr_t)st.ubuf[0][b].addr, st.ubuf[0][b].size, b, st.rt.depth, st.viewport[0][2], st.viewport[0][3]);
    if (g_debug_frame) debug_draw(pr, r, indexed);
    rec_draw(pr);
    if (keep_screen_on() && st.rt.ncolor && st.rt.color[0] && !(st.color_state[0] & 1) && (st.channel_mask & 0xF) == 0xF &&
        st.viewport[0][0] == 0 && st.viewport[0][1] == 0 && st.viewport[0][2] >= (float)st.rt.color[0]->width &&
        st.viewport[0][3] >= (float)st.rt.color[0]->height && vk_texture_scale_group(st.rt.color[0]) == RS_OUT) {
        // (the scene onto the screen: opaque, all of it, from a 3D scene image - keep_screen_skip)
        for (int i = 0; i < pr->fi->ntex; i++) {
            NvnTexture *t = shader_texture_object(1, &pr->fi->tex[i]);
            if (t && t->backend && vk_texture_scale_group(t) == RS_SCENE) {
                keep_screen_rt = st.rt.color[0];
                keep_screen_frame = renderer_present_count();
                break;
            }
        }
    }
    {   // LARECOMP_LOG_RT=<w>x<h>[:<fmt hex>][+<w>x<h>[:<fmt>]...][,<max>[,<from frame>]]: draws into one color target of
        // those guest sizes (and formats), described as in a debug frame, with the frame number (the pause menu's
        // capture of the world and its blur)
        static int nsz = -1, lw[4], lh[4], lf[4], left;
        static long from;
        if (nsz < 0) {
            nsz = 0;
            const char *e = getenv("LARECOMP_LOG_RT");
            while (e && nsz < 4 && sscanf(e, "%dx%d", &lw[nsz], &lh[nsz]) == 2) {
                const char *colon = strchr(e, ':'), *end = strpbrk(e, "+,");
                lf[nsz] = colon && (!end || colon < end) ? (int)strtol(colon + 1, NULL, 16) : -1;
                nsz++;
                const char *plus = strchr(e, '+'), *comma = strchr(e, ',');
                if (!plus || (comma && comma < plus)) break;
                e = plus + 1;
            }
            const char *comma = e ? strchr(e, ',') : NULL;
            if (comma) sscanf(comma + 1, "%d,%ld", &left, &from);
            if (left <= 0) left = 40;
        }
        bool match = false;
        for (int k = 0; k < nsz && st.rt.ncolor == 1 && st.rt.color[0]; k++)
            match |= (int)st.rt.color[0]->width == lw[k] && (int)st.rt.color[0]->height == lh[k] &&
                     (lf[k] < 0 || (int)st.rt.color[0]->format == lf[k]);
        match &= (long)renderer_present_count() >= from;
        static int rt3d = -1;  // (LARECOMP_LOG_RT3D=1: draws into 3D targets too - colour LUTs rendered slice by slice)
        if (rt3d < 0) rt3d = getenv("LARECOMP_LOG_RT3D") != NULL;
        if (rt3d && st.rt.ncolor >= 1 && st.rt.color[0] && st.rt.color[0]->target == 2) match = true;
        if (match && left > 0 && !g_debug_frame) {
            left--;
            LOG("[logrt] frame %llu fs hash %016llx:\n", (unsigned long long)renderer_present_count(), (unsigned long long)g_cur_fs_hash);
            debug_draw(pr, r, indexed);
        }
    }
    {   // LARECOMP_LOG_UI=<frame>: that frame's 2D-layout draws (nn::ui2d: projection in cb3[0..3], the pane's matrix in
        // cb3[4..6], its quad in cb3[33]) - where each pane is
        static long at = -2;
        if (at == -2) at = getenv("LARECOMP_LOG_UI") ? atol(getenv("LARECOMP_LOG_UI")) : -1;
        const Range *u = &st.ubuf[0][0];
        if (at >= 0 && (long)renderer_present_count() == at && u->addr && u->size >= 80) {
            const float *f = (const float *)(uintptr_t)u->addr;
            if (getenv("LARECOMP_LOG_UI_ALL") && st.rt.ncolor && st.rt.color[0] && st.rt.color[0]->width == 1920)
                LOG("[ui-all] fs %016llx vs %llx cb3 size %#llx: %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f\n",
                    (unsigned long long)g_cur_fs_hash, (unsigned long long)st.program->stages[0].code_addr, (unsigned long long)u->size,
                    f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7], f[8], f[9], f[10], f[11], f[12], f[13], f[14], f[15], f[16], f[17],
                    f[18], f[19]);
            if (u->size >= 0x230 && f[12] == 0 && f[13] == 0 && f[14] == -1.0f && f[15] == 0)
                LOG("[ui] fs %016llx rt %ux%u pane x %.1f y %.1f z %.1f scale %.3f %.3f quad %.1f %.1f %.1f %.1f proj %.4f %.4f\n",
                    (unsigned long long)g_cur_fs_hash, st.rt.ncolor && st.rt.color[0] ? st.rt.color[0]->width : 0,
                    st.rt.ncolor && st.rt.color[0] ? st.rt.color[0]->height : 0, f[19], f[23], f[27], f[16], f[21],
                    f[33 * 4], f[33 * 4 + 1], f[33 * 4 + 2], f[33 * 4 + 3], f[0], f[5]);
        }
    }
    {   // LARECOMP_FIND_PROJ=<frame>: the constant buffers of that frame's draws holding a 16:9 perspective projection
        // (P[1][1] / P[0][0] = 16/9, five floats apart in either order): where the camera is (widescreen, frame generation)
        static long at = -2;
        if (at == -2) at = getenv("LARECOMP_FIND_PROJ") ? atol(getenv("LARECOMP_FIND_PROJ")) : -1;
        if (at >= 0 && (long)renderer_present_count() == at) {
            static int nlog;
            static uint64_t seen[64];
            static int nseen;
            for (int sg = 0; sg < 2 && nlog < 80; sg++)
                for (int b = 0; b < 18 && nlog < 80; b++) {
                    const Range *u = &st.ubuf[sg][b];
                    if (!u->addr || u->size < 64) continue;
                    const float *f = (const float *)(uintptr_t)u->addr;
                    uint64_t nf = (u->size > 0x1000 ? 0x1000 : u->size) / 4;
                    for (uint64_t k = 0; k + 15 < nf; k++) {
                        float p0 = f[k], p1 = f[k + 5];
                        if (!(p0 > 0.3f && p0 < 6.0f && p1 > p0)) continue;
                        float r = p1 / p0;
                        if (r < 1.76f || r > 1.80f) continue;
                        uint64_t key = (u->addr + k * 4) ^ ((uint64_t)sg << 62);
                        bool dup = false;
                        for (int i = 0; i < nseen; i++) dup |= seen[i] == key;
                        if (dup) continue;
                        if (nseen < 64) seen[nseen++] = key;
                        LOG("[proj] stage %d cbuf %d (+%#llx of %#llx at %llx) fs %016llx: %.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f\n",
                            sg, b, (unsigned long long)(k * 4), (unsigned long long)u->size, (unsigned long long)u->addr,
                            (unsigned long long)g_cur_fs_hash, f[k], f[k + 1], f[k + 2], f[k + 3], f[k + 4], f[k + 5], f[k + 6],
                            f[k + 7], f[k + 8], f[k + 9], f[k + 10], f[k + 11], f[k + 12], f[k + 13], f[k + 14], f[k + 15]);
                        const uint32_t *w = (const uint32_t *)f;  // (the exact bits: LARECOMP_FIND for the matrix's source)
                        LOG("[proj]   bits %08x %08x %08x %08x and the buffer from +0: %08x %08x %08x %08x %08x %08x %08x %08x\n",
                            w[k], w[k + 5], w[k + 10], w[k + 11], w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
                        nlog++;
                    }
                }
        }
    }
    if (ct_on()) ct_draw(pr, "draw");
    alias_draw_check(pr);
    // (the attachments this draw writes: once a draw - the targets and masks don't change before it is recorded; three
    // computations of it were ~8% of the render thread on the POCO F7 Ultra)
    const uint32_t draw_w = draw_writes(pr);
    const bool rev = revz_on();
    bool rt_revz = rev && revz_tex_is_revz(st.rt.depth);
    if (rt_revz) revz_rows_update();
    uint8_t pipe_revz_rt = (rt_revz ? 1 : 0) | (rt_revz && (pr->fi->writes_depth || pr->fi->reads_frag_z) ? 2 : 0);
    uint64_t pipe_revz_vrm = rev ? revz_read_mask(0, pr->vi) : 0;
    uint64_t pipe_revz_frm = rev ? revz_read_mask(1, pr->fi) : 0;
    if (rev) for (int i = 0; i < st.rt.ncolor; i++) if ((draw_w >> i) & 1) revz_clear_color_flag(st.rt.color[i]);

    fb_draw_count = (uint32_t)r->x[2];
    resolve_feedback(&pr, draw_w);  // (pr: possibly the input attachment variant)
    resolve_band(pr);
    if (nfg_composite) vk_end_pass(), nfg_composite = 0;  // (S2NFG copies the final image between the composite and what is drawn after it)
    scene_upscale(pr, r);
    snap_reason = "draw-depthwrite";
    if (st.rt.depth && st.ds[0] && st.ds[1]) {
        bool fb = false;
        for (int k = 0; k < nfeedback; k++) fb |= feedback_tex[k] == st.rt.depth;
        for (int k = 0; k < ninplace; k++) fb |= inplace_tex[k] == st.rt.depth;
        if (fb) snapshots_mark_fb_dirty(st.rt.depth);
        else snapshots_invalidate(st.rt.depth);
    }
    if (in_pass && !st.rt_dirty && (draw_w & pass_detached))  // (a color target left out of the pass: det_tab learns it)
        det_note(pass_key, (uint8_t)(draw_w & 0xFF)), stat_det_miss++;
    if (in_pass && (draw_w & pass_dup_null)) st.rt_dirty = true, prof_dirty[2]++;  // (writes a slot begin_pass left unbound)
    snap_reason = "draw-colorwrite";
    for (int i = 0; i < st.rt.ncolor; i++) {
        if ((draw_w >> i) & 1) {
            bool fb = false;
            for (int k = 0; k < nfeedback; k++) fb |= feedback_tex[k] == st.rt.color[i];
            for (int k = 0; k < ninplace; k++) fb |= inplace_tex[k] == st.rt.color[i];
            if (fb) snapshots_mark_fb_dirty(st.rt.color[i]);
            else snapshots_invalidate(st.rt.color[i]);
        }
    }
    if (in_pass && pass_noatt) {
        uint32_t nw, nh;
        noatt_dims(&nw, &nh);
        if (nw > pass_w || nh > pass_h) st.rt_dirty = true;
    }
#ifdef __ANDROID__
    if (gcopy_mode && (pr->vi->uses_gmem_store || pr->fi->uses_gmem_store) && (pr->vi->uses_gmem_map || pr->fi->uses_gmem_map))
        gres_premerge((pr->vi->uses_gmem_map ? 1u : 0u) | (pr->fi->uses_gmem_map ? 2u : 0u));  // (before the pass opens)
#endif
    {   // (depth the pass only reads: depth_none_on) a draw writing depth into a pass that won't store it ends it first
        bool writes_depth = st.ds[0] && st.ds[1];
        if (in_pass && pass_dnone && writes_depth) st.rt_dirty = true, stat_dnone_split++, dnone_note_split(st.rt.depth);
        pass_open_dw = writes_depth;
        // (pass barriers held to fragment work: a vertex stage reading textures or memory another pass or dispatch may
        // have just written begins its pass behind a full barrier - ending one held to fragment work)
        // (LARECOMP_VS_HAZARD_GPU_OWNED=1: only textures the GPU writes, or unresolved ones, and memory)
        if (frag_barrier_on() && (pr->vi->ntex > 0 || pr->vi->uses_gmem)) {
            bool vs_haz = pr->vi->uses_gmem || !vs_haz_narrow_on();
            for (int ti = 0; !vs_haz && ti < pr->vi->ntex; ti++) {
                NvnTexture *t = shader_texture_object(0, &pr->vi->tex[ti]);
                if (!t || !t->backend || ((TexBackend *)t->backend)->gpu_owned) vs_haz = true;  // (unresolved: a hazard)
            }
            if (vs_haz) {
                uint64_t dk = (in_pass && !st.rt_dirty) ? pass_key : det_key();
                if (dk && vs_haz_narrow_on()) det_note_vs(dk);
                if (in_pass && pass_frag_only && !st.rt_dirty) st.rt_dirty = true, stat_frag_restarts++;
                pass_vs_reads_next = true;
            }
        }
        pass_open_reads_dirty = false;
        if (pass_elide_on() && pass_ndirty_tex > 0) {
            bool rd = pr->vi->uses_gmem || pr->fi->uses_gmem;
            for (int ti = 0; !rd && ti < pr->fi->ntex; ti++) {
                NvnTexture *t = alias_peek(shader_texture_object(1, &pr->fi->tex[ti]));
                if (t && pass_dirty_has_tex(t)) rd = true;
            }
            for (int ti = 0; !rd && ti < pr->vi->ntex; ti++) {
                NvnTexture *t = alias_peek(shader_texture_object(0, &pr->vi->tex[ti]));
                if (t && pass_dirty_has_tex(t)) rd = true;
            }
            if (rd) {
                uint64_t dk = (in_pass && !st.rt_dirty) ? pass_key : det_key();
                if (dk) det_note_reads_dirty(dk);
                if (in_pass && pass_elided_barrier && !st.rt_dirty) {
                    st.rt_dirty = true;
                    pass_force_barrier_next = true;
                    stat_pass_bar_miss++;
                }
                pass_open_reads_dirty = true;
            }
        }
        begin_pass();
        if (nfg_composite == 1) nfg_composite = in_pass ? 2 : 0, nfg_final = in_pass ? vk_tex(st.rt.color[0], false) : NULL;
        if (fetch_base) {  // (the input attachment variant: it reads the pass's views of its targets - a pass begun just now may lack one)
            bool views = in_pass;
            for (int k = 0; k < pr->fetch_n; k++) views = views && pass_cview_vk[pr->fetch_att[k] & 7];
            if (!views) pr = fetch_base, inplace_att_due = false;  // (its target isn't in this pass: a plain read is what it needs)
            fetch_base = NULL;
        }
        if (inplace_att_due) {  // (LARECOMP_FEEDBACK_INPUT_ATT: resolve_feedback) the pass's writes to its targets, visible to the input attachment reads, per region
            inplace_att_due = false;
            if (in_pass && pr->fetch_n) {
                rpMemBarrierFlags(vk_cmd_rp(), VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                                  VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_INPUT_ATTACHMENT_READ_BIT, VK_DEPENDENCY_BY_REGION_BIT);
                for (int k = 0; k < pr->fetch_n; k++) pass_att_used |= 1u << (pr->fetch_att[k] & 7);
                stat_inplace_atts++;
            }
        }
        if (inplace_bar_due) {  // (LARECOMP_AB=<frames>:fbbar: resolve_feedback)
            inplace_bar_due = false;
            if (in_pass) {
                rpMemBarrierFlags(vk_cmd_rp(), VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                                  VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT, VK_DEPENDENCY_BY_REGION_BIT);
                stat_inplace_bars++;
            }
        }
        // (after begin_pass: a barrier it emits empties the read list and the flag, and this draw's own reads belong to
        // the pass it opened. What it samples, and fragment stores - memory or image: the next pass's barrier can't be
        // elided over them)
        if (pass_elide_on()) {
            if (pr->fi->uses_gmem_store) pass_force_barrier_next = true;
            for (int stg = 0; stg < 2; stg++) {
                ShaderInfo *si = stg ? pr->fi : pr->vi;
                for (int ti = 0; ti < si->ntex; ti++) {
                    if (stg == 1 && si->tex[ti].is_image) pass_force_barrier_next = true;  // (an image it may store to)
                    NvnTexture *t = alias_peek(shader_texture_object(stg, &si->tex[ti]));  // (what stage_set samples)
                    if (!t || !t->backend) { pass_force_barrier_next = true; continue; }
                    if (pass_read_has(t)) continue;
                    if (pass_nread_tex == PASS_DIRTY_MAX) { pass_force_barrier_next = true; continue; }
                    pass_read_tex[pass_nread_tex++] = (PassDirtyTex){((TexBackend *)t->backend)->image, t->addr};
                }
            }
        }
        pass_open_dw = -1;
    }
    VkCommandBuffer cb = vk_cmd_rp();  // (the draw's commands: packets for the replay thread while rp_on, replay.h)

    uint32_t mode = (uint32_t)r->x[0];
    VkPrimitiveTopology topo;
    uint8_t cls;
    bool native = topology(mode, &topo, &cls);
    if (!native && mode != 6 && mode != 7 && mode != 9) { stat_skipped++; return; }
    VkBool32 pre = st.prim_restart && native && (mode == 3 || mode == 5);
    uint8_t pre_key = !g_vk.eds2 && pre;  // (no extended dynamic state 2: in the pipeline, PipeKey.prim_restart)

    uint64_t prof_tk_ = prof ? SDL_GetTicksNS() : 0;
    if (prof) prof_pre += prof_tk_ - prof_tp_;
    // ---- depth / stencil and rasterizer state: set dynamically below, or (no extended dynamic state) baked into the
    // pipeline (PipeKey.fx)
    static int nodt = -1;
    if (nodt < 0) nodt = getenv("LARECOMP_NO_DEPTH_TEST") != NULL;
    bool dt = st.ds[0] && !nodt && pass_depth;
    VkBool32 dw = dt && st.ds[1];
    VkCompareOp dop = dt ? compare_fn(st.ds[2]) : VK_COMPARE_OP_ALWAYS;
    if (rt_revz) dop = revz_compare_op(dop);
    // EQUAL against a depth pre-pass written by a different vertex shader (foliage, trees) needs both shaders to land
    // on identical depths. They do since the translator stopped using unpackHalf2x16 (NVIDIA ran the half math after
    // it in fp16, differently per shader: black slashes in foliage). LARECOMP_VK_EQUAL_TOL=1 brings back the old
    // workaround: LESS_OR_EQUAL with a few ulps of bias towards the camera, which also let walls paint over the
    // plants stuck flat on them (beach) - so it is off.
    static int tol = -1;
    if (tol < 0) tol = getenv("LARECOMP_VK_EQUAL_TOL") != NULL;
    bool equal_tol = dop == VK_COMPARE_OP_EQUAL && tol;
    if (equal_tol) dop = rt_revz ? VK_COMPARE_OP_GREATER_OR_EQUAL : VK_COMPARE_OP_LESS_OR_EQUAL;
    bool sten = st.ds[3] && pass_stencil;
    uint32_t sface[2][7] = {{0}};  // per face: fail, pass, depth fail, compare, compare mask, write mask, reference
    if (sten) {
        uint32_t ops = st.ds[5] | st.ds[6] << 8 | st.ds[7] << 16;
        for (int f = 0; f < 2; f++) {
            uint32_t o = f ? ops >> 12 : ops;
            uint32_t v[7] = {stencil_op(o & 0xF), stencil_op((o >> 8) & 0xF), stencil_op((o >> 4) & 0xF),
                             compare_fn(f ? st.ds[4] >> 4 : st.ds[4] & 0xF), st.stencil_vmask[f] & 0xFF, st.stencil_mask[f] & 0xFF,
                             st.stencil_ref[f]};
            memcpy(sface[f], v, sizeof v);
        }
    }
    uint8_t cull = st.poly[0];
    if (vkey.flip_x) cull = 0;  // (mirror mode's composite: one full-screen quad, either winding)
    {   // LARECOMP_VK_NO_CULL=1: no face culling at all; =<fs hash>+<fs hash>...: not for those (diagnosis: missing faces)
        static int nn = -1, except;  // (=-<list>: every draw except those)
        static uint64_t hs[256];
        if (nn < 0) {
            nn = 0;
            const char *e = getenv("LARECOMP_VK_NO_CULL");
            if (e && *e == '-') except = 1, e++;
            if (e && !strcmp(e, "1")) nn = 1000;
            else for (const char *p = e; p && *p && nn < 256;) {
                hs[nn++] = strtoull(p, (char **)&p, 16);
                while (*p == '+') p++;
            }
        }
        if (nn == 1000) cull = 0;
        else if (nn) {
            bool in = false;
            for (int i = 0; i < nn; i++) in |= g_cur_fs_hash == hs[i];
            if (in != (except != 0)) cull = 0;
        }
    }
    VkCullModeFlags cm = cull == 1 ? VK_CULL_MODE_FRONT_BIT : cull == 2 ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE;
    bool ccw = st.poly[1] == 1;
    static int flipw = -1;  // LARECOMP_VK_FLIP_WINDING: invert the front-face mapping (A/B against Metal)
    if (flipw < 0) flipw = getenv("LARECOMP_VK_FLIP_WINDING") != NULL;
    bool front_ccw = (ccw != vkey.flip_y) != (flipw != 0);
    VkFrontFace ff = front_ccw ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
    VkPrimitiveTopology tp = native ? topo : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    PipeFx fx;
    memset(&fx, 0, sizeof fx);
    if (!g_vk.eds) {
        fx.on = 1, fx.cull = (uint8_t)cm, fx.ff = (uint8_t)ff, fx.topo = (uint8_t)tp;
        fx.dt = dt, fx.dw = (uint8_t)dw, fx.dop = (uint8_t)dop, fx.sten = sten;
        if (sten)
            for (int f = 0; f < 2; f++)
                for (int i = 0; i < 4; i++) fx.sop[f][i] = (uint8_t)sface[f][i];
    }
    // ---- pipeline
    // (last_pipeline: file scope - pipe_evict leaves it alone)
    static int reuse = -1, verify;
    if (reuse < 0) {
        const char *e = getenv("LARECOMP_VK_PIPE_REUSE");
        reuse = !e || atoi(e) != 0;
        verify = getenv("LARECOMP_VK_PIPE_VERIFY") != NULL;
    }
    // Dynamic vertex input: the layout (attributes, strides, divisors, the zero stream) built once per change // (from BOTWRecomp 8146cfa)
    static VkDynVi cur_vi;
    if (g_vk.dyn_vi && (cur_vi.gen != vi_gen || cur_vi.attr_mask != pr->vi->attr_mask)) {
        vk_build_dyn_vi(pr->vi->attr_mask, st.nattrib, st.attrib, st.nstream, st.stream, &g_vk.divisor_caps, dyn_vi_fmt, &cur_vi, vi_gen);
        for (int s = 0; s < 16; s++)
            if (cur_vi.want[s] > 1) divisor_note(s, cur_vi.stride[s], cur_vi.want[s], cur_vi.divisor[s], "dynamic");
    }
    bool hit = reuse && !pipeline_dirty && last_pipeline &&
               last_pipeline->k.prog == pr && last_pipeline->k.topo_class == cls && last_pipeline->k.prim_restart == pre_key &&
               last_pipeline->k.revz_rt == pipe_revz_rt && last_pipeline->k.revz_vs_rm == pipe_revz_vrm &&
               last_pipeline->k.revz_fs_rm == pipe_revz_frm &&
               (g_vk.eds || !memcmp(&last_pipeline->k.fx, &fx, sizeof fx));
    Pipe *pp = hit ? last_pipeline : NULL;
    if (!hit || verify) {
        PipeKey k;
        memset(&k, 0, sizeof k);
        k.prog = pr; k.revz_rt = pipe_revz_rt; k.revz_vs_rm = pipe_revz_vrm; k.revz_fs_rm = pipe_revz_frm;
        k.prim_restart = pre_key;
        k.fx = fx;
        k.ncolor = pass_ncolor;
        memcpy(k.color, pass_color, sizeof k.color);
        k.depth = pass_depth;
        k.stencil = pass_stencil;
        k.samples = pass_samples;
        if (!g_vk.dyn_vi) {  // (dynamic vertex input: none of it in the key, cur_vi above) // (from BOTWRecomp 8146cfa)
            key_div_mask = key_div_approx = 0;
            for (int i = 0; i < 32; i++) {
                if (!(pr->vi->attr_mask & (1u << i))) continue;
                k.attr_mask |= 1u << i;
                uint32_t a = i < st.nattrib ? st.attrib[i] : 0x2E;
                uint32_t fmt = a & 0xFF, stream = (a >> 8) & 0x1F, off = a >> 13;
                if (i >= st.nattrib || fmt == 0 || stream >= 16) {  // unbound attribute: (0, 0, 0, 1) from a constant stream
                    k.attr_fmt[i] = VK_FORMAT_R32G32B32A32_SFLOAT;
                    k.attr_bind[i] = ZERO_BINDING;
                    k.used_streams |= 1u << ZERO_BINDING;
                    continue;
                }
                k.attr_fmt[i] = vertex_format_supported(vertex_format(fmt));
                k.attr_off[i] = off;
                k.attr_bind[i] = stream;
                k.used_streams |= 1u << stream;
            }
            if (k.used_streams >> ZERO_BINDING & 1) {  // (ZERO_BINDING: past the driver's last binding, vk_zero_binding.h)
                uint32_t zb = vk_zero_slot(k.used_streams & ~(1u << ZERO_BINDING), zero_binding_max());
                if (zb < ZERO_BINDING) {
                    for (int i = 0; i < 32; i++)
                        if ((k.attr_mask >> i & 1) && k.attr_bind[i] == ZERO_BINDING) k.attr_bind[i] = zb;
                    k.used_streams = (k.used_streams & ~(1u << ZERO_BINDING)) | 1u << zb;
                    k.divisor[ZERO_BINDING] = zb + 1;
                }
            }
            for (int s = 0; s < 16; s++) {
                if (!(k.used_streams & (1u << s))) continue;
                if (k.divisor[ZERO_BINDING] == (uint32_t)s + 1) continue;  // (the constant stream: stride and divisor 0)
                k.stride[s] = s < st.nstream ? st.stream[s][0] : 0;
                uint32_t want = s < st.nstream && k.stride[s] ? st.stream[s][1] : 0;
                k.divisor[s] = vk_divisor_map(&g_vk.divisor_caps, want, NULL);  // (vk_divisor.h)
                if (want > 1) {
                    divisor_note(s, k.stride[s], want, k.divisor[s], "static");
                    if (k.divisor[s] != want) key_div_approx |= 1u << s;
                }
                if (k.divisor[s] > 1) key_div_mask |= 1u << s;
            }
        }
        for (uint32_t i = 0; i < k.ncolor && i < 8; i++) {
            if (!st.rt.color[i] || k.color[i] == VK_FORMAT_UNDEFINED) continue;
            // Targets the fragment shader doesn't output keep their contents on Metal, but are undefined in Vulkan
            // (NVIDIA writes black): mask them. Foliage depth pre-passes left black silhouettes (user 2026-10-08).
            k.write_mask[i] = ((pr->fs_out_mask >> (i * 4)) & 0xF) ? (st.channel_mask >> (i * 4)) & 0xF : 0;
            if (((st.color_state[0] >> i) & 1) && !rt_kind(rt_format(i))) {
                k.blend_on |= (uint8_t)(1u << i);
                memcpy(k.blend[i], st.blend[i], 8);
            }
        }
        k.a2c = st.ms[0xC] != 0;
        k.topo_class = cls;
        k.poly_fill = st.poly[2] != 1;
        k.depth_clamp = st.depth_clamp;
#ifdef __ANDROID__
        // (consecutive draws mostly share their pipeline: a compare instead of the serial hash of the ~700-byte key)
        static PipeKey last_k;
        static uint64_t last_ph;
        uint64_t ph;
        if (last_ph && !memcmp(&k, &last_k, sizeof k)) ph = last_ph;
        else {
            ph = hash_words(0xcbf29ce484222325ull, &k, sizeof k);
            if (!ph) ph = 1;
            last_k = k, last_ph = ph;
        }
#else
        uint64_t ph = hash_words(0xcbf29ce484222325ull, &k, sizeof k);
        if (!ph) ph = 1;
#endif
        VkObjectEntry *entry = vk_object_slot(&pipe_cache, ph);
        pp = entry->object;
#ifdef __ANDROID__
        if (pp && pp->prewarmed && memcmp(&k, &pp->k, sizeof k) != 0 && !prewarm_resolve_collision(pp, &k)) {
            stat_skipped++;  // (a prewarmed pipeline of another key under this hash, still building: this draw is skipped)
            skip_note("pipeline");
            return;
        }
#endif
        if (!pp) {
            pp = calloc(1, sizeof *pp);
            pp->k = k;
            entry->object = pp;
#ifdef __ANDROID__
            if (prewarm_enabled() && !pr->fetch_n) prewarm_record(&k);  // (a variant is no program the next run finds again)
#endif
            schedule_pipeline_build(pp, keep);
        } else if (pp->evicted) {  // (destroyed by pipe_evict: built again)
            pp->evicted = false;
            schedule_pipeline_build(pp, keep);
        } else if (pp->retry_s && g_exec_s >= pp->retry_s && atomic_load(&pp->state) == 2) {  // (out of memory before)
            static int nlog;
            if (nlog++ < 20) LOG("[vk] graphics pipeline vs %llx fs %llx: built again (out of memory before)\n",
                                 (unsigned long long)pp->k.prog->code[0], (unsigned long long)pp->k.prog->code[1]);
            pp->retry_s = 0;
            atomic_store(&pp->state, 0);
            schedule_pipeline_build(pp, keep);
        }
        // Verification rebuilds the original key to detect missing invalidations during later device tests.
        if (hit && memcmp(&k, &last_pipeline->k, sizeof k)) {
            LOG("[vk] pipeline reuse: stale key detected\n");
            abort();
        }
        last_pipeline = pp;
        pipeline_dirty = pp->evicted;  // (held back by schedule_pipeline_build: looked up again)
    }
#ifdef __ANDROID__
    if (pp->prewarmed) prewarm_first_draw(pp);
#endif
    if (keep) wait_built_job(&pp->state, NULL, pp, pp->k.prog ? pp->k.prog->code[1] : 0);
    else if (!atomic_load(&pp->state) && AB("pipewait") != 0 && !(pp->k.prog && stuck_shader(pp->k.prog->code[1]))) wait_built_budget(&pp->state);
    if (atomic_load(&pp->state) != 1) {
        if (g_debug_frame) LOG("[draw]   skipped: pipeline %s\n", atomic_load(&pp->state) ? "failed" : "still building");
        stat_skipped++;
        skip_note("pipeline");
        if (!atomic_load(&pp->state)) build_bump(pp);
        return;
    }
    ss_enabled();
    if (ss_need(SS_PIPE, ss.pipe == pp->pipe)) {
        ss.pipe = pp->pipe; stat_pipe_binds++; rpCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pp->pipe);
        // Arm's drivers can lose dynamic depth and stencil state set before a pipeline bind (erratum 3809538; cod4-recomp
        // 2e0edfeb, MW2_STATE_AFTER_BIND): set again after each one. LARECOMP_MALI_STATE_REBIND=0 / 1: off / on any GPU.
        static int rebind = -1;
        if (rebind < 0) { const char *e = getenv("LARECOMP_MALI_STATE_REBIND"); rebind = e ? atoi(e) != 0 : g_vk.props.vendorID == 0x13B5; }
        if (rebind) ss.known &= ~(uint32_t)(SS_DT | SS_DW | SS_DOP | SS_STEN | SS_SFACE0 | SS_SFACE1 | SS_DBE | SS_DB);
    }
    // (the vertex input after the pipeline's bind: state of the command buffer, kept over pipelines that have it dynamic) // (from BOTWRecomp 8146cfa)
    if (g_vk.dyn_vi && ss_need(SS_VI, ss.vi_gen == vi_gen && ss.vi_mask == pr->vi->attr_mask)) {
        ss.vi_gen = vi_gen;
        ss.vi_mask = pr->vi->attr_mask;
        rpCmdSetVertexInput(cb, cur_vi.nb, cur_vi.nb ? cur_vi.vb : NULL, cur_vi.na, cur_vi.na ? cur_vi.va : NULL);
    }
    if (rt_revz && ss_need(SS_REVZ_PC, ss.revz_pc_gen == revz_rows_gen && ss.revz_pc_layout == pr->layout)) {
        ss.revz_pc_gen = revz_rows_gen; ss.revz_pc_layout = pr->layout;
        rpCmdPushConstants(cb, pr->layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof revz_rows, revz_rows);
    }
    pp->used_s = g_exec_s, pp->seq = vk_pending_seq();  // (pipe_evict)
    uint64_t prof_td_ = prof ? SDL_GetTicksNS() : 0;
    if (prof) prof_key += prof_td_ - prof_tk_;

    // ---- depth / stencil (dynamic; without extended dynamic state the calls but the masks' do nothing - device.c - and
    // the pipeline has them, PipeKey.fx)
    if (ss_need(SS_DT, ss.dt == (VkBool32)dt)) { ss.dt = dt; rpCmdSetDepthTestEnable(cb, dt); }
    if (ss_need(SS_DW, ss.dw == dw)) { ss.dw = dw; rpCmdSetDepthWriteEnable(cb, dw); }
    if (ss_need(SS_DOP, ss.dop == dop)) { ss.dop = dop; rpCmdSetDepthCompareOp(cb, dop); }  // (EQUAL's tolerance: above)
    if (ss_need(SS_STEN, ss.sten == (VkBool32)sten)) { ss.sten = sten; rpCmdSetStencilTestEnable(cb, sten); }
    if (sten) {
        for (int f = 0; f < 2; f++) {
            VkStencilFaceFlags face = f ? VK_STENCIL_FACE_BACK_BIT : VK_STENCIL_FACE_FRONT_BIT;
            const uint32_t *v = sface[f];
            if (!ss_need(f ? SS_SFACE1 : SS_SFACE0, !memcmp(v, ss.sface[f], sizeof sface[f]))) continue;
            memcpy(ss.sface[f], v, sizeof sface[f]);
            rpCmdSetStencilOp(cb, face, (VkStencilOp)v[0], (VkStencilOp)v[1], (VkStencilOp)v[2], (VkCompareOp)v[3]);
            rpCmdSetStencilCompareMask(cb, face, v[4]);
            rpCmdSetStencilWriteMask(cb, face, v[5]);
            rpCmdSetStencilReference(cb, face, v[6]);
        }
    }
    if (ss_need(SS_BC, !memcmp(ss.bc, st.blend_color, sizeof ss.bc))) { memcpy(ss.bc, st.blend_color, sizeof ss.bc); rpCmdSetBlendConstants(cb, st.blend_color); }

    // ---- rasterizer (as above: computed before the pipeline)
    if (ss_need(SS_CULL, ss.cull == cm)) { ss.cull = cm; rpCmdSetCullMode(cb, cm); }
    if (ss_need(SS_FF, ss.ff == ff)) { ss.ff = ff; rpCmdSetFrontFace(cb, ff); }
    if (ss_need(SS_TOPO, ss.topo == tp)) { ss.topo = tp; rpCmdSetPrimitiveTopology(cb, tp); }
    if (g_vk.eds2 && ss_need(SS_PRE, ss.pre == pre)) { ss.pre = pre; rpCmdSetPrimitiveRestartEnable(cb, pre); }
    {
        float f[3] = {0, 0, 0};
        static int off = -1;
        if (off < 0) off = getenv("LARECOMP_NO_DEPTH_BIAS") != NULL;
        bool on = (st.poly[3] & 4) && !off;
        if (on) memcpy(f, st.poly_offset, sizeof f);
        {   // (diagnosis) LARECOMP_D16_BIAS_SCALE=<k>: the constant bias times k on D16 targets (the shadow maps) - a
            // driver taking D16's unit as 24-bit depth's would leave them 256 times less bias (acne along the terrain)
            static float k16 = -1;
            if (k16 < 0) k16 = getenv("LARECOMP_D16_BIAS_SCALE") ? (float)atof(getenv("LARECOMP_D16_BIAS_SCALE")) : 0;
            if (k16 > 0 && on && st.rt.depth && st.rt.depth->backend &&
                ((TexBackend *)st.rt.depth->backend)->format == VK_FORMAT_D16_UNORM) f[1] *= k16;
            // Game D16 kept as D32 or X8_D24 (textures.c depth16; Maleoon #188): scale constant bias from D16 to wider
            // format units so shadowed surfaces don't self-shadow dark (from BOTWRecomp 15d97e0c). LARECOMP_DEPTH16_BIAS=<k>.
            static float kw = -1;
            if (kw < 0) kw = getenv("LARECOMP_DEPTH16_BIAS") ? (float)atof(getenv("LARECOMP_DEPTH16_BIAS")) : 256.0f;
            if (on && st.rt.depth && st.rt.depth->backend &&
                ((TexBackend *)st.rt.depth->backend)->rs_group == RS_NONE &&
                vk_depth16_wide(st.rt.depth->format, ((TexBackend *)st.rt.depth->backend)->format)) f[1] *= kw;
        }
        {   // LARECOMP_LOG_DEPTH_BIAS=1 (diagnosis): each depth format / bias the draws use, once
            static int log = -1, n;
            static uint64_t seen[32];
            if (log < 0) log = getenv("LARECOMP_LOG_DEPTH_BIAS") != NULL;
            if (log && on && st.rt.depth && st.rt.depth->backend && n < 32) {
                uint64_t key = (uint64_t)((TexBackend *)st.rt.depth->backend)->format << 40 ^ (uint64_t)(uint32_t)(f[1] * 64) << 8 ^
                               (uint64_t)(uint32_t)(f[2] * 64);
                bool found = false;
                for (int i = 0; i < n && !found; i++) found = seen[i] == key;
                if (!found) {
                    seen[n++] = key;
                    LOG("[depthbias] guest fmt %#x %ux%u -> vk %d: constant %g slope %g clamp %g\n", st.rt.depth->format,
                        st.rt.depth->width, st.rt.depth->height, ((TexBackend *)st.rt.depth->backend)->format, f[1], f[2], f[0]);
                }
            }
        }
        if (equal_tol) { f[1] -= 8; on = true; }  // (see the EQUAL comment above: a few depth ulps nearer)
        if (g_vk.eds2 && ss_need(SS_DBE, ss.dbe == (VkBool32)on)) { ss.dbe = on; rpCmdSetDepthBiasEnable(cb, on); }
        if (rt_revz) { f[0] = -f[0]; f[1] = -f[1]; f[2] = -f[2]; }
        if (ss_need(SS_DB, !memcmp(ss.db, f, sizeof f))) { memcpy(ss.db, f, sizeof f); rpCmdSetDepthBias(cb, f[1], f[2], f[0]); }
    }

    // ---- textures first (their scales feed the widescreen decision and the rscale table), then the viewport
    float *vp = st.viewport[0];
    float zn = st.depth_range[0][0], zf = st.depth_range[0][1];
    vp_sx = pass_sx; vp_sy = pass_sy; vp_ox = 0; vp_oy = 0;
    float tint[8] = {0};  // per-draw tint (ShaderInfo.uses_tint; strength 0: untouched): no game feature sets one yet
    // fragment textures are bound before deciding the viewport (tex_sc / tex_wh), rscale depends on the decision:
    // build the vertex set now and the fragment set after the decision (stage_set fills tex_sc for stage 1).
    if (prof) prof_dyn += SDL_GetTicksNS() - prof_td_;
    PROF_T0();
#ifdef __ANDROID__
    uint64_t prof_tg_ = prof ? SDL_GetTicksNS() : 0;
    if (gcopy_mode && (pr->vi->uses_gmem_map || pr->fi->uses_gmem_map))  // (the table both stages' sets use)
        gcopy_prepare((pr->vi->uses_gmem_map ? 1u : 0u) | (pr->fi->uses_gmem_map ? 2u : 0u),
                      pr->vi->uses_gmem_store || pr->fi->uses_gmem_store);
    else if (gwin_mode && (pr->vi->uses_gmem_map || pr->fi->uses_gmem_map))
        gwin_prepare((pr->vi->uses_gmem_map ? 1u : 0u) | (pr->fi->uses_gmem_map ? 2u : 0u));
    if (prof) prof_gcopy += SDL_GetTicksNS() - prof_tg_;
#endif
    uint32_t dyn[64], ndv = 0, ndf = 0;  // (the sets' dynamic uniform buffer offsets: vertex, then fragment)
    memset(cbw_patch, 0, sizeof cbw_patch);  // (cbwin_bind fills them while the sets are written)
    VkDescriptorSet vset = stage_set(pr, pr->set_layout[0], 0, 0, pr->vi, NULL, NULL, 0, 0, 0, NULL, dyn, &ndv);
    PROF_ADD(prof_sets);
    VkDescriptorImageInfo fii[64];
    uint64_t prof_tx_ = prof ? SDL_GetTicksNS() : 0;
    for (int i = 0; i < pr->fi->ntex && i < 64; i++) {
        float sc[2]; uint32_t wh[2];
        texture_info(1, pr->fi, i, &fii[i], sc, wh);
        tex_sc[1][i][0] = sc[0]; tex_sc[1][i][1] = sc[1]; tex_wh[1][i][0] = wh[0]; tex_wh[1][i][1] = wh[1];
    }
    up_fix.sx = 0;
    {   // a scaled scene's half-size buffers brought back by nearest depth: the texel grid and step scaled (up_fix)
        static int off = -1;
        if (off < 0) off = getenv("LARECOMP_NO_UPSAMPLE_FIX") != NULL;
        bool scaled = !off && st.rt.ncolor && st.rt.color[0] && (pass_sx > 1.001f || pass_sy > 1.001f);
        if (scaled && !pr->fs_gather) {  // (the first gathered texture's slot, from the translated source: 2 + slot)
            const char *p = pr->fi->msl ? strstr(pr->fi->msl, "textureGather(t") : NULL;
            int slot = p ? atoi(p + 15) : -1;
            pr->fs_gather = slot >= 0 && slot < pr->fi->ntex && slot < 64 ? (uint8_t)(2 + slot) : 1;
        }
        int gs = scaled ? pr->fs_gather - 2 : -1;
        NvnTexture *gt = gs >= 0 && fabsf(tex_sc[1][gs][0] - pass_sx) < 0.01f * pass_sx &&
                         fabsf(tex_sc[1][gs][1] - pass_sy) < 0.01f * pass_sy ? shader_texture_object(1, &pr->fi->tex[gs]) : NULL;
        TexBackend *gb = gt ? gt->backend : NULL;
        if (gb && gt->width && gt->height) {
            up_fix.gw = st.rt.color[0]->width, up_fix.gh = st.rt.color[0]->height;
            up_fix.sx = (float)gb->width / (float)gt->width, up_fix.sy = (float)gb->height / (float)gt->height;
            up_fix.tw = gt->width, up_fix.th = gt->height, up_fix.aw = gb->width, up_fix.ah = gb->height;
            ndv = 0;  // (the vertex set again, with its constants patched)
            memset(cbw_patch, 0, sizeof cbw_patch);
            vset = stage_set(pr, pr->set_layout[0], 0, 0, pr->vi, NULL, NULL, 0, 0, 0, NULL, dyn, &ndv);
        }
    }
    if (prof) prof_tex += SDL_GetTicksNS() - prof_tx_;
    if (fabsf(pass_sx - pass_sy) > 0.01f * pass_sy && st.rt.ncolor && renderer_texture_presented(st.rt.color[0])) {
        // Draws into the swapchain image (see renderer.m): composites fill the window, UI goes in a centred 16:9 box.
        bool reads_scene = false;
        for (int i = 0; i < pr->fi->ntex && i < 64; i++)
            if ((tex_sc[1][i][0] != 1 || tex_sc[1][i][1] != 1) && tex_wh[1][i][0] == st.rt.color[0]->width &&
                tex_wh[1][i][1] == st.rt.color[0]->height)
                reads_scene = true;
        bool fullscreen_quad = r->x[2] <= 6 && st.viewport[0][0] == 0 && st.viewport[0][1] == 0 &&
                               st.viewport[0][2] >= st.rt.color[0]->width && st.viewport[0][3] >= st.rt.color[0]->height;
        bool fullscreen_fill = pr->fi->ntex == 0 && fullscreen_quad;
        if (fullscreen_quad && !reads_scene && pr->fi->ntex == 1 && (tex_sc[1][0][0] != 1 || tex_sc[1][0][1] != 1)) reads_scene = true;
        static uint64_t wide_frame = ~0ull;
        if (reads_scene) wide_frame = renderer_present_count();
        bool fade_fill = false;
        if (fullscreen_fill && st.ubuf[1][0].addr && st.ubuf[1][0].size >= 12) {
            const float *c = (const float *)(uintptr_t)st.ubuf[1][0].addr;
            bool black = c[0] < 0.01f && c[1] < 0.01f && c[2] < 0.01f, white = c[0] > 0.99f && c[1] > 0.99f && c[2] > 0.99f;
            fade_fill = black || white;
        }
        bool composite = reads_scene || fade_fill || (fullscreen_fill && wide_frame == renderer_present_count());
        if (!composite) wide_frame = ~0ull;
        if (!composite) {
            int pw, ph;
            pass_size(&pw, &ph);
            float u = fminf(pass_sx, pass_sy);
            vp_sx = vp_sy = u;
            vp_ox = (pw - st.rt.color[0]->width * u) * 0.5f;
            vp_oy = (ph - st.rt.color[0]->height * u) * 0.5f;
        }
    }
    {   // camera-attached effects sized for 16:9 are widened with the view (runtime/hle/widescreen.c)
        extern float widescreen_effect_stretch(uint64_t fs_hash);
        float k = widescreen_effect_stretch(g_cur_fs_hash);
        float vx = vp[0] * vp_sx + vp_ox, vw = vp[2] * vp_sx;
        if (k > 1.0f) { vx -= vw * (k - 1) / 2; vw *= k; }
        float vzn = rt_revz ? (1.0f - zf) : zn, vzf = rt_revz ? (1.0f - zn) : zf;
        set_viewport(vx, vp[1] * vp_sy + vp_oy, vw, vp[3] * vp_sy, vzn, vzf);
        if (g_debug_frame) {
            VkRect2D sr = scissor_rect();
            LOG("[draw]   vp %.2f %.2f %.2f %.2f (stretch %.3f, fs hash %016llx) scissor %d %d %u %u | guest sc %d %d %d %d | pass %ux%u s %.4f %.4f\n",
                vx, vp[1] * vp_sy + vp_oy, vw, vp[3] * vp_sy, k, (unsigned long long)g_cur_fs_hash, sr.offset.x, sr.offset.y,
                sr.extent.width, sr.extent.height, st.scissor[0][0], st.scissor[0][1], st.scissor[0][2], st.scissor[0][3], pass_w, pass_h,
                vp_sx, vp_sy);
        }
    }
    apply_scissor();
    float rs0[4] = {vp_sx, vp_sy, vp_ox, vp_oy};
    uint64_t prof_t1_ = prof ? SDL_GetTicksNS() : 0;
    VkDescriptorSet fset = stage_set(pr, pr->set_layout[1], 1, 1, pr->fi, rs0, tint, 0, 0, 0, fii, dyn + ndv, &ndf);
    up_fix.sx = 0;
    if (prof) prof_sets += SDL_GetTicksNS() - prof_t1_;
    VkDescriptorSet sets[2] = {vset, fset};
    // (the same sets and offsets as the previous draw - the set cache, stage_set: not bound again)
    uint32_t nd = ndv + ndf;
    if (ss_need(SS_SETS, ss.layout == pr->layout && ss.sets[0] == vset && ss.sets[1] == fset && ss.ndyn == nd &&
                       !memcmp(ss.dyn, dyn, nd * sizeof dyn[0]))) {
        ss.layout = pr->layout, ss.sets[0] = vset, ss.sets[1] = fset;
        ss.ndyn = nd;
        memcpy(ss.dyn, dyn, nd * sizeof dyn[0]);
        rpCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pr->layout, 0, 2, sets, nd, dyn);
        stat_set_binds++;
    }
    if (pr->vi->uses_gmem) gmem_note_sbuf_reads(0);
    if (pr->fi->uses_gmem) gmem_note_sbuf_reads(1);
    if (pr->vi->uses_gmem_store) vc_mark_sbufs(0), note_gmem_store(0);
    if (pr->fi->uses_gmem_store) vc_mark_sbufs(1), note_gmem_store(1);

    uint64_t prof_t2_ = prof ? SDL_GetTicksNS() : 0;
    // ---- indices (copied; the largest index bounds the vertex data copied below)
    uint32_t first = 0, count = (uint32_t)r->x[2], inst, base_inst, max_index = 0;
    int32_t base_vertex = 0;
    VkSpan ib = {0};
    VkIndexType itype_vk = VK_INDEX_TYPE_UINT32;
    uint32_t icount = 0;
    bool use_index = indexed || !native;
    const void *scan_src = NULL;  // deferred index scan (direct index buffer)
    uint32_t scan_isz = 0, scan_restart = 0;
    if (!indexed) {
        first = (uint32_t)r->x[1]; base_inst = (uint32_t)r->x[3]; inst = (uint32_t)r->x[4] ? (uint32_t)r->x[4] : 1;
        max_index = first + count;
        if (!native) {
            uint32_t *e = expand_indices(mode, count, NULL, 0, first, &icount);
            ib = vk_transient_copy(e, (uint64_t)icount * 4 + 4, 4);
            free(e);
        }
    } else {
        uint32_t itype = (uint32_t)r->x[1];
        uint64_t iaddr = r->x[3];
        base_vertex = (int32_t)r->x[4];
        base_inst = (uint32_t)r->x[5];
        inst = (uint32_t)r->x[6] ? (uint32_t)r->x[6] : 1;
        const void *src = (const void *)(uintptr_t)iaddr;
        uint32_t restart = st.prim_restart ? st.restart_index : 0xFFFFFFFFu;
        static int rewrite_on = -1;  // (LARECOMP_NO_RESTART_REWRITE=1: the indices as they are, as before)
        if (rewrite_on < 0) rewrite_on = !getenv("LARECOMP_NO_RESTART_REWRITE");
        uint32_t ones = itype == 1 ? 0xFFFFu : 0xFFFFFFFFu;
        bool rewrite = rewrite_on && st.prim_restart && native && itype != 0 &&
                       (mode == 0 || mode == 1 || mode == 4 || restart != ones);
        if (rewrite) {
            uint32_t isz = itype == 1 ? 2 : 4;
            itype_vk = itype == 1 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
            ib = restart_rewrite(src, isz, count, (uint32_t)mode, restart, &icount, &max_index);
            static int nlog;
            if (nlog++ < 12)
                LOG("[vk] primitive restart rewritten: mode %u, %u-bit indices, restart %#x: %u -> %u indices\n", (uint32_t)mode,
                    isz * 8, restart, count, icount);
        } else if (native && itype != 0) {
            uint32_t isz = itype == 1 ? 2 : 4;
            itype_vk = itype == 1 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
            icount = count;
            if (iaddr % isz == 0 && guest_direct(iaddr, (uint64_t)count * isz, &ib.buf, &ib.off)) {
                scan_src = src; scan_isz = isz; scan_restart = restart;  // max_index only if a stream gets copied
            } else {
                ib = vk_transient_copy(src, (uint64_t)count * isz + 4, 4);
#ifdef __ANDROID__
                // (no primitive restart - most draws: a plain maximum, which the compiler vectorizes; the scalar
                // loop with the restart test was ~9% of the render thread in the copy mode, every indexed draw)
                if (!st.prim_restart) {
                    uint32_t m = 0;
                    if (isz == 2) { const uint16_t *s = src; for (uint32_t i = 0; i < count; i++) m = s[i] > m ? s[i] : m; }
                    else { const uint32_t *s = src; for (uint32_t i = 0; i < count; i++) m = s[i] > m ? s[i] : m; }
                    if (m > max_index) max_index = m;
                } else
#endif
                if (isz == 2) { const uint16_t *s = src; for (uint32_t i = 0; i < count; i++) if (s[i] > max_index && s[i] != (uint16_t)restart) max_index = s[i]; }
                else { const uint32_t *s = src; for (uint32_t i = 0; i < count; i++) if (s[i] > max_index && s[i] != restart) max_index = s[i]; }
            }
        } else if (native) {  // 8-bit indices: widen to 16
            ib = vk_transient((uint64_t)count * 2 + 4, 4);
            uint16_t *w = ib.ptr;
            const uint8_t *s = src;
            for (uint32_t i = 0; i < count; i++) { w[i] = s[i] == 0xFF && st.prim_restart ? 0xFFFF : s[i]; if (s[i] > max_index && w[i] != 0xFFFF) max_index = s[i]; }
            itype_vk = VK_INDEX_TYPE_UINT16;
            icount = count;
            if (rewrite_on && st.prim_restart && (mode == 0 || mode == 1 || mode == 4))  // (a list: restart_rewrite)
                ib = restart_rewrite(w, 2, count, (uint32_t)mode, 0xFFFF, &icount, &max_index);
        } else {
            uint32_t *e = expand_indices(mode, count, src, (int)itype, 0, &icount);
            for (uint32_t i = 0; i < icount; i++) if (e[i] > max_index) max_index = e[i];
            ib = vk_transient_copy(e, (uint64_t)icount * 4 + 4, 4);
            free(e);
        }
        if (!scan_src) {
            max_index += 1;
            if (base_vertex > 0) max_index += (uint32_t)base_vertex;
        }
    }
    if (use_index && ss_need(SS_IB, ss.ib == ib.buf && ss.io == ib.off && ss.it == itype_vk)) {
        ss.ib = ib.buf; ss.io = ib.off; ss.it = itype_vk;
        rpCmdBindIndexBuffer(cb, ib.buf, ib.off, itype_vk);
    }

    // ---- vertex streams: the range this draw can read, copied once per submission
    uint32_t used_streams = g_vk.dyn_vi ? cur_vi.used_streams : pp->k.used_streams;  // (from BOTWRecomp 8146cfa)
    const uint32_t *vi_strides = g_vk.dyn_vi ? cur_vi.stride : pp->k.stride;
    const uint32_t *vi_divisors = g_vk.dyn_vi ? cur_vi.divisor : pp->k.divisor;
    int zero_slot = !g_vk.dyn_vi && pp->k.divisor[ZERO_BINDING] ? (int)pp->k.divisor[ZERO_BINDING] - 1 : ZERO_BINDING;  // (PipeKey)
    static int div_expand = -1;  // (M08, vk_divisor_expand: LARECOMP_VK_DIVISOR_EXPAND=1)
    if (div_expand < 0) {
        div_expand = getenv("LARECOMP_VK_DIVISOR_EXPAND") && atoi(getenv("LARECOMP_VK_DIVISOR_EXPAND"));
        if (div_expand) LOG("[vk] instance divisors the driver lacks: streams expanded per draw (LARECOMP_VK_DIVISOR_EXPAND)\n");
    }
    for (int s = 0; s < 17; s++) {
        if (!(used_streams & (1u << s))) continue;
        VkSpan sp = {0};
        uint32_t want_div = 0;  // (M08) the divisor this stream asks for where its pipeline reads it with 1 (approximated)
        if (div_expand && s < 16) {
            if (g_vk.dyn_vi) want_div = cur_vi.approx_mask >> s & 1 ? cur_vi.want[s] : 0;
            else if (s < (int)st.nstream && pp->k.stride[s] && pp->k.divisor[ZERO_BINDING] != (uint32_t)s + 1 &&
                     st.stream[s][1] > 1 && pp->k.divisor[s] != st.stream[s][1])
                want_div = st.stream[s][1];  // (the bound pipeline's own key: the last key built may be another's)
        }
        uint64_t exp_bytes = want_div > 1 && vi_strides[s] && st.vbuf[s].addr && st.vbuf[s].size && s != zero_slot
                                 ? ((uint64_t)base_inst + inst) * vi_strides[s] : 0;
        if (exp_bytes > (4u << 20)) exp_bytes = 0;  // (larger: the approximation, as before)
#ifdef __ANDROID__
        if (exp_bytes) {
            // Expanded on the CPU, from what the CPU sees while the draw is recorded: not a stream the GPU wrote (shader
            // stores, buffer copies still to land) or reads in place from the heap, where it may be newer by then
            uint64_t a = st.vbuf[s].addr, n = vk_divisor_reach(vi_strides[s], want_div, base_inst, inst);
            VkBuffer xb;
            VkDeviceSize xo;
            if (n > st.vbuf[s].size) n = st.vbuf[s].size;
            if ((bcopy_npend && bcopy_pending(a, a + n)) || gres_vertex(a, n, &xb, &xo) ||
                (!gcopy_mode && gmem_buf && a >= HEAP_BASE && a + n <= HEAP_BASE + gmem_size)) {
                if (div_expand_gpu++ == 0)
                    LOG("[vk] instance divisor %u: stream %d not expanded - the GPU's data (fs %016llx)\n", want_div, s,
                        (unsigned long long)g_cur_fs_hash);
                exp_bytes = 0;
            }
        }
#endif
        if (s == zero_slot) {
            static const float zero[4] = {0, 0, 0, 1};
            sp = vk_transient_copy(zero, 16, 16);
        } else if (exp_bytes) {  // (M08: the stream every want_div-th instance, expanded)
            sp = vk_transient(exp_bytes + 256, 16);  // (+256: attributes past the last element's stride read zeros, as "need")
            vk_divisor_expand((const uint8_t *)(uintptr_t)st.vbuf[s].addr, st.vbuf[s].size, vi_strides[s], want_div, base_inst, inst,
                              (uint8_t *)sp.ptr);
            memset((uint8_t *)sp.ptr + exp_bytes, 0, 256);
            if (div_draws_expanded++ == 0)
                LOG("[vk] instance divisor %u: stream %d (stride %u) expanded for a draw of %u instances from %u (%llu bytes, fs %016llx)\n",
                    want_div, s, vi_strides[s], inst, base_inst, (unsigned long long)exp_bytes, (unsigned long long)g_cur_fs_hash);
        } else {
            Range v = st.vbuf[s];
            VkBuffer dbuf;
            VkDeviceSize doff;
            // A draw that reads past the stream's bound size (BOTW's lens streaks: a 4-vertex strip over 16-byte
            // streams, one vertex's worth, the corners from the vertex index) reads zeros there on the Switch; bound
            // directly, the heap past the stream (the next buffers' data) bent the quad into a hard-edged band.
            uint64_t reach = 0;
            if (vi_strides[s] && !use_index)
                reach = vi_divisors[s] ? vk_divisor_reach(vi_strides[s], vi_divisors[s], base_inst, inst)
                                     : ((uint64_t)first + count) * vi_strides[s];
            if (v.addr && v.size && reach > v.size && reach <= (1u << 20)) {
                sp = vk_transient(reach, 16);
                memcpy(sp.ptr, (const void *)(uintptr_t)v.addr, v.size);
                memset((uint8_t *)sp.ptr + v.size, 0, reach - v.size);
                VkDeviceSize zoff = sp.off;
                if (!(ss_on && (ss.vb_known >> s & 1) && ss.vb[s] == sp.buf && ss.vo[s] == zoff)) {
                    ss.vb[s] = sp.buf; ss.vo[s] = zoff; ss.vb_known |= 1u << s;
                    rpCmdBindVertexBuffers(cb, (uint32_t)s, 1, &sp.buf, &zoff);
                }
                continue;
            }
            {   // LARECOMP_LOG_VREACH=1 (diagnosis): indexed draws whose largest index reads past a stream's bound size
                static int on = -1, nlog;
                if (on < 0) on = getenv("LARECOMP_LOG_VREACH") != NULL;
                if (on && use_index && vi_strides[s] && !vi_divisors[s] && v.size && nlog < 60) {
                    uint32_t m = 0;
                    if (scan_src) {
                        if (scan_isz == 2) { const uint16_t *q = scan_src; for (uint32_t i = 0; i < icount; i++) if (q[i] > m && q[i] != (uint16_t)scan_restart) m = q[i]; }
                        else { const uint32_t *q = scan_src; for (uint32_t i = 0; i < icount; i++) if (q[i] > m && q[i] != scan_restart) m = q[i]; }
                        m += base_vertex > 0 ? (uint32_t)base_vertex : 0;
                    } else m = max_index ? max_index - 1 : 0;
                    if ((uint64_t)(m + 1) * vi_strides[s] > v.size) {
                        nlog++;
                        LOG("[vk] vertex reach: fs %016llx stream %d stride %u size %llu: index %u reads to %llu (frame %llu)\n",
                            (unsigned long long)g_cur_fs_hash, s, vi_strides[s], (unsigned long long)v.size, m,
                            (unsigned long long)(m + 1) * vi_strides[s], (unsigned long long)renderer_present_count());
                    }
                }
            }
            if (v.addr && v.size && guest_direct(v.addr, v.size, &dbuf, &doff)) {
                if (ss_on && (ss.vb_known >> s & 1) && ss.vb[s] == dbuf && ss.vo[s] == doff) continue;
                ss.vb[s] = dbuf; ss.vo[s] = doff; ss.vb_known |= 1u << s;
                rpCmdBindVertexBuffers(cb, (uint32_t)s, 1, &dbuf, &doff);
                continue;
            }
            if (scan_src) {  // copying after all: the index scan bounds the copy
                if (scan_isz == 2) { const uint16_t *q = scan_src; for (uint32_t i = 0; i < icount; i++) if (q[i] > max_index && q[i] != (uint16_t)scan_restart) max_index = q[i]; }
                else { const uint32_t *q = scan_src; for (uint32_t i = 0; i < icount; i++) if (q[i] > max_index && q[i] != scan_restart) max_index = q[i]; }
                max_index += 1;
                if (base_vertex > 0) max_index += (uint32_t)base_vertex;
                scan_src = NULL;
            }
            uint64_t stride = vi_strides[s], need;
            if (!stride) need = 256;
            else if (vi_divisors[s]) need = vk_divisor_reach((uint32_t)stride, vi_divisors[s], base_inst, inst) + 256;
            else need = (uint64_t)max_index * stride + 256;
            if (v.size && need > v.size) need = v.size;
            if (!v.addr) { static const uint8_t zero[256]; sp = vk_transient_copy(zero, 256, 16); }
            else {
#ifdef __ANDROID__
                // The bound stream may cover an entire pool and cross placed
                // chunks. The range actually reached by this draw can still fit.
                if (vk_vamm_buffer(v.addr, need ? need : 16, &dbuf, &doff))
                    sp = (VkSpan){dbuf, doff, NULL};
                else if (gres_vertex(v.addr, need ? need : 16, &dbuf, &doff))  // (stored by a shader: the arena's slot)
                    sp = (VkSpan){dbuf, doff, NULL};
                else
#endif
                    sp = guest_copy(v.addr, need ? need : 16, GC_VTX);
            }
        }
        VkDeviceSize off = sp.off;
        if (ss_on && (ss.vb_known >> s & 1) && ss.vb[s] == sp.buf && ss.vo[s] == off) continue;
        ss.vb[s] = sp.buf; ss.vo[s] = off; ss.vb_known |= 1u << s;
        rpCmdBindVertexBuffers(cb, (uint32_t)s, 1, &sp.buf, &off);
    }

    if (prof) prof_vtx += SDL_GetTicksNS() - prof_t2_;
    if (g_debug_frame) {  // LARECOMP_LOG_DRAWS=1: the debug frame's draws - shaders, vertex layout, the vertex stage's cbufs
        static int on = -1;
        if (on < 0) on = getenv("LARECOMP_LOG_DRAWS") != NULL;
        if (on) {
            char b[1024];
            int n = snprintf(b, sizeof b, "[draw] pass %d fs %016llx vs %llx %s %u inst %u bv %d |", debug_pass_no,
                             (unsigned long long)g_cur_fs_hash, (unsigned long long)pr->code[0], use_index ? "idx" : "n",
                             use_index ? icount : count, inst, base_vertex);
            for (int i = 0; i < 32 && n < (int)sizeof b - 40; i++)
                if ((g_vk.dyn_vi ? cur_vi.attr_mask : pp->k.attr_mask) >> i & 1) {
                    uint32_t a = i < st.nattrib ? st.attrib[i] : 0;
                    int sb = g_vk.dyn_vi ? 0 : (int)pp->k.attr_bind[i];
                    if (g_vk.dyn_vi) for (uint32_t q = 0; q < cur_vi.na; q++) if (cur_vi.va[q].location == (uint32_t)i) sb = (int)cur_vi.va[q].binding;
                    n += snprintf(b + n, sizeof b - n, " a%d:%02x@s%d+%u/%u", i, a & 0xFF, sb, a >> 13,
                                  sb < 16 ? vi_strides[sb] : 0);
                }
            n += snprintf(b + n, sizeof b - n, " | vs cb");
            for (int k = 0; k < 18 && n < (int)sizeof b - 24; k++)
                if (st.ubuf[0][k].size) n += snprintf(b + n, sizeof b - n, " %d:%llu", k, (unsigned long long)st.ubuf[0][k].size);
            // the fragment shader's textures: address, size, and how many frames ago a draw last rendered into them
            n += snprintf(b + n, sizeof b - n, " | fs tex");
            for (int k = 0; pr->fi && k < pr->fi->ntex && n < (int)sizeof b - 48; k++) {
                NvnTexture *t = shader_texture_object(1, &pr->fi->tex[k]);
                TexBackend *tb = t ? t->backend : NULL;
                if (!t) { n += snprintf(b + n, sizeof b - n, " -"); continue; }
                n += snprintf(b + n, sizeof b - n, " %llx:%ux%u", (unsigned long long)t->addr, t->width, t->height);
                if (tb && tb->rt_frame)
                    n += snprintf(b + n, sizeof b - n, "@%lld", (long long)renderer_present_count() - (long long)(tb->rt_frame - 1));
            }
            LOG("%s\n", b);
        }
    }
    if (g_debug_frame && sweep_want()) {  // LARECOMP_DEBUG_SWEEP: this frame's draw of the pass left out
        static uint64_t first = ~0ull, frame = ~0ull;
        static int last_pass = -1, n;
        uint64_t f = renderer_present_count();
        if (first == ~0ull) first = f;
        if (frame != f) frame = f, sweep_pass = last_pass = -1;
        if (debug_pass_no != last_pass) {
            last_pass = debug_pass_no, n = 0;
            if (sweep_pass < 0 && g_cur_fs_hash == sweep_want()) sweep_pass = debug_pass_no;
        }
        if (sweep_pass == debug_pass_no && (uint64_t)n++ + 1 == f - first) {
            LOG("[sweep] frame %llu: draw %d of pass %d left out (fs %016llx vs %llx, %u)\n", (unsigned long long)f, n - 1,
                debug_pass_no, (unsigned long long)g_cur_fs_hash, (unsigned long long)pr->code[0], use_index ? icount : count);
            return;
        }
    }
    // ---- draw
    {   // (vk_divisor.h) draws reading a stream every n-th instance: as asked, approximated, or from a firstInstance the
        // driver may not offset there (supportsNonZeroFirstInstance false). No indirect draws reach Vulkan: NVN's are not
        // done (CMD_DRAW_*_INDIRECT, logged).
        uint32_t dm = g_vk.dyn_vi ? cur_vi.div_mask : key_div_mask, am = g_vk.dyn_vi ? cur_vi.approx_mask : key_div_approx;
        if (dm | am) {
            div_draws++;
            if (am) div_draws_approx++;
            if (dm && !vk_divisor_first_ok(&g_vk.divisor_caps, 2, base_inst) && div_draws_first++ == 0)
                LOG("[vk] instance divisor: a draw from firstInstance %u (fs %016llx, frame %llu) - the driver does not promise "
                    "a non-zero one with a divisor above 1 (supportsNonZeroFirstInstance)\n", base_inst,
                    (unsigned long long)g_cur_fs_hash, (unsigned long long)renderer_present_count());
        }
    }
    if (dl_each()) {  // (LARECOMP_VK_DEVLOST_TRACE=2: which draws the pass that hung had - the Lightroots, #214)
        NvnTexture *t0 = pr->fi && pr->fi->ntex ? shader_texture_object(1, &pr->fi->tex[0]) : NULL;
        dl_note("  draw fs %016llx vs %llx %s%u x%u, %d tex, first %ux%u f%#x", (unsigned long long)g_cur_fs_hash,
                (unsigned long long)pr->code[0], use_index ? "i" : "v", use_index ? icount : count, inst,
                pr->fi ? pr->fi->ntex : 0, t0 ? t0->width : 0, t0 ? t0->height : 0, t0 ? t0->format : 0);
    }
    if (!use_index) rpCmdDraw(cb, count, inst, first, base_inst);
    else rpCmdDrawIndexed(cb, icount, inst, 0, base_vertex, base_inst);
    if (g_debug_frame) pick_after_draw();
    pass_written |= draw_w;
    stat_draws++;
    cum_draws++;
    if (g_gpuprof_frame && gp_n) {
        if (!gp_draws[gp_n - 1]) {  // first draw of the row: its fragment shader hash
            size_t l = strlen(gp_label[gp_n - 1]);
            snprintf(gp_label[gp_n - 1] + l, sizeof gp_label[0] - l, ", first fs %016llx", (unsigned long long)g_cur_fs_hash);
        }
        gp_draws[gp_n - 1]++;
#ifdef __ANDROID__
        static int per_draw = -1;
        if (per_draw < 0) per_draw = getenv("LARECOMP_GPUPROF_DRAWS") != NULL;
        if (per_draw)
            gp_mark(cb, "draw vs %llx fs %llx n %u inst %u%s", (unsigned long long)pr->code[0], (unsigned long long)pr->code[1],
                    use_index ? icount : count, inst, use_index ? " idx" : "");
#endif
    }
}

// LARECOMP_REC=1 (diagnosis, #76): the last frames' draws, clears, copies and pass starts in a ring - each one's color
// target and up to three of its fragment stage's textures, and whether those are GPU images (drawn) or bytes uploaded
// from memory - written to <LARECOMP_DEBUG_DIR>/rec_<frame>.txt when LARECOMP_WATCH_DEBUG fires (the watched texture
// becomes a render target: a menu opening). The menus' black background is decided before that point, in the frame
// before or in the opening one's first passes, which a debug frame that starts there never shows.
typedef struct {
    uint64_t frame;
    uint8_t kind;  // 0 draw, 1 clear, 2 copy (src in t[0], dst as the target), 3 pass start
    uint8_t n;     // textures in t[]
    uint8_t rgpu, rup;  // the target's backend: drawn by the GPU, uploaded from memory
    uint32_t rw, rh, rf;
    uint64_t ra, code;  // the target's address; draws: the fragment shader's code address; clears: index (or ~0: depth)
    struct { uint64_t a; uint32_t w, h, f; uint8_t gpu, up; } t[3];
} RecEnt;
enum { REC_N = 16384 };
static RecEnt *rec_ring;
static uint64_t rec_pos;
static bool rec_on(void) {
    static int on = -1;
    if (on < 0) {
        on = getenv("LARECOMP_REC") && atoi(getenv("LARECOMP_REC")) != 0;
        if (on) rec_ring = calloc(REC_N, sizeof *rec_ring), on = rec_ring != NULL;
    }
    return on;
}
static RecEnt *rec_new(int kind, const NvnTexture *rt) {
    RecEnt *e = &rec_ring[rec_pos++ % REC_N];
    memset(e, 0, sizeof *e);
    e->frame = renderer_present_count();
    e->kind = (uint8_t)kind;
    if (rt) {
        const TexBackend *b = rt->backend;
        e->ra = rt->addr, e->rw = rt->width, e->rh = rt->height, e->rf = rt->format;
        e->rgpu = b && b->gpu_owned, e->rup = b && b->uploaded;
    }
    return e;
}
static void rec_tex(RecEnt *e, const NvnTexture *t) {
    if (!t || e->n >= 3) return;
    const TexBackend *b = t->backend;
    e->t[e->n].a = t->addr, e->t[e->n].w = t->width, e->t[e->n].h = t->height, e->t[e->n].f = t->format;
    e->t[e->n].gpu = b && b->gpu_owned, e->t[e->n].up = b && b->uploaded;
    e->n++;
}
static void rec_draw(Prog *pr) {
    if (!rec_on()) return;
    RecEnt *e = rec_new(0, st.rt.ncolor ? st.rt.color[0] : st.rt.depth);
    e->code = pr->code[1];
    for (int i = 0; i < pr->fi->ntex && e->n < 3; i++) rec_tex(e, shader_texture_object(1, &pr->fi->tex[i]));
}
static void rec_clear(int index) {
    if (!rec_on()) return;
    RecEnt *e = rec_new(1, index >= 0 && index < st.rt.ncolor ? st.rt.color[index] : st.rt.depth);
    e->code = index >= 0 ? (uint64_t)index : ~0ull;
}
static void rec_copy(const NvnTexture *src, const NvnTexture *dst) {
    if (!rec_on()) return;
    rec_tex(rec_new(2, dst), src);
}
static void rec_pass(uint32_t ncleared) {
    if (!rec_on()) return;
    RecEnt *e = rec_new(3, st.rt.ncolor ? st.rt.color[0] : st.rt.depth);
    e->code = ncleared;
}
static void rec_dump(void) {
    if (!rec_on() || !getenv("LARECOMP_DEBUG_DIR")) return;
    char path[512];
    uint64_t now = renderer_present_count();
    snprintf(path, sizeof path, "%s/rec_%llu.txt", getenv("LARECOMP_DEBUG_DIR"), (unsigned long long)now);
    FILE *f = fopen(path, "w");
    if (!f) return;
    static const char *const kinds[] = {"draw", "clear", "copy", "pass"};
    uint64_t from = rec_pos > REC_N ? rec_pos - REC_N : 0;
    for (uint64_t i = from; i < rec_pos; i++) {
        const RecEnt *e = &rec_ring[i % REC_N];
        if (e->frame + 2 < now) continue;  // (the opening frame and the two before it)
        fprintf(f, "f%llu %s rt %ux%u f%#x @%llx%s%s", (unsigned long long)e->frame, kinds[e->kind], e->rw, e->rh, e->rf,
                (unsigned long long)e->ra, e->rgpu ? " gpu" : "", e->rup ? " up" : "");
        if (e->kind == 0) fprintf(f, " fs %llx", (unsigned long long)e->code);
        if (e->kind == 1) fprintf(f, e->code == ~0ull ? " depth" : " color %llu", (unsigned long long)e->code);
        if (e->kind == 3) fprintf(f, " cleared-by-load %llu", (unsigned long long)e->code);
        for (int k = 0; k < e->n; k++)
            fprintf(f, " | %s %ux%u f%#x @%llx%s%s", e->kind == 2 ? "src" : "tex", e->t[k].w, e->t[k].h, e->t[k].f,
                    (unsigned long long)e->t[k].a, e->t[k].gpu ? " gpu" : "", e->t[k].up ? " up" : "");
        fputc('\n', f);
    }
    fclose(f);
    LOG("[rec] %s written\n", path);
}

static void debug_draw(Prog *pr, CmdRec *r, bool indexed) {
    LOG("[draw] %s inst %llu mode %llu count %llu prog vs=%llx fs=%llx | vs cb %#x fs cb %#x | rt %d", indexed ? "e" : "a",
        (unsigned long long)(indexed ? r->x[6] : r->x[4]), (unsigned long long)r->x[0], (unsigned long long)r->x[2],
        (unsigned long long)st.program->stages[0].code_addr, (unsigned long long)st.program->stages[1].code_addr,
        pr->vi->cbuf_mask, pr->fi->cbuf_mask, st.rt.ncolor);
    for (int i = 0; i < st.rt.ncolor; i++)
        if (st.rt.color[i]) LOG(" %ux%u/f%#x@%llx(%p)", st.rt.color[i]->width, st.rt.color[i]->height, st.rt.color[i]->format,
                                (unsigned long long)st.rt.color[i]->addr, (void *)st.rt.color[i]);
    if (st.rt.depth) LOG(" d%#x %p", st.rt.depth->format, (void *)st.rt.depth);
    LOG(" | vp %.0f %.0f %.0f %.0f | attrs %#x blend %#x ds %02x%02x%02x poly %02x%02x chmask %08x\n", st.viewport[0][0], st.viewport[0][1],
        st.viewport[0][2], st.viewport[0][3], pr->vi->attr_mask, st.color_state[0], st.ds[0], st.ds[1], st.ds[2], st.poly[0], st.poly[1],
        st.channel_mask);
    if (st.color_state[0] & 1)  // (target 0's blend: srcC dstC srcA dstA eqC eqA, as BlendState stores them)
        LOG("[draw]   blend0 %u %u %u %u eq %u %u color %.3f %.3f %.3f %.3f\n", st.blend[0][1], st.blend[0][2],
            st.blend[0][3], st.blend[0][4], st.blend[0][5], st.blend[0][6], st.blend_color[0], st.blend_color[1],
            st.blend_color[2], st.blend_color[3]);
    if (getenv("LARECOMP_DEBUG_TEXSTATE"))  // vertex attributes: guest format, stream, offset, stride
        for (int i = 0; i < 16; i++)
            if (pr->vi->attr_mask & (1u << i)) {
                uint32_t a = i < st.nattrib ? st.attrib[i] : 0;
                uint32_t sn = (a >> 8) & 0x1F;
                LOG("[draw]   attr%d: fmt %#x stream %u off %u stride %u divisor %u buffer %llx size %llu\n", i, a & 0xFF, sn, a >> 13,
                    sn < (uint32_t)st.nstream ? st.stream[sn][0] : 0, sn < (uint32_t)st.nstream ? st.stream[sn][1] : 0,
                    sn < 16 ? (unsigned long long)st.vbuf[sn].addr : 0ull, sn < 16 ? (unsigned long long)st.vbuf[sn].size : 0ull);
            }
    {   // (LARECOMP_DUMP_CBUF_FS + LARECOMP_DEBUG_DIR: those draws' vertex streams too, <dir>/vb_<fs>_<frame>_<n>_s<stream>.bin)
        const char *want = g_debug_frame ? getenv("LARECOMP_DUMP_CBUF_FS") : NULL, *dir = getenv("LARECOMP_DEBUG_DIR");
        static int ndraw;
        bool hit = false;
        for (const char *e = want; e && *e && !hit;) {
            char *end;
            hit = strtoull(e, &end, 16) == g_cur_fs_hash;
            if (end == e) break;
            e = end;
            while (*e == '+' || *e == ',') e++;
        }
        if (hit && dir && ndraw < 32) {
            for (int sn = 0; sn < 16 && sn < st.nstream; sn++) {
                if (!st.vbuf[sn].addr || !st.vbuf[sn].size || st.vbuf[sn].size > (16u << 20)) continue;
                char path[1100];
                snprintf(path, sizeof path, "%s/vb_%016llx_%llu_%d_s%d.bin", dir, (unsigned long long)g_cur_fs_hash,
                         (unsigned long long)renderer_present_count(), ndraw, sn);
                FILE *fp = fopen(path, "wb");
                if (fp) { fwrite((const void *)(uintptr_t)st.vbuf[sn].addr, 1, st.vbuf[sn].size, fp); fclose(fp); }
            }
            LOG("[draw]   (vertex streams dumped as draw %d)\n", ndraw);
            if (indexed) {  // (and the indices: <dir>/ib_<fs>_<frame>_<n>.bin - a shader that builds its vertices from the index)
                uint32_t isz = r->x[1] == 0 ? 1 : r->x[1] == 1 ? 2 : 4;
                char path[1100];
                snprintf(path, sizeof path, "%s/ib_%016llx_%llu_%d.bin", dir, (unsigned long long)g_cur_fs_hash,
                         (unsigned long long)renderer_present_count(), ndraw);
                FILE *fp = fopen(path, "wb");
                if (fp) { fwrite((const void *)(uintptr_t)r->x[3], 1, (size_t)r->x[2] * isz, fp); fclose(fp); }
                LOG("[draw]   (indices: %u bytes each, base vertex %d, base instance %u)\n", isz, (int32_t)r->x[4], (uint32_t)r->x[5]);
            }
            // LARECOMP_DUMP_CBUF_PTR=<cbuf>:<hex size>: the game memory a 64-bit pointer at the start of that vertex-stage
            // constant buffer points at (TOTK's terrain reads its patch tables through one), <dir>/gm_<address>.bin - each
            // address once
            const char *pe = getenv("LARECOMP_DUMP_CBUF_PTR");
            unsigned pk = 0, psize = 0;
            if (pe && sscanf(pe, "%u:%x", &pk, &psize) == 2 && pk >= 3 && pk < 21 && st.ubuf[0][pk - 3].addr && psize) {
                static uint64_t done[8];
                static int ndone;
                uint64_t p;
                memcpy(&p, (const void *)(uintptr_t)st.ubuf[0][pk - 3].addr, 8);
                bool seen = false;
                for (int i = 0; i < ndone; i++) seen |= done[i] == p;
                if (!seen && ndone < 8 && p >= 0x340000000ull && p + psize <= 0x410000000ull) {
                    done[ndone++] = p;
                    char path[1100];
                    snprintf(path, sizeof path, "%s/gm_%llx.bin", dir, (unsigned long long)p);
                    FILE *fp = fopen(path, "wb");
                    if (fp) { fwrite((const void *)(uintptr_t)p, 1, psize, fp); fclose(fp); }
                    LOG("[draw]   (game memory %llx + %#x dumped)\n", (unsigned long long)p, psize);
                }
            }
            ndraw++;
        }
    }
    if (getenv("LARECOMP_DEBUG_DATA")) {  // vertex streams 0-1 and fragment cbufs: the first floats
        LOG("[draw]   depth range %.9g %.9g offset enables %#x factor %.9g units %.9g clamp %.9g\n",
            st.depth_range[0][0], st.depth_range[0][1], st.poly[3], st.poly_offset[0], st.poly_offset[1], st.poly_offset[2]);
        for (int c = 0; c < 18; c++) {
            if (!((pr->vi->cbuf_mask >> c) & 1)) continue;
            Range r = c >= 3 ? st.ubuf[0][c - 3] : (Range){0, 0};
            if (c == 1) r = (Range){st.program->stages[0].code_addr + st.program->stages[0].const_offset,
                                  st.program->stages[0].const_size};
            if (!r.addr) continue;
            const float *u = (const float *)(uintptr_t)r.addr;
            LOG("[draw]   vcb%d %llx size %u:", c, (unsigned long long)r.addr, (unsigned)r.size);
            for (int k = 0; k < 160 && k * 4 < (int)r.size; k++) LOG(" %.9g", u[k]);
            LOG("\n");
        }
        for (int s = 0; s < 2; s++) {
            if (!st.vbuf[s].addr) continue;
            const float *v = (const float *)(uintptr_t)st.vbuf[s].addr;
            LOG("[draw]   vbuf%d %llx size %llu:", s, (unsigned long long)st.vbuf[s].addr, (unsigned long long)st.vbuf[s].size);
            for (int k = 0; k < 16; k++) LOG(" %.4g", v[k]);
            LOG("\n");
        }
        for (int k = 0; k < 4; k++)  // the vertex stage's storage buffers (LDG / STG through driver cb0 0x110..)
            if (st.sbuf[0][k].addr) {
                const uint32_t *u = (const uint32_t *)(uintptr_t)st.sbuf[0][k].addr;
                LOG("[draw]   vsbuf%d %llx size %llu:", k, (unsigned long long)st.sbuf[0][k].addr, (unsigned long long)st.sbuf[0][k].size);
                for (int j = 0; j < 32 && j * 4 < (int)st.sbuf[0][k].size; j++) LOG(" %08x", u[j]);
                LOG("\n");
            }
        for (int c = 0; c < 18; c++) {
            if (!((pr->fi->cbuf_mask >> c) & 1)) continue;
            Range r = c >= 3 ? st.ubuf[1][c - 3] : (Range){0, 0};  // (hardware bank c: ubuf[c - 3]; 1: the shader's own)
            if (c == 1) r = (Range){st.program->stages[1].code_addr + st.program->stages[1].const_offset,
                                  st.program->stages[1].const_size};
            if (!r.addr) continue;
            const float *u = (const float *)(uintptr_t)r.addr;
            LOG("[draw]   fcb%d %llx size %u:", c, (unsigned long long)r.addr, (unsigned)r.size);
            for (int k = 0; k < 96 && k * 4 < (int)r.size; k++) LOG(" %.6g", u[k]);
            LOG("\n");
        }
    }
    for (int i = 0; i < pr->vi->ntex && i < 64 && getenv("LARECOMP_DEBUG_TEXSTATE"); i++) {  // vertex textures
        NvnTexture *t = shader_texture_object(0, &pr->vi->tex[i]);
        const TexBackend *b = t ? (const TexBackend *)t->backend : NULL;
        if (!t) { LOG("[draw]   vtex%d: none\n", i); continue; }
        uint64_t n = t->layout.fmt && t->addr ? tegra_total_size(&t->layout) : 0, nz = 0;
        for (uint64_t k = 0; k < n; k += 64) nz += ((const uint8_t *)(uintptr_t)t->addr)[k] != 0;
        LOG("[draw]   vtex%d: %p %ux%ux%u f%#x target %u flags %#x addr %llx: image %d gpu_owned %d uploaded %d dynamic %d, guest nonzero %llu/%llu\n",
            i, (void *)t, t->width, t->height, t->depth, t->format, t->target, t->flags, (unsigned long long)t->addr, b != NULL,
            b ? b->gpu_owned : 0, b ? b->uploaded : 0, b ? b->dynamic : 0, (unsigned long long)nz, (unsigned long long)(n + 63) / 64);
    }
    for (int i = 0; i < pr->fi->ntex && i < 64; i++) {  // fragment textures: guest size / format, allocation, scale
        NvnTexture *t = shader_texture_object(1, &pr->fi->tex[i]);
        const TexBackend *b = t ? (const TexBackend *)t->backend : NULL;
        if (!t) {
            const ShaderTexture *stx = &pr->fi->tex[i];
            int slot = ((int)stx->handle_offset - 0x20) / 8;
            uint64_t h = shader_texture_handle(1, stx);
            LOG("[draw]   tex%d: none (handle offset %#x slot %d bindless %d c%u[%#x] (ubuf %llx size %llu) handle %llx, pool %d entries, type %d)\n",
                i, stx->handle_offset, slot, stx->bindless, stx->bindless_cbuf, stx->bindless_offset,
                stx->bindless_cbuf >= 3 && stx->bindless_cbuf < 21 ? (unsigned long long)st.ubuf[1][stx->bindless_cbuf - 3].addr : 0ull,
                stx->bindless_cbuf >= 3 && stx->bindless_cbuf < 21 ? (unsigned long long)st.ubuf[1][stx->bindless_cbuf - 3].size : 0ull, (unsigned long long)h,
                st.tpool ? st.tpool->count : -1, stx->type);
            continue;
        }
        LOG("[draw]   tex%d: %p %ux%u f%#x @%llx lv %u -> %ux%u scale %.4f %.4f%s%s\n", i, (void *)t, t->width, t->height, t->format,
            (unsigned long long)t->addr, b ? b->levels : 0, b ? b->width : 0, b ? b->height : 0, b ? b->sx : 0, b ? b->sy : 0,
            b && b->scalable ? " scalable" : "", b && b->presented ? " presented" : "");
        {   // LARECOMP_DUMP_SAMPLED=<w>x<h>:<hex nvn format>: that sampled texture's every layer, level 0, raw (once a
            // debug frame, after the current pass: build/sampled_<w>x<h>_L<layer>.raw)
            // (<w>x<h>:<format>@<hex address>: only the one at that address)
            static int dw = -1, dh, df;
            static unsigned long long da;
            if (dw < 0) { dw = 0; const char *e = getenv("LARECOMP_DUMP_SAMPLED"); if (e) sscanf(e, "%dx%d:%x@%llx", &dw, &dh, &df, &da); }
            extern TexBackend *g_dump_sampled;
            static uint64_t dumped_frame = ~0ull;
            if (dw && b && (int)t->width == dw && (int)t->height == dh && (int)t->format == df && (!da || t->addr == da) &&
                dumped_frame != renderer_present_count()) {
                dumped_frame = renderer_present_count();
                g_dump_sampled = b;
            }
        }
        if (getenv("LARECOMP_DEBUG_TEXSTATE") && !b) {
            uint64_t n = t->layout.fmt && t->addr ? tegra_total_size(&t->layout) : 0, nz = 0;
            for (uint64_t k = 0; k < n; k += 64) nz += ((const uint8_t *)(uintptr_t)t->addr)[k] != 0;
            LOG("[draw]     no image yet: stride %llu flags %#x addr %llx levels %u layout bh %u, guest bytes nonzero %llu/%llu\n",
                (unsigned long long)t->stride, t->flags, (unsigned long long)t->addr, t->levels, t->layout.block_height_log2, (unsigned long long)nz, (unsigned long long)(n + 63) / 64);
        }
        if (getenv("LARECOMP_DEBUG_TEXSTATE") && b && t->addr) {  // where its texels come from: the CPU's memory or GPU work
            uint64_t n = t->layout.fmt ? tegra_total_size(&t->layout) : 0, nz = 0;
            for (uint64_t k = 0; k < n; k += 64) nz += ((const uint8_t *)(uintptr_t)t->addr)[k] != 0;
            LOG("[draw]     flags %#x addr %llx size %llu: gpu_owned %d uploaded %d dynamic %d, guest bytes nonzero %llu/%llu\n",
                t->flags, (unsigned long long)t->addr, (unsigned long long)n, b->gpu_owned, b->uploaded, b->dynamic,
                (unsigned long long)nz, (unsigned long long)(n + 63) / 64);
            const NvnTexEntry *te = shader_texture_entry(1, &pr->fi->tex[i]);
            LOG("[draw]     target %u depth %u layers %u swizzle %u %u %u %u | view %d setmask %#x swizzle %u %u %u %u levels %u+%u "
                "layers %u+%u format %#x target %u ds %u | shader type %d\n",
                t->target, t->depth, b->layers, t->swizzle[0], t->swizzle[1], t->swizzle[2], t->swizzle[3], te ? te->has_view : -1,
                te && te->has_view ? te->view.setmask : 0, te ? te->view.swizzle[0] : 0, te ? te->view.swizzle[1] : 0,
                te ? te->view.swizzle[2] : 0, te ? te->view.swizzle[3] : 0, te ? te->view.base_level : 0, te ? te->view.num_levels : 0,
                te ? te->view.min_layer : 0, te ? te->view.num_layers : 0, te ? te->view.format : 0, te ? te->view.target : 0,
                te ? te->view.ds_mode : 0, pr->fi->tex[i].type);
            uint64_t sh = shader_texture_handle(1, &pr->fi->tex[i]);
            uint32_t tsc = (uint32_t)(sh >> 20) & 0xFFF;
            if (st.spool && tsc < (uint32_t)st.spool->count) {
                const NvnSamplerDesc *sd = &((const NvnSamplerDesc *)st.spool->entries)[tsc];
                LOG("[draw]     sampler %u (handle %llx): min %u mag %u wrap %u %u lod %.3f..%.3f bias %.3f aniso %.1f compare %u/%u border %g %g %g %g\n", tsc,
                    (unsigned long long)sh, sd->min_filter,
                    sd->mag_filter, sd->wrap[0], sd->wrap[1], sd->lod_min, sd->lod_max, sd->lod_bias, sd->max_aniso, sd->compare_mode, sd->compare_func,
                    sd->border[0], sd->border[1], sd->border[2], sd->border[3]);
            }
        }
    }
}

// ================================================================== texture copies
typedef struct { uint64_t tex; NvnTextureView view; uint8_t has_view; int32_t region[6]; } TexRefRec;

static void copy_region_dims(NvnTexture *t, const TexRefRec *ref, const FormatInfo **fi, int32_t rg[6], int *level,
                             uint64_t *row, uint64_t *img) {
    *fi = nvn_format_info(t->format);
    memcpy(rg, ref->region, sizeof ref->region);
    if (!rg[3]) rg[3] = (int32_t)t->width;
    if (!rg[4]) rg[4] = (int32_t)t->height;
    if (!rg[5]) rg[5] = 1;
    *level = ref->has_view && (ref->view.setmask & 1) ? ref->view.base_level : 0;
    uint32_t wb = ((uint32_t)rg[3] + (*fi)->bw - 1) / (*fi)->bw, hb = ((uint32_t)rg[4] + (*fi)->bh - 1) / (*fi)->bh;
    *row = st.copy_row_stride ? st.copy_row_stride : (uint64_t)wb * (*fi)->bpb;
    *img = st.copy_image_stride ? st.copy_image_stride : *row * hb;
}

// GPU-side writes into a BC texture the GPU can't sample as BC (b->bc_vf: decoded on upload, or kept as EAC / ASTC
// blocks with LARECOMP_BC_EAC / LARECOMP_BC3_ASTC). Those copies move the game's raw blocks, not the converted image.
// M05 keeps BC textures with NVN's image flag (0x4) decoded until it is known whether the GPU writes them in the world,
// so each texture written so is logged once (32 at most).
static void bc_write_note(const NvnTexture *t, const TexBackend *b, const char *how) {
    if (!t || !b || !b->bc_vf) return;
    static const NvnTexture *seen[32];
    static int n;
    for (int i = 0; i < n; i++) if (seen[i] == t) return;
    if (n == 32) return;
    seen[n++] = t;
    LOG("[bcwrite] %s into a BC texture %ux%ux%u (nvn %#x, flags %#x, image vk %d) at frame %llu\n", how, t->width, t->height,
        t->depth, t->format, t->flags, (int)b->format, (unsigned long long)renderer_present_count());
}

static void copy_buffer_to_texture(uint64_t src, const TexRefRec *dst) {
    snap_reason = "buf2tex"; snapshots_invalidate(NULL);
    NvnTexture *t = (NvnTexture *)(uintptr_t)dst->tex;
    {   extern uint64_t nvn_watch_texaddr(void);
        uint64_t wa = nvn_watch_texaddr();
        if (wa && t && t->addr <= wa && wa < t->addr + tegra_total_size(&t->layout))
            LOG("[watch] frame %llu: buffer %llx -> texture %ux%ux%u f%#x region %d %d %d %d %d %d\n", (unsigned long long)renderer_present_count(),
                (unsigned long long)src, t->width, t->height, t->depth, t->format, dst->region[0], dst->region[1], dst->region[2],
                dst->region[3], dst->region[4], dst->region[5]);
    }
    if (!t || !src) return;
    alias_before_write(t, 0, "upload");
    vk_end_pass();
    const FormatInfo *fi;
    int32_t rg[6];
    int level;
    uint64_t row, img;
    copy_region_dims(t, dst, &fi, rg, &level, &row, &img);
    if (!fi || !fi->bpb) return;
    TexBackend *b = vk_tex(t, false);  // prior CPU contents uploaded first
    if (b && b->is_revz && t->format != 0x34) b->is_revz = false;  // (rev-Z: standard contents again)
    bc_write_note(t, b, "buffer copy");
    renderer_mark_gpu_owned(t);
    if (b->aspect == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) return;
    if (b->astc_bw) {  // (blocks would need the CPU decode: not seen in the game yet)
        static int nlog;
        if (nlog++ < 5) LOG("[vk] buffer -> ASTC texture copy skipped (%ux%u)\n", t->width, t->height);
        return;
    }
    bool array = b->layers > 1 && b->depth == 1;
    uint32_t hb = ((uint32_t)rg[4] + fi->bh - 1) / fi->bh, wb = ((uint32_t)rg[3] + fi->bw - 1) / fi->bw;
    bool depth16_expand = vk_depth16_wide(t->format, b->format);
    uint32_t out_bpb = fi->bpb == 3 || depth16_expand ? 4 : fi->bpb;
    uint32_t nz = (uint32_t)rg[5];
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    uint64_t out_row = (uint64_t)wb * out_bpb;
    VkSpan s = vk_transient(out_row * hb * nz, 16);
    for (uint32_t z = 0; z < nz; z++)
        for (uint32_t y = 0; y < hb; y++) {
            const uint8_t *sr = (const uint8_t *)(uintptr_t)(src + (uint64_t)z * img + (uint64_t)y * row);
            uint8_t *dr = (uint8_t *)s.ptr + ((uint64_t)z * hb + y) * out_row;
            if (out_bpb == fi->bpb) memcpy(dr, sr, out_row);
            else if (depth16_expand) {
                for (uint32_t x = 0; x < wb; x++) {
                    uint16_t value;
                    memcpy(&value, sr + x * 2, sizeof value);
                    uint32_t wide = vk_depth16_out(value, b->format);
                    memcpy(dr + x * 4, &wide, sizeof wide);
                }
            } else for (uint32_t x = 0; x < wb; x++) { memcpy(dr + x * 4, sr + x * 3, 3); dr[x * 4 + 3] = 255; }
        }
    VkBufferImageCopy c = {.bufferOffset = s.off, .bufferRowLength = wb * fi->bw, .bufferImageHeight = hb * fi->bh,
                           .imageSubresource = {b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : b->aspect,
                                                (uint32_t)level, array ? (uint32_t)rg[2] : 0, array ? nz : 1},
                           .imageOffset = {rg[0], rg[1], array ? 0 : rg[2]},
                           .imageExtent = {(uint32_t)rg[3], (uint32_t)rg[4], array ? 1 : nz}};
    vkCmdCopyBufferToImage(cb, s.buf, b->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
}

static void copy_texture_to_buffer(const TexRefRec *src, uint64_t dst) {
    NvnTexture *t = (NvnTexture *)(uintptr_t)src->tex;
    {   static int nlog;  // LARECOMP_LOG_READBACK=1: the game's texture readbacks (the save thumbnail is one); =2: all
        static int max = -1;
        if (max < 0) max = !getenv("LARECOMP_LOG_READBACK") ? 0 : atoi(getenv("LARECOMP_LOG_READBACK")) > 1 ? 1 << 30 : 20;
        if (nlog++ < max) LOG("[vk] texture -> buffer %p %llx %ux%u f%#x flags %#x -> %llx (frame %llu)\n", (void *)t,
                              (unsigned long long)(t ? t->addr : 0), t ? t->width : 0, t ? t->height : 0, t ? t->format : 0,
                              t ? t->flags : 0, (unsigned long long)dst, (unsigned long long)renderer_present_count());
    }
    if (!t || !dst || dst < HEAP_BASE) return;
    if (revz_tex_is_revz(t)) {
        static int nlog;
        if (nlog < 8) { nlog++; LOG("[revz] WARN readback of revz %ux%u f%#x -> %llx (frame %llu)\n", t->width, t->height, t->format, (unsigned long long)dst, (unsigned long long)renderer_present_count()); }
    }
    alias_catch_up(t);
    t = alias_read(t);
    vk_end_pass();
#ifdef __ANDROID__
    vk_bc_shadows_resolve(NULL, NULL, NULL, 0);
#endif
    const FormatInfo *fi;
    int32_t rg[6];
    int level;
    uint64_t row, img;
    copy_region_dims(t, src, &fi, rg, &level, &row, &img);
    if (!fi || !fi->bpb || fi->bpb == 3 || row % fi->bpb) return;
    TexBackend *b = vk_tex(t, false);
    float tsx, tsy;
    renderer_texture_scale(t, &tsx, &tsy);
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkImage srcimg = b->image;
    VmaAllocation small_mem = NULL;
    if ((tsx != 1 || tsy != 1) && level == 0 && !renderer_format_is_depth(t->format)) {
        // the CPU expects guest-sized texels: filter the scaled allocation down first
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = b->format,
                                .extent = {t->width, t->height, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                                .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &srcimg, &small_mem, NULL));
        vk_image_init_layout(cb, srcimg, VK_IMAGE_ASPECT_COLOR_BIT);
        VkImageBlit bl = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .srcOffsets = {{0, 0, 0}, {(int32_t)b->width, (int32_t)b->height, 1}},
                          .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstOffsets = {{0, 0, 0}, {(int32_t)t->width, (int32_t)t->height, 1}}};
        vkCmdBlitImage(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, srcimg, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, VK_FILTER_LINEAR);
        vk_full_barrier(cb);
    }
    bool array = b->layers > 1 && b->depth == 1;
    uint32_t nz = (uint32_t)rg[5];
    bool depth16_pack = vk_depth16_wide(t->format, b->format);
    uint64_t total = img * nz;
    model_device_write(dst, total);
    uint64_t readback_size = depth16_pack ? total * 2 : total;
    VkSpan out = vk_readback(readback_size);
    VkBufferImageCopy c = {.bufferOffset = out.off, .bufferRowLength = (uint32_t)(row / fi->bpb) * fi->bw,
                           .bufferImageHeight = (uint32_t)(img / row) * fi->bh,
                           .imageSubresource = {b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : b->aspect,
                                                (uint32_t)level, array ? (uint32_t)rg[2] : 0, array ? nz : 1},
                           .imageOffset = {rg[0], rg[1], array ? 0 : rg[2]},
                           .imageExtent = {(uint32_t)rg[3], (uint32_t)rg[4], array ? 1 : nz}};
    vkCmdCopyImageToBuffer(cb, srcimg, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &c);
    wait_why = "texture -> buffer readback";
    renderer_flush();  // the CPU may read the result right after the fence
    vk_readback_ready(readback_size);
    if (depth16_pack) {
        for (uint32_t z = 0; z < nz; z++)
            for (uint32_t y = 0; y < (uint32_t)rg[4]; y++)
                for (uint32_t x = 0; x < (uint32_t)rg[3]; x++) {
                    uint32_t wide;
                    memcpy(&wide, (const uint8_t *)out.ptr + (uint64_t)z * img * 2 + (uint64_t)y * row * 2 + x * 4, sizeof wide);
                    uint16_t value = vk_depth16_in(wide, b->format);
                    memcpy((uint8_t *)(uintptr_t)dst + (uint64_t)z * img + (uint64_t)y * row + x * 2, &value, sizeof value);
                }
    } else memcpy((void *)(uintptr_t)dst, out.ptr, total);
    {   static int nlog, max = -1;
        if (max < 0) max = !getenv("LARECOMP_LOG_READBACK") ? 0 : atoi(getenv("LARECOMP_LOG_READBACK")) > 1 ? 1 << 30 : 20;
        if (nlog++ < max) {
            uint64_t nz = 0;
            for (uint64_t k = 0; k < total; k += 4) nz += ((const uint32_t *)out.ptr)[k / 4] != 0;
            LOG("[vk]   read back %llu bytes (%llu words nonzero), gpu_owned %d, aliased %d, level %d region %d %d %d %d %d %d\n",
                (unsigned long long)total, (unsigned long long)nz, b->gpu_owned, t != (NvnTexture *)(uintptr_t)src->tex, level,
                rg[0], rg[1], rg[2], rg[3], rg[4], rg[5]);
        }
    }
    if (small_mem) vmaDestroyImage(g_vk.vma, srcimg, small_mem);
}

static void revz_note_copy_dst(NvnTexture *st_, NvnTexture *dt, TexBackend *d, bool full_dst) {
    if (!revz_on() || !d) return;
    bool srev = revz_tex_is_revz(st_);
    if (dt->format == 0x34) {
        d->is_revz = true;
        if (!srev) {  // (standard depth landing in a reversed image: would read back turned over)
            static int nlog;
            if (nlog < 8) { nlog++; LOG("[revz] WARN copy std %ux%u f%#x -> revz %ux%u f%#x\n", st_->width, st_->height, st_->format, dt->width, dt->height, dt->format); }
        }
    } else if (dt->format == 0x32) {
        if (srev) {
            static int nlog;
            if (nlog < 8) { nlog++; LOG("[revz] WARN copy revz %ux%u f%#x -> D16 %ux%u f%#x (kept std)\n", st_->width, st_->height, st_->format, dt->width, dt->height, dt->format); }
        }
        d->is_revz = false;
    } else if (srev) {
        if (!d->is_revz) {
            static int nlog;
            if (nlog < 8) { nlog++; LOG("[revz] copy revz %ux%u -> %ux%u f%#x: marked is_revz\n", st_->width, st_->height, dt->width, dt->height, dt->format); }
        }
        d->is_revz = true;
    } else if (full_dst) {
        d->is_revz = false;
    }
}

static void copy_texture(const TexRefRec *src, const TexRefRec *dst, uint64_t flags) {
    {   extern uint64_t nvn_watch_texaddr(void);
        NvnTexture *ws = (NvnTexture *)(uintptr_t)src->tex, *wd = (NvnTexture *)(uintptr_t)dst->tex;
        uint64_t wa = nvn_watch_texaddr();
        bool in_s = ws && ws->addr <= wa && wa < ws->addr + tegra_total_size(&ws->layout);
        bool in_d = wd && wd->addr <= wa && wa < wd->addr + tegra_total_size(&wd->layout);
        if (wa && (in_s || in_d))
            LOG("[watch] frame %llu: copy %ux%u f%#x @%llx -> %ux%u f%#x @%llx\n", (unsigned long long)renderer_present_count(),
                ws ? ws->width : 0, ws ? ws->height : 0, ws ? ws->format : 0, ws ? (unsigned long long)ws->addr : 0ull,
                wd ? wd->width : 0, wd ? wd->height : 0, wd ? wd->format : 0, wd ? (unsigned long long)wd->addr : 0ull);
    }
    snap_reason = "tex2tex"; snapshots_invalidate(NULL);
    rec_copy((const NvnTexture *)(uintptr_t)src->tex, (const NvnTexture *)(uintptr_t)dst->tex);  // (LARECOMP_REC)
    NvnTexture *st_ = (NvnTexture *)(uintptr_t)src->tex, *dt = (NvnTexture *)(uintptr_t)dst->tex;
    if (!st_ || !dt) return;
    vk_end_pass();
#ifdef __ANDROID__
    vk_bc_shadows_resolve(NULL, NULL, NULL, 0);
#endif
    if (dl_each()) renderer_flush();  // (LARECOMP_VK_DEVLOST_TRACE=2: each copy its own submission, waited on)
    gp_mark(vk_cmd(), "copy texture %ux%u -> %ux%u", st_->width, st_->height, dt->width, dt->height);
    dl_note("copy texture %ux%u f%#x -> %ux%u f%#x (%p -> %p)", st_->width, st_->height, st_->format, dt->width, dt->height,
            dt->format, (void *)st_, (void *)dt);
    TexBackend *s = vk_tex(st_, false), *d = vk_tex(dt, true);
    bc_write_note(dt, d, "texture copy");
    renderer_mark_gpu_owned(dt);
    if (renderer_texture_presented(dt) && st_->width == dt->width && st_->height == dt->height) renderer_texture_mark_presented(st_);
    renderer_texture_first_write(dt);
    renderer_texture_level_fresh(dt);
    const int32_t *sr = src->region, *dr = dst->region;
    float ssx, ssy, dsx, dsy;
    renderer_texture_scale(st_, &ssx, &ssy);
    renderer_texture_scale(dt, &dsx, &dsy);
    int sx0 = (int)lroundf(sr[0] * ssx), sy0 = (int)lroundf(sr[1] * ssy);
    int dx0 = (int)lroundf(dr[0] * dsx), dy0 = (int)lroundf(dr[1] * dsy);
    int sw = sr[3] ? (int)lroundf(sr[3] * ssx) : (int)s->width, sh = sr[4] ? (int)lroundf(sr[4] * ssy) : (int)s->height;
    int dw = dr[3] ? (int)lroundf(dr[3] * dsx) : (int)d->width, dh = dr[4] ? (int)lroundf(dr[4] * dsy) : (int)d->height;
    uint32_t slv = src->has_view && (src->view.setmask & 1) ? src->view.base_level : 0;
    uint32_t dlv = dst->has_view && (dst->view.setmask & 1) ? dst->view.base_level : 0;
    uint32_t sly = src->has_view && (src->view.setmask & 2) ? src->view.min_layer : 0;
    uint32_t dly = dst->has_view && (dst->view.setmask & 2) ? dst->view.min_layer : 0;
    bool full_dst = dx0 == 0 && dy0 == 0 && dw == (int)d->width && dh == (int)d->height &&
                    dlv == 0 && d->levels == 1 && dly == 0 && d->layers == 1;
    if (slv >= s->levels || dlv >= d->levels || sly >= s->layers || dly >= d->layers) return;
    {   // whole-image regions are the level's extent, and every region stays inside its level: scaled allocations
        // (internal resolution below 1x) round guest regions past the edge, and out-of-bounds copies / blits are
        // undefined in Vulkan (garbage that changed every frame on NVIDIA: flicker in the depth pyramid's users)
        int slw = (int)level_extent(s->width, slv), slh = (int)level_extent(s->height, slv);
        int dlw = (int)level_extent(d->width, dlv), dlh = (int)level_extent(d->height, dlv);
        if (!sr[3]) sw = slw - sx0;
        if (!sr[4]) sh = slh - sy0;
        if (!dr[3]) dw = dlw - dx0;
        if (!dr[4]) dh = dlh - dy0;
        if (sx0 + sw > slw) sw = slw - sx0;
        if (sy0 + sh > slh) sh = slh - sy0;
        if (dx0 + dw > dlw) dw = dlw - dx0;
        if (dy0 + dh > dlh) dh = dlh - dy0;
        if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return;
    }
    if (g_debug_frame || ct_on())
        LOG("[copytex] %p %ux%u f%#x lv%u (%d,%d %dx%d) [%ux%u] -> %p %ux%u f%#x lv%u (%d,%d %dx%d) [%ux%u] phys (%d,%d %dx%d) -> (%d,%d %dx%d) flags %llx\n",
            (void *)st_, st_->width, st_->height, st_->format, slv, sr[0], sr[1], sr[3], sr[4], s->width, s->height, (void *)dt, dt->width,
            dt->height, dt->format, dlv, dr[0], dr[1], dr[3], dr[4], d->width, d->height, sx0, sy0, sw, sh, dx0, dy0, dw, dh,
            (unsigned long long)flags);
    if (copy_opt() && sx0 == 0 && sy0 == 0 && dx0 == 0 && dy0 == 0 && sw == (int)s->width && sh == (int)s->height && dw == (int)d->width &&
        dh == (int)d->height && slv == 0 && dlv == 0 && sly == 0 && dly == 0 && alias_make(st_, dt, s, d)) {
        if (ct_on()) LOG("[ct] alias made %p -> %p\n", (void *)st_, (void *)dt);
        return;
    }
    alias_before_write(dt, 0, "copy dst");
    if (naliases || nstale) { alias_catch_up(st_); s = alias_read(st_)->backend; }
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkImageAspectFlags sa = s->aspect, da = d->aspect;
    if (s->samples > 1 && d->samples == 1 && sw == dw && sh == dh && s->format == d->format && !(sa & VK_IMAGE_ASPECT_DEPTH_BIT)) {
        VkImageResolve rv = {.srcSubresource = {sa, slv, sly, 1}, .srcOffset = {sx0, sy0, 0}, .dstSubresource = {da, dlv, dly, 1},
                             .dstOffset = {dx0, dy0, 0}, .extent = {(uint32_t)sw, (uint32_t)sh, 1}};
        vkCmdResolveImage(cb, s->image, VK_IMAGE_LAYOUT_GENERAL, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rv);
        return;
    }
    if (s->samples != d->samples) return;
#ifdef __ANDROID__
    if (tex_blocks(d)) {  // (from one kept as blocks into a plain image: the blit below reads it)
        tex_blocks_copy(cb, s, d, slv, sly, dlv, dly, sx0, sy0, dx0, dy0, sw, sh, dw, dh);
        return;
    }
#endif
    if (sw == dw && sh == dh && s->format == d->format) {
        revz_note_copy_dst(st_, dt, d, full_dst);
        VkImageCopy c = {.srcSubresource = {sa, slv, sly, 1}, .srcOffset = {sx0, sy0, 0}, .dstSubresource = {da, dlv, dly, 1},
                         .dstOffset = {dx0, dy0, 0}, .extent = {(uint32_t)sw, (uint32_t)sh, 1}};
        vkCmdCopyImage(cb, s->image, VK_IMAGE_LAYOUT_GENERAL, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
        return;
    }
    // scaled / converting copy: the game builds its depth pyramid this way (nearest), colour copies filter if asked
    bool depth = (sa | da) & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
    if (depth && s->format != d->format) {
        static int nlog;
        if (nlog++ < 20)
            LOG("[copytex] depth copy between formats skipped: %ux%u f%#x vk %d -> %ux%u f%#x vk %d\n", st_->width, st_->height,
                st_->format, s->format, dt->width, dt->height, dt->format, d->format);
        return;
    }
    revz_note_copy_dst(st_, dt, d, full_dst);
    VkImageBlit bl = {.srcSubresource = {depth ? (sa & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : sa) : sa, slv, sly, 1},
                      .srcOffsets = {{sx0, sy0, 0}, {sx0 + sw, sy0 + sh, 1}},
                      .dstSubresource = {depth ? (da & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : da) : da, dlv, dly, 1},
                      .dstOffsets = {{dx0, dy0, 0}, {dx0 + dw, dy0 + dh, 1}}};
    bool linear = (flags & 1) && !depth && !rt_kind(st_->format);
    dl_note("  blit %p lv%u/%u %ux%u (%d,%d %dx%d) -> %p lv%u/%u %ux%u (%d,%d %dx%d) %s", (void *)s->image, slv, s->levels, s->width,
            s->height, sx0, sy0, sw, sh, (void *)d->image, dlv, d->levels, d->width, d->height, dx0, dy0, dw, dh, linear ? "linear" : "nearest");
    vkCmdBlitImage(cb, s->image, VK_IMAGE_LAYOUT_GENERAL, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
}

// ================================================================== present helpers (device.c)
static VkPipelineLayout present_layout;
static VkDescriptorSetLayout present_set_layout;

// fs: present.frag, present_a.frag (the texture's own alpha: debug pass dumps) or present_bicubic.frag (Scaling filter)
static VkPipeline present_pipeline_fs(VkFormat fmt, const char *fs) {
    static struct { VkFormat f; const char *fs; VkPipeline p; } cache[8];
    for (int i = 0; i < 8; i++) if (cache[i].p && cache[i].f == fmt && !strcmp(cache[i].fs, fs)) return cache[i].p;
    if (!present_layout) {
        VkDescriptorSetLayoutBinding b = {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
        VkDescriptorSetLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &b};
        VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &li, NULL, &present_set_layout));
        VkPushConstantRange r = {VK_SHADER_STAGE_VERTEX_BIT, 0, 32};
        VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                         .pSetLayouts = &present_set_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &r};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &present_layout));
    }
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = vk_builtin_shader("present.vert"), .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
         .module = vk_builtin_shader(fs), .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState cba = {.colorWriteMask = 0xF};
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1,
                                              .pAttachments = &cba};
    VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2, .pDynamicStates = dyn};
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1,
                                        .pColorAttachmentFormats = &fmt};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2,
                                       .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vs,
                                       .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds,
                                       .pColorBlendState = &cb, .pDynamicState = &dy, .layout = present_layout};
    {   // (no dynamic rendering: against a compatible render pass, rpcompat.c)
        VkRenderPass crp = vk_rp_compat(1, &fmt, VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED, ms.rasterizationSamples);
        if (crp) pi.pNext = ri.pNext, pi.renderPass = crp;
    }
    VkPipeline p;
    uint64_t fp = vk_fp_host("a pipeline");  // (FPCR 0 around the compile: vk_fpenv.h)
    VK_CHECK(vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, &p));
    vk_fp_put(fp);
    for (int i = 0; i < 8; i++) if (!cache[i].p) { cache[i].f = fmt; cache[i].fs = fs; cache[i].p = p; break; }
    return p;
}
static VkPipeline present_pipeline(VkFormat fmt) { return present_pipeline_fs(fmt, "present.frag"); }

// Scanout shows the bytes the game wrote: sRGB images are read through a UNORM view (no decode), like metal.m.
uint32_t vk_dump_depth_layer = ~0u;
static VkImageView raw_view(TexBackend *b) {
    if (vk_dump_depth_layer != ~0u && (b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT)) {
        static const VkComponentMapping id0 = {0};
        return vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D, b->format, 0, 1, vk_dump_depth_layer, 1, id0, VK_IMAGE_ASPECT_DEPTH_BIT);
    }
    VkFormat f = b->format == VK_FORMAT_R8G8B8A8_SRGB ? VK_FORMAT_R8G8B8A8_UNORM
               : b->format == VK_FORMAT_B8G8R8A8_SRGB ? VK_FORMAT_B8G8R8A8_UNORM : b->format;
    static const VkComponentMapping id = {0};
    return vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D, f, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
}

// ---- post passes (Video tab "Anti-aliasing" / "Upscaler"): SMAA 1x at the game image's size, then AMD FSR 1 (EASU
// upscale to the image's size in the window, RCAS sharpen) when it is smaller than its place in the window, as
// metal.m does with MetalFX. Each pass: a fullscreen triangle into an RGBA8 image (gamma-encoded, like the input);
// up to three inputs (bindings 0-2), sampled linear / clamp.
static VkPipelineLayout post_layout;
static VkDescriptorSetLayout post_set_layout;

static VkPipeline post_pipeline(const char *fs, VkFormat fmt) {
    static struct { const char *fs; VkFormat f; VkPipeline p; } cache[16];
    for (int i = 0; i < 16; i++) if (cache[i].p && cache[i].fs == fs && cache[i].f == fmt) return cache[i].p;
    if (!post_layout) {
        VkDescriptorSetLayoutBinding b[3];
        for (uint32_t i = 0; i < 3; i++)
            b[i] = (VkDescriptorSetLayoutBinding){i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
        VkDescriptorSetLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 3, .pBindings = b};
        VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &li, NULL, &post_set_layout));
        VkPushConstantRange r = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32};
        VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                         .pSetLayouts = &post_set_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &r};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &post_layout));
    }
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = vk_builtin_shader("post.vert"), .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
         .module = vk_builtin_shader(fs), .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState cba = {.colorWriteMask = 0xF};
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1,
                                              .pAttachments = &cba};
    VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2, .pDynamicStates = dyn};
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1,
                                        .pColorAttachmentFormats = &fmt};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2,
                                       .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vs,
                                       .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds,
                                       .pColorBlendState = &cb, .pDynamicState = &dy, .layout = post_layout};
    {   // (no dynamic rendering: against a compatible render pass, rpcompat.c)
        VkRenderPass crp = vk_rp_compat(1, &fmt, VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED, ms.rasterizationSamples);
        if (crp) pi.pNext = ri.pNext, pi.renderPass = crp;
    }
    VkPipeline p;
    uint64_t fp = vk_fp_host("a pipeline");  // (FPCR 0 around the compile: vk_fpenv.h)
    VK_CHECK(vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, &p));
    vk_fp_put(fp);
    for (int i = 0; i < 16; i++) if (!cache[i].p) { cache[i].fs = fs; cache[i].f = fmt; cache[i].p = p; break; }
    return p;
}

// Post image `i` at w x h in format f (kept until the size or format changes). 0, 1: SMAA edges / weights, 2: SMAA
// output, 3, 4: FSR EASU / RCAS (or SGSR) of the presented image; 5, 6: the same of the 3D scene (scene_upscale).
enum { POST_IMAGES = 7 };
static TexBackend *post_image(int i, uint32_t w, uint32_t h, VkFormat f) {
    static TexBackend img[POST_IMAGES];
    TexBackend *d = &img[i];
    if (d->image && (d->width != w || d->height != h || d->format != f)) {
        vk_views_forget(d);
        vk_defer_image(d->image, d->mem);
        d->image = VK_NULL_HANDLE;
        d->mem = VK_NULL_HANDLE;
    }
    if (!d->image) {
        // (the scene's EASU output, A2B10G10R10: compressed (UBWC) on Turnip, RCAS's texelFetch of it read 16x4 blocks
        // of zeros - black dashes in the grass, about one a frame on the Adreno 830; uncompressed with a mutable
        // format, as SGSR's single pass and an RGBA8 intermediate showed none either)
        bool plain = i == 5 && f == VK_FORMAT_A2B10G10R10_UNORM_PACK32;
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
                                .flags = plain ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0,
                                .format = f, .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1,
                                .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                                .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &d->image, &d->mem, NULL));
        d->format = f; d->width = w; d->height = h; d->depth = 1; d->layers = 1; d->levels = 1;
        d->samples = 1; d->aspect = VK_IMAGE_ASPECT_COLOR_BIT; d->base_type = VK_IMAGE_VIEW_TYPE_2D;
        vk_image_init_layout(vk_cmd(), d->image, d->aspect);
    }
    return d;
}

static VkImageView post_view(TexBackend *d) {
    static const VkComponentMapping id = {0};
    return vk_image_view(d, VK_IMAGE_VIEW_TYPE_2D, d->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
}

// SMAA's lookup textures (runtime/nvn/smaa_data.c): 0 = area (160 x 560 R8G8), 1 = search (64 x 16 R8), uploaded once.
static VkImageView smaa_lut(int i) {
    static TexBackend t[2];
    TexBackend *d = &t[i];
    if (!d->image) {
        extern const unsigned char *smaa_area_tex(void);
        extern const unsigned char *smaa_search_tex(void);
        uint32_t w = i ? 64 : 160, h = i ? 16 : 560, bpp = i ? 1 : 2;
        VkFormat f = i ? VK_FORMAT_R8_UNORM : VK_FORMAT_R8G8_UNORM;
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = f,
                                .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                                .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &d->image, &d->mem, NULL));
        d->format = f; d->width = w; d->height = h; d->depth = 1; d->layers = 1; d->levels = 1;
        d->samples = 1; d->aspect = VK_IMAGE_ASPECT_COLOR_BIT; d->base_type = VK_IMAGE_VIEW_TYPE_2D;
        VkCommandBuffer cb = vk_cmd();
        vk_image_init_layout(cb, d->image, d->aspect);
        VkSpan s = vk_transient_copy(i ? smaa_search_tex() : smaa_area_tex(), (uint64_t)w * h * bpp, 16);
        VkBufferImageCopy c = {.bufferOffset = s.off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {w, h, 1}};
        vkCmdCopyBufferToImage(cb, s.buf, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    }
    return post_view(d);
}

// One post pass (outside the window image's rendering): srcs (bindings 0..n-1) -> dst, fragment shader `fs`.
// clear: start from zero (SMAA's edge pass only writes edge pixels; its weights / output read them).
static void post_pass(VkCommandBuffer cb, const char *fs, const VkImageView *srcs, int n, TexBackend *dst, const float pc[8],
                      bool clear) {
    VkPipeline pipe = post_pipeline(fs, dst->format);  // (before the rendering begins: created inside it, the NVIDIA driver crashed)
    vk_full_barrier(cb);
    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = post_view(dst),
                                    .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
                                    .loadOp = clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                    .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {dst->width, dst->height}},
                          .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &ca};
    vk_begin_rendering(cb, &ri, &dst->format, VK_FORMAT_UNDEFINED, VK_SAMPLE_COUNT_1_BIT);
    VkDescriptorSet ds = vk_alloc_set(post_set_layout);
    VkDescriptorImageInfo ii[3];
    VkWriteDescriptorSet w[3];
    for (int i = 0; i < n; i++) {
        ii[i] = (VkDescriptorImageInfo){vk_default_sampler(true), srcs[i], VK_IMAGE_LAYOUT_GENERAL};
        w[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = (uint32_t)i,
                                      .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                      .pImageInfo = &ii[i]};
    }
    vkUpdateDescriptorSets(g_vk.dev, (uint32_t)n, w, 0, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, post_layout, 0, 1, &ds, 0, NULL);
    VkViewport vp = {0, 0, (float)dst->width, (float)dst->height, 0, 1};
    VkRect2D sc = {{0, 0}, {dst->width, dst->height}};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
    vkCmdPushConstants(cb, post_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32, pc);
    ss_forget();  // (static-VI pipeline and another layout: draws bind their state again; from BOTWRecomp 8146cfa)
    vkCmdDraw(cb, 3, 1, 0, 0);
    vk_end_rendering(cb);
}

// The Scaling filter this frame: the setting's (Settings > Video), or bilinear in turns with LARECOMP_AB=<frames>:sfilter
// (an A/B of the filter's cost in one run: post_process and vk_present_draw ask in the same frame).
static int scale_filter_now(void) { return AB("sfilter") == 1 ? SCALE_FILTER_BILINEAR : g_settings.scale_filter; }

// The view the present samples: the game image, or its anti-aliased / upscaled version. ow x oh: the whole image's
// size in the window (its crop is drawn into the viewport). *iw x *ih: the returned view's image size.
static VkImageView post_process(VkCommandBuffer cb, TexBackend *b, double ow_d, double oh_d, uint32_t *iw_out, uint32_t *ih_out) {
    VkImageView v = raw_view(b);
    *iw_out = b->width, *ih_out = b->height;
    bool smaa = g_settings.antialias == AA_SMAA, fxaa = g_settings.antialias == AA_FXAA;
    uint32_t ow = (uint32_t)lround(ow_d), oh = (uint32_t)lround(oh_d);
    if (ow > 16384) ow = 16384;
    if (oh > 16384) oh = 16384;
    bool upscale = ow > b->width + 1 || oh > b->height + 1;  // (an upscale only)
    // The final image (scene already upscaled, and the HUD) below the window - Output resolution 1080p / Auto on a
    // 1440-line screen: the present's own sampling (Video > Scaling filter, vk_present_draw), whichever upscaler is
    // chosen. FSR 1's two passes ran here again over the whole window (~3 ms of the Adreno 830's frame at 3200x1440),
    // and SGSR 1's one took 1.9 ms against bilinear's 0.14, with no difference to see in the HUD or the scene at a
    // scale of 1.33 (POCO F7 Ultra, 2026-10-26): the scene had its own upscale already. Scaling filter "AMD FSR 1" runs
    // FSR 1 here, by choice. LARECOMP_PRESENT_UPSCALE (over the setting, A/B): =sgsr: SGSR 1, =setting: the Upscaler's
    // - both only with the Upscaler on FSR 1 / SGSR 1 -, anything else: none.
    static int pmode = -1;
    if (pmode < 0) {
        const char *e = getenv("LARECOMP_PRESENT_UPSCALE");
        pmode = !e ? 98 : !strcmp(e, "sgsr") ? UPSCALE_SGSR1 : !strcmp(e, "setting") ? 99 : UPSCALE_BILINEAR;
    }
    int up = pmode == 98 ? (scale_filter_now() == SCALE_FILTER_FSR1 ? UPSCALE_FSR1 : UPSCALE_BILINEAR)
           : pmode == 99 ? g_settings.upscaler : pmode;
    bool fsr = upscale && (up == UPSCALE_FSR1 || up == UPSCALE_SGSR1) &&
               (pmode == 98 || g_settings.upscaler == UPSCALE_FSR1 || g_settings.upscaler == UPSCALE_SGSR1);
    if (fsr) *iw_out = ow, *ih_out = oh;
    if (!smaa && !fxaa && !fsr) return v;
    gp_mark(cb, "present: %s%s %ux%u -> %ux%u", smaa ? "smaa " : fxaa ? "fxaa " : "", !fsr ? "" : up == UPSCALE_SGSR1 ? "sgsr1" : "easu+rcas",
            b->width, b->height, ow, oh);
    extern void vk_frame_suspend(void);
    extern void vk_frame_resume(void);
    vk_frame_suspend();
    if (smaa) {  // SMAA 1x: luma edges -> blending weights -> neighbourhood blending
        float w = (float)b->width, h = (float)b->height;
        float m[8] = {1.0f / w, 1.0f / h, w, h};
        TexBackend *edges = post_image(0, b->width, b->height, VK_FORMAT_R8G8B8A8_UNORM), *weights = post_image(1, b->width, b->height, VK_FORMAT_R8G8B8A8_UNORM);
        TexBackend *out = post_image(2, b->width, b->height, VK_FORMAT_R8G8B8A8_UNORM);
        VkImageView in[3] = {v};
        post_pass(cb, "smaa_edge.frag", in, 1, edges, m, true);
        VkImageView wi[3] = {post_view(edges), smaa_lut(0), smaa_lut(1)};
        post_pass(cb, "smaa_weight.frag", wi, 3, weights, m, true);
        VkImageView bi[3] = {v, post_view(weights)};
        post_pass(cb, "smaa_blend.frag", bi, 2, out, m, false);
        v = post_view(out);
    } else if (fxaa) {  // FXAA (shaders.c fxaa.frag): one pass
        float w = (float)b->width, h = (float)b->height;
        float m[8] = {1.0f / w, 1.0f / h, w, h};
        TexBackend *out = post_image(2, b->width, b->height, VK_FORMAT_R8G8B8A8_UNORM);
        VkImageView in[3] = {v};
        post_pass(cb, "fxaa.frag", in, 1, out, m, false);
        v = post_view(out);
    }
    if (fsr) gp_mark(cb, "present: upscale");  // ([gpuprof]: the AA pass's own row above, the upscale's here)
    if (fsr && up == UPSCALE_SGSR1) {
        float iw = (float)b->width, ih = (float)b->height;
        TexBackend *o = post_image(3, ow, oh, VK_FORMAT_R8G8B8A8_UNORM);
        float ps[8] = {1.0f / iw, 1.0f / ih, iw, ih, (float)ow, (float)oh};
        VkImageView si[3] = {v};
        post_pass(cb, "sgsr1.frag", si, 1, o, ps, false);
        v = post_view(o);
    } else if (fsr) {
        float iw = (float)b->width, ih = (float)b->height;
        TexBackend *e = post_image(3, ow, oh, VK_FORMAT_R8G8B8A8_UNORM), *r = post_image(4, ow, oh, VK_FORMAT_R8G8B8A8_UNORM);
        float pe[8] = {iw / ow, ih / oh, 0.5f * iw / ow - 0.5f, 0.5f * ih / oh - 0.5f, iw, ih};
        VkImageView ei[3] = {v};
        post_pass(cb, "easu.frag", ei, 1, e, pe, false);
        float pr[8] = {exp2f(-0.2f), 0, 0, 0, (float)ow, (float)oh};  // (sharpness 0.2 stops: AMD's default)
        VkImageView ri_[3] = {post_view(e)};
        post_pass(cb, "rcas.frag", ri_, 1, r, pr, false);
        v = post_view(r);
    }
    vk_full_barrier(cb);
    vk_frame_resume();
    gp_mark(cb, "present: the final image drawn to the window");  // ([gpuprof]: apart from the AA / upscale passes)
    {
        static uint32_t piw, pih, pow_, poh;
        static int psm = -1, pfs = -1;
        if (b->width != piw || b->height != pih || ow != pow_ || oh != poh || g_settings.antialias != psm || fsr != pfs)
            LOG("[post] %ux%u%s%s -> %ux%u\n", b->width, b->height, smaa ? " smaa" : fxaa ? " fxaa" : "",
                !fsr ? "" : up == UPSCALE_SGSR1 ? " sgsr1" : " fsr1", ow, oh);
        piw = b->width; pih = b->height; pow_ = ow; poh = oh; psm = g_settings.antialias; pfs = fsr;
    }
    return v;
}

// ---- the upscaler at the scene -> final image composite (Video > Upscaler: AMD FSR 1, Snapdragon GSR 1; SavageWind-
// Recomp's). The 3D scene's targets are at the internal resolution (textures.c RS_SCENE), the final image at the
// screen's (RS_OUT), and the game's composite draw would scale the scene up bilinearly. Before that draw, EASU + RCAS
// (or SGSR 1) bring the scene to its size in the final image, in the scene's own format (10-bit: no banding); the draw
// then samples that at 1:1 (texture_info). LARECOMP_SCENE_UPSCALE=0: the game's own bilinear composite (A/B).
static void scene_upscale(Prog *pr, CmdRec *r) {
    scene_up.t = NULL;
    static int on = -1;
    if (on < 0) on = getenv("LARECOMP_SCENE_UPSCALE") ? atoi(getenv("LARECOMP_SCENE_UPSCALE")) : 1;
    int mode = g_settings.upscaler;
    extern int vk_ab(const char *what);
    if (AB("sgsr") == 1) mode = UPSCALE_SGSR1;
    bool capture = vk_nfg_on();  // (S2NFG takes the scene's depth here: the scene is drawn, the HUD not yet)
    bool up = on && (mode == UPSCALE_FSR1 || mode == UPSCALE_SGSR1 || mode == UPSCALE_S2NSR);
    bool pairs = vk_nsr_dump_on();  // (S2NSR's training pairs)
    if (!up && !capture && !pairs) return;
    NvnTexture *rt = st.rt.ncolor ? st.rt.color[0] : NULL;
    if (!rt || r->x[2] > 6 || !pr->fi->ntex || vk_texture_scale_group(rt) != RS_OUT) return;
    const float *vp = st.viewport[0];
    if (vp[2] < rt->width * 0.5f || vp[3] < rt->height * 0.5f) return;  // (a composite fills most of the image)
    float osx, osy;
    renderer_texture_scale(rt, &osx, &osy);
    uint32_t ow = (uint32_t)lroundf(vp[2] * osx), oh = (uint32_t)lroundf(vp[3] * osy);
    if (ow > 16384) ow = 16384;
    if (oh > 16384) oh = 16384;
    for (int i = 0; i < pr->fi->ntex && i < 64; i++) {
        NvnTexture *t = shader_texture_object(1, &pr->fi->tex[i]);
        // the scene: a full-size scene target (not one of its reduced steps: bloom, blur)
        if (!t || t->target != 1 || vk_texture_scale_group(t) != RS_SCENE || t->width * 2 < vp[2] || t->height * 2 < vp[3]) continue;
        TexBackend *b = vk_tex(t, false);
        if (!b->image || b->layers != 1 || b->samples != 1 || b->depth != 1 || (b->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT)) continue;
        if (capture && vk_nfg_capture()) nfg_composite = 1;
        if (pairs) vk_end_pass(), vk_nsr_dump_scene(b, ow, oh);
        if (!up) return;
        if (ow <= b->width + 1 && oh <= b->height + 1) return;  // (at its size in the final image already)
        VkFormatProperties fp;
        vkGetPhysicalDeviceFormatProperties(g_vk.phys, b->format, &fp);
        if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) continue;
        vk_end_pass();
        VkCommandBuffer cb = vk_cmd();
        float iw = (float)b->width, ih = (float)b->height;
        static const VkComponentMapping id = {0};
        VkImageView in[3] = {vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D, b->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT)};
        TexBackend *o = NULL;
        if (mode == UPSCALE_S2NSR && !(o = vk_nsr_upscale(b, ow, oh))) mode = UPSCALE_SGSR1;  // (being built, or no NPU: SGSR 1)
        if (o) goto done;
        o = post_image(6, ow, oh, b->format);
        gp_mark(cb, "scene upscale %ux%u -> %ux%u: %s", b->width, b->height, ow, oh, mode == UPSCALE_SGSR1 ? "sgsr1" : "easu");
        if (mode == UPSCALE_SGSR1) {
            float ps[8] = {1.0f / iw, 1.0f / ih, iw, ih, (float)ow, (float)oh};
            post_pass(cb, AB("sgsrfetch") == 1 ? "sgsr1f.frag" : "sgsr1.frag", in, 1, o, ps, false);
        } else {
            TexBackend *e = post_image(5, ow, oh, b->format);
            float pe[8] = {iw / ow, ih / oh, 0.5f * iw / ow - 0.5f, 0.5f * ih / oh - 0.5f, iw, ih};
            post_pass(cb, "easu.frag", in, 1, e, pe, false);
            gp_mark(cb, "scene upscale: rcas");
            float pr_[8] = {exp2f(-0.2f), 0, 0, 0, (float)ow, (float)oh};  // (sharpness 0.2 stops: AMD's default)
            VkImageView ri[3] = {post_view(e)};
            post_pass(cb, "rcas.frag", ri, 1, o, pr_, false);
        }
        vk_full_barrier(cb);
    done:
        scene_up.t = t;
        scene_up.img = o;
        scene_up.view = post_view(o);
        scene_up.sx = (float)ow / (float)t->width;
        scene_up.sy = (float)oh / (float)t->height;
        static uint32_t lw, lh, low, loh;
        static int lmode = -1;
        if (b->width != lw || b->height != lh || ow != low || oh != loh || mode != lmode)
            LOG("[post] scene %ux%u -> %s %ux%u (format %d)\n", b->width, b->height,
                mode == UPSCALE_S2NSR ? "s2nsr" : mode == UPSCALE_SGSR1 ? "sgsr1" : "fsr1", ow, oh, b->format);
        lw = b->width; lh = b->height; low = ow; loh = oh; lmode = mode;
        return;
    }
}

// Settings > Video > "Scaling filter" (g_settings.scale_filter) acts here, the one place the final image (3D scene and
// HUD) is resized to the window - the game's frames and frame generation's alike (device.c vk_present_now) - and only
// when the image is smaller than its place: Output resolution below the screen's lines, scaled by the GPU. With
// "Scaling to the screen: Display" the window images are the final image's size (device.c swap_size): drawn 1:1 here,
// the display scales them with its own filter. Bilinear: the linear sampler, as the present always was; Nearest
// neighbor: the nearest sampler; Bicubic: present_bicubic.frag (shaders.c); AMD FSR 1: post_process's EASU + RCAS to
// the image's size in the window, then drawn 1:1. Drawn 1:1 (Output resolution Screen, Display, FSR 1 done): bilinear,
// whatever is chosen. Not the 3D scene's upscale into the final image (Upscaler: scene_upscale) nor the anti-aliasing
// (post_process), which come before.
static bool g_present_scaled;
bool vk_present_scaled(void) { return g_present_scaled; }  // (menu.mm: the last present scaled the final image up)

// Inside the window image's rendering (device.c vk_frame_begin): the game image into (vx, vy, vw, vh).
void vk_present_draw(VkCommandBuffer cb, TexBackend *b, float vx, float vy, float vw, float vh, const float pv[8]) {
    if (!b || !b->image || (b->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT)) return;
    double ow = pv[6] > 0 ? vw / pv[6] : vw, oh = pv[7] > 0 ? vh / pv[7] : vh;  // (the whole image's size in the window)
    uint32_t iw, ih;
    VkImageView src = post_process(cb, b, ow, oh, &iw, &ih);
    g_present_scaled = ow > b->width + 1 || oh > b->height + 1;
    int filter = ow > iw + 1 || oh > ih + 1 ? scale_filter_now() : SCALE_FILTER_BILINEAR;
    {
        static int last = -1;
        int now = filter * 2 + (iw != b->width);
        if (now != last)
            LOG("[present] %ux%u -> %.0fx%.0f: %s\n", iw, ih, ow, oh, filter == SCALE_FILTER_NEAREST ? "nearest"
                : filter == SCALE_FILTER_BICUBIC ? "bicubic" : iw != b->width ? "fsr1 done, bilinear 1:1" : "bilinear");
        last = now;
    }
    VkPipeline p = present_pipeline_fs(g_vk.sc_format, filter == SCALE_FILTER_BICUBIC ? "present_bicubic.frag" : "present.frag");
    VkDescriptorSet ds = vk_alloc_set(present_set_layout);
    VkDescriptorImageInfo ii = {vk_default_sampler(filter != SCALE_FILTER_NEAREST), src, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet w = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 0, .descriptorCount = 1,
                              .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii};
    vkUpdateDescriptorSets(g_vk.dev, 1, &w, 0, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, present_layout, 0, 1, &ds, 0, NULL);
    VkViewport vp = {vx, vy, vw, vh, 0, 1};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdPushConstants(cb, present_layout, VK_SHADER_STAGE_VERTEX_BIT, 0, 32, pv);
    ss_forget();  // (static-VI pipeline and another layout: draws bind their state again; from BOTWRecomp 8146cfa)
    vkCmdDraw(cb, 3, 1, 0, 0);
    gp_mark(cb, "present: done (the menus and overlay after it)");  // ([gpuprof]: the final draw's own row ends here)
    VkViewport full = {0, 0, (float)g_vk.sc_extent.width, (float)g_vk.sc_extent.height, 0, 1};
    vkCmdSetViewport(cb, 0, 1, &full);
}

// Pre-rotation (device.c vk_frame_end): the landscape window image src into the portrait window image whose rendering
// is begun, turned a quarter (mode 1 / 2, present.vert), texel for texel.
void vk_present_rotate(VkCommandBuffer cb, VkImageView src, int mode) {
    VkPipeline p = present_pipeline(g_vk.sc_format);
    VkDescriptorSet ds = vk_alloc_set(present_set_layout);
    VkDescriptorImageInfo ii = {vk_default_sampler(false), src, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet w = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 0, .descriptorCount = 1,
                              .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii};
    vkUpdateDescriptorSets(g_vk.dev, 1, &w, 0, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, present_layout, 0, 1, &ds, 0, NULL);
    float pv[8] = {0, (float)mode, 0, 0, 0, 0, 1, 1};
    vkCmdPushConstants(cb, present_layout, VK_SHADER_STAGE_VERTEX_BIT, 0, 32, pv);
    ss_forget();
    vkCmdDraw(cb, 3, 1, 0, 0);
}

// Screenshot of a game texture (presented crop applied to build/frame_* shots), via the present shader into RGBA8.
// (debug frame, LARECOMP_DEBUG_RAW_PASSES=1) a color target's texels as they are, level 0 / layer 0: <path>.raw, its
// Vulkan format and size in the log - the PNGs clip HDR values at 1
static void save_texture_raw(TexBackend *b, const char *path, uint32_t layer) {
    uint32_t bpp = 0;
    VkImageAspectFlags asp = VK_IMAGE_ASPECT_COLOR_BIT;
    switch (b->format) {
    // (depth: the pass's layer, D16 / D32 float as stored - a shadow cascade's values to compare with an emulator's)
    case VK_FORMAT_D16_UNORM: bpp = 2; asp = VK_IMAGE_ASPECT_DEPTH_BIT; break;
    case VK_FORMAT_D32_SFLOAT: bpp = 4; asp = VK_IMAGE_ASPECT_DEPTH_BIT; break;
    case VK_FORMAT_R16G16B16A16_SFLOAT: bpp = 8; break;
    case VK_FORMAT_R32G32B32A32_SFLOAT: bpp = 16; break;
    case VK_FORMAT_B10G11R11_UFLOAT_PACK32: case VK_FORMAT_R32_SFLOAT: case VK_FORMAT_R16G16_SFLOAT:
    case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_A2B10G10R10_UNORM_PACK32: bpp = 4; break;
    case VK_FORMAT_R16_SFLOAT: bpp = 2; break;
    default: return;
    }
    if (!(b->aspect & asp) || b->samples > 1) return;
    vk_end_pass();
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    uint64_t size = (uint64_t)b->width * b->height * bpp;
    VkSpan out = vk_readback(size);
    VkBufferImageCopy c = {.bufferOffset = out.off, .imageSubresource = {asp, 0, layer, 1},
                           .imageExtent = {b->width, b->height, 1}};
    vkCmdCopyImageToBuffer(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &c);
    renderer_flush();
    vk_readback_ready(size);
    char rp[300];
    snprintf(rp, sizeof rp, "%s.raw", path);
    FILE *f = fopen(rp, "wb");
    if (f) { fwrite(out.ptr, 1, size, f); fclose(f); }
    LOG("[vk] raw %s: %ux%u vkformat %d\n", rp, b->width, b->height, (int)b->format);
}

void renderer_save_texture_tex(TexBackend *b, const char *path) {
    extern uint32_t vk_dump_depth_layer;
    if (!b || !b->image || ((b->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT) && vk_dump_depth_layer == ~0u)) return;
    extern const float *vk_shot_crop(void);
    float crop[4] = {0, 0, 1, 1};
    if (strstr(path, "frame_")) memcpy(crop, vk_shot_crop(), sizeof crop);
    uint32_t w = (uint32_t)(b->width * crop[2]), h = (uint32_t)(b->height * crop[3]);
    if (!w || !h) return;
    vk_end_pass();
    VkImage img;
    VmaAllocation mem;
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM,
                            .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                            .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &img, &mem, NULL));
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    vk_image_init_layout(cb, img, VK_IMAGE_ASPECT_COLOR_BIT);
    VkImageViewCreateInfo vci = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img, .viewType = VK_IMAGE_VIEW_TYPE_2D,
                                 .format = VK_FORMAT_R8G8B8A8_UNORM, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkImageView tv;
    VK_CHECK(vkCreateImageView(g_vk.dev, &vci, NULL, &tv));
    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = tv, .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
                                    .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {w, h}}, .layerCount = 1,
                          .colorAttachmentCount = 1, .pColorAttachments = &ca};
    const VkFormat rgba8 = VK_FORMAT_R8G8B8A8_UNORM;
    vk_begin_rendering(cb, &ri, &rgba8, VK_FORMAT_UNDEFINED, VK_SAMPLE_COUNT_1_BIT);
    VkPipeline p = present_pipeline_fs(VK_FORMAT_R8G8B8A8_UNORM, strstr(path, "pass_") ? "present_a.frag" : "present.frag");
    VkDescriptorSet ds = vk_alloc_set(present_set_layout);
    VkDescriptorImageInfo ii = {vk_default_sampler(true), raw_view(b), VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet wr = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 0, .descriptorCount = 1,
                               .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii};
    vkUpdateDescriptorSets(g_vk.dev, 1, &wr, 0, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, present_layout, 0, 1, &ds, 0, NULL);
    VkViewport vp = {0, 0, (float)w, (float)h, 0, 1};
    VkRect2D sc = {{0, 0}, {w, h}};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
    float pv[8] = {renderer_origin_lower_left() && !strstr(path, "window") ? 1.0f : 0.0f, 0, 0, 0, crop[0], crop[1], crop[2], crop[3]};
    vkCmdPushConstants(cb, present_layout, VK_SHADER_STAGE_VERTEX_BIT, 0, 32, pv);
    ss_forget();  // (static-VI pipeline and another layout: draws bind their state again; from BOTWRecomp 8146cfa)
    vkCmdDraw(cb, 3, 1, 0, 0);
    vk_end_rendering(cb);
    vk_full_barrier(cb);
    VkSpan out = vk_readback((uint64_t)w * h * 4);
    VkBufferImageCopy c = {.bufferOffset = out.off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {w, h, 1}};
    vkCmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &c);
    renderer_flush();
    vk_readback_ready((uint64_t)w * h * 4);
    vk_save_png(path, out.ptr, w, h);
    vk_rp_forget_view(tv);
    vkDestroyImageView(g_vk.dev, tv, NULL);
    vmaDestroyImage(g_vk.vma, img, mem);
}

// ================================================================== executor (renderer.m exec_list)
// LARECOMP_VK_SPLIT_US=<us> (Android, async; 3000 on Turnip): a pass translating that long without a submission is
// ended and submitted after a draw, so the GPU starts on it while the rest is translated (the next draw reopens it,
// loading its targets). BOTW's G-buffer is one pass of ~3250 draws, ~10 ms of translation the GPU waited for.
// LARECOMP_AB=<frames>:<switch> (a measurement): the switch alternates every <frames> presented frames - on (1) in
// the odd stretches - so both sides run in the same heat (back-to-back runs on a warm phone differed by more than the
// change); LARECOMP_LOG_PACE tags each frame "ab 0/1". Switches: split (no long-pass split), ubo (constant buffers
// read in place), sgsr (Snapdragon GSR 1 for the scene instead of the setting's upscaler), nobarrier (no barrier at
// the start of a pass: unsafe, what they cost), copy (feedback copies instead of in-place reads), chunk (submissions
// every 0.5 ms of translation instead of LARECOMP_VK_CHUNK_US), nosubmit (neither the long-pass split nor the chunks),
// sgsrfetch (the scene upscale's SGSR 1 with texelFetch, as on Turnip), fbnobreak (a target its pass wrote, read in
// place without ending the pass first - resolve_feedback: unsafe, what those pass breaks cost on a tile GPU), dcopy
// (depth sampled after its pass wrote it: a copy instead of ending the pass, the rule off Mali - resolve_feedback), fbbar
// (a colour target its pass wrote, read after a barrier per region inside the pass instead of ending it - resolve_feedback:
// what that barrier costs, the read itself still undefined), inatt (with LARECOMP_FEEDBACK_INPUT_ATT=1: side 1 reads those
// targets as input attachments, side 0 ends the pass as without it - resolve_feedback). -1:
// not under test.
int vk_ab(const char *what) {
    int n = ab_n;
    static char w[32];
    if (n < 0) {
        const char *e = getenv("LARECOMP_AB"), *c = e ? strchr(e, ':') : NULL;
        n = e ? atoi(e) : 0;
        snprintf(w, sizeof w, "%s", c ? c + 1 : "");
        ab_n = n > 0 ? n : 0;
    }
    if (n <= 0 || (what && strcmp(what, w))) return -1;
    return (int)((renderer_present_count() / (uint64_t)n) & 1);
}

static void split_long_pass(void) {
#ifdef __ANDROID__
    static long split = -1;
    if (split < 0) {  // (3 ms by default; not on Qualcomm's driver, as LARECOMP_VK_CHUNK_US)
        extern bool vk_driver_is_qualcomm(void);
        const char *e = getenv("LARECOMP_VK_SPLIT_US");
        split = e ? atol(e) : vk_driver_is_qualcomm() ? 0 : 3000;
    }
    extern bool vk_async_on(void);
    static unsigned n;  // (the clock every 32 draws: a clock read per draw showed up in the profile)
    if (split > 0 && in_pass && !(++n & 31) && AB("split") != 1 && vk_async_on() && last_submit_ns &&
        SDL_GetTicksNS() - last_submit_ns > (uint64_t)split * 1000 && !no_chunks_now())
        renderer_submit();
#endif
}

// Render enable (nvnCommandBufferSetRenderEnable / ...Conditional): while off, draws and clears do nothing. The
// conditional form compares two counter reports at an address as the list runs - the counters are written then too,
// in order (CMD_REPORT_COUNTER) - as Maxwell does (yuzu ProcessQueryCondition): each report's 64-bit value, at +0 and
// +16, mode 0 renders when equal, 1 when not. TOTK clears a transient target "on first use" so: a clear under
// "render if the slot's report differs from zero", and a timestamp report into the slot right after. Ignored, every
// such clear ran: its half-resolution lighting array was cleared before each lighting group and before the ambient
// pass read it - cave rock and cutscene backdrops lit by fog alone. LARECOMP_NO_RENDER_ENABLE=1: ignored, as before.
static bool render_off;
static bool render_enable_on(void) {
    static int on = -1;
    if (on < 0) on = getenv("LARECOMP_NO_RENDER_ENABLE") == NULL;
    return on;
}

static void exec_list(uint64_t handle, int depth) {
    uint64_t p = handle;
    for (int guard = 0; guard < 10000000; guard++) {
        CmdRec *r = (CmdRec *)(uintptr_t)p;
        void *x = r->extra;
        g_cur_rec = r;
        if (nlclear && r->op != CMD_CLEAR_COLOR && r->op != CMD_CLEAR_DEPTH_STENCIL) nlclear = 0;  // (begin_pass's, used up)
        if (r->op < CMD_COUNT) op_counts[r->op]++;
        if (render_off && (r->op == CMD_DRAW_ARRAYS || r->op == CMD_DRAW_ELEMENTS || r->op == CMD_DRAW_ARRAYS_INDIRECT ||
                           r->op == CMD_DRAW_ELEMENTS_INDIRECT || r->op == CMD_DRAW_TEXTURE || r->op == CMD_CLEAR_COLOR ||
                           r->op == CMD_CLEAR_DEPTH_STENCIL || r->op == CMD_CLEAR_TEXTURE)) {
            static int log = -1;  // (LARECOMP_LOG_RENDER_ENABLE: how many draws and clears were left out, every 120 frames)
            static uint64_t ndraw, nclear, at;
            if (log < 0) log = getenv("LARECOMP_LOG_RENDER_ENABLE") != NULL;
            bool clr = r->op == CMD_CLEAR_COLOR || r->op == CMD_CLEAR_DEPTH_STENCIL || r->op == CMD_CLEAR_TEXTURE;
            clr ? nclear++ : ndraw++;
            if (log && renderer_present_count() >= at) {
                at = renderer_present_count() + 120;
                LOG("[vk] render enable: %llu draws, %llu clears left out\n", (unsigned long long)ndraw, (unsigned long long)nclear);
                ndraw = nclear = 0;
            }
            p += r->size;
            continue;
        }
        if ((dchain || dchain_after) && r->op != CMD_DISPATCH && !dchain_keeps(r->op)) {  // (the dispatches' run ends)
            dchain = false;
            if (dchain_after) rpFullBarrier(vk_cmd_rp());
            dchain_after = false;
        }
        switch (r->op) {
        case CMD_SET_RENDER_ENABLE: render_off = render_enable_on() && r->x[0] == 0; break;
        case CMD_SET_RENDER_ENABLE_COND: {  // (mode, counters address)
            const uint64_t *v = (const uint64_t *)(uintptr_t)r->x[1];
            render_off = false;
            if (!render_enable_on() || (uint64_t)(uintptr_t)v < GUEST_LO || (uint64_t)(uintptr_t)v + 32 > GUEST_HI) break;
            bool eq = v[0] == v[2];
            render_off = r->x[0] == 0 ? !eq : eq;
            static int log = -1, nlog;
            if (log < 0) log = getenv("LARECOMP_LOG_RENDER_ENABLE") != NULL;
            if (log && nlog++ < 60)
                LOG("[vk] frame %llu: render enable if %s: %llx vs %llx -> %s\n", (unsigned long long)renderer_present_count(),
                    r->x[0] == 0 ? "equal" : "not equal", (unsigned long long)v[0], (unsigned long long)v[2], render_off ? "off" : "on");
            break;
        }
        case CMD_END: return;
        case CMD_JUMP: p = r->x[0]; continue;
        case CMD_CALL: {
            const uint64_t *h = x;
            for (uint64_t i = 0; i < r->x[0] && depth < 8; i++) exec_list(h[i], depth + 1);
            break;
        }
        case CMD_BIND_PROGRAM: st.program = (NvnProgram *)(uintptr_t)r->x[0]; break;
        case CMD_BIND_BLEND: { uint8_t *b = x; pipeline_dirty |= memcmp(st.blend[b[0] & 7], b, 8) != 0; memcpy(st.blend[b[0] & 7], b, 8); break; }
        case CMD_BIND_CHANNEL_MASK: pipeline_dirty |= memcmp(&st.channel_mask, x, 4) != 0; memcpy(&st.channel_mask, x, 4); break;
        case CMD_BIND_COLOR: pipeline_dirty |= memcmp(st.color_state, x, 4) != 0; memcpy(st.color_state, x, 4); break;
        case CMD_BIND_DEPTH_STENCIL: memcpy(st.ds, x, 8); break;
        case CMD_BIND_MULTISAMPLE: pipeline_dirty |= st.ms[0xC] != ((uint8_t *)x)[0xC]; memcpy(st.ms, x, 0x18); break;
        case CMD_BIND_POLYGON: pipeline_dirty |= st.poly[2] != ((uint8_t *)x)[2]; memcpy(st.poly, x, 4); break;
        case CMD_BIND_VERTEX_ATTRIB: {
            int n = (int)r->x[0] > 16 ? 16 : (int)r->x[0];
            bool chg = n != st.nattrib || memcmp(st.attrib, x, n * 4) != 0;  // (from BOTWRecomp 8146cfa)
            if (chg) vi_gen++;
            if (!g_vk.dyn_vi) pipeline_dirty |= chg;
            st.nattrib = n;
            memcpy(st.attrib, x, n * 4);
            break;
        }
        case CMD_BIND_VERTEX_STREAM: {
            int n = (int)r->x[0] > 16 ? 16 : (int)r->x[0];
            bool chg = n != st.nstream || memcmp(st.stream, x, n * 8) != 0;
            if (chg) vi_gen++;
            if (!g_vk.dyn_vi) pipeline_dirty |= chg;
            st.nstream = n;
            memcpy(st.stream, x, n * 8);
            break;
        }
        case CMD_BIND_VERTEX_BUFFERS:
            for (uint64_t i = 0; i < r->x[1] && r->x[0] + i < 16; i++) memcpy(&st.vbuf[r->x[0] + i], (uint8_t *)x + i * 16, 16);
            break;
        case CMD_BIND_UNIFORM_BUFFERS:
#ifdef __ANDROID__
            if (r->x[0] == 0 && r->x[1] <= NVN_MODEL_SLOT && r->x[2] > NVN_MODEL_SLOT - r->x[1]) {
                size_t original = sizeof(CmdRec) + r->x[2] * 16;
                submitted_model = r->size == original + NVN_MODEL_BLOCK_BYTES ? (const uint8_t *)r + original : NULL;
                if (submitted_model) memcpy(&submitted_model_addr, r->extra + (NVN_MODEL_SLOT - r->x[1]) * 16, 8);
            }
#endif
            for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 18 && r->x[0] < 6; i++)
                memcpy(&st.ubuf[r->x[0]][r->x[1] + i], (uint8_t *)x + i * 16, 16);
            break;
        case CMD_BIND_STORAGE_BUFFERS:
            for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 16 && r->x[0] < 6; i++)
                memcpy(&st.sbuf[r->x[0]][r->x[1] + i], (uint8_t *)x + i * 16, 16);
            break;
        case CMD_BIND_TEXTURES:
            for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 32 && r->x[0] < 6; i++)
                memcpy(&st.tex[r->x[0]][r->x[1] + i], (uint8_t *)x + i * 8, 8);
            break;
        case CMD_BIND_TEXTURES_DEFERRED:  // (stage, first, count, handles): the handles as they are now
            if (r->x[3] >= GUEST_LO && r->x[3] + r->x[2] * 8 <= GUEST_HI)
                for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 32 && r->x[0] < 6; i++)
                    memcpy(&st.tex[r->x[0]][r->x[1] + i], (const uint8_t *)(uintptr_t)r->x[3] + i * 8, 8);
            break;
        case CMD_BIND_IMAGES:
            for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 8 && r->x[0] < 6; i++)
                memcpy(&st.img[r->x[0]][r->x[1] + i], (uint8_t *)x + i * 8, 8);
            break;
        case CMD_SET_TEXTURE_POOL: st.tpool = (NvnDescPool *)(uintptr_t)r->x[0]; break;
        case CMD_SET_SAMPLER_POOL: st.spool = (NvnDescPool *)(uintptr_t)r->x[0]; break;
        case CMD_SET_RENDER_TARGETS: {
            const struct { uint64_t tex[8]; NvnTextureView views[8]; uint8_t has_view[8]; uint64_t depth;
                           NvnTextureView dview; uint8_t has_dview; } *rt = x;
            RtState prev = st.rt;  // the same targets again: keep the pass (a restart = full barrier + reload)
            memset(&st.rt, 0, sizeof st.rt);
            st.rt.ncolor = (int)r->x[0] > 8 ? 8 : (int)r->x[0];
            for (int i = 0; i < st.rt.ncolor; i++) {
                st.rt.color[i] = (NvnTexture *)(uintptr_t)rt->tex[i];
                st.rt.cview[i] = rt->views[i];
                st.rt.has_cview[i] = rt->has_view[i];
            }
            st.rt.depth = (NvnTexture *)(uintptr_t)rt->depth;
            st.rt.dview = rt->dview;
            st.rt.has_dview = rt->has_dview;
            static int always = -1;
            if (always < 0) always = getenv("LARECOMP_VK_PASS_RESTART") != NULL;
            if (always || memcmp(&prev, &st.rt, sizeof prev)) {
                if (in_pass && !st.rt_dirty) prof_dirty[3]++;
                st.rt_dirty = true;
                snapshots_flush_fb_dirty("rt-change");
            }
            break;
        }
        case CMD_SET_VIEWPORTS:
            for (uint64_t i = 0; i < r->x[1] && r->x[0] + i < 16; i++) memcpy(st.viewport[r->x[0] + i], (uint8_t *)x + i * 16, 16);
            break;
        case CMD_SET_SCISSORS:
            for (uint64_t i = 0; i < r->x[1] && r->x[0] + i < 16; i++) memcpy(st.scissor[r->x[0] + i], (uint8_t *)x + i * 16, 16);
            break;
        case CMD_SET_DEPTH_RANGES:
            for (uint64_t i = 0; i < r->x[1] && r->x[0] + i < 16; i++) memcpy(st.depth_range[r->x[0] + i], (uint8_t *)x + i * 8, 8);
            break;
        case CMD_SET_BLEND_COLOR: memcpy(st.blend_color, x, 16); break;
        case CMD_SET_STENCIL: {
            int face = (int)r->x[0];
            for (int f = 0; f < 2; f++) {
                if (!(face & (1 << f))) continue;
                if (r->x[6] == 0) st.stencil_ref[f] = (uint32_t)r->x[1];
                else if (r->x[6] == 1) st.stencil_mask[f] = (uint32_t)r->x[1];
                else st.stencil_vmask[f] = (uint32_t)r->x[1];
            }
            break;
        }
        case CMD_SET_POLYGON_OFFSET: memcpy(st.poly_offset, r->f, sizeof st.poly_offset); break;
        case CMD_SET_PRIMITIVE_RESTART: st.prim_restart = r->x[0] != 0; st.restart_index = (uint32_t)r->x[1]; break;
        case CMD_SET_DEPTH_CLAMP: pipeline_dirty |= st.depth_clamp != (r->x[0] != 0); st.depth_clamp = r->x[0] != 0; break;
        case CMD_SET_COPY_STRIDES: break;  // (no longer recorded: each copy carries its strides)
        case CMD_CLEAR_COLOR: {
            snap_reason = "clear-color"; snapshots_invalidate(NULL);
            int index = (int)r->x[0];
            static long clears_from = -1;  // (LARECOMP_LOG_CLEARS=<from frame>)
            if (clears_from < 0) clears_from = getenv("LARECOMP_LOG_CLEARS") ? atol(getenv("LARECOMP_LOG_CLEARS")) : 0x7fffffffL;
            if ((long)renderer_present_count() >= clears_from && index < st.rt.ncolor && st.rt.color[index]) {
                const float *c = x;
                LOG("[cclear] frame %llu idx %d %ux%u f%#x @%llx mask %#x color %.3f %.3f %.3f %.3f\n",
                    (unsigned long long)renderer_present_count(), index, st.rt.color[index]->width, st.rt.color[index]->height,
                    st.rt.color[index]->format, (unsigned long long)st.rt.color[index]->addr, (uint32_t)r->x[2], c[0], c[1], c[2], c[3]);
            }
            if (ct_on() && index < st.rt.ncolor && st.rt.color[index])
                LOG("[ct] clear-color %p mask %#x sc %d %d %d %d\n", (void *)st.rt.color[index], (uint32_t)r->x[2], st.scissor[0][0], st.scissor[0][1],
                    st.scissor[0][2], st.scissor[0][3]);
            {   // (diagnosis) LARECOMP_SKIP_CLEAR=<w>x<h>:<hex nvn format>:<hex mask of target indices>: those clears not done
                static int sw = -1, sh, sf, sm;
                if (sw < 0) { sw = 0; const char *e = getenv("LARECOMP_SKIP_CLEAR"); if (e) sscanf(e, "%dx%d:%x:%x", &sw, &sh, &sf, &sm); }
                NvnTexture *ct = index < st.rt.ncolor ? st.rt.color[index] : NULL;
                if (sw && ct && (int)ct->width == sw && (int)ct->height == sh && (int)ct->format == sf && index < 8 && (sm >> index & 1))
                    break;
            }
            if (index < st.rt.ncolor && st.rt.color[index]) alias_before_write(st.rt.color[index], 0, "clear");
            if (index < st.rt.ncolor && st.rt.color[index]) clear(index, (int)r->x[5], x, (uint32_t)r->x[2], false, 0, false, 0, 0);
            break;
        }
        case CMD_CLEAR_TEXTURE: {
            // ClearTexture(cmd, texture, view, region, color, mask): a render-target clear of the texture alone (renderer.m)
            const struct { uint64_t tex; NvnTextureView view; uint8_t has_view; int32_t region[6]; float color[4]; } *ct = x;
            NvnTexture *t = (NvnTexture *)(uintptr_t)ct->tex;
            if (!t) break;
            snap_reason = "clear-texture"; snapshots_invalidate(NULL);
            alias_before_write(t, 0, "clear");
            RtState saved = st.rt;
            int32_t sc[4];
            memcpy(sc, st.scissor[0], sizeof sc);
            vk_end_pass();
            memset(&st.rt, 0, sizeof st.rt);
            st.rt.ncolor = 1;
            st.rt.color[0] = t;
            if (ct->has_view) { st.rt.cview[0] = ct->view; st.rt.has_cview[0] = 1; }
            st.rt_dirty = true;
            const int32_t *rg = ct->region;
            if (rg[3] > 0 && rg[4] > 0) { st.scissor[0][0] = rg[0]; st.scissor[0][1] = rg[1]; st.scissor[0][2] = rg[3]; st.scissor[0][3] = rg[4]; }
            else { st.scissor[0][0] = st.scissor[0][1] = 0; st.scissor[0][2] = st.scissor[0][3] = 16384; }
            // The region's z offset and depth: layers [view's first + z, + depth) of an array texture, each its own
            // pass with a one-layer view of it (from totk-android b028bc4: it cleared them too). Only arrays: a 3D
            // texture's slices aren't reachable the same way through these views, so those clear the view's one
            // layer as before. Logged once when it happens, to learn whether the game uses it.
            const uint32_t cmask = (uint32_t)r->x[4] ? (uint32_t)r->x[4] : 0xF;
            uint32_t nz = 1, z0 = 0, nlay = 0;
            if (rg[2] != 0 || rg[5] > 1) {
                TexBackend *tb = vk_tex(t, true);
                bool arr = tb && tb->layers > 1 && tb->depth == 1;
                static int logged;
                if (!logged++)
                    LOG("[vk] ClearTexture with z %d depth %d on a %s texture (%ux%ux%u layers %u)\n", rg[2], rg[5], arr ? "array" : "non-array",
                        t->width, t->height, t->depth, tb ? tb->layers : 0);
                if (arr) {
                    nlay = tb->layers;
                    nz = rg[5] > 1 ? (uint32_t)rg[5] : 1;
                    z0 = rg[2] > 0 ? (uint32_t)rg[2] : 0;
                    if (ct->has_view && (ct->view.setmask & 2)) z0 += ct->view.min_layer;
                }
            }
            if (!nlay) clear(0, (int)r->x[6], ct->color, cmask, false, 0, false, 0, 0);
            else
                for (uint32_t i = 0; i < nz && z0 + i < nlay; i++) {
                    NvnTextureView v = ct->has_view ? ct->view : (NvnTextureView){0};
                    v.setmask |= 2;
                    v.min_layer = (uint16_t)(z0 + i);
                    st.rt.cview[0] = v;
                    st.rt.has_cview[0] = 1;
                    st.rt_dirty = true;
                    clear(0, (int)r->x[6], ct->color, cmask, false, 0, false, 0, 0);
                    vk_end_pass();
                }
            vk_end_pass();
            st.rt = saved;
            memcpy(st.scissor[0], sc, sizeof sc);
            st.rt_dirty = true;
            break;
        }
        case CMD_CLEAR_DEPTH_STENCIL:
            snap_reason = "clear-depth"; snapshots_invalidate(NULL);
            if (ct_on() && st.rt.depth)
                LOG("[ct] clear-depth %p d%d s%d sc %d %d %d %d\n", (void *)st.rt.depth, r->x[0] != 0, r->x[2] != 0, st.scissor[0][0],
                    st.scissor[0][1], st.scissor[0][2], st.scissor[0][3]);
            if (st.rt.depth && naliases) {  // (copy aliases: which aspects of the depth target this clear replaces whole)
                NvnTexture *d = st.rt.depth;
                bool whole = st.scissor[0][0] <= 0 && st.scissor[0][1] <= 0 && (int64_t)st.scissor[0][0] + st.scissor[0][2] >= (int64_t)d->width &&
                             (int64_t)st.scissor[0][1] + st.scissor[0][3] >= (int64_t)d->height &&
                             !(st.rt.has_dview && (((st.rt.dview.setmask & 1) && st.rt.dview.base_level) ||
                                                   ((st.rt.dview.setmask & 2) && st.rt.dview.min_layer)));
                for (int i = 0; i < st.rt.ncolor; i++)  // (the clear covers the smallest attachment only)
                    if (st.rt.color[i] && (st.rt.color[i]->width < d->width || st.rt.color[i]->height < d->height)) whole = false;
                VkImageAspectFlags full = 0;
                if (whole && r->x[0] != 0) full |= VK_IMAGE_ASPECT_DEPTH_BIT;
                if (whole && renderer_format_has_stencil(d->format) && (r->x[2] & 0xFF) == 0xFF) full |= VK_IMAGE_ASPECT_STENCIL_BIT;
                if (!renderer_format_has_stencil(d->format)) full |= VK_IMAGE_ASPECT_STENCIL_BIT;
                if (ct_on())
                    LOG("[ct] alias clear %p full %#x (whole %d, x0 %llu x1 %#llx x2 %#llx, dview %d/%#x, ncolor %d)\n", (void *)d, full, whole,
                        (unsigned long long)r->x[0], (unsigned long long)r->x[1], (unsigned long long)r->x[2], st.rt.has_dview,
                        st.rt.dview.setmask, st.rt.ncolor);
                alias_before_write(d, full, "clear");
            }
            if (st.rt.depth) {
                bool has_stencil = renderer_format_has_stencil(st.rt.depth->format);
                clear(-1, 0, NULL, 0, r->x[0] != 0, r->f[0], has_stencil && r->x[2] != 0, (uint32_t)r->x[1], (uint32_t)r->x[2]);
            }
            break;
        case CMD_DISPATCH: dispatch_compute((uint32_t)r->x[0], (uint32_t)r->x[1], (uint32_t)r->x[2]); break;
        case CMD_DRAW_ARRAYS: draw(r, false); split_long_pass(); break;
        case CMD_DRAW_ELEMENTS: draw(r, true); split_long_pass(); break;
        case CMD_UPDATE_UNIFORM_BUFFER: {
            uint64_t dst = r->x[0] + r->x[2], sz = r->x[3];
            model_device_write(dst, sz);
            if (ct_on()) LOG("[ct] ubo-update %llx + %llx size %llx%s\n", (unsigned long long)r->x[0], (unsigned long long)r->x[2],
                             (unsigned long long)sz, sz && memcmp((const void *)(uintptr_t)dst, x, sz) ? "" : " (same)");
            if (sz && memcmp((const void *)(uintptr_t)dst, x, sz)) {
                memcpy((void *)(uintptr_t)dst, x, sz);
                guest_copy_invalidate(dst, dst + sz);
            }
            break;
        }
        case CMD_BARRIER: snapshots_flush_fb_dirty("barrier"); break;
        case CMD_FENCE_SYNC: {
            static int fence_flush = -1;
            if (fence_flush < 0) fence_flush = getenv("LARECOMP_FENCE_FLUSH") ? 1 : 0;
            if (fence_flush) renderer_flush();
            extern void nvn_sync_set_seq(uint64_t guest, uint64_t seq);
            if (r->x[1]) nvn_sync_set_seq(r->x[1], renderer_fence_seq());
            break;
        }
        case CMD_REPORT_COUNTER: {
            // The game times its GPU work with these (two per frame) and drops to 30 fps when that looks slow: the
            // host clock now, replaced by the GPU's time at this point once the submission is done (cq_resolve).
            uint64_t *out = (uint64_t *)(uintptr_t)r->x[1];
            uint32_t type = (uint32_t)r->x[0];
            model_device_write(r->x[1], 16);
            static uint32_t seen;
            if (type < 32 && !(seen & (1u << type))) { seen |= 1u << type; LOG("[nvn] ReportCounter type %u\n", type); }
            int mode = vk_counter_mode();
            static uint64_t frame_seen = ~0ull, frame_ts;
            extern uint64_t vk_frame_counter(void);
            if (mode == 1 && vk_frame_counter() != frame_seen) { frame_seen = vk_frame_counter(); frame_ts = ns_to_gpu_ticks(plat_now_ns()); }
            if (!out) break;
            if ((uint64_t)(uintptr_t)out < GUEST_LO || (uint64_t)(uintptr_t)out >= GUEST_HI) {  // (not guest memory)
                static int bad;
                if (bad++ < 5) LOG("[nvn] ReportCounter record %p: destination %p is not guest memory, skipped\n", (void *)r, (void *)out);
                break;
            }
            // Type 1 is SAMPLES_PASSED, the game's occlusion test: a count of 0 told it everything it tested was
            // hidden, and what it thinks hidden it stops animating (birds, smoke and mist far off, frozen in the sky
            // until Link moved). It grows by a lot at every report, so any two give a difference: always visible.
            // (LARECOMP_SAMPLES_PASSED=0: zero, as before)
            static int samples = -1;
            static uint64_t samples_n;
            if (samples < 0) samples = !getenv("LARECOMP_SAMPLES_PASSED") || atoi(getenv("LARECOMP_SAMPLES_PASSED")) != 0;
            out[0] = type == 1 && samples ? (samples_n += 1u << 20) : 0;
            out[1] = mode == 1 ? frame_ts : mode == 3 ? SDL_GetTicksNS() : ns_to_gpu_ticks(plat_now_ns());  // (3 legacy: ns, the old bug)
            static uint64_t *prev_out;  // (frame pacing: the pair's start)
            if (mode == 0 || mode == 2) out[1] = pace_end_counter(prev_out, out, out[1]);
            prev_out = out;
            {   // (test) LARECOMP_TEST_COUNTER_DELAY_MS=<ms>: stall the host after a frame's first counter - a slow CPU
                // (LARECOMP_TEST_SLOW_AT=<frame>:<count>: only those presented frames, 40 ms unless the delay is set:
                // the game's dynamic resolution drops at a known frame)
                static double delay = -1;
                static uint64_t delayed_frame = ~0ull, slow_at, slow_n;
                if (delay < 0) {
                    delay = getenv("LARECOMP_TEST_COUNTER_DELAY_MS") ? atof(getenv("LARECOMP_TEST_COUNTER_DELAY_MS")) : 0;
                    const char *e = getenv("LARECOMP_TEST_SLOW_AT");
                    if (e && sscanf(e, "%llu:%llu", (unsigned long long *)&slow_at, (unsigned long long *)&slow_n) == 2 && delay <= 0) delay = 40;
                }
                bool in_window = !slow_n || (renderer_present_count() >= slow_at && renderer_present_count() < slow_at + slow_n);
                if (delay > 0 && in_window && vk_frame_counter() != delayed_frame) {
                    delayed_frame = vk_frame_counter();
                    SDL_DelayPrecise((Uint64)(delay * 1e6));
                }
            }
            if (mode == 2 && type == 0) {  // (type 0: timestamp)
                VkCommandBuffer cb = vk_cmd();  // (first: may begin the buffer, which resets the slot's queries)
                CounterQ *q = &cq[cur_sub];
                pthread_mutex_lock(&cq_lock);
                if (q->pool && q->n < CQ_MAX) {
                    vkCmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, q->pool, q->n);
#ifdef __ANDROID__
                    if (vk_timing_trace_on()) { q->frame[q->n] = vk_frame_counter(); q->host_ns[q->n] = plat_now_ns(); }
#endif
                    q->out[q->n++] = out;
                }
#ifdef __ANDROID__
                else vk_timing_trace_query_failure(-1, 1, q->seq);
#endif
                pthread_mutex_unlock(&cq_lock);
            }
            break;
        }
        case CMD_COPY_TEXTURE_TO_TEXTURE: { const TexRefRec *t = x; copy_texture(&t[0], &t[1], r->x[6]); break; }
        case CMD_DOWNSAMPLE: { const TexRefRec *t = x; copy_texture(&t[0], &t[1], 1); break; }
        // (the strides of the command buffer that recorded the copy: cmdbuf.c record_copy_strides)
        case CMD_COPY_BUFFER_TO_TEXTURE: st.copy_row_stride = r->x[5]; st.copy_image_stride = r->x[6]; copy_buffer_to_texture(r->x[0], x); break;
        case CMD_COPY_TEXTURE_TO_BUFFER: st.copy_row_stride = r->x[5]; st.copy_image_stride = r->x[6]; copy_texture_to_buffer(x, r->x[3]); break;
        case CMD_SIGNAL_EVENT: event_signal(r); break;
        case CMD_DRAW_ARRAYS_INDIRECT: case CMD_DRAW_ELEMENTS_INDIRECT: case CMD_DISPATCH_INDIRECT: {
            static int n[3];
            int k = r->op == CMD_DISPATCH_INDIRECT ? 2 : r->op == CMD_DRAW_ELEMENTS_INDIRECT;
            if (n[k]++ < 4)
                LOG("[vk] %s: not done (frame %llu, fs %016llx)\n", k == 2 ? "DispatchComputeIndirect" : k ? "DrawElementsIndirect" :
                    "DrawArraysIndirect", (unsigned long long)renderer_present_count(), (unsigned long long)g_cur_fs_hash);
            break;
        }
        case CMD_WAIT_EVENT: break;  // (one queue, in order: what it waits for already ran - or is the CPU's to signal)
        case CMD_COPY_BUFFER_TO_BUFFER:
            model_device_write(r->x[1], r->x[2]);
#ifdef __ANDROID__
            if (gpu_buffer_copy(r->x[0], r->x[1], r->x[2])) break;
#endif
            wait_why = "buffer -> buffer copy";
            {   // LARECOMP_LOG_BUFCOPY=1: the first 30 (where in the frame, how large: each waits for the GPU here)
                static int log = -1, n;
                if (log < 0) log = getenv("LARECOMP_LOG_BUFCOPY") != NULL;
                if (log && n++ < 30) {
                    // (whether the GPU writes the source: its bytes before and after the wait)
                    uint64_t h0 = hmix(1469598103934665603ull, (const void *)(uintptr_t)r->x[0], r->x[2] < 4096 ? r->x[2] : 4096);
                    renderer_flush();
                    uint64_t h1 = hmix(1469598103934665603ull, (const void *)(uintptr_t)r->x[0], r->x[2] < 4096 ? r->x[2] : 4096);
                    LOG("[vk] frame %llu: buffer copy %llx -> %llx, %llu bytes; the source %s by the wait\n",
                        (unsigned long long)renderer_present_count(), (unsigned long long)r->x[0], (unsigned long long)r->x[1],
                        (unsigned long long)r->x[2], h0 == h1 ? "unchanged" : "CHANGED");
                }
            }
            renderer_flush();
            memmove((void *)(uintptr_t)r->x[1], (void *)(uintptr_t)r->x[0], r->x[2]);
            break;
        default: break;
        }
        p += r->size;
    }
}

#ifdef __ANDROID__
// LARECOMP_VK_ASYNC=1: queued for the render thread (vulkan/async.c), which runs vk_execute_now
bool vk_async_on(void);
void vk_async_execute(uint64_t handle);
void vk_execute_now(uint64_t handle);
void backend_execute(uint64_t handle) {
    if (vk_async_on()) vk_async_execute(handle);
    else vk_execute_now(handle);
}
void vk_execute_now(uint64_t handle) {
#else
void backend_execute(uint64_t handle) {
#endif
#ifdef __ANDROID__
    if (prewarm_enabled()) prewarm_tick();
#endif
    PROF_T0();
#ifdef __ANDROID__
    game_pending = true;  // (renderer_fence_seq)
#endif
    static int log_lists = -1;  // LARECOMP_LOG_LISTS=1: the command lists of one frame in 120 (draws, passes, time)
    if (log_lists < 0) log_lists = getenv("LARECOMP_LOG_LISTS") != NULL;
    uint64_t ll_d = stat_draws, ll_p = stat_passes, ll_t = log_lists ? plat_now_ns() : 0;
    exec_list(handle, 0);
#ifdef __ANDROID__
    submitted_model = NULL;  // snap_list releases the backing allocation after this request
#endif
    if (log_lists && renderer_present_count() % 120 == 0)
        LOG("[lists] frame %llu: list %llx %llu draws %llu passes %.2f ms\n", (unsigned long long)renderer_present_count(),
            (unsigned long long)handle, (unsigned long long)(stat_draws - ll_d), (unsigned long long)(stat_passes - ll_p),
            (plat_now_ns() - ll_t) / 1e6);
    PROF_ADD(prof_exec);
    if (prof) cum_exec += SDL_GetTicksNS() - prof_t0_;
    static int sync_submit = -1;
    if (sync_submit < 0) sync_submit = getenv("LARECOMP_SYNC_SUBMIT") ? 1 : 0;
    if (sync_submit) renderer_flush();
    else renderer_submit();
#ifdef __ANDROID__
    game_pending = false;
    if (prewarm_enabled()) prewarm_tick();
#endif
}

// What the Vulkan side holds, for the memory mappings log (platform/android.c): on a Mali the process's large mallocs
// and the driver's own maps grew all session long (#249 #264)
int vk_live_counts(char *out, int cap) {
    extern int vk_texture_count(void);
    extern uint64_t vk_texture_bytes(uint64_t *targets);
    uint64_t ring = 0, rt = 0, tex = vk_texture_bytes(&rt);
    for (int i = 0; i < nchunks; i++) ring += chunks[i].size;
    return snprintf(out, (size_t)cap, "programs %d, pipelines %d + compute %d, textures %d (%llu MB, render targets %llu MB), "
                    "ring %llu MB in %d, buffer cache %llu MB", atomic_load(&live_programs), atomic_load(&live_gpipes),
                    atomic_load(&live_cpipes), vk_texture_count(), (unsigned long long)(tex >> 20), (unsigned long long)(rt >> 20),
                    (unsigned long long)(ring >> 20), nchunks, (unsigned long long)(vc_bytes >> 20));
}
