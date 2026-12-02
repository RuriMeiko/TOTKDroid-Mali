// Executes recorded NVN command lists with Vulkan (port of renderer.m; same structure, same behaviour).
#include <SDL3/SDL_cpuinfo.h>
#include "writeback_policy.h"
#include <SDL3/SDL_timer.h>
#include <ctype.h>
#include <dlfcn.h>
#include <float.h>
#include <math.h>
#include <stdarg.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <time.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __ANDROID__
#include <sys/mman.h>
#if defined(__aarch64__)
#include <arm_acle.h>
#include <sys/auxv.h>
#ifndef HWCAP_CRC32
#define HWCAP_CRC32 (1 << 7)
#endif
#endif
#endif

#include "../../hle.h"
#include "../../kernel.h"
#include "../nvn_pool_table.h"
#include "../tex_pool_watch.h"
#include "shaders.h"
#include "shader_meta_cache.h"
#include "vk.h"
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
typedef struct {
    uint64_t fs_hash;
    uint32_t att_bit, fmt, ncolor, draw_w_hit, tex_idx, sg, count;
} BreakHistEnt;
static BreakHistEnt g_break_hist[64];
static int g_break_hist_n;
static void break_hist_add(uint64_t fs_hash, uint32_t sg, uint32_t tex_idx, uint32_t att_bit, uint32_t fmt, uint32_t ncolor, uint32_t draw_w_hit) {
    static int on = -1;
    if (on < 0) on = getenv("LARECOMP_LOG_BREAKS") && atoi(getenv("LARECOMP_LOG_BREAKS")) != 0;
    if (!on) return;
    for (int i = 0; i < g_break_hist_n; i++) {
        if (g_break_hist[i].fs_hash == fs_hash && g_break_hist[i].att_bit == att_bit &&
            g_break_hist[i].tex_idx == tex_idx && g_break_hist[i].sg == sg) {
            g_break_hist[i].count++;
            g_break_hist[i].draw_w_hit |= draw_w_hit;
            return;
        }
    }
    if (g_break_hist_n < 64) {
        g_break_hist[g_break_hist_n++] = (BreakHistEnt){fs_hash, att_bit, fmt, ncolor, draw_w_hit, tex_idx, sg, 1};
    }
}
static uint64_t stat_store_none;      // (attachment tile stores avoided via VK_ATTACHMENT_STORE_OP_NONE)
static uint64_t stat_memo_hits, stat_memo_miss;  // (stage_set: a set as the last draw made it)
static uint64_t stat_vrs_draws;       // (draws executed with coarse fragment shading rate > 1x1)
static uint64_t stat_aot_hits;        // (pipelines adopted instantly from AOT pre-warm table)
static uint64_t stat_aot_progs;       // (programs adopted synchronously from AOT program cache)
static uint64_t stat_aot_cs;          // (compute pipelines adopted synchronously from AOT compute cache)
static int g_exec_depth;              // (current CMD_CALL recursion depth in exec_list)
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
static uint64_t cum_exec, cum_wait, cum_draws, cum_submits, g_cum_dispatches;  // (profiling) never reset: hitch log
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
static uint32_t pass_dup_null;  // (color slots left unbound: their image is bound in another slot - begin_pass)
static uint8_t pass_open_fb_reads;  // (color slots read via subpassLoad on the draw opening this pass)
static uint8_t pass_fb_reads;       // (color slots read via subpassLoad during the open pass)
static uint8_t pass_c_discarded;    // (color slots discarded via CMD_DISCARD_COLOR for this pass -> STORE_OP_DONT_CARE)

// ---- Color targets a pass never draws into, left out of it (a tiler's: Mali; LARECOMP_DETACH=0 / 1: off / on any
// GPU). A tiler loads every attachment into tile memory when a pass begins and stores it all back when it ends, and
// the game's lighting passes keep the whole G-buffer bound while drawing into one target. Which targets a pass writes
// is known only once its draws have run, so it is remembered per pass (its targets and first fragment shader) and the
// next time that pass begins the others are left out (as pass_dup_null's: a draw writing one ends the pass first, so a
// wrong guess costs a pass, not a picture). From SavageWindRecomp's Mali branch (087f2c5, MIT).
#define DET_TAB 4096
#define DET_F_VS_READS      1u
#define DET_F_WRITTEN_VALID 2u
#define DET_F_READS_DIRTY   4u
static struct { uint64_t key; uint8_t written; uint8_t flags; } det_tab[DET_TAB];
static uint64_t pass_key;      // (the open pass's, 0: none)
static uint8_t pass_detached;  // color slots left out of the open pass
static bool det_clear_next;    // (a clear begins the next pass: everything attached)
static uint64_t stat_det_passes, stat_det_slots, stat_det_miss;
static uint64_t stat_tile_discard_dc, stat_tile_load_dc, stat_tile_store_none;
enum {
    LDC_REJ_NO_DRAW,
    LDC_REJ_CNT_INST,
    LDC_REJ_DS_POLY,
    LDC_REJ_PROG_MISS,
    LDC_REJ_FB_DISC,
    LDC_REJ_VS_COV,
    LDC_REJ_NDC,
    LDC_REJ_FEEDBACK,
    LDC_REJ_BLEND_MASK_VP,
    LDC_REJ_N
};
static uint64_t stat_ldc_rej[LDC_REJ_N];
static bool ldc_reject_log_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("LARECOMP_LOG_LDC_REJECT");
        on = e && atoi(e) != 0;
    }
    return on != 0;
}
static uint64_t g_cur_fs_hash;
static int det_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("LARECOMP_DETACH");
        on = e ? atoi(e) != 0 : g_vk.props.vendorID == 0x13B5;
        if (on) LOG("[vk] color targets a pass doesn't draw into left out of it\n");
    }
    return on;
}
static bool det_with_fbfetch_on(void) {
    static int on = -1;
    if (on < 0) on = env_flag("LARECOMP_DET_WITH_FBFETCH", true);
    return on != 0;
}
static bool discard_dont_care_on(void) {
    static int on = -1;
    if (on < 0) {
        bool mali = g_vk.props.vendorID == 0x13B5;
        on = env_flag("LARECOMP_VK_DISCARD_DONT_CARE", mali);
        if (on) LOG("[vk] discard -> STORE_OP_DONT_CARE: on\n");
    }
    return on != 0;
}
static bool load_dont_care_on(void) {
    static int on = -1;
    if (on < 0) {
        bool mali = g_vk.props.vendorID == 0x13B5;
        on = env_flag("LARECOMP_VK_LOAD_DONT_CARE", mali);
        if (on) LOG("[vk] full-screen opaque overwrite -> LOAD_OP_DONT_CARE: on\n");
    }
    return on != 0;
}
static bool keep_discard_on(void) {
    static int on = -1;
    if (on < 0) on = getenv("LARECOMP_KEEP_DISCARD") != NULL;
    return on != 0;
}
static bool pass_summary_on(void) {
    static int on = -1;
    if (on < 0) on = env_flag("LARECOMP_LOG_PASS_SUMMARY", false);
    return on != 0;
}
#define PASS_HIST_MAX 256
typedef struct {
    uint32_t w, h;
    uint8_t ncolor, has_depth, had_fb_fetch, c_load, d_load;
    uint64_t passes, draws;
} PassHistEnt;
static PassHistEnt pass_hist[PASS_HIST_MAX];
static int pass_hist_n;
static uint32_t ps_w, ps_h;
static uint8_t ps_has_depth, ps_fb_fetch, ps_c_load, ps_d_load;
static uint64_t ps_draws;
static void pass_hist_note(uint32_t w, uint32_t h, uint8_t ncolor, uint8_t has_depth, uint8_t fb_fetch, uint8_t c_load,
                           uint8_t d_load, uint64_t draws) {
    for (int i = 0; i < pass_hist_n; i++) {
        PassHistEnt *e = &pass_hist[i];
        if (e->w == w && e->h == h && e->ncolor == ncolor && e->has_depth == has_depth &&
            e->had_fb_fetch == fb_fetch && e->c_load == c_load && e->d_load == d_load) {
            e->passes++;
            e->draws += draws;
            return;
        }
    }
    if (pass_hist_n < PASS_HIST_MAX) {
        pass_hist[pass_hist_n++] = (PassHistEnt){w, h, ncolor, has_depth, fb_fetch, c_load, d_load, 1, draws};
    }
}
static const char *load_kind_str(uint8_t k) {
    return k == 4 ? "dc" : k == 2 ? "clr" : k == 1 ? "load" : k == 3 ? "mix" : "-";
}
static void mali_tile_log_tick(void) {
    if (!det_on() && !discard_dont_care_on() && !load_dont_care_on() && !pass_summary_on() &&
        g_vk.props.vendorID != 0x13B5)
        return;
    static uint64_t next;
    uint64_t now = plat_now_ns();
    if (now < next) return;
    if (next) {
        LOG("[mali-tile] det_passes %llu, det_slots_dropped %llu, det_miss %llu, discard_dont_care %llu, load_dont_care %llu, store_none %llu (10s)\n",
            (unsigned long long)stat_det_passes, (unsigned long long)stat_det_slots, (unsigned long long)stat_det_miss,
            (unsigned long long)stat_tile_discard_dc, (unsigned long long)stat_tile_load_dc,
            (unsigned long long)stat_tile_store_none);
        if (ldc_reject_log_on()) {
            LOG("[ldc-reject] no_draw=%llu cnt_inst=%llu ds_poly=%llu prog_miss=%llu fb_disc=%llu vs_cov=%llu ndc=%llu feedback=%llu blend_mask_vp=%llu\n",
                (unsigned long long)stat_ldc_rej[LDC_REJ_NO_DRAW], (unsigned long long)stat_ldc_rej[LDC_REJ_CNT_INST],
                (unsigned long long)stat_ldc_rej[LDC_REJ_DS_POLY], (unsigned long long)stat_ldc_rej[LDC_REJ_PROG_MISS],
                (unsigned long long)stat_ldc_rej[LDC_REJ_FB_DISC], (unsigned long long)stat_ldc_rej[LDC_REJ_VS_COV],
                (unsigned long long)stat_ldc_rej[LDC_REJ_NDC], (unsigned long long)stat_ldc_rej[LDC_REJ_FEEDBACK],
                (unsigned long long)stat_ldc_rej[LDC_REJ_BLEND_MASK_VP]);
        }
        if (pass_summary_on() && pass_hist_n > 0) {
            uint64_t total_p = 0;
            for (int i = 0; i < pass_hist_n; i++) total_p += pass_hist[i].passes;
            for (int i = 0; i < pass_hist_n - 1; i++) {
                for (int j = i + 1; j < pass_hist_n; j++) {
                    if (pass_hist[j].passes > pass_hist[i].passes) {
                        PassHistEnt tmp = pass_hist[i];
                        pass_hist[i] = pass_hist[j];
                        pass_hist[j] = tmp;
                    }
                }
            }
            int top = pass_hist_n < 20 ? pass_hist_n : 20;
            LOG("[mali-tile] pass summary (top %d of %d patterns, %llu passes, 10s):\n",
                top, pass_hist_n, (unsigned long long)total_p);
            for (int i = 0; i < top; i++) {
                const PassHistEnt *e = &pass_hist[i];
                LOG("[mali-tile]   #%02d %ux%u ncolor=%u depth=%u fb_fetch=%u load=%s/%s passes=%llu draws=%llu\n",
                    i + 1, e->w, e->h, e->ncolor, e->has_depth, e->had_fb_fetch,
                    load_kind_str(e->c_load), load_kind_str(e->d_load),
                    (unsigned long long)e->passes, (unsigned long long)e->draws);
            }
        }
    }
    next = now + 10000000000ull;
    stat_det_passes = stat_det_slots = stat_det_miss = 0;
    stat_tile_discard_dc = stat_tile_load_dc = stat_tile_store_none = 0;
    memset(stat_ldc_rej, 0, sizeof stat_ldc_rej);
    pass_hist_n = 0;
}
static bool vk_fb_fetch_on(void);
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
static bool det_predict_vs(uint64_t key) {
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
#ifdef __ANDROID__
    plat_thread_unpin();
#endif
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
static bool gmem_mali_bda;         // relocated unified heap via vkMapMemory + BDA (vk_prealloc_mali_heap)
static uint64_t gmem_mali_base;    // actual mapped VA of gmem_buf (survives main.c resetting g_heap_base)
static bool mali_heap_noncoherent; // 0xb HOST_CACHED requires flush/invalidate
static bool mali_bda_bound_flush;  // flush GPU-bound heap ranges instead of heap write tracking
static bool mali_prealloc_busy;    // true while vk_prealloc_mali_heap() initializes Vulkan via ui_window_init()
// Page write tracking and the vertex cache's page tables cover two logical spaces:
//   [0, ALIAS_SIZE)              -> [ALIAS_BASE, ALIAS_BASE + ALIAS_SIZE)
//   [ALIAS_SIZE, ALIAS_SIZE+MAX) -> [HEAP_BASE, HEAP_BASE + HEAP_MAX)
// Decoupling from address adjacency lets relocated HEAP_BASE live below or above ALIAS_BASE.
#define VC_HEAP_OFF ALIAS_SIZE
static inline uint64_t vc_span_bytes(void) { return VC_HEAP_OFF + HEAP_MAX; }
static inline bool vc_in_alias(uint64_t addr, uint64_t size) {
    return addr >= ALIAS_BASE && addr <= ALIAS_BASE + ALIAS_SIZE && size <= ALIAS_BASE + ALIAS_SIZE - addr;
}
static inline bool vc_in_heap(uint64_t addr, uint64_t size) {
    return HEAP_BASE && addr >= HEAP_BASE && addr <= HEAP_BASE + HEAP_MAX && size <= HEAP_BASE + HEAP_MAX - addr;
}
static inline uint64_t vc_to_rel(uint64_t addr) {
    return (addr >= ALIAS_BASE && addr < ALIAS_BASE + ALIAS_SIZE) ? (addr - ALIAS_BASE) : (VC_HEAP_OFF + (addr - HEAP_BASE));
}
static inline uint64_t vc_to_addr(uint64_t rel) {
    return rel < VC_HEAP_OFF ? (ALIAS_BASE + rel) : (HEAP_BASE + (rel - VC_HEAP_OFF));
}
static bool gwin_mode;    // (heap placed, larger than a storage buffer reaches, no pointer: draws get a window of it, gwin_prepare)
static uint64_t hch_size;  // (AHardwareBuffer block size; zero for one heap buffer)
static uint64_t gmem_bda;  // the placed heap's device address when shaders reach it by pointer (vk_heap_place), else 0
// LARECOMP_VC_ALIAS=0: the tracking and the cache on the heap alone, as in 0.3.0 (an A/B)
static bool vc_alias_on(void) {
    static int on = -1;
    if (on < 0) on = !getenv("LARECOMP_VC_ALIAS") || atoi(getenv("LARECOMP_VC_ALIAS")) != 0;
    return on;
}
static VkSpan gc_span;    // this draw's / dispatch's copy, gc_size bytes (0: none)
static uint64_t gc_size;
static void gcopy_retire(uint64_t done);
static void ga_flush_dirty(void);
static void ga_invalidate(const void *p, uint64_t len);
static void mali_heap_pre_submit_flush(void);
static bool gpu_nonraster_pending;
static bool pass_is_out;
static uint64_t mali_sbuf_pend[6];
static uint16_t mali_sbuf_dirty[6];
static uint32_t mali_ubuf_dirty[6];
#define MALI_UBUF_SEEN 2048
static struct { uint64_t pend, addr, lim; } mali_ubuf_seen[MALI_UBUF_SEEN];
static uint32_t mali_ubuf_epoch;
static inline void note_nonraster_write(void) { gpu_nonraster_pending = true; }
static void mali_gpu_read_note(uint64_t off, uint64_t size);
static void mali_gpu_read_note_cpu_only(uint64_t off, uint64_t size);
static void mali_note_sbufs(int stage, const ShaderInfo *si);
static int mali_inv_mode(void);
static void mali_inv_queue(uint64_t off, uint64_t size, uint64_t seq);
static void mali_inv_retire(uint64_t done);
static void vc_note_heap_dirty(uint64_t base_off, uint64_t csz, const uint64_t *pages, int n, uint64_t pg, uint32_t *gen);
static bool mali_bda_vcache_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("LARECOMP_MALI_BDA_VCACHE"); on = e ? atoi(e) != 0 : 1; }
    return on != 0;
}
static _Atomic uint64_t stat_nvn_pool_flush_calls, stat_nvn_pool_flush_bytes, stat_nvn_pool_flush_total;
static _Atomic uint64_t stat_tex_pool_skip_noaccess, stat_tex_pool_skip_cached, stat_tex_pool_dirty_hits;
static uint64_t stat_vc_skip_noaccess, stat_vc_skip_cached, stat_ubo_static_hits, stat_ubo_ring_hits;
static void nvn_mem_telemetry_tick(void) {
    static uint64_t next;
    uint64_t now = plat_now_ns();
    if (now < next) return;
    uint64_t fcalls = atomic_exchange_explicit(&stat_nvn_pool_flush_calls, 0, memory_order_relaxed);
    uint64_t fbytes = atomic_exchange_explicit(&stat_nvn_pool_flush_bytes, 0, memory_order_relaxed);
    uint64_t tex_skips_noaccess = atomic_exchange_explicit(&stat_tex_pool_skip_noaccess, 0, memory_order_relaxed);
    uint64_t tex_skips_cached = atomic_exchange_explicit(&stat_tex_pool_skip_cached, 0, memory_order_relaxed);
    uint64_t tex_dirty_hits = atomic_exchange_explicit(&stat_tex_pool_dirty_hits, 0, memory_order_relaxed);
    if (next) {
        LOG("[nvn-mem] vc_skip_noaccess=%llu vc_skip_cached=%llu pool_flush_calls=%llu pool_flush_mb=%.2f ubo_static_hits=%llu ubo_ring_hits=%llu (10s)\n",
            (unsigned long long)stat_vc_skip_noaccess, (unsigned long long)stat_vc_skip_cached,
            (unsigned long long)fcalls, (double)fbytes / (1024.0 * 1024.0),
            (unsigned long long)stat_ubo_static_hits, (unsigned long long)stat_ubo_ring_hits);
        LOG("[tex-mem] skips_noaccess=%llu skips_cached=%llu dirty_hits=%llu (10s)\n",
            (unsigned long long)tex_skips_noaccess, (unsigned long long)tex_skips_cached,
            (unsigned long long)tex_dirty_hits);
    }
    stat_vc_skip_noaccess = 0;
    stat_vc_skip_cached = 0;
    stat_ubo_static_hits = 0;
    stat_ubo_ring_hits = 0;
    next = now + 10000000000ull;
}
static void bufcopy_barrier(VkCommandBuffer cb, bool before) {
    VkMemoryBarrier2 mb = before
        ? (VkMemoryBarrier2){.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                             .srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT |
                                             VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
                                             VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT,
                             .srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT |
                                              VK_ACCESS_2_UNIFORM_READ_BIT | VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT |
                                              VK_ACCESS_2_INDEX_READ_BIT,
                             .dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                             .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT}
        : (VkMemoryBarrier2){.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                             .srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                             .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
                             .dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT |
                                             VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
                                             VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT,
                             .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT |
                                              VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT |
                                              VK_ACCESS_2_UNIFORM_READ_BIT | VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT |
                                              VK_ACCESS_2_INDEX_READ_BIT};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vkCmdPipelineBarrier2(cb, &di);
}
#else
#define VC_HEAP_OFF 0
static inline uint64_t vc_span_bytes(void) { return HEAP_MAX; }
static inline bool vc_in_alias(uint64_t addr, uint64_t size) { (void)addr; (void)size; return false; }
static inline bool vc_in_heap(uint64_t addr, uint64_t size) {
    return addr >= HEAP_BASE && addr <= HEAP_BASE + HEAP_MAX && size <= HEAP_BASE + HEAP_MAX - addr;
}
static inline uint64_t vc_to_rel(uint64_t addr) { return addr - HEAP_BASE; }
static inline uint64_t vc_to_addr(uint64_t rel) { return HEAP_BASE + rel; }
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
    else if (r == VK_SUCCESS) done_note(seq), cq_resolve_done(seq);  // (the game reads its timing counters after waiting)
#ifdef __ANDROID__
    if (r == VK_SUCCESS) { gcopy_retire(seq); mali_inv_retire(seq); }
#endif
    else {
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
static void note_gmem_store(int stage);  // (below: it reads the bound storage buffers)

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
uint64_t vk_gpu_busy_total_ns(void) { return atomic_load_explicit(&gpu_busy_total, memory_order_relaxed); }
static double g_pace_gpu_ms;  // (the last presented frame's GPU busy time: LARECOMP_LOG_PACE)
// The last presented frame's GPU busy time in ms, -1 unknown (the performance overlay: ui/perf_overlay.mm)
double vk_frame_gpu_ms(void) { return g_pace_gpu_ms > 0 ? g_pace_gpu_ms : -1; }
#else
#define CQ_QUERIES CQ_MAX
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
        if ((v = vk_completed_seq())) wb_apply(v);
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
    {   // LARECOMP_ADPF_GPU=0/1: report GPU duration via API 35+ reportActualWorkDuration2(cpu, gpu).
        // Default ON on ARM Mali (vendor 0x13B5): lets MediaTek ged/fpsgo allocate shared SoC power directly
        // to Mali-G925 instead of over-boosting CPUs when GPU-bound (-99% SyncWait, -10C SoC at 41C batt).
        static int no_gpu = -1;
        if (no_gpu < 0) {
            const char *ge = getenv("LARECOMP_ADPF_GPU");
            no_gpu = ge && *ge ? (atoi(ge) == 0) : (g_vk.props.vendorID != 0x13B5);
        }
        static uint64_t last_busy, last_gpu_wait;
        uint64_t total = gpu_busy_total, gpu = total - last_busy;
        last_busy = total;
        uint64_t cur_wait = __atomic_load_n(&cum_wait, __ATOMIC_RELAXED);
        uint64_t gpu_wt = cur_wait >= last_gpu_wait ? cur_wait - last_gpu_wait : 0;
        last_gpu_wait = cur_wait;
        g_pace_gpu_ms = gpu / 1e6;
        // (per presented frame, against 60 fps's budget in either mode: a 30 fps frame renders one image too - its GPU
        // time is what a 60 fps frame would take, and halved it looked comfortable: the clock stayed low)
        // The render hint defaults to the established wall-time signal; CPU-only timing is opt-in.
        extern uint64_t vk_async_frame_cpu_ns(void);
        double hint_busy = game_busy;
        double render_cpu = vk_async_on() ? vk_async_frame_cpu_ns() / 1e6 : 0;
        if (render_cpu > hint_busy) hint_busy = render_cpu;
        // The frame's whole period minus vsync AND GPU fence wait (SyncWait): captures guest job-worker CPU time at all
        // thermal levels (preventing 26-28 fps CPU-worker dips when wt=23ms) while NEVER letting GPU wait over-boost CPUs.
        // LARECOMP_ADPF_PERIOD=0: threads' own CPU work only; LARECOMP_AB=<n>:adpfw alternates.
        static int adpf_period = -1;
        if (adpf_period < 0) adpf_period = !getenv("LARECOMP_ADPF_PERIOD") || atoi(getenv("LARECOMP_ADPF_PERIOD")) != 0;
        int abw = AB("adpfw");
        if (abw >= 0 ? abw == 1 : adpf_period) {
            extern uint64_t g_present_vsync_wait_ns;  // (nvn/objects.c: this frame's wait for the vsync grid)
            uint64_t wait_tot = g_present_vsync_wait_ns + gpu_wt;
            uint64_t crit = p > wait_tot ? p - wait_tot : 0;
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
    if (!addr || !rt_in_guest((uint64_t)(uintptr_t)addr, sizeof(uint32_t))) return;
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
    wb_apply(done);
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
        if (vk_counter_mode() == 2) {  // this slot's timing counter queries (reset outside any render pass)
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
static bool pass_vs_reads_next;  // the pass about to begin has a draw whose vertex stage reads GPU-written textures or memory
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
static inline void pass_dirty_clear(void) {
    pass_ndirty_sub = 0;
    pass_ndirty_tex = 0;
    pass_elided_barrier = false;
}
static bool frag_barrier_on(void) {  // (LARECOMP_BARRIER_FRAG=0 / 1: off / on; default on for Mali-G925 with det_tab zero-restart)
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("LARECOMP_BARRIER_FRAG");
        if (!e) e = getenv("LARECOMP_VK_NARROW_PASS_BARRIER");
        bool mali_g925 = g_vk.props.vendorID == 0x13B5 && strstr(g_vk.props.deviceName, "G925") != NULL;
        on = e ? atoi(e) == 1 : (mali_g925 ? 1 : 0);
        if (on) LOG("[vk] pass barriers hold back fragment work only, unless a vertex stage may read fresh GPU writes\n");
    }
    return on;
}
static bool pass_elide_on(void) {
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
    pass_dirty_clear();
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
// LARECOMP_VK_DEVLOST_TRACE=1: the last 64 GPU operations, dumped on device loss (with LARECOMP_SYNC_SUBMIT=1 the
// dump ends with the command list that faulted).
static char dl_ring[64][128];
static unsigned dl_n;
static int dl_on = -1;
static void dl_note(const char *fmt, ...) {
    if (dl_on < 0) dl_on = getenv("LARECOMP_VK_DEVLOST_TRACE") ? atoi(getenv("LARECOMP_VK_DEVLOST_TRACE")) : 0;
    if (!dl_on) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(dl_ring[dl_n++ & 63], sizeof dl_ring[0], fmt, ap);
    va_end(ap);
}
void vk_dl_note_upload(void *img, uint32_t w, uint32_t h, uint32_t lv) { dl_note("  upload %p %ux%u lv%u", img, w, h, lv); }
void vk_devlost_dump(void) {
    if (!dl_on) return;
    LOG("[vk] last GPU operations before the device loss (oldest first):\n");
    for (unsigned i = dl_n > 64 ? dl_n - 64 : 0; i < dl_n; i++) LOG("[vk]   %s\n", dl_ring[i & 63]);
}
static void gp_mark(VkCommandBuffer cb, const char *fmt, ...) {
    if (!g_gpuprof_frame || gp_n >= GP_MAX - 1) return;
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
#ifdef __ANDROID__
    nvn_mem_telemetry_tick();
    ga_flush_dirty();  // (the arena's CPU writes, before the GPU reads them)
    mali_heap_pre_submit_flush();
#endif
    if (s->upload_begun) {
        vk_full_barrier(s->upload);  // uploads complete before anything in the main buffer reads them
        VK_CHECK(vkEndCommandBuffer(s->upload));
        cbs[n++] = (VkCommandBufferSubmitInfo){.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = s->upload};
        note_nonraster_write();
    }
    vk_cmd();  // (an empty main buffer still carries the semaphores)
    if (dchain_after) vk_full_barrier(s->main);  // (the barrier a chained storing dispatch still owes, from BOTWRecomp 7845d58)
    dchain = dchain_after = false;
    pass_dirty_clear();
#ifdef __ANDROID__
    if (vk_counter_mode() == 2 && cq[cur_sub].pool) {  // the submission's end (cq_resolve: the idle between submissions)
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
        VkResult sr = vkQueueSubmit2(g_vk.queue, 1, &si, sfence);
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
                                            {VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, 8192}};
            VkDescriptorPoolCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 8192,
                                             .poolSizeCount = 7, .pPoolSizes = sizes};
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
typedef struct { VkBuffer buf; VmaAllocation mem; uint8_t *ptr; uint64_t size, used, seq, frame, bda, gen; } Chunk;  // frame: last picked; gen: bumped on recycle
static Chunk *chunks;
static int nchunks, active = -1;
static uint64_t chunk_gen_counter;

static int new_chunk(uint64_t size) {
    chunks = realloc(chunks, (nchunks + 1) * sizeof *chunks);
    Chunk *c = &chunks[nchunks];
    memset(c, 0, sizeof *c);
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
                             .usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                      VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                      VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                      (g_vk.bda ? VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT : 0)};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO,
                                  .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
    if (getenv("LARECOMP_VK_RING_SYSMEM")) ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;  // (test: a GPU without resizable BAR)
    VmaAllocationInfo info;
    VK_CHECK(vmaCreateBuffer(g_vk.vma, &bi, &ai, &c->buf, &c->mem, &info));
    c->ptr = info.pMappedData;
    c->size = size;
    if (g_vk.bda) {
        VkBufferDeviceAddressInfo di = {.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = c->buf};
        c->bda = vkGetBufferDeviceAddress(g_vk.dev, &di);
    }
    if (!nchunks) {  // where the ring lives: device-local (resizable BAR) or system memory read across PCIe
        VkMemoryPropertyFlags f;
        vmaGetMemoryTypeProperties(g_vk.vma, info.memoryType, &f);
        LOG("[vk] transient ring: memory type %u (%s%s%s)\n", info.memoryType, f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT ? "device-local " : "system memory ",
            f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT ? "host-visible " : "", f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT ? "cached" : "");
    }
    return nchunks++;
}

static void ring_retire(void) {
#ifdef __ANDROID__
    gcopy_retire(vk_completed_seq());
#endif
}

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
    chunks[pick].gen = ++chunk_gen_counter;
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
enum { DEDUPE_RSCALE_V, DEDUPE_RSCALE_F, DEDUPE_TINT, DEDUPE_DRV_V, DEDUPE_DRV_F, DEDUPE_DRV_C, DEDUPE_CBP_V, DEDUPE_CBP_F, DEDUPE_SLOTS };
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

// Guest memory copied once per submission (or across mid-list chunk submits on Mali-G925, LARECOMP_VK_GCOPY_LIST=1):
// draws binding the same range share the copy. Chunk lifetime is guarded by Chunk.gen + bumping Chunk.seq on hit.
#define GCOPY_TAB 8192
static struct { uint64_t addr, size, seq, listed_seq, cgen; int cidx; VkSpan span; } gcopy[GCOPY_TAB];
static uint16_t gcopy_active[GCOPY_TAB];
static int gcopy_nactive;
static uint64_t gcopy_active_seq;
// The 64 KB blocks the active copies touch, hashed into 4096 bits: guest_copy_invalidate (every storing draw, for each bound
// storage buffer) skips its scan of up to 8192 copies when none can overlap. Only false positives: a block's bit stays set
// until the list is reset. Cleared with gcopy_nactive. LARECOMP_GCOPY_FILTER=0: always scan (v80, render thread -10%).
#define GCOPY_BLK_SHIFT 16
#define GCOPY_BLK_BITS 4096
static uint64_t gcopy_blk[GCOPY_BLK_BITS / 64];
static int gcopy_filter_on = -1;
static inline void gcopy_blk_clear(void) { memset(gcopy_blk, 0, sizeof gcopy_blk); }
static inline void gcopy_blk_mark(uint64_t addr, uint64_t size) {
    uint64_t b0 = addr >> GCOPY_BLK_SHIFT, b1 = (addr + (size ? size - 1 : 0)) >> GCOPY_BLK_SHIFT;
    if (b1 - b0 >= GCOPY_BLK_BITS) { memset(gcopy_blk, 0xff, sizeof gcopy_blk); return; }
    for (uint64_t b = b0; b <= b1; b++) gcopy_blk[(b & (GCOPY_BLK_BITS - 1)) >> 6] |= 1ull << (b & 63);
}
static inline bool gcopy_blk_any(uint64_t lo, uint64_t hi) {  // (may [lo, hi) overlap an active copy?)
    if (hi <= lo) return false;
    uint64_t b0 = lo >> GCOPY_BLK_SHIFT, b1 = (hi - 1) >> GCOPY_BLK_SHIFT;
    if (b1 - b0 >= GCOPY_BLK_BITS) return true;
    for (uint64_t b = b0; b <= b1; b++)
        if (gcopy_blk[(b & (GCOPY_BLK_BITS - 1)) >> 6] & (1ull << (b & 63))) return true;
    return false;
}
static uint64_t gcopy_gen;       // bumped to drop every shared copy (guest memory written mid-list)
static uint64_t gcopy_list_seq;  // bumped at each top-level vk_execute_now (safe across mid-list chunk submits)
static bool gcopy_list_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("LARECOMP_VK_GCOPY_LIST");
        bool mali_g925 = g_vk.props.vendorID == 0x13B5 && strstr(g_vk.props.deviceName, "G925") != NULL;
        on = e ? (atoi(e) != 0) : (mali_g925 ? 1 : 0);
    }
    return on != 0;
}
static inline uint64_t gcopy_cur_seq(void) {
    return (gcopy_list_on() ? (gcopy_list_seq + 1) : vk_pending_seq()) + (gcopy_gen << 40);
}
#ifdef __ANDROID__
#define BCOPY_UBO_PATCHES 32
static struct { uint64_t addr, size, seq; VkSpan span; } bcopy_upatch[BCOPY_UBO_PATCHES];
static int bcopy_nupatch;
#endif
static void guest_copy_flush(void) {
    gcopy_gen++; gcopy_nactive = 0; gcopy_blk_clear();
#ifdef __ANDROID__
    bcopy_nupatch = 0;
#endif
}
#ifdef __ANDROID__
static void set_memo_invalidate_range(uint64_t lo, uint64_t hi);
#endif
static void guest_copy_invalidate(uint64_t lo, uint64_t hi) {
#ifdef __ANDROID__
    set_memo_invalidate_range(lo, hi);
    for (int i = 0; i < bcopy_nupatch; i++)
        if (bcopy_upatch[i].seq && bcopy_upatch[i].addr < hi && lo < bcopy_upatch[i].addr + bcopy_upatch[i].size)
            bcopy_upatch[i].seq = 0;
#endif
    uint64_t seq = gcopy_cur_seq();
    if (gcopy_active_seq != seq) return;
    if (gcopy_filter_on < 0) gcopy_filter_on = env_flag("LARECOMP_GCOPY_FILTER", true);
    if (gcopy_filter_on && !gcopy_blk_any(lo, hi)) return;
    for (int i = 0; i < gcopy_nactive; i++) {
        uint16_t s = gcopy_active[i];
        if (gcopy[s].seq == seq && gcopy[s].addr < hi && lo < gcopy[s].addr + gcopy[s].size) gcopy[s].seq = 0;
    }
}
// Buffer copies made on the GPU (gpu_buffer_copy, below): their destinations, until the submission that copies is done.
// The CPU copy they replace was in guest memory at once, so a draw reading one (guest_copy) reads the GPU's bytes.
#define BCOPY_PEND 64
static VkBuffer gmem_buf;  // (the heap's GPU buffer, below)
static bool heap_at(uint64_t off, uint64_t size, VkBuffer *b, VkDeviceSize *o);  // (the heap in blocks: below gmem_buf)
static struct { uint64_t lo, hi, seq; } bcopy_pend[BCOPY_PEND];
static int bcopy_npend;
static uint64_t bcopy_done, bcopy_done_at;  // (bcopy_pending: the GPU's progress as last asked, and in which submission)
static bool bcopy_pending_seq_at(uint64_t lo, uint64_t hi, uint64_t *need_seq) {
    static int every = -1;
    if (every < 0) every = getenv("LARECOMP_BCOPY_ASK_EVERY") && atoi(getenv("LARECOMP_BCOPY_ASK_EVERY"));
    int ab = AB("bcpoll");
    uint64_t done;
    if (!need_seq && bcopy_done_at == vk_pending_seq() && (ab >= 0 ? ab == 1 : !every)) done = bcopy_done;
    else done = bcopy_done = vk_completed_seq(), bcopy_done_at = vk_pending_seq();
    bool hit = false;
    uint64_t max_seq = 0;
    int k = 0;
    for (int i = 0; i < bcopy_npend; i++) {
        if (bcopy_pend[i].seq <= done) continue;
        if (bcopy_pend[i].lo < hi && lo < bcopy_pend[i].hi) {
            hit = true;
            if (bcopy_pend[i].seq > max_seq) max_seq = bcopy_pend[i].seq;
        }
        bcopy_pend[k++] = bcopy_pend[i];
    }
    bcopy_npend = k;
    if (need_seq) *need_seq = max_seq;
    return hit;
}
static bool bcopy_pending(uint64_t lo, uint64_t hi) {  // (render thread) drops the done ones; is [lo, hi) still to land?
    return bcopy_pending_seq_at(lo, hi, NULL);
}
#ifdef __ANDROID__
static bool bcopy_ga_span(uint64_t addr, uint64_t size, int kind, VkSpan *out);
#define BCOPY_HOT 64
static struct { uint64_t addr; uint32_t hits; } bcopy_hot[BCOPY_HOT];
static bool bcopy_hot_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("LARECOMP_BCOPY_HOT_SKIP"); on = e ? atoi(e) != 0 : 1; }
    return on != 0;
}
static void bcopy_hot_note(uint64_t lo) {
    if (!bcopy_hot_on()) return;
    uint64_t key = lo & ~63ull;
    uint32_t s = (uint32_t)((key * 0x9E3779B97F4A7C15ull) >> 58);
    if (bcopy_hot[s].addr == key) { if (bcopy_hot[s].hits < 1000) bcopy_hot[s].hits++; }
    else { bcopy_hot[s].addr = key; bcopy_hot[s].hits = 1; }
}
static bool bcopy_is_hot_dst(uint64_t dst, uint64_t size) {
    if (!bcopy_hot_on()) return false;
    uint64_t lo = dst & ~63ull, hi = (dst + size + 63) & ~63ull;
    for (uint64_t a = lo; a < hi && a < lo + 4096; a += 64) {
        uint32_t s = (uint32_t)((a * 0x9E3779B97F4A7C15ull) >> 58);
        if (bcopy_hot[s].addr == a && bcopy_hot[s].hits >= 2) return true;
    }
    return false;
}
static void bcopy_sync_cpu(uint64_t lo, uint64_t hi) {
    if (!bcopy_npend) { wait_why = NULL; return; }
    uint64_t need = 0;
    if (!bcopy_pending_seq_at(lo, hi, &need) || !need) { wait_why = NULL; return; }
    if (need <= submit_seq) { vk_wait_seq(need); gcopy_retire(need); }
    else {
        static int nlog;
        for (int i = 0; i < bcopy_npend; i++) {
            if (bcopy_pend[i].lo < hi && lo < bcopy_pend[i].hi && bcopy_pend[i].seq > submit_seq) {
                if (nlog++ < 8)
                    LOG("[bc-sync] %s range=%llx..%llx dst=%llx..%llx need=%llu\n",
                        wait_why ? wait_why : "?", (unsigned long long)lo, (unsigned long long)hi,
                        (unsigned long long)bcopy_pend[i].lo, (unsigned long long)bcopy_pend[i].hi,
                        (unsigned long long)need);
                bcopy_hot_note(bcopy_pend[i].lo);
            }
        }
        renderer_submit();
        vk_wait_seq(need);
        gcopy_retire(need);
    }
    bcopy_pending_seq_at(0, 0, NULL);
}
#endif

uint64_t prof_gcopy_bytes, prof_gcopy_reused;  // (LARECOMP_VK_PROF: bytes copied, and bytes a copy already made served)
// (LARECOMP_VK_PROF: bytes copied by kind - shader constants, uniform buffers, vertices - and by where the source is:
// the heap, the physical memory alias region, elsewhere)
enum { GC_CONST, GC_UBO, GC_VTX };
static uint64_t prof_gcopy_kind[3], prof_gcopy_where[3], prof_gcopy_alias[16];  // (alias: by 256 MB from its base)

// Content-hash dedup cache for GC_UBO copies: distinct guest addresses or re-written UBOs with identical bytes
// reuse the same immutable transient ring span, turning both guest_copy misses and descriptor set misses into hits.
#define GC_DEDUP_SETS 2048
#define GC_DEDUP_MAX 8192
typedef struct {
    uint64_t seq, frame, size, h1, h2, cgen;
    int cidx;
    VkSpan span;
} GcDedupEnt;
static GcDedupEnt gc_dedup[GC_DEDUP_SETS][4];
static uint8_t gc_dedup_rr[GC_DEDUP_SETS];

static inline uint64_t gc_splitmix64(uint64_t z) {
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

#if defined(__ANDROID__) && defined(__aarch64__)
__attribute__((target("crc")))
static void gc_hash_ubo_crc32(const uint8_t *p, uint64_t size, uint64_t *h1_out, uint64_t *h2_out) {
    // Mix 4 hardware CRC lanes (Castagnoli + IEEE polynomials) with 64-bit arithmetic accumulators (non-linear over GF(2))
    // so neither intra-lane CRC cancellation nor equal changes across lanes can produce collisions.
    uint32_t a = 0x243F6A88u ^ (uint32_t)size, b = 0x13198A2Eu ^ (uint32_t)(size >> 32);
    uint32_t c = 0xA4093822u ^ (uint32_t)size, d = 0x082EFA98u;
    uint64_t s0 = 0x9E3779B97F4A7C15ull ^ size, s1 = 0xC2B2AE3D27D4EB4Full + size;
    while (size >= 32) {
        uint64_t w0, w1, w2, w3;
        memcpy(&w0, p, 8);
        memcpy(&w1, p + 8, 8);
        memcpy(&w2, p + 16, 8);
        memcpy(&w3, p + 24, 8);
        a = __crc32cd(a, w0);
        b = __crc32cd(b, w1);
        c = __crc32d(c, w2);
        d = __crc32d(d, w3);
        s0 += w0 + (w1 << 1);
        s1 += w2 ^ (w3 * 0x9E3779B97F4A7C15ull);
        p += 32;
        size -= 32;
    }
    while (size >= 8) {
        uint64_t w;
        memcpy(&w, p, 8);
        a = __crc32cd(a, w);
        c = __crc32d(c, w);
        s0 = (s0 + w) * 0x9E3779B97F4A7C15ull;
        p += 8;
        size -= 8;
    }
    for (uint64_t i = 0; i < size; i++) {
        uint8_t byte = p[i];
        b = __crc32cb(b, byte);
        d = __crc32b(d, byte);
        s1 = s1 * 131ull + byte + 1ull;
    }
    uint64_t lo = ((uint64_t)a << 32) | b;
    uint64_t hi = ((uint64_t)c << 32) | d;
    uint64_t h1 = gc_splitmix64(lo ^ s0 ^ (hi * 0x165667B19E3779F9ull));
    uint64_t h2 = gc_splitmix64(hi ^ s1 ^ (lo * 0x85EBCA77C2B2AE63ull) ^ h1);
    *h1_out = h1;
    *h2_out = h2;
}
#endif

static void gc_hash_ubo_scalar(const uint8_t *p, uint64_t size, uint64_t *h1_out, uint64_t *h2_out) {
    uint64_t a = 0x243F6A8885A308D3ull ^ size, b = 0x13198A2E03707344ull + size;
    uint64_t c = 0xA4093822299F31D0ull, d = 0x082EFA98EC4E6C89ull;
    while (size >= 32) {
        uint64_t w0, w1, w2, w3;
        memcpy(&w0, p, 8);
        memcpy(&w1, p + 8, 8);
        memcpy(&w2, p + 16, 8);
        memcpy(&w3, p + 24, 8);
        a = (a ^ w0) * 0x9E3779B97F4A7C15ull;
        b = (b + w1) * 0xC2B2AE3D27D4EB4Full;
        c = (c ^ w2) * 0x165667B19E3779F9ull;
        d = (d + w3) * 0x85EBCA77C2B2AE63ull;
        a ^= a >> 29;
        b ^= b >> 31;
        c ^= c >> 27;
        d ^= d >> 33;
        p += 32;
        size -= 32;
    }
    while (size >= 8) {
        uint64_t w;
        memcpy(&w, p, 8);
        a = (a ^ w) * 0x9E3779B97F4A7C15ull;
        b = (b + w) * 0xC2B2AE3D27D4EB4Full;
        a ^= a >> 29;
        b ^= b >> 31;
        p += 8;
        size -= 8;
    }
    for (uint64_t i = 0; i < size; i++) {
        c = (c ^ p[i]) * 0x100000001B3ull;
        d = (d + p[i] + 1ull) * 0x9E3779B97F4A7C15ull;
    }
    a ^= a >> 29;
    b ^= b >> 31;
    c ^= c >> 27;
    d ^= d >> 33;
    uint64_t h1 = gc_splitmix64(a ^ c ^ (b * 0x9E3779B97F4A7C15ull) ^ (d * 0x165667B19E3779F9ull));
    uint64_t h2 = gc_splitmix64(b ^ d ^ (a * 0xC2B2AE3D27D4EB4Full) ^ (c * 0x85EBCA77C2B2AE63ull) ^ h1);
    *h1_out = h1;
    *h2_out = h2;
}

static inline void gc_hash_ubo(const void *data, uint64_t size, uint64_t *h1_out, uint64_t *h2_out) {
#if defined(__ANDROID__) && defined(__aarch64__)
    static int has_crc = -1;
    if (has_crc < 0)
        has_crc = env_flag("LARECOMP_GC_CRC32", true) && ((getauxval(AT_HWCAP) & HWCAP_CRC32) != 0);
    if (has_crc) {
        gc_hash_ubo_crc32((const uint8_t *)data, size, h1_out, h2_out);
        return;
    }
#endif
    gc_hash_ubo_scalar((const uint8_t *)data, size, h1_out, h2_out);
}

static inline bool gcopy_chunk_alive(int *cidx, uint64_t cgen, VkBuffer buf, uint64_t pend) {
    int ci = *cidx;
    if (ci < 0 || ci >= nchunks || chunks[ci].buf != buf) {
        ci = -1;
        for (int k = 0; k < nchunks; k++) {
            if (chunks[k].buf == buf) { ci = k; *cidx = k; break; }
        }
    }
    if (ci >= 0 && chunks[ci].gen == cgen) {
        if (chunks[ci].seq < pend) chunks[ci].seq = pend;
        return true;
    }
    return false;
}

static inline void gcopy_record_slot(uint32_t slot, uint64_t addr, uint64_t size, uint64_t seq, VkSpan s, int cidx, uint64_t cgen) {
    // A slot stays on this list after invalidation. Reusing it must not hide later slots by filling the list twice.
    if (gcopy[slot].listed_seq != seq) {
        gcopy[slot].listed_seq = seq;
        gcopy_active[gcopy_nactive++] = (uint16_t)slot;
    }
    gcopy[slot].addr = addr;
    gcopy[slot].size = size;
    gcopy[slot].seq = seq;
    gcopy_blk_mark(addr, size);
    gcopy[slot].span = s;
    gcopy[slot].cidx = cidx;
    gcopy[slot].cgen = cgen;
}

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
#ifdef __ANDROID__
        VkSpan ga_sp;
        if (!gmem_buf && bcopy_ga_span(addr, size, kind, &ga_sp)) return ga_sp;
#endif
        uint64_t off = addr - HEAP_BASE;
        VkBuffer hb;
        VkDeviceSize ho;
        if ((kind == GC_VTX || !(off % g_vk.props.limits.minUniformBufferOffsetAlignment)) && heap_at(off, size, &hb, &ho))
            return (VkSpan){hb, ho, (void *)(uintptr_t)addr};
        static int nlog;
        if (nlog++ < 8) LOG("[vk] uniforms at %llx read before a GPU buffer copy into them lands (offset not aligned)\n", (unsigned long long)addr);
    }
    uint64_t pend = vk_pending_seq();
    uint64_t seq = gcopy_cur_seq(), h = addr * 0x9E3779B97F4A7C15ull;
    if (gcopy_active_seq != seq) { gcopy_active_seq = seq; gcopy_nactive = 0; gcopy_blk_clear(); }
    uint32_t base_slot = (uint32_t)(h ^ (h >> 32)) & (GCOPY_TAB - 1), slot = base_slot;
    int ab_gc = AB("gcreuse");
    for (int p = 0; p < 4; p++) {
        uint32_t s = (base_slot + p) & (GCOPY_TAB - 1);
        if (gcopy[s].seq == seq && gcopy[s].addr == addr &&
            (gcopy[s].size == size || (gcopy[s].size > size && ab_gc != 0))) {
            if (gcopy_chunk_alive(&gcopy[s].cidx, gcopy[s].cgen, gcopy[s].span.buf, pend)) {
                prof_gcopy_reused += size;
                return gcopy[s].span;
            }
            gcopy[s].seq = 0;  // chunk was recycled/destroyed: re-copy safely
        }
        if (gcopy[s].seq != seq && slot == base_slot && p > 0) slot = s;
    }
    if (gcopy[slot].seq == seq) {
        for (int p = 1; p < 4; p++) {
            uint32_t s = (base_slot + p) & (GCOPY_TAB - 1);
            if (gcopy[s].seq != seq) { slot = s; break; }
        }
    }
    static int dedup_on = -1, dedup_frame = -1;
    static uint64_t dedup_max = 0;
    if (dedup_on < 0) {
        dedup_on = env_flag("LARECOMP_GC_DEDUP", true);
        dedup_frame = env_flag("LARECOMP_GC_DEDUP_FRAME", false);
        const char *em = getenv("LARECOMP_GC_DEDUP_MAX");
        dedup_max = em && atol(em) > 0 ? (uint64_t)atol(em) : GC_DEDUP_MAX;
    }
    bool use_dedup = dedup_on && kind == GC_UBO && size > 0 && size <= dedup_max;
    uint64_t cur_frame = dedup_frame ? renderer_present_count() : 0;
    uint64_t h1 = 0, h2 = 0;
    uint32_t dset = 0;
    int dpick = -1;
    if (use_dedup) {
        gc_hash_ubo((const void *)(uintptr_t)addr, size, &h1, &h2);
        dset = (uint32_t)(h1 ^ (h1 >> 32)) & (GC_DEDUP_SETS - 1);
        for (int way = 0; way < 4; way++) {
            GcDedupEnt *e = &gc_dedup[dset][way];
            if (e->seq != 0 && (dedup_frame ? (e->frame == cur_frame) : (e->seq == seq))) {
                if (e->size == size && e->h1 == h1 && e->h2 == h2) {
                    if (gcopy_chunk_alive(&e->cidx, e->cgen, e->span.buf, pend)) {
                        gcopy_record_slot(slot, addr, size, seq, e->span, e->cidx, e->cgen);
                        prof_gcopy_reused += size;
                        return e->span;
                    }
                    e->seq = 0;
                    e->frame = 0;
                    if (dpick < 0) dpick = way;
                }
            } else if (dpick < 0) {
                dpick = way;
            }
        }
    }
    prof_gcopy_bytes += size;
    prof_gcopy_kind[kind] += size;
    prof_gcopy_where[addr >= HEAP_BASE && addr < HEAP_BASE + HEAP_MAX ? 0 : addr >= ALIAS_BASE && addr < ALIAS_BASE + ALIAS_SIZE ? 1 : 2] += size;
    if (addr >= ALIAS_BASE && addr < ALIAS_BASE + ALIAS_SIZE) prof_gcopy_alias[(addr - ALIAS_BASE) >> 28] += size;
    VkSpan s = vk_transient_copy((const void *)(uintptr_t)addr, size, 256);
    static int log_copy = -1, logged_copy;
    if (log_copy < 0) log_copy = getenv("LARECOMP_LOG_GUEST_COPY") != NULL;
    static long log_copy_from = -1;
    if (log_copy_from < 0) { const char *e = getenv("LARECOMP_LOG_GUEST_COPY_FROM"); log_copy_from = e ? atol(e) : 0; }
    if (log_copy && renderer_present_count() >= (uint64_t)log_copy_from && size >= 65536 && logged_copy++ < 32)
        LOG("[guest-copy] addr %llx size %llu seq %llu\n", (unsigned long long)addr,
            (unsigned long long)size, (unsigned long long)pend);
    stat_cb_copied += size;
    uint64_t cgen = active >= 0 && active < nchunks ? chunks[active].gen : 0;
    gcopy_record_slot(slot, addr, size, seq, s, active, cgen);
    if (use_dedup) {
        if (dpick < 0) dpick = gc_dedup_rr[dset]++ & 3;
        gc_dedup[dset][dpick] = (GcDedupEnt){seq, cur_frame, size, h1, h2, cgen, active, s};
    }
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

static void build_done_wake(void) {
    pthread_mutex_lock(&build_done_lock);
    pthread_cond_broadcast(&build_done_cond);
    pthread_mutex_unlock(&build_done_lock);
}

// (a build's last act: the state store, then the wake - the waiters re-check the state under build_done_lock)
static void signal_build_done(_Atomic int *state, int val) {
    atomic_store_explicit(state, val, memory_order_release);
    build_done_wake();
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
    if (av) n = av < 600 ? 1 : av < 1200 && n > 2 ? 2 : n;
    if (mx > 0 && maps >= 0) {
        if (maps * 100 >= mx * 75) n = 1;
        else if (maps * 100 >= mx * 60 && n > 2) n = 2;
    }
    if (n < 1) n = 1;
    int was = atomic_exchange(&g_gate_slots, n);
    static int logged;  // (only this thread, one at a time: the exchange above)
    if (n != was && (n < g_gate_workers || logged) && logged++ < 12)
        LOG("[vk] compiles: %d at a time (MemAvailable %llu MB, maps %ld/%ld)\n", n, (unsigned long long)av, maps, mx);
}
#else
static void gate_refresh(void) {}
#endif

static void *worker(void *a) {
    (void)a;
    vk_fp_thread("vk-compile");  // (made from a game thread: its FPCR - vk_fpenv.h)
    for (;;) {
        pthread_mutex_lock(&jobs_lock);
        while (!jobs_head) pthread_cond_wait(&jobs_cond, &jobs_lock);
        if (!g_gate_off) {
            pthread_mutex_unlock(&jobs_lock);
            gate_refresh();  // (rate-limited; the /proc reads outside the lock)
            pthread_mutex_lock(&jobs_lock);
            if (!jobs_head) { pthread_mutex_unlock(&jobs_lock); continue; }  // (another worker took it)
            if (!atomic_load(&g_urgent) && !atomic_load_explicit(&jobs_abort, memory_order_acquire) &&
                g_gate_active >= atomic_load(&g_gate_slots)) {  // (a drain lets the queue run out: its jobs end at once)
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
        pthread_mutex_unlock(&jobs_lock);
        j->fn(j->arg);
        free(j);
        pthread_mutex_lock(&jobs_lock);
        g_gate_active--;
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

// Shader translation: parallel pool of translator threads (translate.c is re-entrant with __thread scratch buffers
// and one-time global config init). Compiles go on to the compile worker pool.
static Job *tjobs_head, *tjobs_tail;
static pthread_mutex_t tjobs_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t tjobs_cond = PTHREAD_COND_INITIALIZER;
static int tjobs_active;  // (translating now; tjobs_lock)
static void *translator(void *a) {
    (void)a;
    vk_fp_thread("vk-translate");
#ifdef __ANDROID__
    plat_thread_unpin();
#endif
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
    bool idle = !jobs_head && g_gate_active == 0 && !tjobs_head && tjobs_active == 0;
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
static void wait_built_job(_Atomic int *state, _Atomic int *urgent_flag, void *steal_arg, uint64_t wd_arg) {
    if (atomic_load_explicit(state, memory_order_acquire)) return;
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
    while (!atomic_load_explicit(state, memory_order_acquire)) {
        if (urg && steal_arg) {
            Job *j = mw_job_steal(&jobs_lock, &jobs_head, &jobs_tail, steal_arg);
            if (!j && urgent_flag) j = mw_job_steal(&tjobs_lock, &tjobs_head, &tjobs_tail, steal_arg);
            if (j) {
                atomic_fetch_add_explicit(&stat_stolen_jobs, 1, memory_order_relaxed);
                bool prev = g_inline_steal;
                g_inline_steal = true;
                uint64_t fp = vk_fp_host("a stolen build");  // (FPCR 0 around it: vk_fpenv.h)
                j->fn(j->arg);
                vk_fp_put(fp);
                g_inline_steal = prev;
                free(j);
                continue;
            }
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
// A draw whose shader or pipeline is still building, in a target that doesn't wait for it (keep, above): wait up to
// what's left of this frame's budget, then skip. Skipped, an object drawn with a new pipeline vanished for a frame or
// more (items, props flickering while new ones built - ~10-400 draws a 2 s window in the world); most pipelines are
// done in 1-2 ms on the Find X8, so a few ms a frame save most of them and still cap the hitch.
// LARECOMP_PIPE_WAIT_MS=<ms a frame> (default 4; 0: skip at once, as before).
static bool wait_built_budget(_Atomic int *state) {
    int s = atomic_load_explicit(state, memory_order_acquire);
    if (s) return s == 1;
    static int64_t budget_ns = -1;
    if (budget_ns < 0) {
        const char *e = getenv("LARECOMP_PIPE_WAIT_MS");
        bool mali_g925 = g_vk.props.vendorID == 0x13B5 && strstr(g_vk.props.deviceName, "G925") != NULL;
        budget_ns = (int64_t)((e ? atof(e) : (mali_g925 ? 500.0 : 4.0)) * 1e6);
        if (budget_ns < 0) budget_ns = 0;
    }
    static uint64_t frame = ~0ull;
    static int64_t left;
    uint64_t f = renderer_present_count();
    if (f != frame) frame = f, left = budget_ns;
    if (left <= 0) return false;
    uint64_t t0 = plat_now_ns();
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    int64_t ns = (int64_t)ts.tv_nsec + left;
    ts.tv_sec += (time_t)(ns / 1000000000LL);
    ts.tv_nsec = (long)(ns % 1000000000LL);
    pthread_mutex_lock(&build_done_lock);
    while (!(s = atomic_load_explicit(state, memory_order_acquire))) {
        if (pthread_cond_timedwait(&build_done_cond, &build_done_lock, &ts) == ETIMEDOUT) {
            s = atomic_load_explicit(state, memory_order_acquire);
            break;
        }
    }
    pthread_mutex_unlock(&build_done_lock);
    uint64_t spent = plat_now_ns() - t0;
    left -= (int64_t)spent;
    stat_build_wait_ns += spent;
    return s == 1;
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

#define REVZ_TEX_DECLARED 1
static bool revz_on(void);
static bool revz_tex_is_revz(NvnTexture *t);
static VkCompareOp revz_compare_op(VkCompareOp op);

// Inside begin_pass coalesced clear: replace extern with call to static forward decl
// Handled cleanly below
static uint64_t det_key(void) {  // (a pass's targets, views and first fragment shader: det_tab)
    if ((!det_with_fbfetch_on() && vk_fb_fetch_on()) || !det_on()) return 0;  // (input attachment bindings must stay compatible)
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
             "%llu draws, %llu skipped, %llu passes, %llu dispatches (%llu chained), %llu flushes, wait %.0fms, compile %d (waited %.0fms, aot %llu/%llu cs %llu), fbcopy %llu (read %llu, breaks %llu), snone %llu, vrs %llu, upload %.1fMB, binds %llu pipe %llu sets",
             (unsigned long long)stat_draws, (unsigned long long)stat_skipped, (unsigned long long)stat_passes,
             (unsigned long long)stat_dispatches, (unsigned long long)stat_dchained, (unsigned long long)stat_flushes, (double)stat_wait_ns / 1e6,
             atomic_exchange(&stat_compiles, 0), (double)stat_build_wait_ns / 1e6, (unsigned long long)stat_aot_hits, (unsigned long long)stat_aot_progs, (unsigned long long)stat_aot_cs, (unsigned long long)stat_feedback_copies, (unsigned long long)stat_feedback_reads, (unsigned long long)stat_inplace_breaks, (unsigned long long)stat_store_none, (unsigned long long)stat_vrs_draws, (double)stat_upload_bytes / 1048576.0,
             (unsigned long long)stat_pipe_binds, (unsigned long long)stat_set_binds);
    {   extern uint64_t vk_full_sync_count(void);  // (LARECOMP_FULL_SYNC: barriers since the last line)
        static uint64_t fs_last;
        uint64_t fs = vk_full_sync_count();
        if (fs) {
            size_t l = strlen(stats_text);
            snprintf(stats_text + l, sizeof stats_text - l, ", fullsync %llu", (unsigned long long)(fs - fs_last));
            fs_last = fs;
        }
    }
    stat_feedback_copies = stat_feedback_reads = stat_inplace_breaks = stat_store_none = stat_vrs_draws = stat_aot_hits = stat_aot_progs = stat_aot_cs = stat_upload_bytes = stat_build_wait_ns = stat_pipe_binds = stat_set_binds = 0;
    if (g_break_hist_n > 0) {
        LOG("[breaks] %d entries:\n", g_break_hist_n);
        for (int i = 0; i < g_break_hist_n; i++) {
            BreakHistEnt *e = &g_break_hist[i];
            LOG("[breaks]   cnt=%4u fs=%016llx sg=%u t%u att=0x%x fmt=0x%x nc=%u dw=%u\n",
                e->count, (unsigned long long)e->fs_hash, e->sg, e->tex_idx, e->att_bit, e->fmt, e->ncolor, e->draw_w_hit);
        }
        g_break_hist_n = 0;
    }
#ifdef __ANDROID__
    {   // Periodically persist AOT pipeline manifest (~every 30 s) so force-stop / crash doesn't lose newly compiled pipelines
        static uint64_t next_aot_save;
        uint64_t now_s = SDL_GetTicksNS();
        if (!next_aot_save) next_aot_save = now_s + 25000000000ull;
        else if (now_s >= next_aot_save) {
            next_aot_save = now_s + 30000000000ull;
            vk_aot_save();
        }
    }
#endif
    up_log();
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
        snprintf(stats_text + n, sizeof stats_text - n, " | sets: driver %.0f cbuf %.0f gmem tables %.0f vtex %.0f deferred %.0f hash %.0f ms (%llu reused), cache %llu hits %llu misses, as the last draw %llu of %llu",
                 prof_dsw / 1e6, prof_cbuf / 1e6, prof_gcopy / 1e6, prof_set_tex / 1e6, prof_set_def / 1e6, prof_set_hash / 1e6, (unsigned long long)stat_gc_memo_hits, (unsigned long long)prof_set_hits,
                 (unsigned long long)prof_set_miss, (unsigned long long)stat_memo_hits, (unsigned long long)(stat_memo_hits + stat_memo_miss));
        stat_memo_hits = stat_memo_miss = 0;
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
static uint64_t g_rt_bind_gen = 1;

static inline void rt_mark_bound(void) {
    uint64_t g = ++g_rt_bind_gen;
    for (int i = 0; i < st.rt.ncolor; i++)
        if (st.rt.color[i]) st.rt.color[i]->rt_bind_gen = g;
    if (st.rt.depth) st.rt.depth->rt_bind_gen = g;
}

static void st_defaults(void) {
    pipeline_dirty = true;
    vi_gen++;
    g_rt_bind_gen++;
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
    if (!mali_prealloc_busy && gcopy_mode && !g_vk.map_placed && !vk_heap_file_asked()) {
        plat_write_tracking_enable(ALIAS_BASE, ALIAS_BASE + ALIAS_SIZE);
        plat_write_tracking_enable(HEAP_BASE, HEAP_BASE + HEAP_MAX);
    }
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
static VkImageView pass_color_view[8];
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
    extern bool rt_in_cutscene(void);
    extern bool rt_movie_playing(void);
    if (rt_in_cutscene() || rt_movie_playing()) return false;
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
        on = (e ? atoi(e) != 0 : g_vk.props.vendorID == 0x13B5) && g_vk.dyn_render && g_vk.api >= VK_API_VERSION_1_3;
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
       SS_VP = 1 << 14, SS_SC = 1 << 15, SS_IB = 1 << 16, SS_SETS = 1 << 17, SS_VRS = 1 << 18, SS_VTXIN = 1 << 19 };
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
    uint32_t vrs_w, vrs_h;
    uint64_t vi_gen;
    uint32_t vi_mask;
} ss;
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
typedef struct { uint64_t seq, addr, pitch, off, order, guest_size; uint32_t wb, hb, bpb, bh, fmt, size; bool busy; } WbEntry;  // (pitch: linear rows, 0: block-linear; off, size: its slot in wb_buf; order: when queued)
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
    uint64_t pitch = (t->flags & 0x10) ? t->stride : (t->flags & 0x40) ? nvn_linear_rt_pitch((uint64_t)l.wb * fi->bpb) : 0;
    uint64_t gsz = (uint64_t)l.hb * (pitch ? pitch : (uint64_t)l.wb * fi->bpb);
    *e = (WbEntry){.seq = submit_seq + 1, .addr = t->addr + l.offset, .wb = l.wb, .hb = l.hb, .bpb = fi->bpb,
                   .pitch = pitch, .guest_size = gsz ? gsz : (small ? WB_MAX : WB_SLOT),
                   .bh = l.block_height_log2, .fmt = t->format, .off = off, .size = small ? WB_MAX : WB_SLOT,
                   .order = ++wb_order, .busy = true};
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
    note_nonraster_write();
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
static void save_texture_raw(TexBackend *b, const char *path);
static TexBackend *pass_dump_b;  // (debug frame) the color target the open pass draws into
static uint32_t pass_dump_layer = ~0u;  // (a depth-only pass: its depth target's layer, dumped as red)
// (diagnosis) LARECOMP_PASSDUMP_WH=<w>x<h>[:<w>x<h>...] with LARECOMP_DEBUG_DIR: once <dir>/pdump_now appears (checked
// every 30 frames), the next LARECOMP_PASSDUMP_N (default 90) frames save each such pass's first color target and its
// depth as <dir>/pd_<frame>_<pass>_<w>x<h>_{c,d}.png at the pass's end - no draw log, unlike a debug frame
static TexBackend *pd_b[2];
static uint32_t pd_layer;
static int pd_no;
static uint64_t pd_until, pd_frame = ~0ull;
static bool pd_match(uint32_t w, uint32_t h) {
    static const char *e = (const char *)1;
    if (e == (const char *)1) e = getenv("LARECOMP_PASSDUMP_WH");
    if (!e || !getenv("LARECOMP_DEBUG_DIR")) return false;
    uint64_t f = renderer_present_count();
    if (f % 30 == 0 && f != pd_frame && pd_until <= f) {
        char path[1024];
        snprintf(path, sizeof path, "%s/pdump_now", getenv("LARECOMP_DEBUG_DIR"));
        if (remove(path) == 0) {
            const char *n = getenv("LARECOMP_PASSDUMP_N");
            pd_until = f + 1 + (n ? (uint64_t)atol(n) : 90);
            LOG("[pd] dumping frames %llu..%llu\n", (unsigned long long)f + 1, (unsigned long long)pd_until - 1);
        }
    }
    if (f != pd_frame) pd_frame = f, pd_no = 0;
    if (!pd_until || f >= pd_until) return false;
    for (const char *q = e; q && *q;) {
        unsigned mw = 0, mh = 0;
        if (sscanf(q, "%ux%u", &mw, &mh) == 2 && mw == w && mh == h) return true;
        q = strpbrk(q, ",:");
        if (q) q++;
    }
    return false;
}
void vk_end_pass(void) { vk_end_pass_at(0); }
#define vk_end_pass() vk_end_pass_at(__LINE__)
static void vk_end_pass_at(int line) {
    if (!in_pass) return;
    if (prof && line < 4096) prof_end_line[line]++;
    if (g_vk.dyn_render && rp_on) rpCmdEndRendering(vk_cmd_rp());  // (a packet for the replay thread, replay.h)
    else vk_end_rendering(vk_cmd());
    if (pass_summary_on())
        pass_hist_note(ps_w, ps_h, (uint8_t)pass_ncolor, ps_has_depth, ps_fb_fetch, ps_c_load, ps_d_load, ps_draws);
    in_pass = false;
    pass_is_out = false;
    det_note(pass_key, (uint8_t)((pass_written & 0xFF) | pass_fb_reads));  // (what it drew into, cleared, or fb-fetched: the next such pass, begin_pass)
    pass_key = 0;
    pass_detached = 0;
    pass_fb_reads = 0;
    pass_c_discarded = 0;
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
        if (raw && pass_dump_layer == ~0u) save_texture_raw(b, path);
    }
    if (pd_b[0] || pd_b[1]) {
        int no = pd_no++;
        for (int k = 0; k < 2; k++) {
            TexBackend *b = pd_b[k];
            pd_b[k] = NULL;
            if (!b) continue;
            char path[1024];
            snprintf(path, sizeof path, "%s/pd_%llu_%03d_%ux%u_%c.png", getenv("LARECOMP_DEBUG_DIR"), (unsigned long long)pd_frame,
                     no, b->width, b->height, k ? 'd' : 'c');
            extern uint32_t vk_dump_depth_layer;
            if (k) vk_dump_depth_layer = pd_layer;
            renderer_save_texture_tex(b, path);
            vk_dump_depth_layer = ~0u;
        }
    }
}

static uint32_t level_extent(uint32_t v, uint32_t lv) { v >>= lv; return v ? v : 1; }
static int rt_kind(uint32_t f);

// The frame the 3D scene's G-buffer was last drawn in (a pass of 3+ scene-sized targets with depth): widescreen.c
// keeps the title screen and loading screens - no scene - at 16:9
static volatile uint64_t g_scene_frame;
uint64_t vk_scene_frame(void) { return g_scene_frame; }
static _Atomic uint64_t g_world_frame, g_menu_close_warm_until;
static uint64_t g_scene_base_draws, g_scene_base_disp, g_menu_close_sync_until, g_menu_close_wait_until;
// The first frames back in the world after a menu wait for their shaders and pipelines instead of skipping the draws:
// closing TOTK's inventory needs ~220 pipelines, and the frame drawn without them showed only the far terrain (no
// trees, no Link) - the "terrain flicker" closing the inventory (Find X8, screenrecord 2026-11-18; 2595 draws
// skipped). Waiting costs ~35 ms there. LARECOMP_MENU_CLOSE_WAIT=<frames> (3; 0 off).
static bool menu_close_wait_active(void) {
    static int n = -1;
    if (n < 0) {
        bool mali_g925 = g_vk.props.vendorID == 0x13B5 && strstr(g_vk.props.deviceName, "G925") != NULL;
        n = getenv("LARECOMP_MENU_CLOSE_WAIT") ? atoi(getenv("LARECOMP_MENU_CLOSE_WAIT")) : (mali_g925 ? 6 : 3);
    }
    return n > 0 && g_menu_close_wait_until && renderer_present_count() <= g_menu_close_wait_until;
}
uint64_t vk_world_frame(void) { return atomic_load_explicit(&g_world_frame, memory_order_relaxed); }
static bool menu_close_fix_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("LARECOMP_MENU_CLOSE_FIX");
        on = e ? atoi(e) != 0 : 1;
    }
    return on != 0;
}
bool vk_menu_close_warm_active(void) {
    if (!menu_close_fix_on()) return false;
    uint64_t until = atomic_load_explicit(&g_menu_close_warm_until, memory_order_relaxed);
    return until && renderer_present_count() <= until;
}
static void note_world_activity(void) {
    if (!g_scene_frame) return;
    if (cum_draws - g_scene_base_draws >= 500 && g_cum_dispatches > g_scene_base_disp) {
        uint64_t f = renderer_present_count();
        if (g_scene_frame == f && atomic_load_explicit(&g_world_frame, memory_order_relaxed) != f)
            atomic_store_explicit(&g_world_frame, f, memory_order_relaxed);
    }
}

static VkRect2D scissor_rect(void);
// No submissions in the middle of a frame (LARECOMP_VK_CHUNK_US, LARECOMP_VK_SPLIT_US) while a menu is up (inventory, map,
// pause: hle/framepace.c framepace_in_menu): each one has the vertex cache read the game's memory again (vc_flush), and
// by then the game was writing its next frame's text - the menus' letters were those of other words, a frame at a time
// (Galaxy Tab A9+, 2026-11-13: none in 640 frames without them; the map's flickering buttons, #304 too). In the world
// they keep the GPU busy while the frame is still being translated. LARECOMP_MENU_CHUNKS=1: kept in menus too.
// TOTK has no menu flag here (framepace_in_menu is BOTW 1.8.2's), and its text isn't only in menus: once the frame has
// drawn from a linear texture the CPU writes (flags 0x10 - the font's glyph cache; the game lays new text out into
// images of its own), the rest of the frame goes in one submission at the present. Mid-frame submits after that drew
// the quest title "Main Quests" as "Main  onstu" for a frame or two, more often as the phone heated (Find X8,
// screenrecord 2026-11-19). Turning the chunks off altogether cost the world its 40 fps (replay: 33.3 -> 29.5 fps,
// frames at 38+ 29% -> 1%), so only the frame's text part would wait. It did not remove the glitch (play sessions,
// 2026-11-19), so it is opt-in: LARECOMP_TEXT_HOLD=1.
static uint64_t text_hold_frame = ~0ull;
static bool no_chunks_now(void) {
    static int keep = -1, keep_text = -1;
    if (keep < 0) keep = getenv("LARECOMP_MENU_CHUNKS") && atoi(getenv("LARECOMP_MENU_CHUNKS"));
    if (keep_text < 0) keep_text = !(getenv("LARECOMP_TEXT_HOLD") && atoi(getenv("LARECOMP_TEXT_HOLD")));
    extern bool framepace_in_menu(void);
    if (!keep_text && text_hold_frame == renderer_present_count()) return true;
    return !keep && framepace_in_menu();
}
static bool rt_matches_rec(const CmdRec *q) {
    const struct { uint64_t tex[8]; NvnTextureView views[8]; uint8_t has_view[8]; uint64_t depth;
                   NvnTextureView dview; uint8_t has_dview; } *rt = (const void *)q->extra;
    int nc = (int)q->x[0] > 8 ? 8 : (int)q->x[0];
    bool same = nc == st.rt.ncolor && (NvnTexture *)(uintptr_t)rt->depth == st.rt.depth &&
                rt->has_dview == st.rt.has_dview &&
                (!rt->has_dview || !memcmp(&rt->dview, &st.rt.dview, sizeof rt->dview));
    for (int ci = 0; same && ci < nc; ci++) {
        same = (NvnTexture *)(uintptr_t)rt->tex[ci] == st.rt.color[ci] &&
               rt->has_view[ci] == st.rt.has_cview[ci] &&
               (!rt->has_view[ci] || !memcmp(&rt->views[ci], &st.rt.cview[ci], sizeof rt->views[ci]));
    }
    return same;
}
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
static bool pass_dirty_overlaps_rt(uint8_t detached) {
    int count = 0;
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
static void begin_pass_load_dont_care(const CmdRec *q, uint32_t pass_ncolor, VkRenderingAttachmentInfo ca[8],
                                      const uint32_t cw[8], const uint32_t ch[8], const bool bc_shadow[8],
                                      bool has_d, bool has_s);
static void begin_pass(void) {
    if (in_pass && !st.rt_dirty) return;
    pipeline_dirty = true;
    uint64_t new_key = det_key();
    uint8_t present = 0;
    for (int i = 0; i < st.rt.ncolor && i < 8; i++) if (st.rt.color[i]) present |= (uint8_t)(1u << i);
    uint8_t new_detached = det_predict(new_key, present, st.rt.depth != NULL);
    new_detached &= (uint8_t)~pass_open_fb_reads;
    det_clear_next = false;
    vk_end_pass();  // (notes what the pass that ends wrote under its own key)
    pass_key = new_key;
    pass_detached = new_detached;
    if (pass_open_fb_reads) det_note(pass_key, pass_open_fb_reads);
    if (new_key) {
        stat_det_passes++;
        stat_det_slots += (uint64_t)__builtin_popcount(new_detached);
    }
    mali_tile_log_tick();
    if (st.rt.depth && st.rt.ncolor >= 3 && st.rt.color[0] && vk_texture_scale_group(st.rt.color[0]) == RS_SCENE) {
        // (LARECOMP_LOG_SCENE=1: the game's dynamic resolution - the first such pass of each frame, its target's size,
        // when it differs from the last frame's; TOTK draws several of them a frame, at other sizes too)
        static uint32_t last_w, last_h;
        static int log_scene = -1;
        if (log_scene < 0) log_scene = getenv("LARECOMP_LOG_SCENE") ? atoi(getenv("LARECOMP_LOG_SCENE")) : 0;
        uint64_t cur = renderer_present_count();
        bool first = g_scene_frame != cur;
        g_scene_frame = cur;
        if (first) {
            g_scene_base_draws = cum_draws;
            g_scene_base_disp = g_cum_dispatches;
            uint64_t wf = atomic_load_explicit(&g_world_frame, memory_order_relaxed);
            if (wf && cur > wf + 2) {
                atomic_store_explicit(&g_menu_close_warm_until, cur + 30, memory_order_relaxed);
                g_menu_close_sync_until = cur + 2;
            }
            if (wf && cur > wf + 2) {
                static int n = -1;
                if (n < 0) {
                    bool mali_g925 = g_vk.props.vendorID == 0x13B5 && strstr(g_vk.props.deviceName, "G925") != NULL;
                    n = getenv("LARECOMP_MENU_CLOSE_WAIT") ? atoi(getenv("LARECOMP_MENU_CLOSE_WAIT")) : (mali_g925 ? 6 : 3);
                }
                g_menu_close_wait_until = cur + (uint64_t)(n > 0 ? n - 1 : 0);
                static int nlog;
                if (n > 0 && nlog++ < 16) LOG("[vk] back in the world at frame %llu (scene last at %llu): pipelines waited for %d frames\n",
                                              (unsigned long long)cur, (unsigned long long)wf, n);
            }
        }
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
        static bool chunk_from_env, mali_g925_chunk;
        if (chunk < 0) {
            // (not on Qualcomm's driver: its render thread is slow - ~12 ms a frame in the copy mode - so the GPU sat
            // idle between the chunks, and the game, timing its frames on the GPU from start to end, saw the gaps as
            // GPU time and stayed at 30 even indoors; a whole frame at once, it chose 60 there)
            extern bool vk_driver_is_qualcomm(void);
            mali_g925_chunk = g_vk.props.vendorID == 0x13B5 && strstr(g_vk.props.deviceName, "G925") != NULL;
            const char *e = getenv("LARECOMP_VK_CHUNK_US");
            chunk_from_env = (e != NULL);
            chunk = e ? atol(e) : vk_driver_is_qualcomm() ? 0 : (mali_g925_chunk ? 3500 : 2000);
        }
        extern int vk_ab(const char *what);
        long eff_chunk = chunk;
        if (!chunk_from_env && mali_g925_chunk && chunk > 0) {
            extern int framepace_thermal_level(void);
            extern bool rt_in_cutscene(void);
            bool pace_30 = framepace_thermal_level() >= 2 ||
                           __atomic_load_n(&g_settings.fps_mode, __ATOMIC_RELAXED) == 1 ||
                           rt_in_cutscene();
            if (pace_30 && eff_chunk < 6500) eff_chunk = 6500;
        }
        long ch = eff_chunk > 0 && AB("chunk") == 1 ? 500 : eff_chunk;
        if (ch > 0 && vk_async_on() && last_submit_ns && SDL_GetTicksNS() - last_submit_ns > (uint64_t)ch * 1000 && !no_chunks_now())
            renderer_submit();
    }
#endif
    if (dl_on == 2) renderer_flush();  // (LARECOMP_VK_DEVLOST_TRACE=2: each pass its own submission)
#ifdef __ANDROID__
    vk_bc_shadows_resolve(st.rt.color, st.rt.cview, st.rt.has_cview, st.rt.ncolor);  // (BC textures drawn into before: decoded, unless this pass draws on)
#endif
    st.rt_dirty = false;
    pass_is_out = st.rt.ncolor && st.rt.color[0] && vk_texture_scale_group(st.rt.color[0]) == RS_OUT;
    VkCommandBuffer cb = vk_cmd_rp();  // (the barrier and the begin: packets for the replay thread while rp_on, replay.h)
    static int no_barrier = -1;  // (LARECOMP_VK_NO_PASS_BARRIER=1: none - unsafe, a measurement of what it costs)
    if (no_barrier < 0) no_barrier = getenv("LARECOMP_VK_NO_PASS_BARRIER") != NULL;
    bool pred_vs = det_predict_vs(pass_key);
    bool frag_only = frag_barrier_on() && !vtx_hazard && !gpu_nonraster_pending &&
                     !pass_vs_reads_next && !pred_vs && !vk_menu_close_warm_active();
    bool elide_bar = pass_elide_on() && frag_only && pass_ndirty_sub > 0 &&
                     !pass_open_reads_dirty && !pass_force_barrier_next &&
                     det_known_no_dirty_read(pass_key) &&
                     !pass_dirty_overlaps_rt(pass_detached);
    gpu_nonraster_pending = false;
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
            if (next) LOG("[vk] pass barriers: %llu frag, %llu elided, %llu frag restarts, %llu elide misses (10 s)\n",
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
    uint32_t pass_cw[8] = {0}, pass_ch[8] = {0};
    bool pass_bc_shadow[8] = {0};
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
        pass_cw[i] = ew;
        pass_ch[i] = eh;
        pass_bc_shadow[i] = bc_shadow;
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
    for (int i = 0; i < 8; i++) pass_color_view[i] = i < (int)pass_ncolor ? ca[i].imageView : VK_NULL_HANDLE;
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
    const CmdRec *q_after_clear = (const CmdRec *)g_cur_rec;
    {
        static int off = -1;
        if (off < 0) off = getenv("LARECOMP_NO_CLEAR_LOAD") != NULL;
        const CmdRec *q = q_after_clear;
        if (!off && AB("clrload") != 0 && q &&
            (q->op == CMD_CLEAR_COLOR || (q->op == CMD_DISCARD_COLOR && !keep_discard_on()) || q->op == CMD_CLEAR_DEPTH_STENCIL) &&
            minw && minh && minw != UINT32_MAX) {
            float s0 = vp_sx, s1 = vp_sy, s2 = vp_ox, s3 = vp_oy;
            vp_sx = pass_sx; vp_sy = pass_sy; vp_ox = 0; vp_oy = 0;
            VkRect2D rc = scissor_rect();
            vp_sx = s0; vp_sy = s1; vp_ox = s2; vp_oy = s3;
            bool whole = rc.offset.x == 0 && rc.offset.y == 0 && rc.extent.width >= minw && rc.extent.height >= minh;
            uint32_t done = 0;  // (colour slots bits 0-7, depth 8, stencil 9: one clear each)
            for (int k = 0; whole && k < 16 && q->size; k++) {
                uint32_t asp = 0;
                if (q->op == CMD_CLEAR_COLOR || (q->op == CMD_DISCARD_COLOR && !keep_discard_on())) {
                    int idx = (int)q->x[0];
                    if (idx < 0 || idx >= (int)pass_ncolor || !ca[idx].imageView || (q->x[2] & 0xF) != 0xF || (done >> idx & 1)) break;
                    if (keep_screen_active(st.rt.color[idx])) break;  // (kept: keep_screen_skip)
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
            q_after_clear = q;
        }
    }
    if (load_dont_care_on() && q_after_clear && q_after_clear->op != CMD_CLEAR_TEXTURE)
        begin_pass_load_dont_care(q_after_clear, pass_ncolor, ca, pass_cw, pass_ch, pass_bc_shadow, has_d, has_s);
    // VK_KHR_load_store_op_none & CMD_DISCARD_* -> VK_ATTACHMENT_STORE_OP_DONT_CARE:
    // Scan forward in the recorded command list to determine whether attachments are read-only (STORE_OP_NONE)
    // or explicitly discarded before pass end (STORE_OP_DONT_CARE, skipping Mali DRAM tile write-back).
    pass_c_discarded = 0;
    if ((g_vk.store_op_none || discard_dont_care_on()) && g_cur_rec && ((const CmdRec *)g_cur_rec)->op != CMD_CLEAR_TEXTURE) {
        static int snone_mode = -1;
        if (snone_mode < 0) {
            const char *se = getenv("LARECOMP_VK_STORE_NONE");
            bool mali_g925 = g_vk.props.vendorID == 0x13B5 && strstr(g_vk.props.deviceName, "G925") != NULL;
            snone_mode = se ? atoi(se) : (mali_g925 ? 2 : 0);
            if (g_vk.store_op_none && snone_mode > 0)
                LOG("[vk] STORE_OP_NONE mode %d (%s)\n", snone_mode, snone_mode >= 2 ? "color+depth" : "depth/stencil read-only");
        }
        bool do_snone = g_vk.store_op_none && snone_mode > 0;
        bool do_discard = discard_dont_care_on();
        if (do_snone || do_discard) {
            uint8_t lds[8];
            memcpy(lds, st.ds, 8);
            uint32_t lch = st.channel_mask;
            uint32_t lsm[2] = {st.stencil_mask[0], st.stencil_mask[1]};
            uint32_t wcolor = 0, c_discarded_mask = 0;
            bool wdepth = false, wstencil = false, exact = true;
            bool d_discarded = false, s_discarded = false, stop_discard = false;
            const CmdRec *q = (const CmdRec *)g_cur_rec;
            for (int k = 0; k < 512; k++) {
                if (!q || !q->size) break;
                uint32_t op = q->op;
                if (op == CMD_END) {
                    if (g_exec_depth > 0) exact = false;  // sublist returns into same open pass
                    break;
                }
                // Fences can just sample a sequence number. Transfers and dispatches
                // can return early too. Scan past them so later writes in the same
                // rendering instance still require STORE, but stop accepting discards
                // once a pass-ending or conditional command could split the pass.
                if (op == CMD_CALL || op == CMD_JUMP || op == CMD_DRAW_TEXTURE ||
                    op == CMD_DRAW_ARRAYS_INDIRECT || op == CMD_DRAW_ELEMENTS_INDIRECT ||
                    op == CMD_RESOLVE_DEPTH) {
                    exact = false;
                    break;
                }
                if (op == CMD_DISCARD_DEPTH_STENCIL) {
                    if (!do_discard) { exact = false; break; }
                    if (!stop_discard) { d_discarded = true; s_discarded = true; }
                } else if (op == CMD_DISCARD_COLOR) {
                    int idx = (int)q->x[0];
                    if (do_discard && !stop_discard && k > 0) {
                        if (idx >= 0 && idx < 8) c_discarded_mask |= 1u << idx;
                    } else if (!keep_discard_on()) {
                        if (idx >= 0 && idx < 8) { wcolor |= 1u << idx; c_discarded_mask &= ~(1u << idx); }
                    }
                } else if (op == CMD_DISPATCH || op == CMD_DISPATCH_INDIRECT || op == CMD_COPY_BUFFER_TO_TEXTURE ||
                           op == CMD_COPY_TEXTURE_TO_BUFFER || op == CMD_COPY_TEXTURE_TO_TEXTURE ||
                           op == CMD_DOWNSAMPLE || op == CMD_COPY_BUFFER_TO_BUFFER || op == CMD_CLEAR_TEXTURE ||
                           op == CMD_SET_RENDER_ENABLE || op == CMD_SET_RENDER_ENABLE_COND) {
                    stop_discard = true;
                } else if (op == CMD_SET_RENDER_TARGETS) {
                    if (!rt_matches_rec(q)) break;
                } else if (op == CMD_BIND_CHANNEL_MASK) {
                    memcpy(&lch, q->extra, 4);
                } else if (op == CMD_BIND_DEPTH_STENCIL) {
                    memcpy(lds, q->extra, 8);
                } else if (op == CMD_SET_STENCIL && q->x[6] == 1) {
                    int face = (int)q->x[0];
                    if (face & 1) lsm[0] = (uint32_t)q->x[1];
                    if (face & 2) lsm[1] = (uint32_t)q->x[1];
                } else if (op == CMD_CLEAR_COLOR) {
                    int idx = (int)q->x[0];
                    if (idx >= 0 && idx < 8) { wcolor |= 1u << idx; c_discarded_mask &= ~(1u << idx); }
                } else if (op == CMD_CLEAR_DEPTH_STENCIL) {
                    if (q->x[0]) { wdepth = true; d_discarded = false; }
                    if (q->x[2]) { wstencil = true; s_discarded = false; }
                } else if (op == CMD_DRAW_ARRAYS || op == CMD_DRAW_ELEMENTS) {
                    for (uint32_t ci = 0; ci < pass_ncolor; ci++) {
                        if ((lch >> (ci * 4)) & 0xF) {
                            wcolor |= 1u << ci;
                            c_discarded_mask &= ~(1u << ci);
                        }
                    }
                    if (lds[0] && lds[1]) { wdepth = true; d_discarded = false; }
                    if (lds[3] && ((lsm[0] | lsm[1]) & 0xFF)) { wstencil = true; s_discarded = false; }
                }
                if (k == 511) exact = false;
                q = (const CmdRec *)((const uint8_t *)q + q->size);
            }
            if (exact) {
                if (do_discard) pass_c_discarded = (uint8_t)c_discarded_mask;
                for (uint32_t ci = 0; ci < pass_ncolor; ci++) {
                    if (!ca[ci].imageView) continue;
                    if (do_discard && (c_discarded_mask & (1u << ci))) {
                        ca[ci].storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
                        stat_tile_discard_dc++;
                    } else if (do_snone && snone_mode >= 2 && ca[ci].loadOp == VK_ATTACHMENT_LOAD_OP_LOAD && !(wcolor & (1u << ci))) {
                        ca[ci].storeOp = VK_ATTACHMENT_STORE_OP_NONE;
                        stat_store_none++;
                        stat_tile_store_none++;
                    }
                }
                if (has_d) {
                    if (do_discard && d_discarded) {
                        da.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
                        stat_tile_discard_dc++;
                    } else if (do_snone && da.loadOp == VK_ATTACHMENT_LOAD_OP_LOAD && !wdepth) {
                        da.storeOp = VK_ATTACHMENT_STORE_OP_NONE;
                        stat_store_none++;
                        stat_tile_store_none++;
                    }
                }
                if (has_s) {
                    if (do_discard && s_discarded) {
                        sa.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
                        stat_tile_discard_dc++;
                    } else if (do_snone && sa.loadOp == VK_ATTACHMENT_LOAD_OP_LOAD && !wstencil) {
                        sa.storeOp = VK_ATTACHMENT_STORE_OP_NONE;
                        stat_store_none++;
                        stat_tile_store_none++;
                    }
                }
            }
        }
    }
    rec_pass((uint32_t)nlclear);
    pass_dnone = false;
    if (has_d && !has_s && pass_open_dw == 0 && da.loadOp == VK_ATTACHMENT_LOAD_OP_LOAD &&
        da.storeOp == VK_ATTACHMENT_STORE_OP_STORE && depth_none_on() && !dnone_recent_split(st.rt.depth)) {
        da.storeOp = VK_ATTACHMENT_STORE_OP_NONE;  // (depth the pass only reads: depth_none_on)
        pass_dnone = true;
        stat_dnone++;
        stat_tile_store_none++;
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
    if (!g_vk.dyn_render || !rpCmdBeginRendering(cb, &ri))
        vk_begin_rendering(cb, &ri, pass_color, pass_depth != VK_FORMAT_UNDEFINED ? pass_depth : pass_stencil,
                           (VkSampleCountFlagBits)pass_samples);
    if (g_debug_frame) {  // (LARECOMP_DEBUG_RT=<n>: the pass's color target n where it has one, else its first)
        static int rt_i = -1;
        if (rt_i < 0) rt_i = getenv("LARECOMP_DEBUG_RT") ? atoi(getenv("LARECOMP_DEBUG_RT")) & 7 : 0;
        int i = rt_i < st.rt.ncolor && st.rt.color[rt_i] ? rt_i : 0;
        pass_dump_b = st.rt.ncolor && st.rt.color[i] ? st.rt.color[i]->backend : NULL;
    }
    pass_dump_layer = ~0u;
    pd_b[0] = pd_b[1] = NULL;
    {   const NvnTexture *t0 = st.rt.ncolor && st.rt.color[0] ? st.rt.color[0] : st.rt.depth;
        if (t0 && pd_match(t0->width, t0->height)) {
            pd_b[0] = st.rt.ncolor && st.rt.color[0] ? st.rt.color[0]->backend : NULL;
            pd_b[1] = st.rt.depth ? st.rt.depth->backend : NULL;
            pd_layer = st.rt.has_dview && (st.rt.dview.setmask & 2) ? st.rt.dview.min_layer : 0;
        }
    }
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
    pass_fb_reads = pass_open_fb_reads;
    if (pass_summary_on()) {
        uint8_t c_has_load = 0, c_has_clear = 0, c_has_dc = 0;
        for (uint32_t ci = 0; ci < pass_ncolor; ci++) {
            if (!ca[ci].imageView) continue;
            if (ca[ci].loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR) c_has_clear = 1;
            else if (ca[ci].loadOp == VK_ATTACHMENT_LOAD_OP_DONT_CARE) c_has_dc = 1;
            else c_has_load = 1;
        }
        ps_w = pass_w;
        ps_h = pass_h;
        ps_has_depth = (uint8_t)((has_d ? 1 : 0) | (has_s ? 2 : 0));
        ps_fb_fetch = pass_open_fb_reads != 0;
        uint8_t ck = (uint8_t)((c_has_load ? 1 : 0) + (c_has_clear ? 1 : 0) + (c_has_dc ? 1 : 0));
        ps_c_load = ck > 1 ? 3 : c_has_dc ? 4 : c_has_clear ? 2 : c_has_load ? 1 : 0;
        ps_d_load = has_d ? (da.loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR ? 2 : 1) : 0;
        ps_draws = 0;
    }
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
#define TOTK_TALK_FS 0x0ull
bool vk_minimap_known(void) { return TOTK_MINIMAP_FS != 0; }

static bool g_wide_backdrop;  // (this draw is a layout pane showing a target widened to the window: cbuf_info, scissor_rect)
static bool g_off_layout;  // (this draw is a menu layout's pane placed past the 16:9 screen's sides: scissor_rect)
static uint64_t g_totk_load_frame = ~0ull;  // (TOTK loading screen active frame for 20:9 right-panel & shadow alignment)

static VkRect2D scissor_rect(void) {
    int w, h;
    pass_size(&w, &h);
    if (!w) { w = (int)pass_w; h = (int)pass_h; }
    int x = st.scissor[0][0], y = st.scissor[0][1], sw = st.scissor[0][2], sh = st.scissor[0][3];
    float sx = vp_sx, sy = vp_sy, ox = vp_ox, oy = vp_oy;
    {   // The minimap group up top (widescreen.c widescreen_hud_top): a scissor of it (the map's own) goes up with its panes
        // (TOTK's layouts: 1080 units high, centred)
        extern float widescreen_hud_top(float x, float y);
        extern float widescreen_hud_top_x(float x, float y);
        NvnTexture *t0 = st.rt.ncolor ? st.rt.color[0] : NULL;
        if (g_game_version == 143 && t0 && vk_texture_scale_group(t0) == RS_OUT && sw < 16384 && sh < 16384 &&
            !(x <= 0 && y <= 0 && x + sw >= (int)t0->width && y + sh >= (int)t0->height)) {
            float k = t0->height / 1080.0f;  // (target pixels a layout unit)
            float lx = (x + sw * 0.5f - t0->width * 0.5f) / k;
            float ly = (t0->height * 0.5f - (y + sh * 0.5f)) / k;
            float dy = widescreen_hud_top(lx, ly);
            float dx = widescreen_hud_top_x(lx, ly);
            if (dy != 0) y -= (int)lroundf(dy * k);
            // (and out to the screen's edge with its panes: widescreen_hud_shift_143 - the minimap's own scissor stayed
            // in the middle 16:9 part, and only a sliver of the map showed in its moved disc)
            extern float widescreen_hud_shift_143(float x);
            dx += widescreen_hud_shift_143((x + sw * 0.5f - t0->width * 0.5f) / k);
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
            if (g_game_version != 143) {
                // (and moves with the HUD's panes out to the edge: widescreen_hud_shift, in 1280-wide layout units; BOTW only)
                extern float widescreen_hud_shift(float x);
                float k = t0->width / 1280.0f;
                x += (int)lroundf(widescreen_hud_shift(((float)x + sw * 0.5f - t0->width * 0.5f) / k) * k);
            }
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
        VkRenderPass crp = vk_rp_compat(pass_ncolor, pass_color, pass_depth, pass_stencil, ms.rasterizationSamples);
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
static inline bool is_ubo(VkDescriptorType t) {
    return t == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER || t == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
}
static inline bool is_img_desc(VkDescriptorType t) {
    return t == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER || t == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT;
}
typedef union {
    VkDescriptorBufferInfo b;
    VkDescriptorImageInfo i;
} DescTplSlot;
#ifdef __ANDROID__
// Reflection is immutable once a program is published. Partition its bindings once, rather than scanning both
// stages twice per draw. Only metadata is reused: live buffers, texture views and UBO contents are still resolved.
typedef struct {
    uint8_t regular[MAX_BIND], deferred[MAX_BIND];
    uint8_t is_img[MAX_BIND], dyn_slot[MAX_BIND];
    int nregular, ndeferred, ndyn;
} DescriptorPlan;
static inline void descriptor_plan_add_dyn(const VkBindingInfo *binds, int bidx, uint8_t slot, uint8_t *dyn_bind, DescriptorPlan *plan) {
    if (binds[bidx].type != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) return;
    int k = plan->ndyn++;
    uint8_t bind = (uint8_t)binds[bidx].binding;
    while (k > 0 && dyn_bind[k - 1] > bind) {
        dyn_bind[k] = dyn_bind[k - 1];
        plan->dyn_slot[k] = plan->dyn_slot[k - 1];
        k--;
    }
    dyn_bind[k] = bind;
    plan->dyn_slot[k] = slot;
}
static void descriptor_plan(const VkBindingInfo *binds, int count, uint32_t set, DescriptorPlan *plan) {
    plan->nregular = plan->ndeferred = plan->ndyn = 0;
    uint8_t dyn_bind[MAX_BIND];
    for (int i = 0; i < count; i++) {
        const VkBindingInfo *b = &binds[i];
        if (b->set != set) continue;
        if ((is_img_desc(b->type) && b->binding >= 32) ||
            (is_ubo(b->type) && b->binding < 17) || b->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER)
            plan->regular[plan->nregular++] = (uint8_t)i;
        else if (is_ubo(b->type) &&
                 (b->binding == 18 || b->binding == 19 || b->binding == GMAP_BUFFER_INDEX || b->binding == CBPATCH_BUFFER_INDEX))
            plan->deferred[plan->ndeferred++] = (uint8_t)i;
    }
    int slot = 0;
    for (int i = 0; i < plan->nregular; i++, slot++) {
        int bidx = plan->regular[i];
        plan->is_img[slot] = is_img_desc(binds[bidx].type);
        descriptor_plan_add_dyn(binds, bidx, (uint8_t)slot, dyn_bind, plan);
    }
    for (int i = 0; i < plan->ndeferred; i++, slot++) {
        int bidx = plan->deferred[i];
        plan->is_img[slot] = 0;
        descriptor_plan_add_dyn(binds, bidx, (uint8_t)slot, dyn_bind, plan);
    }
}

static int desc_tpl_flag;
static pthread_once_t desc_tpl_once = PTHREAD_ONCE_INIT;
static void desc_tpl_init(void) {
    desc_tpl_flag = g_vk.api >= VK_API_VERSION_1_1 && vkCreateDescriptorUpdateTemplate &&
                    vkDestroyDescriptorUpdateTemplate && vkUpdateDescriptorSetWithTemplate &&
                    env_flag("LARECOMP_VK_DESC_TEMPLATE", true);
    LOG("[vk] descriptor update templates: %s\n", desc_tpl_flag ? "on" : "off");
}
static bool desc_tpl_on(void) {
    pthread_once(&desc_tpl_once, desc_tpl_init);
    return desc_tpl_flag != 0;
}

static void make_desc_templates(const VkDescriptorSetLayout *set_layout, const VkBindingInfo *binds,
                                const DescriptorPlan *plans, int nsets, VkDescriptorUpdateTemplate *out) {
    for (int s = 0; s < nsets && s < 2; s++) out[s] = VK_NULL_HANDLE;
    if (!desc_tpl_on()) return;
    for (int s = 0; s < nsets && s < 2; s++) {
        const DescriptorPlan *pl = &plans[s];
        uint32_t count = (uint32_t)(pl->nregular + pl->ndeferred);
        if (!count || count > MAX_BIND || !set_layout[s]) continue;
        VkDescriptorUpdateTemplateEntry entries[MAX_BIND];
        uint32_t k = 0;
        for (int i = 0; i < pl->nregular; i++, k++) {
            const VkBindingInfo *b = &binds[pl->regular[i]];
            entries[k] = (VkDescriptorUpdateTemplateEntry){
                .dstBinding = b->binding, .dstArrayElement = 0, .descriptorCount = 1,
                .descriptorType = b->type, .offset = (size_t)k * sizeof(DescTplSlot), .stride = sizeof(DescTplSlot),
            };
        }
        for (int i = 0; i < pl->ndeferred; i++, k++) {
            const VkBindingInfo *b = &binds[pl->deferred[i]];
            entries[k] = (VkDescriptorUpdateTemplateEntry){
                .dstBinding = b->binding, .dstArrayElement = 0, .descriptorCount = 1,
                .descriptorType = b->type, .offset = (size_t)k * sizeof(DescTplSlot), .stride = sizeof(DescTplSlot),
            };
        }
        VkDescriptorUpdateTemplateCreateInfo tci = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_UPDATE_TEMPLATE_CREATE_INFO,
            .descriptorUpdateEntryCount = count,
            .pDescriptorUpdateEntries = entries,
            .templateType = VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_DESCRIPTOR_SET,
            .descriptorSetLayout = set_layout[s],
        };
        if (vkCreateDescriptorUpdateTemplate(g_vk.dev, &tci, NULL, &out[s]) != VK_SUCCESS)
            out[s] = VK_NULL_HANDLE;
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
    uint64_t vs_spv_hash, fs_spv_hash, prog_key_hash;
    VkBindingInfo binds[MAX_BIND];
    int nbinds;
#ifdef __ANDROID__
    DescriptorPlan descriptor_plans[2];
    VkDescriptorUpdateTemplate desc_tpl[2];
    PwProgId pw_id;  // (pipeline prewarming; written once by the worker that makes the program, read after state 1)
#endif
    VkDescriptorSetLayout set_layout[2];
    VkPipelineLayout layout;
    bool vs_uses_vid;
    bool aot_borrowed;
    struct {
        void *program;
        uint64_t generation;
        uint16_t mask;
        uint8_t attachment[16];
    } fetch;
    uint32_t fs_out_mask;  // fi->out_mask: the render targets the fragment shader writes (read by every draw; in
                           // ShaderInfo it sits 1.4 KB in, past the 64 textures - a cache miss each draw, ~7% of the
                           // render thread on the POCO F7 Ultra: draw_writes)
    uint8_t fs_gather;  // (up_fix) the first gathered texture: 1 none, 2 + slot
    _Atomic int state;  // 0 building, 1 ready, 2 failed
    _Atomic int urgent; // 1: a draw waits on this program (its jobs go to the head of the queues; BOTWRecomp e8fac0f)
    uint64_t meta_h1[2], meta_h2[2];  // (.smeta keys of its stages: vertex, fragment; BOTWRecomp b4e80e7)
    bool meta_key_ok[2];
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
#ifdef __ANDROID__
    make_desc_templates(p->set_layout, p->binds, p->descriptor_plans, nsets, p->desc_tpl);
#endif
    VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = (uint32_t)nsets,
                                     .pSetLayouts = p->set_layout};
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

#ifdef __ANDROID__
static void aot_prog_record(const Prog *p);
static bool aot_try_adopt_prog(Prog *p);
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
        for (int pass = 0; pass < 2; pass++)
            for (int i = 0; i < p->nbinds && used < lim; i++) {
                VkBindingInfo *b = &p->binds[i];
                bool game = b->binding >= 1 && b->binding < 17;
                if (b->type != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER || game != (pass == 0)) continue;
                b->type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
                used++;
            }
    }
#endif
    p->layout = make_layout(p, 2, VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_FRAGMENT_BIT);
#ifdef __ANDROID__
    if (p->vs && p->fs && p->layout) aot_prog_record(p);
#endif
    atomic_fetch_add(&stat_compiles, 1);
    if (p->layout) atomic_fetch_add(&live_programs, 1);
    if (from_meta) atomic_fetch_add_explicit(&stat_meta_hits, 1, memory_order_relaxed);
    signal_build_done(&p->state, p->vs && p->fs ? 1 : 2);
}

static void vs_cov_record_from_msl(uint64_t vs_spv_hash, const char *vs_msl, const ShaderInfo *vi, const ShaderKey *vkey);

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
    p->vs_spv_hash = vs_h;
    p->fs_spv_hash = fs_h;
    if (vs_h && p->vi && p->vi->msl) vs_cov_record_from_msl(vs_h, p->vi->msl, p->vi, &p->vkey);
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

// The translator's settings (translate.c, per translating thread): set before every translation from the runtime's
// state then. The copy-mode ones change when the heap is placed (vk_heap_place: copy mode -> the Mali BDA heap) - set
// once at the first translation, they stayed copy mode for every shader after when that came first, and those shaders
// read global memory through tables the runtime no longer binds (TOTK: lighting wrong, text gone - by timing, so one
// run in two). The environment's switches are read once.
static struct {
    bool int32_env, brx_all, dyn_stacks, no_skips, no_gfind, qcom_local, bitwise_half, safe_math, no_gmiss;
    int fp16_env;  // -1: auto (on for Mali-G925), 0: off, 1: on
    bool gmiss_stages_set;
    unsigned gmiss_stages;
} tenv;
static pthread_once_t tenv_once = PTHREAD_ONCE_INIT;
static void tenv_read(void) {
    tenv.int32_env = getenv("LARECOMP_VK_INT32") != NULL;
    tenv.brx_all = getenv("LARECOMP_BRX_ALL_LABELS") != NULL;
    tenv.dyn_stacks = getenv("LARECOMP_DYN_STACKS") != NULL;
    tenv.no_skips = getenv("LARECOMP_NO_STRUCT_SKIPS") != NULL;
    tenv.no_gfind = getenv("LARECOMP_NO_GFIND_CACHE") != NULL;
    tenv.qcom_local = getenv("LARECOMP_QCOM_LOCAL") != NULL;
    tenv.bitwise_half = getenv("LARECOMP_BITWISE_HALF") != NULL;
    const char *fe = getenv("LARECOMP_FP16_ALU");
    tenv.fp16_env = fe ? (atoi(fe) != 0 ? 1 : 0) : -1;
    tenv.safe_math = getenv("LARECOMP_SAFE_MATH") != NULL;
    tenv.no_gmiss = getenv("LARECOMP_NO_GMISS") != NULL;
    if (getenv("LARECOMP_GMISS_STAGES")) {  // (a test: which stages log misses - 1 vertex, 2 fragment, 32 compute)
        tenv.gmiss_stages_set = true;
        tenv.gmiss_stages = (unsigned)strtoul(getenv("LARECOMP_GMISS_STAGES"), NULL, 0);
    }
}

// Native f16vec2 execution for Switch's own SM53 half-precision fragment ops (HADD2/HMUL2/HFMA2; translate.c:3310).
// Never alters FP32 math, Vertex, or Depth passes; default on for Mali-G925 (2x FP16 throughput, half register pressure).
static bool vk_fp16_alu_on(void) {
    pthread_once(&tenv_once, tenv_read);
    bool on = false;
    if (g_vk.shader_float16) {
        if (tenv.fp16_env >= 0) on = tenv.fp16_env != 0;
        else on = g_vk.props.vendorID == 0x13B5 && strstr(g_vk.props.deviceName, "G925") != NULL;
    }
    static _Atomic bool logged;
    if (!atomic_exchange(&logged, true)) {
        const char *nc_e = getenv("LARECOMP_VK_FRAG_NC");
        bool frag_nc = nc_e ? atoi(nc_e) != 0 : false;
        LOG("[vk] shader opts: fp16_alu=%d (half-ops only), frag_nc=%d\n", on ? 1 : 0, frag_nc ? 1 : 0);
    }
    return on;
}

#ifdef __ANDROID__
static bool gmiss_log_on(void) {  // (the runtime's side of maxwell_gmem_miss_log)
    pthread_once(&tenv_once, tenv_read);
    return gcopy_mode && !tenv.no_gmiss;
}
// What of the runtime's state the translated GLSL depends on (AOT program keys: a program translated in copy mode
// isn't one for the placed heap)
static uint32_t translator_mode_word(void) {
    pthread_once(&tenv_once, tenv_read);
    bool no_i64 = !g_vk.shader_int64 || g_settings.shader_int32 || tenv.int32_env;
    return (gcopy_mode ? 1u : 0u) | (gwin_mode ? 2u : 0u) | (gmem_bda ? 4u : 0u) | (cbwin_wanted() ? 8u : 0u) |
           (no_i64 ? 16u : 0u) | (gmiss_log_on() ? 32u : 0u) | (vk_fp16_alu_on() ? 64u : 0u) |
           (hch_size ? (uint32_t)(__builtin_ctzll(hch_size) - 2) << 16 : 0u);
}
#endif

#ifdef __ANDROID__
// (BOTWRecomp b4e80e7) The translator's switches for one translation, gathered in one place: translate_program applies
// them to the maxwell_* globals and the .smeta keys hash them, so what a key covers is what the translation used.
static void trans_cfg_get(MwTransCfg *c) {
    memset(c, 0, sizeof *c);
    uint32_t f = 0, e = 0;
    if (!g_vk.shader_int64 || g_settings.shader_int32 || getenv("LARECOMP_VK_INT32") != NULL) f |= MW_TF_NO_INT64;
    if (gcopy_mode || gwin_mode) f |= MW_TF_GMEM_MAP_ALL;
    if (gmem_bda != 0) f |= MW_TF_GMEM_BDA;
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
    if (getenv("LARECOMP_VK_OPT") != NULL) f |= MW_TF_VK_OPT;
    // (translate.c's own getenv switches)
    if (getenv("LARECOMP_NO_VS_SNAP")) e |= MW_TE_NO_VS_SNAP;
    if (getenv("LARECOMP_FS_SNAP")) e |= MW_TE_FS_SNAP;
    if (getenv("LARECOMP_NO_GATHER_SNAP")) e |= MW_TE_NO_GATHER_SNAP;
    if (getenv("LARECOMP_NO_GATHER_DREF_ROUND")) e |= MW_TE_NO_GATHER_DREF;
    if (getenv("LARECOMP_NO_TXD")) e |= MW_TE_NO_TXD;
    if (getenv("LARECOMP_NO_BANK2")) e |= MW_TE_NO_BANK2;
    if (getenv("LARECOMP_NO_DISCARD")) e |= MW_TE_NO_DISCARD;
    if (vk_fp16_alu_on()) f |= 1u << 22;
    if (env_flag("LARECOMP_VK_FRAG_NC", false)) f |= 1u << 23;
    bool mali = g_vk.props.vendorID == 0x13b5 && strstr(g_vk.props.deviceName, "G925");
    if (env_flag("LARECOMP_VK_OPT_FRAG_CS", mali)) f |= 1u << 24;
    if (getenv("LARECOMP_TXD_ORDER")) f |= 1u << 25;
    c->flags = f;
    c->env_flags = e;
    c->subgroup_stages = g_vk.subgroup_stages;
    c->miss_stages = getenv("LARECOMP_GMISS_STAGES") ? (uint32_t)strtoul(getenv("LARECOMP_GMISS_STAGES"), NULL, 0) : ~0u;  // (a test: which stages log misses - 1 vertex, 2 fragment, 32 compute)
    c->txd_order = getenv("LARECOMP_TXD_ORDER") ? (uint32_t)atoi(getenv("LARECOMP_TXD_ORDER")) : 0;
    c->vk_api = g_vk.api ? g_vk.api : VK_API_VERSION_1_3;
    // Under Mali BDA, GLSL reads gheap_.base/.size dynamically via GHeapAddr (binding 17),
    // so .smeta cache keys must not depend on vkMapMemory ASLR base address.
    c->gmem_base = gmem_bda ? 0 : HEAP_BASE;
    c->gmem_size = gmem_bda ? 0 : HEAP_MAX;
}

static void trans_cfg_apply(const MwTransCfg *c) {
    maxwell_gmem_base = c->gmem_base ? c->gmem_base : HEAP_BASE;
    maxwell_gmem_size = c->gmem_size ? c->gmem_size : HEAP_MAX;
    maxwell_no_int64 = (c->flags & MW_TF_NO_INT64) != 0;
    maxwell_subgroup_stages = c->subgroup_stages;
    maxwell_gmem_map_all = (c->flags & MW_TF_GMEM_MAP_ALL) != 0;
    maxwell_gmem_bda = (c->flags & MW_TF_GMEM_BDA) != 0;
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
    maxwell_fp16_alu = (c->flags & (1u << 22)) != 0;
    maxwell_cb_window = (c->flags & MW_TF_CB_WINDOW) != 0;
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

#ifdef __ANDROID__
static uint64_t aot_prog_key_hash(const Prog *p);  // (below)
#endif

#include "fb_fetch_analyze.h"

static void translate_program(void *arg) {
    Prog *p = arg;
    if (atomic_load_explicit(&jobs_abort, memory_order_acquire)) { signal_build_done(&p->state, 2); return; }
    maxwell_gmem_base = HEAP_BASE;
    maxwell_gmem_size = HEAP_MAX;
#ifdef __ANDROID__
    MwTransCfg cfg;
    trans_cfg_get(&cfg);
    trans_cfg_apply(&cfg);
#endif
#ifdef __ANDROID__
    if (p->prog_key_hash) p->prog_key_hash = aot_prog_key_hash(p);  // (the mode it's translated in now: the AOT record's key)
#endif
    p->vi = maxwell_translate_bounded((const uint8_t *)(uintptr_t)p->code[0], p->cmax[0], p->const_bytes[0], STAGE_VERTEX, &p->vkey);
    if (p->vi->msl) {
        p->fkey.vs_out_mask = p->vi->out_mask;
        p->fi = maxwell_translate_bounded((const uint8_t *)(uintptr_t)p->code[1], p->cmax[1], p->const_bytes[1], STAGE_FRAGMENT, &p->fkey);
        p->fs_out_mask = p->fi ? p->fi->out_mask : 0;
    }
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
            if (*end != ',' && *end != '+') break;  // ('+' too: the launch intent's env list is comma-separated)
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
    if (!p->fkey.fb_fetch_mask && p->fi)
        p->fi->fb_fetch_cand_mask = analyze_1to1_gbuf_slots(p->vi->msl, p->fi->msl, p->vkey.flip_y != 0, p->vkey.flip_x != 0);
    {
        const char *gp = strstr(p->fi->msl, "textureGather(t");
        int gslot = gp ? atoi(gp + 15) : -1;
        p->fs_gather = gslot >= 0 && gslot < p->fi->ntex && gslot < 64 ? (uint8_t)(2 + gslot) : 1;
    }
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
#ifdef __ANDROID__
    if (meta_cache_on()) {  // (the keys of what was just translated, by the same switches - cfg - and the shader bytes now)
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
            p->vs_spv_hash = vs_h;
            p->fs_spv_hash = fs_h;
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
static uint64_t prog_cache_generation;
static VkObjectCache prog_cache;
static Prog *last_prog;  // (get_program's: the previous draw's - file scope, cleared when programs are freed)

static Prog *prog_used(Prog *p) {
    p->used_s = g_exec_s, p->used_seq = vk_pending_seq();  // (prog_evict)
    return p;
}

static bool prog_early_z(const NvnProgram *np) {
    static int off = -1;
    if (off < 0) off = getenv("LARECOMP_NO_EARLY_Z") != NULL;
    const uint8_t *ctl = np ? np->stages[1].control : NULL;
    if (!ctl || off) return false;
    uint32_t size;
    memcpy(&size, ctl + 0x20, 4);
    return !(size >= 0x7cc && size < 0x880) && (ctl[0x718] & 1);
}

static bool vk_flip_winding_on(void) {
    static int flipw = -1;  // LARECOMP_VK_FLIP_WINDING: invert the front-face mapping (A/B against Metal)
    if (flipw < 0) flipw = getenv("LARECOMP_VK_FLIP_WINDING") != NULL;
    return flipw != 0;
}

static uint64_t prog_cache_hash(const NvnProgram *np, const ShaderKey *vkey, const ShaderKey *fkey) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (int i = 0; i < 2; i++) { uint64_t a = np->stages[i].code_addr; for (int k = 0; k < 8; k++) { h ^= (a >> (k * 8)) & 0xFF; h *= 0x100000001B3ull; } }
    h = hash_words(h, vkey, sizeof *vkey);  // (8 bytes a step: the table is in memory only)
    for (int i = 0; i < 8; i++) { h ^= fkey->rt_kind[i]; h *= 0x100000001B3ull; }
    if (fkey->fb_fetch_mask) {
        h ^= fkey->fb_fetch_mask | 0xF0000u; h *= 0x100000001B3ull;
        for (int i = 0; i < 16; i++)
            if (fkey->fb_fetch_mask & (1u << i)) { h ^= fkey->fb_fetch_att[i]; h *= 0x100000001B3ull; }
    }
    if (fkey->revz_frag || fkey->revz_read_mask) {
        h ^= (uint64_t)(fkey->revz_frag ? 0xA500000000ull : 0ull) ^ fkey->revz_read_mask;
        h *= 0x100000001B3ull;
    }
#ifdef __ANDROID__
    if (fkey->no_ds_write) { h ^= 0xE1; h *= 0x100000001B3ull; }  // (keys without it hash as before)
#endif
    return h ? h : 1;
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
    uint64_t h = prog_cache_hash(np, vkey, fkey);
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
    if (aot_try_adopt_prog(p)) return p;
#endif
#ifdef __ANDROID__
    if (meta_cache_on()) {  // (a .smeta file for its vertex stage: a build job, not the translator's queue - the fast path, or the translation after it)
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
    uint8_t roaa_color;    // selective ROAA: set only on subpassLoad framebuffer-fetch pipelines (keeps Mali FPK on others)
    uint8_t no_fragment;  // serialized in both live and AOT keys
    uint32_t write_mask[8];
    PipeFx fx;
} PipeKey;

static bool vk_fb_fetch_on(void) {
    static int on = -1;
    if (on < 0) {
        bool mali_g925 = g_vk.props.vendorID == 0x13B5 && strstr(g_vk.props.deviceName, "G925") != NULL;
        on = env_flag("LARECOMP_VK_FB_FETCH", mali_g925) && !g_vk.dyn_render && vk_roaa_on() && g_vk.roaa_color;
        if (on) LOG("[vk] framebuffer fetch (subpassLoad + selective ROAA): on\n");
    }
    return on != 0;
}

static bool vk_selective_roaa_on(void) {
    static int on = -1;
    if (on < 0) on = env_flag("LARECOMP_VK_SELECTIVE_ROAA", true);
    return on != 0;
}

typedef struct {
    PipeKey k;
    uint64_t hash;
    VkPipeline pipe;
    _Atomic int state;   // 0 building, 1 ready, 2 failed
    uint32_t used_s;     // when it was last bound (g_exec_s: no clock read per draw, BOTWRecomp fd7ec98)
    uint64_t seq;        // and that submission (pipe_evict)
    bool evicted;        // its VkPipeline destroyed by pipe_evict: built again at its next use
    uint32_t retry_s;    // (failed for lack of memory) built again at its first use from then on (g_exec_s), 0: never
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
        keep = e ? atoi(e) : (g_vk.props.vendorID != 0x5143 || vk_low_ram()) ? 1500 : 0;
        // (14 GB+ of RAM, a Mali: 10000 for multi-region open world; 11-14 GB: 3000 - at 1500 a Find X8 (16 GB) evicted ~500 every 10 s in TOTK's caves and
        // rebuilt them as it turned, 23 -> 28 fps with 3000 in android/autotest.sh; the 1500 is for the 6-8 GB phones)
        uint64_t phys_bytes = (uint64_t)sysconf(_SC_PHYS_PAGES) * (uint64_t)sysconf(_SC_PAGESIZE);
        if (!e && keep == 1500 && !vk_low_ram() && phys_bytes >= (11ull << 30))
            keep = phys_bytes >= (14ull << 30) ? 10000 : 3000;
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
    if (p->layout) atomic_fetch_sub(&live_programs, 1);
    if (!p->aot_borrowed) {
        if (p->vs) vkDestroyShaderModule(g_vk.dev, p->vs, NULL);
        if (p->fs) vkDestroyShaderModule(g_vk.dev, p->fs, NULL);
        if (p->layout) vkDestroyPipelineLayout(g_vk.dev, p->layout, NULL);
        for (int i = 0; i < 2; i++) {
#ifdef __ANDROID__
            if (p->desc_tpl[i]) vkDestroyDescriptorUpdateTemplate(g_vk.dev, p->desc_tpl[i], NULL);
#endif
            if (p->set_layout[i]) vkDestroyDescriptorSetLayout(g_vk.dev, p->set_layout[i], NULL);
        }
    }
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
        extern bool vk_low_ram(void);
        const char *e = getenv("LARECOMP_PROG_KEEP");
        keep = e ? atoi(e) : pipe_keep() > 0 ? 1000 : 0;
        uint64_t phys_bytes = (uint64_t)sysconf(_SC_PHYS_PAGES) * (uint64_t)sysconf(_SC_PAGESIZE);
        if (!e && keep == 1000 && !vk_low_ram() && phys_bytes >= (11ull << 30))
            keep = phys_bytes >= (14ull << 30) ? 4000 : 2000;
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
        prog_cache_generation++;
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
static bool fs_elide(const PipeKey *k, const ShaderInfo *fi) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("LARECOMP_FS_ELIDE");
        on = e ? atoi(e) != 0 : g_vk.props.vendorID == 0x13B5;
    }
    if (!on || !fi || k->roaa_color || k->samples != VK_SAMPLE_COUNT_1_BIT || k->a2c || fi->writes_depth || fi->uses_discard || fi->uses_gmem_store) return false;
    for (uint32_t i = 0; i < k->ncolor; i++)
        if (k->write_mask[i]) return false;
    for (int i = 0; i < fi->ntex; i++)
        if (fi->tex[i].is_image) return false;
    return true;
}

static VkResult make_graphics_pipeline(const PipeKey *k, VkShaderModule vs_mod, VkShaderModule fs_mod, VkPipelineLayout layout,
                                       VkPipeline *out) {
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs_mod, .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs_mod, .pName = "main"}};
    VkVertexInputAttributeDescription va[32];
    VkVertexInputBindingDescription vb[17];
    VkVertexInputBindingDivisorDescriptionEXT vd[17];
    uint32_t na = 0, nb = 0, nd = 0;
    if (!g_vk.dyn_vtx_input) {
        for (int i = 0; i < 32; i++)
            if (k->attr_mask & (1u << i)) va[na++] = (VkVertexInputAttributeDescription){(uint32_t)i, k->attr_bind[i], k->attr_fmt[i], k->attr_off[i]};
        for (uint32_t s = 0; s < 17; s++) {
            if (!(k->used_streams & (1u << s))) continue;
            bool inst = k->divisor[s] != 0;
            vb[nb++] = (VkVertexInputBindingDescription){s, k->stride[s], inst ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX};
            if (inst && k->divisor[s] > 1 && g_vk.divisor) vd[nd++] = (VkVertexInputBindingDivisorDescriptionEXT){s, k->divisor[s]};
        }
    }
    VkPipelineVertexInputDivisorStateCreateInfoEXT dvi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_EXT,
        .vertexBindingDivisorCount = nd, .pVertexBindingDivisors = vd};
    VkPipelineVertexInputStateCreateInfo vi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, .pNext = nd ? &dvi : NULL,
        .vertexBindingDescriptionCount = nb, .pVertexBindingDescriptions = vb,
        .vertexAttributeDescriptionCount = na, .pVertexAttributeDescriptions = va};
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
    VkRenderPass crp = vk_rp_compat(k->ncolor, k->color, k->depth, k->stencil, ms.rasterizationSamples);
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                              .attachmentCount = k->ncolor, .pAttachments = cba};
    if (crp && vk_roaa_for(k->ncolor)) {
        if (g_vk.roaa_color && k->ncolor && (!vk_selective_roaa_on() || k->roaa_color))
            cb.flags |= VK_PIPELINE_COLOR_BLEND_STATE_CREATE_RASTERIZATION_ORDER_ATTACHMENT_ACCESS_BIT_EXT;
    }
    VkDynamicState dyn_list[24];
    uint32_t ndyn = (uint32_t)NDYN;
    memcpy(dyn_list, DYN, ndyn * sizeof dyn_list[0]);
    if (g_vk.fsr_pipe) dyn_list[ndyn++] = VK_DYNAMIC_STATE_FRAGMENT_SHADING_RATE_KHR;
    if (g_vk.dyn_vtx_input) dyn_list[ndyn++] = VK_DYNAMIC_STATE_VERTEX_INPUT_EXT;
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                           .dynamicStateCount = ndyn, .pDynamicStates = dyn_list};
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
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = k->no_fragment ? 1u : 2u,
                                       .pStages = stages, .pVertexInputState = g_vk.dyn_vtx_input ? NULL : &vi, .pInputAssemblyState = &ia, .pViewportState = &vs,
                                       .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds,
                                       .pColorBlendState = &cb, .pDynamicState = &dy, .layout = layout};
    if (crp) pi.pNext = ri.pNext, pi.renderPass = crp;  // (no dynamic rendering: against a compatible render pass, rpcompat.c)
#ifdef __ANDROID__
    if (g_vk.exec_stats) pi.flags |= VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR;
#endif
    uint64_t fp = vk_fp_host("vkCreateGraphicsPipelines");
    VkResult res = vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, out);
    vk_fp_put(fp);
    if (res == VK_SUCCESS && k->no_fragment) atomic_fetch_add(&stat_fs_elided, 1);
    return res;
}

#ifdef __ANDROID__
// ---- Persistent AOT program + pipeline pre-warming (cache/pipeline_manifest.bin + cache/prog_manifest.bin):
// Records compiled graphics pipelines by (vs_spv_hash, fs_spv_hash, PipeKey POD hash) AND translated program
// metadata by Maxwell bytecode hash. At startup, background workers pre-build VkShaderModule + VkPipelineLayout +
// VkPipeline from cache/spirv/ + cache/vk_pipelines.bin and RETAIN the shader modules & layouts in aot_prog_tab,
// so get_program() + get_pipeline() adopt cached programs & pipelines synchronously in ~3 us with ZERO translate,
// ZERO compile wait, and ZERO skipped draws.
// LARECOMP_AOT_PIPELINES=0: off; LARECOMP_AOT_MAX=<n>: cap pre-warmed pipelines (default 16384 on >=11 GB RAM).
#define AOT_MAGIC      0x544F4150u
#define AOT_PROG_MAGIC 0x52504F41u
#define AOT_VER        5u  // 5: v29.3 1:1 fb_fetch prover + content-hashed translator key (survives non-translator rebuilds)
#define AOT_CAP        16384
#define AOT_TAB        32768  // power of 2
#define AOT_PROG_CAP   8192
#define AOT_PROG_TAB   16384  // power of 2
#if __has_include("aot_trans_hash.h")
#include "aot_trans_hash.h"
#else
#define AOT_TRANS_SRC_HASH 0x0ull
#endif
typedef struct { uint32_t magic, ver, key_size, env_flags, count; uint64_t trans_hash; } AotHdr;
typedef struct { uint64_t vs_hash, fs_hash, pod_hash; PipeKey k; } AotRec;
typedef struct { uint64_t vs_hash, fs_hash, pod_hash; VkPipeline pipe; bool used; } AotEnt;
typedef struct {
    uint64_t key_hash, vs_hash, fs_hash;
    ShaderInfo vi, fi;
    bool vs_uses_vid;
    uint8_t fs_gather;
} AotProgRec;
typedef struct {
    uint64_t vh, fh;
    VkShaderModule vs, fs;
    VkPipelineLayout layout;
    VkDescriptorSetLayout set_layout[2];
    VkBindingInfo binds[MAX_BIND];
    DescriptorPlan descriptor_plans[2];
    VkDescriptorUpdateTemplate desc_tpl[2];
    int nbinds;
    bool used, bad;
} AotProg;
static pthread_mutex_t aot_lock = PTHREAD_MUTEX_INITIALIZER;
static AotEnt aot_tab[AOT_TAB];
static AotRec *aot_recs;
static uint32_t *aot_rec_idx;      // AOT_TAB open-addressed index+1 into aot_recs by (vh, fh, ph)
static uint32_t aot_nrecs, aot_saved_nrecs;
static AotProg *aot_prog_tab;      // AOT_PROG_TAB open-addressed by (vh, fh), retained for get_program()
static AotProgRec *aot_precs;      // recorded/loaded Prog metadata (AOT_PROG_CAP)
static uint32_t aot_nprecs, aot_saved_nprecs;
static uint32_t *aot_prec_idx;     // AOT_PROG_TAB open-addressed index+1 into aot_precs by key_hash
static _Atomic int aot_warmed, aot_pending, aot_progs_ready;

// ---- Compute pipeline AOT pre-warming (cache/compute_manifest.bin) + progress tracking ----
#define AOT_CS_MAGIC 0x53434F41u  // "AOCS"
#define AOT_CS_CAP   512
#define AOT_CS_TAB   1024  // power of 2
typedef struct {
    uint64_t key_hash, spv_hash;
    uint32_t local[3];
    ShaderInfo si;
} AotCsRec;
typedef struct {
    uint64_t key_hash;
    ShaderInfo si;
    VkPipeline pipe;
    VkPipelineLayout layout;
    VkDescriptorSetLayout set_layout;
    VkBindingInfo binds[MAX_BIND];
    DescriptorPlan descriptor_plan;
    VkDescriptorUpdateTemplate desc_tpl;
    int nbinds;
    bool used, taken;
} AotCsEnt;
static AotCsEnt aot_cs_tab[AOT_CS_TAB];
static AotCsRec *aot_csrecs;
static uint32_t *aot_csrec_idx;
static uint32_t aot_ncsrecs, aot_saved_ncsrecs;
static _Atomic int aot_cs_warmed, aot_total_jobs, aot_done_jobs, aot_loader_done, aot_loader_started;

static bool aot_cs_on(void) {
    static int on = -1;
    if (on < 0) on = env_flag("LARECOMP_AOT_COMPUTE", true);
    return on;
}

static uint32_t aot_env_flags(void) {
    bool fp16 = vk_fp16_alu_on();
    const char *nc_e = getenv("LARECOMP_VK_FRAG_NC");
    bool frag_nc = nc_e ? atoi(nc_e) != 0 : false;
    const char *opt_e = getenv("LARECOMP_VK_OPT");
    const char *opt_fc = getenv("LARECOMP_VK_OPT_FRAG_CS");
    bool mali_g925 = g_vk.props.vendorID == 0x13B5 && strstr(g_vk.props.deviceName, "G925") != NULL;
    bool spv_opt_v = opt_e ? atoi(opt_e) != 0 : false;
    bool spv_opt_fc = opt_e ? atoi(opt_e) != 0 : (opt_fc ? atoi(opt_fc) != 0 : mali_g925);
    bool no_i64 = !g_vk.shader_int64 || g_settings.shader_int32 || getenv("LARECOMP_VK_INT32") != NULL;
    bool bit_half = getenv("LARECOMP_BITWISE_HALF") != NULL;
    bool safe_math = getenv("LARECOMP_SAFE_MATH") != NULL;
    bool dyn_off = getenv("LARECOMP_NO_DYN_UBO") != NULL;
    int roaa = vk_roaa_mode();
    uint32_t api_bucket = g_vk.api >= VK_API_VERSION_1_3 ? 0u : (g_vk.api >= VK_API_VERSION_1_2 ? 1u : 2u);
    uint32_t flags = (g_vk.dyn_render ? 1u : 0u) | (g_vk.eds ? 2u : 0u) | (g_vk.eds2 ? 4u : 0u) |
           (g_vk.fsr_pipe ? 8u : 0u) | ((roaa & 1) ? 16u : 0u) | (fp16 ? 32u : 0u) |
           (no_i64 ? 64u : 0u) | (bit_half ? 128u : 0u) | (safe_math ? 256u : 0u) |
           (dyn_off ? 512u : 0u) | (structure_on() ? 1024u : 0u) | ((roaa & 2) ? 2048u : 0u) |
           (frag_nc ? 4096u : 0u) | (vk_fb_fetch_on() ? 8192u : 0u) | (vk_selective_roaa_on() ? 16384u : 0u) |
           (spv_opt_v ? (1u << 15) : 0u) | (spv_opt_fc ? (1u << 16) : 0u) |
           (qcom_no_switch() ? (1u << 17) : 0u) | (g_vk.divisor ? (1u << 18) : 0u) |
           (api_bucket << 19);
    if (getenv("LARECOMP_BRX_ALL_LABELS")) flags ^= 1u << 21;
    if (getenv("LARECOMP_DYN_STACKS")) flags ^= 1u << 22;
    if (getenv("LARECOMP_NO_STRUCT_SKIPS")) flags ^= 1u << 23;
    if (getenv("LARECOMP_NO_GFIND_CACHE")) flags ^= 1u << 24;
    if (getenv("LARECOMP_QCOM_LOCAL")) flags ^= 1u << 25;
    if (getenv("LARECOMP_NO_VS_SNAP") || getenv("LARECOMP_FS_SNAP") ||
        getenv("LARECOMP_NO_GATHER_SNAP") || getenv("LARECOMP_NO_GATHER_DREF_ROUND") ||
        getenv("LARECOMP_TXD_ORDER") || getenv("LARECOMP_NO_TXD") ||
        getenv("LARECOMP_NO_BANK2") || getenv("LARECOMP_NO_DISCARD"))
        flags ^= 1u << 26;
    if (g_vk.dyn_vtx_input) flags ^= 1u << 27;
    return flags;
}

static uint64_t pipe_pod_hash(const PipeKey *k) {
    const uint8_t *p = (const uint8_t *)k + sizeof k->prog;
    uint64_t h = hash_words(0xcbf29ce484222325ull, p, sizeof(*k) - sizeof k->prog);
    return h ? h : 1;
}

static uint32_t aot_slot(uint64_t vh, uint64_t fh, uint64_t ph) {
    uint64_t h = (vh * 0x9E3779B97F4A7C15ull) ^ (fh * 0xC2B2AE3D27D4EB4Full) ^ (ph * 0x165667B19E3779F9ull);
    return (uint32_t)(h ^ (h >> 32)) & (AOT_TAB - 1);
}

static uint32_t aot_prog_slot(uint64_t vh, uint64_t fh) {
    uint64_t h = (vh * 0x9E3779B97F4A7C15ull) ^ (fh * 0xC2B2AE3D27D4EB4Full);
    return (uint32_t)(h ^ (h >> 32)) & (AOT_PROG_TAB - 1);
}

static bool aot_on(void) {  // (LARECOMP_AOT_PIPELINES=0: off; vk_aot_start also needs the RAM for pre-warming)
    static int on = -1;
    if (on < 0) on = env_flag("LARECOMP_AOT_PIPELINES", true);
    return on;
}

static uint64_t aot_prog_key_hash(const Prog *p) {
    size_t l0 = p->cmax[0] < 0x10000 ? p->cmax[0] : 0x10000;
    size_t l1 = p->cmax[1] < 0x10000 ? p->cmax[1] : 0x10000;
    if (!l0 || !l1 || !rt_in_guest(p->code[0], l0) || !rt_in_guest(p->code[1], l1)) return 0;
    uint64_t h = 0xcbf29ce484222325ull;
    uint64_t meta[4] = {p->cmax[0], p->const_bytes[0], p->cmax[1], p->const_bytes[1]};
    h = hash_words(h, meta, sizeof meta);
    h = hash_words(h, &p->vkey, sizeof p->vkey);
    uint32_t mode = translator_mode_word();  // (copy mode / placed heap / cbwin / int64: other GLSL)
    h = hash_words(h, &mode, sizeof mode);
    if (!gmem_bda) {  // (non-BDA shaders bake HEAP_BASE/HEAP_MAX into GLSL literals)
        uint64_t hrange[2] = {HEAP_BASE, HEAP_MAX};
        h = hash_words(h, hrange, sizeof hrange);
    }
    ShaderKey fk = p->fkey;
    fk.vs_out_mask = 0;
    h = hash_words(h, &fk, sizeof fk);
    h = hash_words(h, (const void *)(uintptr_t)p->code[0], l0);
    h = hash_words(h, (const void *)(uintptr_t)p->code[1], l1);
    // (the constants after the code - branch tables - are translated in too: same code, other constants = other GLSL)
    for (int i = 0; i < 2; i++) {
        size_t cb = p->const_bytes[i] < 0x10000 ? p->const_bytes[i] : 0x10000;
        if (cb && rt_in_guest(p->code[i] + p->cmax[i], cb)) h = hash_words(h, (const void *)(uintptr_t)(p->code[i] + p->cmax[i]), cb);
    }
    return h ? h : 1;
}

static void aot_prec_index_insert(uint64_t kh, uint32_t idx) {  // aot_lock held
    if (!aot_prec_idx || !kh) return;
    uint32_t s = (uint32_t)(kh ^ (kh >> 32)) & (AOT_PROG_TAB - 1);
    for (uint32_t i = 0; i < 64; i++, s = (s + 1) & (AOT_PROG_TAB - 1)) {
        if (!aot_prec_idx[s]) { aot_prec_idx[s] = idx + 1; return; }
        if (aot_precs[aot_prec_idx[s] - 1].key_hash == kh) return;
    }
}

static void aot_prog_record(const Prog *p) {
    if (!p || !p->prog_key_hash || !p->vs_spv_hash || !p->fs_spv_hash || !p->vi || !p->fi) return;
    if (p->vkey.revz_vs || p->fkey.revz_frag || p->fkey.revz_read_mask) return;
    if (!aot_on()) return;
    pthread_mutex_lock(&aot_lock);
    if (!aot_precs) aot_precs = calloc(AOT_PROG_CAP, sizeof *aot_precs);
    if (!aot_prec_idx) aot_prec_idx = calloc(AOT_PROG_TAB, sizeof *aot_prec_idx);
    if (aot_precs && aot_prec_idx && aot_nprecs < AOT_PROG_CAP) {
        uint64_t kh = p->prog_key_hash;
        bool dup = false;
        uint32_t s = (uint32_t)(kh ^ (kh >> 32)) & (AOT_PROG_TAB - 1);
        for (uint32_t i = 0; i < 64; i++, s = (s + 1) & (AOT_PROG_TAB - 1)) {
            if (!aot_prec_idx[s]) break;
            if (aot_precs[aot_prec_idx[s] - 1].key_hash == kh) { dup = true; break; }
        }
        if (!dup) {
            uint32_t idx = aot_nprecs++;
            AotProgRec *r = &aot_precs[idx];
            r->key_hash = kh;
            r->vs_hash = p->vs_spv_hash;
            r->fs_hash = p->fs_spv_hash;
            r->vi = *p->vi; r->vi.msl = NULL;
            r->fi = *p->fi; r->fi.msl = NULL;
            r->vs_uses_vid = p->vs_uses_vid;
            r->fs_gather = p->fs_gather;
            aot_prec_index_insert(kh, idx);
        }
    }
    pthread_mutex_unlock(&aot_lock);
}

static bool aot_try_adopt_prog(Prog *p) {
    if (!aot_on()) return false;
    if (p->vkey.revz_vs || p->fkey.revz_frag || p->fkey.revz_read_mask) return false;
    // Skip adoption if diagnostic/override flags need raw GLSL text
    if (getenv("LARECOMP_DUMP_FS") || getenv("LARECOMP_SHADER_SUBST") || getenv("LARECOMP_SAVE_MSL")) return false;
    uint64_t kh = aot_prog_key_hash(p);
    p->prog_key_hash = kh;
    if (!kh || !atomic_load_explicit(&aot_progs_ready, memory_order_acquire)) return false;
    pthread_mutex_lock(&aot_lock);
    const AotProgRec *rec = NULL;
    if (aot_precs && aot_prec_idx) {
        uint32_t s = (uint32_t)(kh ^ (kh >> 32)) & (AOT_PROG_TAB - 1);
        for (uint32_t i = 0; i < 64; i++, s = (s + 1) & (AOT_PROG_TAB - 1)) {
            if (!aot_prec_idx[s]) break;
            if (aot_precs[aot_prec_idx[s] - 1].key_hash == kh) { rec = &aot_precs[aot_prec_idx[s] - 1]; break; }
        }
    }
    const AotProg *ap = NULL;
    if (rec && aot_prog_tab) {
        uint32_t s = aot_prog_slot(rec->vs_hash, rec->fs_hash);
        for (uint32_t i = 0; i < 64; i++, s = (s + 1) & (AOT_PROG_TAB - 1)) {
            if (!aot_prog_tab[s].used) break;
            if (aot_prog_tab[s].vh == rec->vs_hash && aot_prog_tab[s].fh == rec->fs_hash && !aot_prog_tab[s].bad) {
                ap = &aot_prog_tab[s];
                break;
            }
        }
    }
    if (!rec || !ap) { pthread_mutex_unlock(&aot_lock); return false; }
    ShaderInfo *vi = malloc(sizeof *vi);
    ShaderInfo *fi = malloc(sizeof *fi);
    if (!vi || !fi) { free(vi); free(fi); pthread_mutex_unlock(&aot_lock); return false; }
    *vi = rec->vi; vi->msl = NULL;
    *fi = rec->fi; fi->msl = NULL;
    p->vi = vi; p->fi = fi;
    p->fkey.vs_out_mask = vi->out_mask;
    p->fs_out_mask = fi->out_mask;
    p->vs_uses_vid = rec->vs_uses_vid;
    p->fs_gather = rec->fs_gather;
    p->vs_spv_hash = rec->vs_hash;
    p->fs_spv_hash = rec->fs_hash;
    p->aot_borrowed = true;
    p->vs = ap->vs; p->fs = ap->fs;
    p->layout = ap->layout;
    p->set_layout[0] = ap->set_layout[0]; p->set_layout[1] = ap->set_layout[1];
    p->nbinds = ap->nbinds;
    memcpy(p->binds, ap->binds, (size_t)ap->nbinds * sizeof(VkBindingInfo));
    memcpy(p->descriptor_plans, ap->descriptor_plans, sizeof p->descriptor_plans);
    p->desc_tpl[0] = ap->desc_tpl[0];
    p->desc_tpl[1] = ap->desc_tpl[1];
    pthread_mutex_unlock(&aot_lock);
    atomic_fetch_add(&live_programs, 1);
    atomic_store(&p->state, 1);
    stat_aot_progs++;
    return true;
}

// Used under aot_lock by both runtime compilation and manifest loading.
static bool aot_add_record(const AotRec *rec) {
    if (!aot_recs) aot_recs = calloc(AOT_CAP, sizeof *aot_recs);
    if (!aot_rec_idx) aot_rec_idx = calloc(AOT_TAB, sizeof *aot_rec_idx);
    if (!aot_recs || !aot_rec_idx || aot_nrecs >= AOT_CAP) return false;
    uint32_t s = aot_slot(rec->vs_hash, rec->fs_hash, rec->pod_hash);
    while (aot_rec_idx[s]) {
        const AotRec *e = &aot_recs[aot_rec_idx[s] - 1];
        if (e->vs_hash == rec->vs_hash && e->fs_hash == rec->fs_hash && e->pod_hash == rec->pod_hash) return false;
        s = (s + 1) & (AOT_TAB - 1);  // AOT_TAB is larger than AOT_CAP.
    }
    aot_recs[aot_nrecs] = *rec;
    aot_rec_idx[s] = ++aot_nrecs;
    return true;
}

static void aot_record(uint64_t vh, uint64_t fh, const PipeKey *k) {
    if (!vh || !fh || !aot_on()) return;
    AotRec rec = {.vs_hash = vh, .fs_hash = fh, .pod_hash = pipe_pod_hash(k), .k = *k};
    rec.k.prog = NULL;
    pthread_mutex_lock(&aot_lock);
    aot_add_record(&rec);
    pthread_mutex_unlock(&aot_lock);
}

static VkPipeline aot_take_pipeline(uint64_t vh, uint64_t fh, uint64_t ph) {
    if (!vh || !fh || !atomic_load_explicit(&aot_warmed, memory_order_relaxed)) return VK_NULL_HANDLE;
    VkPipeline out = VK_NULL_HANDLE;
    pthread_mutex_lock(&aot_lock);
    uint32_t s = aot_slot(vh, fh, ph);
    for (uint32_t i = 0; i < 32; i++, s = (s + 1) & (AOT_TAB - 1)) {
        if (!aot_tab[s].used) break;
        if (aot_tab[s].vs_hash == vh && aot_tab[s].fs_hash == fh && aot_tab[s].pod_hash == ph && aot_tab[s].pipe) {
            out = aot_tab[s].pipe;
            aot_tab[s].pipe = VK_NULL_HANDLE;
            break;
        }
    }
    pthread_mutex_unlock(&aot_lock);
    return out;
}

void vk_aot_save(void) {
    uint32_t envf = aot_env_flags();
    AotRec *copy = NULL;
    uint32_t n = 0;
    AotProgRec *pcopy = NULL;
    uint32_t pn = 0;
    pthread_mutex_lock(&aot_lock);
    if (aot_recs && aot_nrecs > 0 && aot_nrecs != aot_saved_nrecs) {
        n = aot_nrecs;
        copy = malloc((size_t)n * sizeof *copy);
        if (copy) { memcpy(copy, aot_recs, (size_t)n * sizeof *copy); aot_saved_nrecs = n; }
    }
    if (aot_precs && aot_nprecs > 0 && aot_nprecs != aot_saved_nprecs) {
        pn = aot_nprecs;
        pcopy = malloc((size_t)pn * sizeof *pcopy);
        if (pcopy) { memcpy(pcopy, aot_precs, (size_t)pn * sizeof *pcopy); aot_saved_nprecs = pn; }
    }
    pthread_mutex_unlock(&aot_lock);
    if (copy || pcopy || (aot_csrecs && aot_ncsrecs > 0 && aot_ncsrecs != aot_saved_ncsrecs)) mkdir("cache", 0755);
    AotCsRec *ccopy = NULL;
    uint32_t cn = 0;
    pthread_mutex_lock(&aot_lock);
    if (aot_csrecs && aot_ncsrecs > 0 && aot_ncsrecs != aot_saved_ncsrecs) {
        cn = aot_ncsrecs;
        ccopy = malloc((size_t)cn * sizeof *ccopy);
        if (ccopy) { memcpy(ccopy, aot_csrecs, (size_t)cn * sizeof *ccopy); aot_saved_ncsrecs = cn; }
    }
    pthread_mutex_unlock(&aot_lock);
    if (copy) {
        FILE *f = fopen("cache/pipeline_manifest.bin.tmp", "wb");
        if (f) {
            AotHdr hdr = {AOT_MAGIC, AOT_VER, (uint32_t)sizeof(PipeKey), envf, n, AOT_TRANS_SRC_HASH};
            bool ok = fwrite(&hdr, sizeof hdr, 1, f) == 1 && fwrite(copy, sizeof *copy, n, f) == n;
            fclose(f);
            if (ok) { remove("cache/pipeline_manifest.bin"); rename("cache/pipeline_manifest.bin.tmp", "cache/pipeline_manifest.bin"); }
            else remove("cache/pipeline_manifest.bin.tmp");
        }
        free(copy);
    }
    if (pcopy) {
        FILE *f = fopen("cache/prog_manifest.bin.tmp", "wb");
        if (f) {
            AotHdr hdr = {AOT_PROG_MAGIC, AOT_VER, (uint32_t)sizeof(AotProgRec), envf, pn, AOT_TRANS_SRC_HASH};
            bool ok = fwrite(&hdr, sizeof hdr, 1, f) == 1 && fwrite(pcopy, sizeof *pcopy, pn, f) == pn;
            fclose(f);
            if (ok) { remove("cache/prog_manifest.bin"); rename("cache/prog_manifest.bin.tmp", "cache/prog_manifest.bin"); }
            else remove("cache/prog_manifest.bin.tmp");
        }
        free(pcopy);
    }
    if (ccopy) {
        FILE *f = fopen("cache/compute_manifest.bin.tmp", "wb");
        if (f) {
            AotHdr hdr = {AOT_CS_MAGIC, AOT_VER, (uint32_t)sizeof(AotCsRec), envf, cn, AOT_TRANS_SRC_HASH};
            bool ok = fwrite(&hdr, sizeof hdr, 1, f) == 1 && fwrite(ccopy, sizeof *ccopy, cn, f) == cn;
            fclose(f);
            if (ok) { remove("cache/compute_manifest.bin"); rename("cache/compute_manifest.bin.tmp", "cache/compute_manifest.bin"); }
            else remove("cache/compute_manifest.bin.tmp");
        }
        free(ccopy);
    }
}

static uint32_t aot_cs_slot(uint64_t kh) {
    return (uint32_t)(kh ^ (kh >> 32)) & (AOT_CS_TAB - 1);
}

static uint32_t translator_mode_word(void);  // (above)

static uint64_t aot_cs_key_hash(const uint8_t *code, size_t max_size, const uint32_t local[3], bool check_guest) {
    size_t len = max_size < 0x10000 ? max_size : 0x10000;
    if (!len || !code) return 0;
    if (check_guest && !rt_in_guest((uint64_t)(uintptr_t)code, len)) return 0;
    uint64_t h = 0xcbf29ce484222325ull;
    uint64_t sz64 = (uint64_t)max_size;
    h = hash_words(h, &sz64, sizeof sz64);
    h = hash_words(h, local, 3 * sizeof(uint32_t));
    uint32_t mode = translator_mode_word();
    h = hash_words(h, &mode, sizeof mode);
    if (!gmem_bda) {
        uint64_t hrange[2] = {HEAP_BASE, HEAP_MAX};
        h = hash_words(h, hrange, sizeof hrange);
    }
    extern bool vk_driver_is_qualcomm(void);
    uint8_t qg = vk_driver_is_qualcomm() ? 1 : 0;
    h = hash_words(h, &qg, 1);
    h = hash_words(h, code, len);
    return h ? h : 1;
}

static void aot_csrec_index_insert(uint64_t kh, uint32_t idx) {  // aot_lock held
    if (!aot_csrec_idx || !kh) return;
    uint32_t s = aot_cs_slot(kh);
    for (uint32_t i = 0; i < 64; i++, s = (s + 1) & (AOT_CS_TAB - 1)) {
        if (!aot_csrec_idx[s]) { aot_csrec_idx[s] = idx + 1; return; }
        if (aot_csrecs[aot_csrec_idx[s] - 1].key_hash == kh) return;
    }
}

static void aot_cs_record(uint64_t kh, uint64_t spv_hash, const uint32_t local[3], const ShaderInfo *si) {
    if (!kh || !spv_hash || !si || !aot_on() || !aot_cs_on()) return;
    pthread_mutex_lock(&aot_lock);
    if (!aot_csrecs) aot_csrecs = calloc(AOT_CS_CAP, sizeof *aot_csrecs);
    if (!aot_csrec_idx) aot_csrec_idx = calloc(AOT_CS_TAB, sizeof *aot_csrec_idx);
    if (aot_csrecs && aot_csrec_idx && aot_ncsrecs < AOT_CS_CAP) {
        bool dup = false;
        uint32_t s = aot_cs_slot(kh);
        for (uint32_t i = 0; i < 64; i++, s = (s + 1) & (AOT_CS_TAB - 1)) {
            if (!aot_csrec_idx[s]) break;
            if (aot_csrecs[aot_csrec_idx[s] - 1].key_hash == kh) { dup = true; break; }
        }
        if (!dup) {
            uint32_t idx = aot_ncsrecs++;
            AotCsRec *r = &aot_csrecs[idx];
            r->key_hash = kh;
            r->spv_hash = spv_hash;
            memcpy(r->local, local, sizeof r->local);
            r->si = *si;
            r->si.msl = NULL;
            aot_csrec_index_insert(kh, idx);
        }
    }
    pthread_mutex_unlock(&aot_lock);
}

static bool aot_cs_take(uint64_t kh, ShaderInfo **si_out, VkPipeline *pipe_out, VkPipelineLayout *layout_out,
                        VkDescriptorSetLayout *sl_out, VkBindingInfo *binds_out, int *nbinds_out,
                        DescriptorPlan *dp_out, VkDescriptorUpdateTemplate *tpl_out) {
    if (!kh || !aot_on() || !aot_cs_on() || !atomic_load_explicit(&aot_cs_warmed, memory_order_acquire)) return false;
    bool hit = false;
    pthread_mutex_lock(&aot_lock);
    uint32_t s = aot_cs_slot(kh);
    for (uint32_t i = 0; i < 64; i++, s = (s + 1) & (AOT_CS_TAB - 1)) {
        if (!aot_cs_tab[s].used) break;
        if (aot_cs_tab[s].key_hash == kh && !aot_cs_tab[s].taken && aot_cs_tab[s].pipe) {
            ShaderInfo *si = malloc(sizeof *si);
            if (!si) break;
            *si = aot_cs_tab[s].si;
            si->msl = NULL;
            *si_out = si;
            *pipe_out = aot_cs_tab[s].pipe;
            aot_cs_tab[s].pipe = VK_NULL_HANDLE;
            aot_cs_tab[s].taken = true;
            *layout_out = aot_cs_tab[s].layout;
            *sl_out = aot_cs_tab[s].set_layout;
            *nbinds_out = aot_cs_tab[s].nbinds;
            memcpy(binds_out, aot_cs_tab[s].binds, (size_t)aot_cs_tab[s].nbinds * sizeof(VkBindingInfo));
            *dp_out = aot_cs_tab[s].descriptor_plan;
            *tpl_out = aot_cs_tab[s].desc_tpl;
            hit = true;
            break;
        }
    }
    pthread_mutex_unlock(&aot_lock);
    return hit;
}

typedef struct {
    AotCsRec rec;
    VkShaderModule mod;
    VkPipelineLayout layout;
    VkDescriptorSetLayout set_layout;
    VkBindingInfo binds[MAX_BIND];
    DescriptorPlan descriptor_plan;
    VkDescriptorUpdateTemplate desc_tpl;
    int nbinds;
} AotCsJob;

static void aot_build_cs_job(void *arg) {
    AotCsJob *cj = arg;
    VkSpecializationMapEntry me[3] = {{0, 0, 4}, {1, 4, 4}, {2, 8, 4}};
    VkSpecializationInfo spec = {3, me, 12, cj->rec.local};
    VkComputePipelineCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                  .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = cj->mod, .pName = "main",
                  .pSpecializationInfo = &spec},
        .layout = cj->layout};
    VkPipeline pipe = VK_NULL_HANDLE;
    uint64_t fp = vk_fp_host("vkCreateComputePipelines");
    VkResult r = vkCreateComputePipelines(g_vk.dev, g_vk.pcache, 1, &ci, NULL, &pipe);
    vk_fp_put(fp);
    vkDestroyShaderModule(g_vk.dev, cj->mod, NULL);
    bool stored = false;
    if (r == VK_SUCCESS && pipe) {
        pthread_mutex_lock(&aot_lock);
        uint32_t s = aot_cs_slot(cj->rec.key_hash);
        for (uint32_t i = 0; i < 64; i++, s = (s + 1) & (AOT_CS_TAB - 1)) {
            if (!aot_cs_tab[s].used) {
                aot_cs_tab[s] = (AotCsEnt){
                    .key_hash = cj->rec.key_hash, .si = cj->rec.si, .pipe = pipe,
                    .layout = cj->layout, .set_layout = cj->set_layout,
                    .descriptor_plan = cj->descriptor_plan, .desc_tpl = cj->desc_tpl,
                    .nbinds = cj->nbinds, .used = true, .taken = false};
                aot_cs_tab[s].si.msl = NULL;
                memcpy(aot_cs_tab[s].binds, cj->binds, (size_t)cj->nbinds * sizeof(VkBindingInfo));
                stored = true;
                break;
            }
            if (aot_cs_tab[s].key_hash == cj->rec.key_hash) break;
        }
        pthread_mutex_unlock(&aot_lock);
    }
    if (stored) {
        atomic_fetch_add(&aot_cs_warmed, 1);
    } else {
        if (pipe) vkDestroyPipeline(g_vk.dev, pipe, NULL);
        if (cj->layout) vkDestroyPipelineLayout(g_vk.dev, cj->layout, NULL);
        if (cj->desc_tpl) vkDestroyDescriptorUpdateTemplate(g_vk.dev, cj->desc_tpl, NULL);
        if (cj->set_layout) vkDestroyDescriptorSetLayout(g_vk.dev, cj->set_layout, NULL);
    }
    free(cj);
    atomic_fetch_add(&aot_done_jobs, 1);
    atomic_fetch_sub(&aot_pending, 1);
}

typedef struct {
    AotRec rec;
    VkShaderModule vs, fs;
    VkPipelineLayout layout;
} AotJob;

static void aot_build_job(void *arg) {
    AotJob *j = arg;
    VkPipeline p = VK_NULL_HANDLE;
    if (make_graphics_pipeline(&j->rec.k, j->vs, j->fs, j->layout, &p) == VK_SUCCESS && p) {
        pthread_mutex_lock(&aot_lock);
        uint32_t s = aot_slot(j->rec.vs_hash, j->rec.fs_hash, j->rec.pod_hash);
        bool stored = false;
        for (uint32_t i = 0; i < 32; i++, s = (s + 1) & (AOT_TAB - 1)) {
            if (!aot_tab[s].used) {
                aot_tab[s] = (AotEnt){j->rec.vs_hash, j->rec.fs_hash, j->rec.pod_hash, p, true};
                stored = true;
                break;
            }
            if (aot_tab[s].vs_hash == j->rec.vs_hash && aot_tab[s].fs_hash == j->rec.fs_hash && aot_tab[s].pod_hash == j->rec.pod_hash) {
                stored = false;
                break;
            }
        }
        pthread_mutex_unlock(&aot_lock);
        if (stored) atomic_fetch_add(&aot_warmed, 1);
        else vkDestroyPipeline(g_vk.dev, p, NULL);
    }
    free(j);
    atomic_fetch_add(&aot_done_jobs, 1);
    atomic_fetch_sub(&aot_pending, 1);
}

static void *aot_loader_thread(void *arg) {
    (void)arg;
    vk_fp_thread("vk-aot");
    plat_thread_unpin();
    uint64_t t0 = SDL_GetTicksNS();
    uint32_t envf = aot_env_flags();
    // 1. Load cached Prog metadata (cache/prog_manifest.bin)
    uint32_t loaded_precs = 0;
    {
        FILE *pf = fopen("cache/prog_manifest.bin", "rb");
        if (pf) {
            AotHdr ph;
            if (fread(&ph, sizeof ph, 1, pf) == 1 && ph.magic == AOT_PROG_MAGIC && ph.ver == AOT_VER &&
                ph.key_size == sizeof(AotProgRec) && ph.env_flags == envf && ph.trans_hash == AOT_TRANS_SRC_HASH &&
                ph.count && ph.count <= AOT_PROG_CAP) {
                AotProgRec *tmp = malloc((size_t)ph.count * sizeof *tmp);
                if (tmp && fread(tmp, sizeof *tmp, ph.count, pf) == ph.count) {
                    pthread_mutex_lock(&aot_lock);
                    if (!aot_precs) aot_precs = calloc(AOT_PROG_CAP, sizeof *aot_precs);
                    if (!aot_prec_idx) aot_prec_idx = calloc(AOT_PROG_TAB, sizeof *aot_prec_idx);
                    if (aot_precs && aot_prec_idx) {
                        for (uint32_t i = 0; i < ph.count && aot_nprecs < AOT_PROG_CAP; i++) {
                            uint64_t kh = tmp[i].key_hash;
                            if (!kh) continue;
                            bool dup = false;
                            uint32_t s = (uint32_t)(kh ^ (kh >> 32)) & (AOT_PROG_TAB - 1);
                            for (uint32_t k = 0; k < 64; k++, s = (s + 1) & (AOT_PROG_TAB - 1)) {
                                if (!aot_prec_idx[s]) break;
                                if (aot_precs[aot_prec_idx[s] - 1].key_hash == kh) { dup = true; break; }
                            }
                            if (!dup) {
                                uint32_t idx = aot_nprecs++;
                                aot_precs[idx] = tmp[i];
                                aot_precs[idx].vi.msl = NULL;
                                aot_precs[idx].fi.msl = NULL;
                                aot_prec_index_insert(kh, idx);
                                loaded_precs++;
                            }
                        }
                        aot_saved_nprecs = aot_nprecs;
                    }
                    pthread_mutex_unlock(&aot_lock);
                }
                free(tmp);
            }
            fclose(pf);
        }
    }
    // 2. Load graphics pipeline manifest & pre-build VkShaderModule + VkPipelineLayout + VkPipeline
    uint32_t nprogs = 0, queued = 0, cs_queued = 0;
    {
        FILE *f = fopen("cache/pipeline_manifest.bin", "rb");
        if (f) {
            AotHdr hdr;
            if (fread(&hdr, sizeof hdr, 1, f) != 1 || hdr.magic != AOT_MAGIC || hdr.ver != AOT_VER ||
                hdr.key_size != sizeof(PipeKey) || hdr.env_flags != envf || hdr.trans_hash != AOT_TRANS_SRC_HASH ||
                !hdr.count || hdr.count > AOT_CAP) {
                fclose(f);
                LOG("[aot] manifest ignored (format/flags/translator changed); rebuilding\n");
            } else {
                AotRec *recs = malloc((size_t)hdr.count * sizeof *recs);
                if (recs && fread(recs, sizeof *recs, hdr.count, f) == hdr.count) {
                    fclose(f);
                    pthread_mutex_lock(&aot_lock);
                    uint32_t unique = 0;
                    bool rewrite = aot_nrecs != 0;
                    for (uint32_t i = 0; i < hdr.count; i++) {
                        AotRec *r = &recs[i];
                        if (r->k.ncolor > 8) { rewrite = true; continue; }
                        memset(r->k.color + r->k.ncolor, 0, (8 - r->k.ncolor) * sizeof r->k.color[0]);
                        uint64_t ph = pipe_pod_hash(&r->k);
                        if (ph != r->pod_hash) rewrite = true;
                        r->pod_hash = ph;
                        if (aot_add_record(r)) recs[unique++] = *r;
                        else rewrite = true;
                    }
                    aot_saved_nrecs = rewrite ? 0 : aot_nrecs;
                    hdr.count = unique;
                    pthread_mutex_unlock(&aot_lock);

                    const char *me = getenv("LARECOMP_AOT_MAX");
                    uint32_t limit = me && atoi(me) > 0 ? (uint32_t)atoi(me) : AOT_CAP;
                    if (limit > hdr.count) limit = hdr.count;
                    AotProg *ptab = calloc(AOT_PROG_TAB, sizeof *ptab);
                    int dyn_off = getenv("LARECOMP_NO_DYN_UBO") != NULL;
                    for (uint32_t i = 0; i < limit && ptab; i++) {
                        uint64_t vh = recs[i].vs_hash, fh = recs[i].fs_hash;
                        AotProg *ap = NULL;
                        uint32_t s = aot_prog_slot(vh, fh);
                        for (uint32_t k = 0; k < 64; k++, s = (s + 1) & (AOT_PROG_TAB - 1)) {
                            if (!ptab[s].used) { ap = &ptab[s]; break; }
                            if (ptab[s].vh == vh && ptab[s].fh == fh) { ap = &ptab[s]; break; }
                        }
                        if (!ap) continue;
                        if (!ap->used) {
                            ap->used = true;
                            ap->vh = vh, ap->fh = fh;
                            nprogs++;
                            size_t nv = 0, nf = 0;
                            uint32_t *sv = vk_spirv_cache_load(vh, &nv);
                            uint32_t *sf = sv ? vk_spirv_cache_load(fh, &nf) : NULL;
                            if (!sv || !sf) { free(sv); free(sf); ap->bad = true; continue; }
                            int nb = vk_reflect(sv, nv, ap->binds, MAX_BIND);
                            nb += vk_reflect(sf, nf, ap->binds + nb, MAX_BIND - nb);
                            ap->nbinds = nb;
                            ap->vs = vk_module(sv, nv);
                            ap->fs = vk_module(sf, nf);
                            free(sv); free(sf);
                            if (!ap->vs || !ap->fs) { ap->bad = true; continue; }
                            uint32_t lim = dyn_off ? 0 : g_vk.props.limits.maxDescriptorSetUniformBuffersDynamic, used = 0;
                            if (lim > 64) lim = 64;
                            for (int pass = 0; pass < 2; pass++)
                                for (int bi = 0; bi < nb && used < lim; bi++) {
                                    bool game = ap->binds[bi].binding >= 1 && ap->binds[bi].binding < 17;
                                    if (ap->binds[bi].type != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER || game != (pass == 0)) continue;
                                    ap->binds[bi].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
                                    used++;
                                }
                            for (int set = 0; set < 2; set++) descriptor_plan(ap->binds, nb, (uint32_t)set, &ap->descriptor_plans[set]);
                            ap->set_layout[0] = vk_set_layout(ap->binds, nb, 0, VK_SHADER_STAGE_VERTEX_BIT);
                            ap->set_layout[1] = vk_set_layout(ap->binds, nb, 1, VK_SHADER_STAGE_FRAGMENT_BIT);
                            VkPipelineLayoutCreateInfo lci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 2, .pSetLayouts = ap->set_layout};
                            if (vkCreatePipelineLayout(g_vk.dev, &lci, NULL, &ap->layout) != VK_SUCCESS) { ap->bad = true; continue; }
                            make_desc_templates(ap->set_layout, ap->binds, ap->descriptor_plans, 2, ap->desc_tpl);
                        }
                        if (ap->bad) continue;
                        AotJob *j = malloc(sizeof *j);
                        if (!j) break;
                        j->rec = recs[i];
                        j->vs = ap->vs, j->fs = ap->fs, j->layout = ap->layout;
                        atomic_fetch_add(&aot_total_jobs, 1);
                        atomic_fetch_add(&aot_pending, 1);
                        run_job(aot_build_job, j);
                        queued++;
                    }
                    pthread_mutex_lock(&aot_lock);
                    aot_prog_tab = ptab;
                    pthread_mutex_unlock(&aot_lock);
                    atomic_store_explicit(&aot_progs_ready, 1, memory_order_release);
                } else {
                    fclose(f);
                }
                free(recs);
            }
        }
    }
    // 3. Load compute pipeline manifest (cache/compute_manifest.bin)
    if (aot_cs_on()) {
        FILE *cf = fopen("cache/compute_manifest.bin", "rb");
        if (cf) {
            AotHdr ch;
            if (fread(&ch, sizeof ch, 1, cf) == 1 && ch.magic == AOT_CS_MAGIC && ch.ver == AOT_VER &&
                ch.key_size == sizeof(AotCsRec) && ch.env_flags == envf && ch.trans_hash == AOT_TRANS_SRC_HASH &&
                ch.count && ch.count <= AOT_CS_CAP) {
                AotCsRec *crecs = malloc((size_t)ch.count * sizeof *crecs);
                if (crecs && fread(crecs, sizeof *crecs, ch.count, cf) == ch.count) {
                    for (uint32_t i = 0; i < ch.count; i++) {
                        AotCsRec *r = &crecs[i];
                        r->si.msl = NULL;
                        aot_cs_record(r->key_hash, r->spv_hash, r->local, &r->si);
                        size_t nc = 0;
                        uint32_t *sc = vk_spirv_cache_load(r->spv_hash, &nc);
                        if (!sc) continue;
                        AotCsJob *cj = calloc(1, sizeof *cj);
                        if (!cj) { free(sc); break; }
                        cj->rec = *r;
                        cj->nbinds = vk_reflect(sc, nc, cj->binds, MAX_BIND);
                        cj->mod = vk_module(sc, nc);
                        free(sc);
                        if (!cj->mod) { free(cj); continue; }
                        descriptor_plan(cj->binds, cj->nbinds, 0, &cj->descriptor_plan);
                        cj->set_layout = vk_set_layout(cj->binds, cj->nbinds, 0, VK_SHADER_STAGE_COMPUTE_BIT);
                        VkPipelineLayoutCreateInfo lci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &cj->set_layout};
                        if (vkCreatePipelineLayout(g_vk.dev, &lci, NULL, &cj->layout) != VK_SUCCESS) {
                            if (cj->set_layout) vkDestroyDescriptorSetLayout(g_vk.dev, cj->set_layout, NULL);
                            vkDestroyShaderModule(g_vk.dev, cj->mod, NULL);
                            free(cj);
                            continue;
                        }
                        VkDescriptorUpdateTemplate tmp_tpl[2] = {0};
                        make_desc_templates(&cj->set_layout, cj->binds, &cj->descriptor_plan, 1, tmp_tpl);
                        cj->desc_tpl = tmp_tpl[0];
                        atomic_fetch_add(&aot_total_jobs, 1);
                        atomic_fetch_add(&aot_pending, 1);
                        run_job(aot_build_cs_job, cj);
                        cs_queued++;
                    }
                }
                free(crecs);
                pthread_mutex_lock(&aot_lock);
                aot_saved_ncsrecs = aot_ncsrecs;
                pthread_mutex_unlock(&aot_lock);
            }
            fclose(cf);
        }
    }
    while (atomic_load(&aot_pending) > 0) usleep(2000);
    atomic_store_explicit(&aot_loader_done, 1, memory_order_release);
    LOG("[aot] pre-warmed %d / %u gfx + %d / %u cs pipelines (%u programs, %u prog-meta) in %.0f ms\n",
        atomic_load(&aot_warmed), queued, atomic_load(&aot_cs_warmed), cs_queued, nprogs, loaded_precs, (SDL_GetTicksNS() - t0) / 1e6);
    return NULL;
}

void vk_aot_start(void) {
    if (atomic_exchange(&aot_loader_started, 1)) return;
    if (!aot_on()) { atomic_store_explicit(&aot_loader_done, 1, memory_order_release); return; }
    extern bool vk_low_ram(void);
    if (vk_low_ram()) { atomic_store_explicit(&aot_loader_done, 1, memory_order_release); return; }
    uint64_t phys_bytes = (uint64_t)sysconf(_SC_PHYS_PAGES) * (uint64_t)sysconf(_SC_PAGESIZE);
    if (!getenv("LARECOMP_AOT_PIPELINES") && phys_bytes < (11ull << 30)) {
        atomic_store_explicit(&aot_loader_done, 1, memory_order_release);
        return;  // (=1 pre-warms with less RAM too)
    }
    pthread_t t;
    if (pthread_create(&t, NULL, aot_loader_thread, NULL) == 0) pthread_detach(t);
    else atomic_store_explicit(&aot_loader_done, 1, memory_order_release);
}

void vk_aot_progress(int *done, int *total, bool *finished) {
    if (done) *done = atomic_load_explicit(&aot_done_jobs, memory_order_relaxed);
    if (total) *total = atomic_load_explicit(&aot_total_jobs, memory_order_relaxed);
    if (finished) *finished = !atomic_load_explicit(&aot_loader_started, memory_order_acquire) ||
                              atomic_load_explicit(&aot_loader_done, memory_order_acquire) != 0;
}

bool vk_precomp_env_info(uint32_t *env_flags, uint64_t *trans_hash, uint64_t *mw_id_hash, bool *bda_on) {
    if (env_flags) *env_flags = aot_env_flags();
    if (trans_hash) *trans_hash = AOT_TRANS_SRC_HASH;
    if (mw_id_hash) *mw_id_hash = hash_words(0xcbf29ce484222325ull, MW_TRANSLATOR_ID, strlen(MW_TRANSLATOR_ID));
    if (bda_on) *bda_on = gmem_bda != 0;
    return true;
}

static bool precomp_spv_exists(uint64_t h) {
    if (!h) return false;
    char p[80];
    snprintf(p, sizeof p, "cache/spirv/%016llx.spv", (unsigned long long)h);
    return access(p, R_OK) == 0;
}

int vk_precomp_translate_gfx(const uint8_t *vs_code, size_t vs_cmax, size_t vs_cbytes,
                             const uint8_t *fs_code, size_t fs_cmax, size_t fs_cbytes, bool fs_early_z) {
    if (!vs_code || !fs_code || vs_cmax <= 0x80 || fs_cmax <= 0x80 || !meta_cache_on()) return -1;
    MwTransCfg cfg;
    trans_cfg_get(&cfg);
    trans_cfg_apply(&cfg);
    ShaderKey vkey = {0}, fkey = {0};
    vkey.glsl = fkey.glsl = 1;
    vkey.flip_y = fkey.flip_y = false;  // (TOTK 1.4.3 uses window origin mode 1 -> flip_y=0)
    vkey.depth_minus_one = true;        // (TOTK 1.4.3 uses depth mode 0 -> depth_minus_one=1)
    fkey.early_z = fs_early_z;
    if (gmiss_log_on()) fkey.no_ds_write = true;

    uint64_t vh1 = 0, vh2 = 0, fh1 = 0, fh2 = 0;
    if (!mw_stage_key(vs_code, vs_cmax, vs_cbytes, STAGE_VERTEX, &vkey, &cfg, MW_TRANSLATOR_ID, &vh1, &vh2)) return -1;

    uint64_t vs_h = 0, fs_h = 0;
    size_t vn = 0, fn = 0, nv = 0, nf = 0;
    bool vs_vid = false;
    uint8_t fs_gather = 1;
    ShaderInfo *vi = mw_meta_load("cache/spirv", vh1, vh2, STAGE_VERTEX, &vs_h, &vn, &vs_vid, NULL);
    bool vs_ok = vi && precomp_spv_exists(vs_h);

    if (vs_ok) {
        fkey.vs_out_mask = vi->out_mask;
        if (mw_stage_key(fs_code, fs_cmax, fs_cbytes, STAGE_FRAGMENT, &fkey, &cfg, MW_TRANSLATOR_ID, &fh1, &fh2)) {
            ShaderInfo *fi_cached = mw_meta_load("cache/spirv", fh1, fh2, STAGE_FRAGMENT, &fs_h, &fn, NULL, &fs_gather);
            if (fi_cached && precomp_spv_exists(fs_h)) {
                maxwell_free(vi);
                maxwell_free(fi_cached);
                return 0;  // already cached
            }
            maxwell_free(fi_cached);
        }
    }

    if (!vs_ok) {
        maxwell_free(vi);
        vi = maxwell_translate_bounded(vs_code, vs_cmax, vs_cbytes, STAGE_VERTEX, &vkey);
        if (!vi || !vi->msl) { maxwell_free(vi); return -1; }
        vs_vid = strstr(vi->msl, "gl_VertexIndex") != NULL;
        uint32_t *sv = vk_glsl_to_spirv_ex(vi->msl, STAGE_VERTEX, "vs", &nv, &vs_h);
        if (!sv || !vs_h) { free(sv); maxwell_free(vi); return -1; }
        free(sv);
        vk_shader_cache_ensure_dirs();
        mw_meta_store("cache/spirv", vh1, vh2, STAGE_VERTEX, vi, vs_h, nv, vs_vid, 1);
    }

    fkey.vs_out_mask = vi->out_mask;
    if (!mw_stage_key(fs_code, fs_cmax, fs_cbytes, STAGE_FRAGMENT, &fkey, &cfg, MW_TRANSLATOR_ID, &fh1, &fh2)) {
        maxwell_free(vi);
        return -1;
    }
    ShaderInfo *fi = mw_meta_load("cache/spirv", fh1, fh2, STAGE_FRAGMENT, &fs_h, &fn, NULL, &fs_gather);
    if (fi && precomp_spv_exists(fs_h)) {
        maxwell_free(vi);
        maxwell_free(fi);
        return 1;  // built VS only
    }
    maxwell_free(fi);

    ShaderInfo *vi_msl = NULL;
    const char *vs_src = vi->msl;
    if (!vs_src) {
        vi_msl = maxwell_translate_bounded(vs_code, vs_cmax, vs_cbytes, STAGE_VERTEX, &vkey);
        vs_src = vi_msl ? vi_msl->msl : NULL;
    }
    fi = maxwell_translate_bounded(fs_code, fs_cmax, fs_cbytes, STAGE_FRAGMENT, &fkey);
    if (!fi || !fi->msl) {
        maxwell_free(vi_msl);
        maxwell_free(vi);
        maxwell_free(fi);
        return -1;
    }
    if (vs_src) fi->fb_fetch_cand_mask = analyze_1to1_gbuf_slots(vs_src, fi->msl, false, false);
    const char *gp = strstr(fi->msl, "textureGather(t");
    int gslot = gp ? atoi(gp + 15) : -1;
    fs_gather = gslot >= 0 && gslot < fi->ntex && gslot < 64 ? (uint8_t)(2 + gslot) : 1;
    uint32_t *sf = vk_glsl_to_spirv_ex(fi->msl, STAGE_FRAGMENT, "fs", &nf, &fs_h);
    bool ok = sf && fs_h;
    if (ok) {
        vk_shader_cache_ensure_dirs();
        mw_meta_store("cache/spirv", fh1, fh2, STAGE_FRAGMENT, fi, fs_h, nf, false, fs_gather);
    }
    free(sf);
    maxwell_free(vi_msl);
    maxwell_free(vi);
    maxwell_free(fi);
    return ok ? 1 : -1;
}

int vk_precomp_translate_cs(const uint8_t *cs_code, size_t cs_cmax, size_t cs_skip) {
    if (!cs_code || cs_cmax <= cs_skip + 8) return -1;
    MwTransCfg cfg;
    trans_cfg_get(&cfg);
    trans_cfg_apply(&cfg);
    ShaderKey k = {0};
    k.glsl = 1;
    extern bool vk_driver_is_qualcomm(void);
    k.gmem_linear_lookup = vk_driver_is_qualcomm();
    ShaderInfo *si = maxwell_translate(cs_code + cs_skip, cs_cmax - cs_skip, STAGE_COMPUTE, &k);
    if (!si || !si->msl) { maxwell_free(si); return -1; }
    size_t n = 0;
    uint64_t ch = 0;
    uint32_t *spv = vk_glsl_to_spirv_ex(si->msl, STAGE_COMPUTE, "cs", &n, &ch);
    bool ok = spv != NULL;
    free(spv);
    maxwell_free(si);
    return ok ? 1 : -1;
}
#endif

static void build_pipeline(void *arg) {
    Pipe *pp = arg;
    PipeKey *k = &pp->k;
#ifdef __ANDROID__
    {   // LARECOMP_LOG_PIPE=1: each pipeline's shaders before the driver compiles them (a crash in its compiler: the
        // last line names the pair; their sources with LARECOMP_SAVE_MSL, build/glsl/<address>_vs|fs.glsl)
        static int logp = -1;
        if (logp < 0) logp = getenv("LARECOMP_LOG_PIPE") != NULL;
        if (logp) LOG("[pipe] compiling vs %llx fs %llx\n", (unsigned long long)k->prog->code[0], (unsigned long long)k->prog->code[1]);
    }
#endif
    VkResult r = make_graphics_pipeline(k, k->prog->vs, k->prog->fs, k->prog->layout, &pp->pipe);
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
    if (r == VK_SUCCESS) aot_record(k->prog->vs_spv_hash, k->prog->fs_spv_hash, k);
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

// A pipeline a draw is about to wait for (keep): built right here, no queue, no gate (from BOTWRecomp e8fac0f).
// When !keep && urgent, enqueue at the head of the worker queue so wait_built_budget finishes faster without blocking forever.
static void schedule_pipeline_build(Pipe *pp, bool keep, bool urgent) {
    if (keep && !sync_shaders() && urgent_builds_on()) {
#ifdef __ANDROID__
        WdMark wm = vk_wd_enter(WD_R_BUILD_WAIT, pp->k.prog ? pp->k.prog->code[1] : 0);
#endif
        uint64_t t0 = plat_now_ns();
        build_pipeline(pp);
        stat_build_wait_ns += plat_now_ns() - t0;
#ifdef __ANDROID__
        vk_wd_leave(wm);
#endif
        return;
    }
    run_job_ex(build_pipeline, pp, urgent && urgent_builds_on());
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
static uint64_t shader_texture_handle_at(const Range *ubuf_stage, const uint64_t *tex_stage, const ShaderTexture *st_) {
    if (st_->bindless) {
        const Range *u = st_->bindless_cbuf >= 3 && st_->bindless_cbuf < 21 ? &ubuf_stage[st_->bindless_cbuf - 3] : NULL;  // (cbuf_base 3)
        if (!u || !u->addr || (uint64_t)st_->bindless_offset + 4 > u->size) return 0;
        return *(const uint32_t *)(uintptr_t)(u->addr + st_->bindless_offset);
    }
    int slot = ((int)st_->handle_offset - 0x20) / 8;
    return (slot >= 0 && slot < 32) ? tex_stage[slot] : 0;
}

static NvnTexEntry *shader_texture_entry_at(const NvnDescPool *tpool, const Range *ubuf_stage, const uint64_t *tex_stage,
                                            const ShaderTexture *st_) {
    uint64_t h = shader_texture_handle_at(ubuf_stage, tex_stage, st_);
    uint32_t tic = h & 0xFFFFF;
    if (!h || !tpool || tic >= (uint32_t)tpool->count) return NULL;
    return &((NvnTexEntry *)tpool->entries)[tic];
}

static uint64_t shader_texture_handle(int stage, const ShaderTexture *st_) {
    return shader_texture_handle_at(st.ubuf[stage], st.tex[stage], st_);
}

static NvnTexEntry *shader_texture_entry(int stage, ShaderTexture *st_) {
    return shader_texture_entry_at(st.tpool, st.ubuf[stage], st.tex[stage], st_);
}

// The 3D scene upscaled for this draw (scene_upscale): sampled instead of the scene texture, at its scale.
static struct { NvnTexture *t; TexBackend *img; VkImageView view; float sx, sy; } scene_up;

// That upscaled image seen through the game's own swizzle for the scene texture. BOTW's quick menu (weapons, shields)
// draws its 1280x720 copy of the world full-screen like a scene composite, through a view forcing alpha to one; the
// copy's alpha is 0, so the plain view drew it transparent - a black background.
static VkImageView scene_up_view(const NvnTexEntry *e) {
    const uint8_t *s = e->has_view && (e->view.setmask & 8) ? e->view.swizzle : e->tex->swizzle;
    uint8_t c[4];
    for (int i = 0; i < 4; i++) c[i] = s[i] <= 5 ? s[i] : (uint8_t)(2 + i);
    if (!(c[0] || c[1] || c[2] || c[3])) c[0] = 2, c[1] = 3, c[2] = 4, c[3] = 5;  // (never set: identity)
    if (vk_format_alpha_one(e->tex->format))
        for (int i = 0; i < 4; i++) if (c[i] == 5) c[i] = 1;
    if (c[0] == 2 && c[1] == 3 && c[2] == 4 && c[3] == 5) return scene_up.view;
    // NVN swizzle 0 zero, 1 one, 2..5 r,g,b,a == VkComponentSwizzle - 1
    VkComponentMapping sw = {(VkComponentSwizzle)(c[0] + 1), (VkComponentSwizzle)(c[1] + 1), (VkComponentSwizzle)(c[2] + 1),
                             (VkComponentSwizzle)(c[3] + 1)};
    return vk_image_view(scene_up.img, VK_IMAGE_VIEW_TYPE_2D, scene_up.img->format, 0, 1, 0, 1, sw, VK_IMAGE_ASPECT_COLOR_BIT);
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
    if (!e || !e->tex || e->tex->rt_bind_gen != g_rt_bind_gen) return false;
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


// A sampled texture whose lookup a subpassLoad of colour target k returns unchanged (framebuffer fetch): the
// target's own single level and layer, read in the target's format, through no swizzle - a mip chain's other
// level, a reinterpreting view, forced alpha or a channel remap would each read something else.
static bool fetch_entry_exact(const NvnTexEntry *e, int k) {
    const NvnTexture *t = e->tex;
    if (!t || t->samples > 1 || st.rt.color[k] != t) return false;
    if (!view_overlaps_rt(e, &st.rt.cview[k], st.rt.has_cview[k] != 0)) return false;  // (target at level 0, layer 0)
    bool hv = e->has_view;
    uint32_t lv0 = hv && (e->view.setmask & 1) ? e->view.base_level : 0;
    uint32_t nlv = hv && (e->view.setmask & 1) && e->view.num_levels ? e->view.num_levels : (t->levels > lv0 ? t->levels - lv0 : 1);
    uint32_t ly0 = hv && (e->view.setmask & 2) ? e->view.min_layer : 0;
    if (lv0 != 0 || nlv != 1 || ly0 != 0) return false;
    uint32_t ef = hv && (e->view.setmask & 4) ? e->view.format : t->format;
    if (ef != rt_format(k) || !vk_format_view_exact(ef)) return false;
    const uint8_t *sw = hv && (e->view.setmask & 8) ? e->view.swizzle : t->swizzle;
    uint8_t c[4];
    for (int i = 0; i < 4; i++) c[i] = sw[i] <= 5 ? sw[i] : (uint8_t)(2 + i);
    if (!(c[0] || c[1] || c[2] || c[3])) return true;  // (never set: identity)
    // Vulkan subpassLoad() on an IDENTITY-swizzled input attachment fills omitted channels with
    // G=0, B=0, A=1 (e.g. B10G11R11_UFLOAT 0x3F -> {R,G,B,1}, R32_SFLOAT 0x0A -> {R,0,0,1}).
    int nc = vk_format_components(ef);
    for (int i = 0; i < 4; i++) {
        uint8_t expect = (uint8_t)(2 + i);
        if (c[i] == expect) continue;
        if (i >= nc && c[i] == (i == 3 ? 1u : 0u)) continue;
        return false;
    }
    return true;
}

// ================================================================== Full-screen opaque overwrite -> LOAD_OP_DONT_CARE
// Statically verifies whether a pass's first draw (CMD_DRAW_ARRAYS, count 3..6) is mathematically guaranteed to
// overwrite 100% of pixels in eligible color attachment(s), so Mali-G925 skips loading stale DRAM tile contents.
enum { VS_COV_UNKNOWN = 0, VS_COV_NONE = 1, VS_COV_ATTR0_AFFINE = 2, VS_COV_VID_CONST = 3, VS_COV_PENDING = 4 };
typedef struct {
    uint64_t vs_spv_hash;
    uint8_t kind;
    uint8_t depth_mode;
    float sx, bx;
    float sy, by;
    float cz, cw;
    float vid_pos[6][4];
} VsCovEnt;

#define VS_COV_TAB 2048
static VsCovEnt vs_cov_tab[VS_COV_TAB];
static pthread_mutex_t vs_cov_lock = PTHREAD_MUTEX_INITIALIZER;

static inline float vs_u2f(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
static inline uint32_t vs_f2u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }

static const char *vs_trim(const char *s, size_t *len) {
    while (*len && (*s == ' ' || *s == '\t' || *s == '\r')) s++, (*len)--;
    while (*len && (s[*len - 1] == ' ' || s[*len - 1] == '\t' || s[*len - 1] == '\r')) (*len)--;
    return s;
}

static bool vs_parse_reg(const char *s, size_t len, int *out) {
    s = vs_trim(s, &len);
    if (len < 2 || s[0] != 'r' || s[1] < '0' || s[1] > '9') return false;
    int v = 0;
    for (size_t i = 1; i < len; i++) {
        if (s[i] < '0' || s[i] > '9') return false;
        v = v * 10 + (s[i] - '0');
    }
    if (v < 0 || v >= 256) return false;
    *out = v;
    return true;
}

static bool vs_parse_u32_lit(const char *s, size_t len, uint32_t *out) {
    s = vs_trim(s, &len);
    if (len < 2 || s[len - 1] != 'u') return false;
    char buf[32];
    if (len >= sizeof buf) return false;
    memcpy(buf, s, len - 1);
    buf[len - 1] = 0;
    char *end = NULL;
    unsigned long v = strtoul(buf, &end, 0);
    if (!end || *end != 0) return false;
    *out = (uint32_t)v;
    return true;
}

enum { SV_UNK = 0, SV_CONST = 1, SV_A0X = 2, SV_A0Y = 3 };
typedef struct { uint8_t kind; float scale, bias; } VsSym;

static VsSym vs_sym_const(float v) { return isfinite(v) ? (VsSym){SV_CONST, 0.0f, v} : (VsSym){SV_UNK, 0, 0}; }
static VsSym vs_sym_neg(VsSym a) {
    if (a.kind == SV_CONST) return vs_sym_const(-a.bias);
    if (a.kind == SV_A0X || a.kind == SV_A0Y) return (VsSym){a.kind, -a.scale, -a.bias};
    return (VsSym){SV_UNK, 0, 0};
}
static VsSym vs_sym_mul(VsSym a, VsSym b) {
    if (a.kind == SV_CONST && b.kind == SV_CONST) return vs_sym_const(a.bias * b.bias);
    if (a.kind == SV_CONST && (b.kind == SV_A0X || b.kind == SV_A0Y)) {
        float sc = a.bias * b.scale, bi = a.bias * b.bias;
        return isfinite(sc) && isfinite(bi) ? (VsSym){b.kind, sc, bi} : (VsSym){SV_UNK, 0, 0};
    }
    if (b.kind == SV_CONST && (a.kind == SV_A0X || a.kind == SV_A0Y)) {
        float sc = b.bias * a.scale, bi = b.bias * a.bias;
        return isfinite(sc) && isfinite(bi) ? (VsSym){a.kind, sc, bi} : (VsSym){SV_UNK, 0, 0};
    }
    return (VsSym){SV_UNK, 0, 0};
}
static VsSym vs_sym_add(VsSym a, VsSym b) {
    if (a.kind == SV_CONST && b.kind == SV_CONST) return vs_sym_const(a.bias + b.bias);
    if (a.kind == SV_CONST && (b.kind == SV_A0X || b.kind == SV_A0Y)) {
        float bi = a.bias + b.bias;
        return isfinite(bi) ? (VsSym){b.kind, b.scale, bi} : (VsSym){SV_UNK, 0, 0};
    }
    if (b.kind == SV_CONST && (a.kind == SV_A0X || a.kind == SV_A0Y)) {
        float bi = b.bias + a.bias;
        return isfinite(bi) ? (VsSym){a.kind, a.scale, bi} : (VsSym){SV_UNK, 0, 0};
    }
    return (VsSym){SV_UNK, 0, 0};
}

static bool vs_parse_float_op(const char *s, size_t len, const VsSym r[256], VsSym *out) {
    s = vs_trim(s, &len);
    bool neg = false;
    if (len >= 3 && s[0] == '(' && s[len - 1] == ')') {
        s++; len -= 2;
        s = vs_trim(s, &len);
        if (len >= 2 && s[0] == '-') { neg = true; s++; len--; s = vs_trim(s, &len); }
    }
    if (len > 16 && !strncmp(s, "uintBitsToFloat(", 16) && s[len - 1] == ')') {
        const char *in = s + 16;
        size_t il = len - 17;
        int rn = -1;
        uint32_t lit = 0;
        if (vs_parse_reg(in, il, &rn)) *out = r[rn];
        else if (vs_parse_u32_lit(in, il, &lit)) *out = vs_sym_const(vs_u2f(lit));
        else return false;
        if (neg) *out = vs_sym_neg(*out);
        return out->kind != SV_UNK;
    }
    if (len >= 2 && s[len - 1] == 'f') {
        char buf[32];
        if (len >= sizeof buf) return false;
        memcpy(buf, s, len - 1);
        buf[len - 1] = 0;
        char *end = NULL;
        float v = strtof(buf, &end);
        if (!end || *end != 0) return false;
        *out = vs_sym_const(neg ? -v : v);
        return out->kind != SV_UNK;
    }
    return false;
}

static VsSym vs_eval_float_expr(const char *s, size_t len, const VsSym r[256]) {
    s = vs_trim(s, &len);
    if (len > 4 && !strncmp(s, "fma(", 4) && s[len - 1] == ')') {
        const char *in = s + 4;
        size_t il = len - 5;
        size_t c1 = 0, c2 = 0;
        int depth = 0, nc = 0;
        for (size_t i = 0; i < il; i++) {
            if (in[i] == '(') depth++;
            else if (in[i] == ')') depth--;
            else if (depth == 0 && in[i] == ',') {
                if (nc == 0) c1 = i;
                else if (nc == 1) c2 = i;
                nc++;
            }
        }
        if (nc != 2) return (VsSym){SV_UNK, 0, 0};
        VsSym a, b, c;
        if (!vs_parse_float_op(in, c1, r, &a) ||
            !vs_parse_float_op(in + c1 + 1, c2 - c1 - 1, r, &b) ||
            !vs_parse_float_op(in + c2 + 1, il - c2 - 1, r, &c))
            return (VsSym){SV_UNK, 0, 0};
        return vs_sym_add(vs_sym_mul(a, b), c);
    }
    if (len >= 2 && s[0] == '(' && s[len - 1] == ')') {
        const char *in = s + 1;
        size_t il = len - 2;
        size_t ops[4];
        char opch = 0;
        int depth = 0, nop = 0;
        for (size_t i = 0; i < il; i++) {
            if (in[i] == '(') depth++;
            else if (in[i] == ')') depth--;
            else if (depth == 0 && i > 0 && i + 1 < il && in[i - 1] == ' ' && in[i + 1] == ' ' &&
                     (in[i] == '*' || in[i] == '+')) {
                if (nop == 0) opch = in[i];
                else if (opch != in[i]) { nop = 99; break; }
                if (nop < 4) ops[nop++] = i;
                else { nop = 99; break; }
            }
        }
        if (opch == '+' && nop == 1) {
            VsSym a, b;
            if (vs_parse_float_op(in, ops[0] - 1, r, &a) &&
                vs_parse_float_op(in + ops[0] + 2, il - ops[0] - 2, r, &b))
                return vs_sym_add(a, b);
        } else if (opch == '*' && (nop == 1 || nop == 2)) {
            VsSym acc = {SV_CONST, 0.0f, 1.0f};
            size_t prev = 0;
            for (int k = 0; k <= nop; k++) {
                size_t end = k < nop ? ops[k] - 1 : il;
                VsSym f;
                if (!vs_parse_float_op(in + prev, end - prev, r, &f)) return (VsSym){SV_UNK, 0, 0};
                acc = vs_sym_mul(acc, f);
                if (acc.kind == SV_UNK) return acc;
                prev = end + 3;
            }
            return acc;
        }
    }
    VsSym v;
    if (vs_parse_float_op(s, len, r, &v)) return v;
    return (VsSym){SV_UNK, 0, 0};
}

static bool vs_line_has_ctrl_flow(const char *line) {
    return strstr(line, "if (") || strstr(line, "else") || strstr(line, "for (") || strstr(line, "while (") ||
           strstr(line, "switch (") || !strncmp(line, "case ", 5) || !strncmp(line, "default:", 8) ||
           strstr(line, "exit_now") || strstr(line, "return") || strstr(line, "continue");
}

static bool vs_eval_vid_body(const char *body, size_t body_len, uint32_t vid, float out_pos[4]) {
    uint32_t rv[256] = {0};
    bool valid[256];
    memset(valid, 1, sizeof valid);
    float pos[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    bool pos_ok[4] = {true, true, true, true};
    const char *p = body, *end = body + body_len;
    while (p < end) {
        const char *eol = memchr(p, '\n', (size_t)(end - p));
        size_t len = eol ? (size_t)(eol - p) : (size_t)(end - p);
        const char *s = vs_trim(p, &len);
        p = eol ? eol + 1 : end;
        if (!len || !strcmp(s, "break;") || (len == 1 && (s[0] == '{' || s[0] == '}'))) continue;
        if (len >= 512) return false;
        char line[512];
        memcpy(line, s, len);
        line[len] = 0;
        if (vs_line_has_ctrl_flow(line)) return false;
        int rd = -1, ra = -1, rb = -1, pc = -1;
        uint32_t imm = 0, imm2 = 0;
        if (sscanf(line, "gl_Position[%d] = ", &pc) == 1 && pc >= 0 && pc < 4) {
            const char *eq = strstr(line, " = ");
            if (!eq || len < 16 || line[len - 1] != ';') return false;
            VsSym rsym[256];
            for (int i = 0; i < 256; i++) rsym[i] = valid[i] ? vs_sym_const(vs_u2f(rv[i])) : (VsSym){SV_UNK, 0, 0};
            VsSym pv = vs_eval_float_expr(eq + 3, strlen(eq + 3) - 1, rsym);
            if (pv.kind == SV_CONST) { pos[pc] = pv.bias; pos_ok[pc] = true; }
            else pos_ok[pc] = false;
            continue;
        }
        if (line[0] == 'r' && strchr(line, '=') && !strchr(line, '{')) {
            const char *eq = strstr(line, " = ");
            if (eq && vs_parse_reg(line, (size_t)(eq - line), &rd) && line[len - 1] == ';') {
                const char *rhs = eq + 3;
                size_t rl = strlen(rhs) - 1;
                if (!strncmp(rhs, "uint(gl_VertexIndex);", rl + 1)) {
                    rv[rd] = vid; valid[rd] = true; continue;
                }
                if (vs_parse_u32_lit(rhs, rl, &imm)) {
                    rv[rd] = imm; valid[rd] = true; continue;
                }
                if (vs_parse_reg(rhs, rl, &ra)) {
                    rv[rd] = rv[ra]; valid[rd] = valid[ra]; continue;
                }
                if (sscanf(rhs, "floatBitsToUint(float(int(r%d)));", &ra) == 1 && ra >= 0 && ra < 256) {
                    rv[rd] = valid[ra] ? vs_f2u((float)(int32_t)rv[ra]) : 0; valid[rd] = valid[ra]; continue;
                }
                if (sscanf(rhs, "floatBitsToUint(float(r%d));", &ra) == 1 && ra >= 0 && ra < 256) {
                    rv[rd] = valid[ra] ? vs_f2u((float)rv[ra]) : 0; valid[rd] = valid[ra]; continue;
                }
                if (!strncmp(rhs, "floatBitsToUint(", 16) && rhs[rl - 1] == ')') {
                    VsSym rsym[256];
                    for (int i = 0; i < 256; i++) rsym[i] = valid[i] ? vs_sym_const(vs_u2f(rv[i])) : (VsSym){SV_UNK, 0, 0};
                    VsSym v = vs_eval_float_expr(rhs + 16, rl - 17, rsym);
                    if (v.kind == SV_CONST) { rv[rd] = vs_f2u(v.bias); valid[rd] = true; }
                    else valid[rd] = false;
                    continue;
                }
                if (sscanf(rhs, "(r%d << 0x%xu);", &ra, &imm) == 2 && ra >= 0 && ra < 256) {
                    rv[rd] = (valid[ra] && imm < 32) ? (rv[ra] << imm) : 0; valid[rd] = valid[ra]; continue;
                }
                if (sscanf(rhs, "((0x%xu) >= 32u ? 0u : (r%d >> (0x%xu)));", &imm, &ra, &imm2) == 3 && ra >= 0 && ra < 256 && imm == imm2) {
                    rv[rd] = (valid[ra] && imm < 32) ? (rv[ra] >> imm) : 0; valid[rd] = valid[ra]; continue;
                }
                if (sscanf(rhs, "uint(int(r%d) >> min(0x%xu, 31u));", &ra, &imm) == 2 && ra >= 0 && ra < 256) {
                    rv[rd] = valid[ra] ? (uint32_t)((int32_t)rv[ra] >> (imm < 31 ? imm : 31)) : 0; valid[rd] = valid[ra]; continue;
                }
                if (sscanf(rhs, "(r%d & 0x%xu);", &ra, &imm) == 2 && ra >= 0 && ra < 256) {
                    rv[rd] = valid[ra] ? (rv[ra] & imm) : 0; valid[rd] = valid[ra]; continue;
                }
                if (sscanf(rhs, "(r%d | 0x%xu);", &ra, &imm) == 2 && ra >= 0 && ra < 256) {
                    rv[rd] = valid[ra] ? (rv[ra] | imm) : 0; valid[rd] = valid[ra]; continue;
                }
                if (sscanf(rhs, "(r%d ^ 0x%xu);", &ra, &imm) == 2 && ra >= 0 && ra < 256) {
                    rv[rd] = valid[ra] ? (rv[ra] ^ imm) : 0; valid[rd] = valid[ra]; continue;
                }
                if (sscanf(rhs, "(r%d + r%d);", &ra, &rb) == 2 && ra >= 0 && ra < 256 && rb >= 0 && rb < 256) {
                    rv[rd] = rv[ra] + rv[rb]; valid[rd] = valid[ra] && valid[rb]; continue;
                }
                if (sscanf(rhs, "(r%d + 0x%xu);", &ra, &imm) == 2 && ra >= 0 && ra < 256) {
                    rv[rd] = rv[ra] + imm; valid[rd] = valid[ra]; continue;
                }
                if (sscanf(rhs, "(-r%d + r%d);", &ra, &rb) == 2 && ra >= 0 && ra < 256 && rb >= 0 && rb < 256) {
                    rv[rd] = (~rv[ra] + 1u) + rv[rb]; valid[rd] = valid[ra] && valid[rb]; continue;
                }
            }
        }
        uint8_t asg[16];
        int na = line_assigned_regs(line, asg);
        if (na > 16) memset(valid, 0, sizeof valid);
        else for (int i = 0; i < na; i++) valid[asg[i]] = false;
    }
    if (!pos_ok[0] || !pos_ok[1] || !pos_ok[2] || !pos_ok[3]) return false;
    memcpy(out_pos, pos, sizeof pos);
    return true;
}

static void analyze_vs_fullscreen_ndc(const char *vs, const ShaderInfo *vi, bool flip_y, bool flip_x,
                                      bool depth_minus_one, VsCovEnt *out) {
    out->kind = VS_COV_NONE;
    out->depth_mode = depth_minus_one ? 1 : 0;
    if (!vs || !vi || vi->uses_gmem || vi->writes_layer || vi->writes_point_size) return;
    const char *mainp = strstr(vs, "void main()");
    if (!mainp) return;
    const char *body = strstr(mainp, "do {");
    const char *end = body ? strstr(body, "} while (false);") : NULL;
    if (!body || !end || end <= body + 4) return;
    body += 4;
    size_t body_len = (size_t)(end - body);

    if (vi->attr_mask == 0 && strstr(vs, "gl_VertexIndex") != NULL && strstr(vs, "gl_InstanceIndex") == NULL) {
        float vp[6][4];
        bool ok = true;
        for (uint32_t v = 0; v < 6 && ok; v++) {
            ok = vs_eval_vid_body(body, body_len, v, vp[v]);
            if (ok) {
                if (flip_y) vp[v][1] = -vp[v][1];
                if (flip_x) vp[v][0] = -vp[v][0];
            }
        }
        if (ok) {
            out->kind = VS_COV_VID_CONST;
            memcpy(out->vid_pos, vp, sizeof vp);
            return;
        }
    }

    if (!(vi->attr_mask & 1u) || strstr(vs, "gl_VertexIndex") != NULL || strstr(vs, "gl_InstanceIndex") != NULL)
        goto ldc_vs_done;

    VsSym r[256];
    for (int i = 0; i < 256; i++) r[i] = vs_sym_const(0.0f);
    VsSym pos[4] = {vs_sym_const(0.0f), vs_sym_const(0.0f), vs_sym_const(0.0f), vs_sym_const(1.0f)};
    const char *p = body;
    while (p < end) {
        const char *eol = memchr(p, '\n', (size_t)(end - p));
        size_t len = eol ? (size_t)(eol - p) : (size_t)(end - p);
        const char *s = vs_trim(p, &len);
        p = eol ? eol + 1 : end;
        if (!len || !strcmp(s, "break;") || (len == 1 && (s[0] == '{' || s[0] == '}'))) continue;
        if (len >= 512) goto ldc_vs_done;
        char line[512];
        memcpy(line, s, len);
        line[len] = 0;
        if (vs_line_has_ctrl_flow(line)) goto ldc_vs_done;
        int pc = -1, rd = -1, ra = -1, ai = -1, ac = -1;
        uint32_t imm = 0;
        if (sscanf(line, "gl_Position[%d] = ", &pc) == 1 && pc >= 0 && pc < 4) {
            const char *eq = strstr(line, " = ");
            if (!eq || line[len - 1] != ';') goto ldc_vs_done;
            pos[pc] = vs_eval_float_expr(eq + 3, strlen(eq + 3) - 1, r);
            continue;
        }
        if (line[0] == 'r' && strchr(line, '=') && !strchr(line, '{')) {
            const char *eq = strstr(line, " = ");
            if (eq && vs_parse_reg(line, (size_t)(eq - line), &rd) && line[len - 1] == ';') {
                const char *rhs = eq + 3;
                size_t rl = strlen(rhs) - 1;
                if (vs_parse_u32_lit(rhs, rl, &imm)) {
                    r[rd] = vs_sym_const(vs_u2f(imm)); continue;
                }
                if (vs_parse_reg(rhs, rl, &ra)) {
                    r[rd] = r[ra]; continue;
                }
                if (sscanf(rhs, "as_u(a%d[%d]);", &ai, &ac) == 2 && ai == 0 && (ac == 0 || ac == 1)) {
                    r[rd] = (VsSym){ac == 0 ? SV_A0X : SV_A0Y, 1.0f, 0.0f}; continue;
                }
                if (!strncmp(rhs, "floatBitsToUint(", 16) && rhs[rl - 1] == ')') {
                    r[rd] = vs_eval_float_expr(rhs + 16, rl - 17, r); continue;
                }
            }
        }
        uint8_t asg[16];
        int na = line_assigned_regs(line, asg);
        if (na > 16) memset(r, 0, sizeof r);
        else for (int i = 0; i < na; i++) r[asg[i]] = (VsSym){SV_UNK, 0, 0};
    }
    if (pos[0].kind == SV_A0X && pos[1].kind == SV_A0Y && pos[2].kind == SV_CONST && pos[3].kind == SV_CONST &&
        isfinite(pos[0].scale) && pos[0].scale != 0.0f && isfinite(pos[0].bias) &&
        isfinite(pos[1].scale) && pos[1].scale != 0.0f && isfinite(pos[1].bias) &&
        isfinite(pos[2].bias) && isfinite(pos[3].bias) && pos[3].bias > 0.0f) {
        out->kind = VS_COV_ATTR0_AFFINE;
        out->sx = flip_x ? -pos[0].scale : pos[0].scale;
        out->bx = flip_x ? -pos[0].bias : pos[0].bias;
        out->sy = flip_y ? -pos[1].scale : pos[1].scale;
        out->by = flip_y ? -pos[1].bias : pos[1].bias;
        out->cz = pos[2].bias;
        out->cw = pos[3].bias;
    }
ldc_vs_done:;
    static int log_vs = -1;
    if (log_vs < 0) { const char *e = getenv("LARECOMP_LOG_LDC_VS"); log_vs = e && atoi(e) != 0; }
    if (log_vs && out->kind == VS_COV_NONE && vi->attr_mask <= 1u) {
        static _Atomic int nlogged;
        int id = atomic_fetch_add_explicit(&nlogged, 1, memory_order_relaxed);
        if (id < 12) {
            int has_vid = strstr(vs, "gl_VertexIndex") != NULL;
            LOG("[ldc-vs] #%d attr=%#x cb=%#x ntex=%d vid=%d\n", id, vi->attr_mask, vi->cbuf_mask, vi->ntex, has_vid);
            const char *lp = body;
            int printed = 0;
            while (lp < end && printed < 16) {
                const char *eol = memchr(lp, '\n', (size_t)(end - lp));
                size_t ll = eol ? (size_t)(eol - lp) : (size_t)(end - lp);
                const char *ls = vs_trim(lp, &ll);
                lp = eol ? eol + 1 : end;
                if (!ll || ll >= 240) continue;
                char tmp[240];
                memcpy(tmp, ls, ll);
                tmp[ll] = 0;
                if (strstr(tmp, "gl_Position") || strstr(tmp, "a0[") || strstr(tmp, "gl_VertexIndex") || strstr(tmp, "cb")) {
                    LOG("[ldc-vs]   %s\n", tmp);
                    printed++;
                }
            }
        }
    }
}

static void vs_cov_store(const VsCovEnt *e) {
    if (!e->vs_spv_hash) return;
    pthread_mutex_lock(&vs_cov_lock);
    uint32_t s = (uint32_t)(e->vs_spv_hash ^ (e->vs_spv_hash >> 32)) & (VS_COV_TAB - 1);
    for (uint32_t i = 0; i < VS_COV_TAB; i++) {
        VsCovEnt *slot = &vs_cov_tab[(s + i) & (VS_COV_TAB - 1)];
        if (!slot->vs_spv_hash || slot->vs_spv_hash == e->vs_spv_hash) {
            *slot = *e;
            break;
        }
    }
    pthread_mutex_unlock(&vs_cov_lock);
}

static void vs_cov_record_from_msl(uint64_t vs_spv_hash, const char *vs_msl, const ShaderInfo *vi, const ShaderKey *vkey) {
    if (!vs_spv_hash || !vs_msl || !vi || !vkey) return;
    VsCovEnt e = {.vs_spv_hash = vs_spv_hash};
    analyze_vs_fullscreen_ndc(vs_msl, vi, vkey->flip_y != 0, vkey->flip_x != 0, vkey->depth_minus_one != 0, &e);
    vs_cov_store(&e);
}

typedef struct {
    uint64_t vs_spv_hash, code, cmax;
    size_t const_bytes;
    ShaderKey vkey;
#ifdef __ANDROID__
    MwTransCfg cfg;
#endif
} VsCovJob;

static void vs_cov_job(void *arg) {
    VsCovJob *j = arg;
    VsCovEnt e = {.vs_spv_hash = j->vs_spv_hash, .kind = VS_COV_NONE};
    if (!atomic_load_explicit(&jobs_abort, memory_order_acquire)) {
        maxwell_gmem_base = HEAP_BASE;
        maxwell_gmem_size = HEAP_MAX;
#ifdef __ANDROID__
        trans_cfg_apply(&j->cfg);
#endif
        ShaderInfo *vi = maxwell_translate_bounded((const uint8_t *)(uintptr_t)j->code, j->cmax, j->const_bytes,
                                                   STAGE_VERTEX, &j->vkey);
        if (vi) {
            if (vi->msl)
                analyze_vs_fullscreen_ndc(vi->msl, vi, j->vkey.flip_y != 0, j->vkey.flip_x != 0,
                                          j->vkey.depth_minus_one != 0, &e);
            maxwell_free(vi);
        }
    }
    vs_cov_store(&e);
    free(j);
}

static bool vs_cov_lookup(const Prog *pr, VsCovEnt *out) {
    if (!pr || !pr->vs_spv_hash || !pr->vi) return false;
    uint64_t h = pr->vs_spv_hash;
    bool found = false, pending = false;
    pthread_mutex_lock(&vs_cov_lock);
    uint32_t s = (uint32_t)(h ^ (h >> 32)) & (VS_COV_TAB - 1);
    for (uint32_t i = 0; i < VS_COV_TAB; i++) {
        VsCovEnt *slot = &vs_cov_tab[(s + i) & (VS_COV_TAB - 1)];
        if (!slot->vs_spv_hash) {
            if (!pr->vi->msl) {
                slot->vs_spv_hash = h;
                slot->kind = VS_COV_PENDING;
                pending = true;
            }
            break;
        }
        if (slot->vs_spv_hash == h) {
            found = true;
            *out = *slot;
            break;
        }
    }
    pthread_mutex_unlock(&vs_cov_lock);
    if (found) return out->kind == VS_COV_ATTR0_AFFINE || out->kind == VS_COV_VID_CONST;
    if (pr->vi->msl) {
        VsCovEnt e = {.vs_spv_hash = h};
        analyze_vs_fullscreen_ndc(pr->vi->msl, pr->vi, pr->vkey.flip_y != 0, pr->vkey.flip_x != 0,
                                  pr->vkey.depth_minus_one != 0, &e);
        vs_cov_store(&e);
        *out = e;
        return e.kind == VS_COV_ATTR0_AFFINE || e.kind == VS_COV_VID_CONST;
    }
    if (pending) {
        size_t l0 = pr->cmax[0] < 0x10000 ? pr->cmax[0] : 0x10000;
        if (!l0 || !rt_in_guest(pr->code[0], l0)) {
            VsCovEnt e = {.vs_spv_hash = h, .kind = VS_COV_NONE};
            vs_cov_store(&e);
            return false;
        }
        VsCovJob *j = malloc(sizeof *j);
        if (!j) {
            VsCovEnt e = {.vs_spv_hash = h, .kind = VS_COV_NONE};
            vs_cov_store(&e);
            return false;
        }
        j->vs_spv_hash = h;
        j->code = pr->code[0];
        j->cmax = pr->cmax[0];
        j->const_bytes = pr->const_bytes[0];
        j->vkey = pr->vkey;
#ifdef __ANDROID__
        trans_cfg_get(&j->cfg);
#endif
        run_translate_ex(vs_cov_job, j, false);
    }
    return false;
}

static Prog *find_ready_program(const NvnProgram *np, int nattrib, const uint32_t *attrib, const uint8_t ds[8],
                                const uint32_t sm[2]) {
    if (!np || !(np->stage_mask & 1) || !(np->stage_mask & 2)) return NULL;
    ShaderKey vkey = {0}, fkey = {0};
    vkey.glsl = fkey.glsl = 1;
    vkey.flip_y = fkey.flip_y = nvn_window_origin() == 0;
    vkey.depth_minus_one = nvn_depth_mode() == 0;
    for (int i = 0; i < nattrib && i < 16; i++) vkey.attr_kind[i] = (uint8_t)attr_kind(attrib[i] & 0xFF);
    for (int i = 0; i < st.rt.ncolor && i < 8; i++) if (st.rt.color[i]) fkey.rt_kind[i] = (uint8_t)rt_kind_key(rt_format(i));
#ifdef __ANDROID__
    if (gmiss_log_on())
        fkey.no_ds_write = !st.rt.depth || !((ds[0] && ds[1]) || (ds[3] && ((sm[0] | sm[1]) & 0xFF)));
#else
    (void)ds; (void)sm;
#endif
    fkey.early_z = prog_early_z(np);
    Prog *pr = vk_object_find(&prog_cache, prog_cache_hash(np, &vkey, &fkey));
    if (!pr || atomic_load_explicit(&pr->state, memory_order_acquire) != 1) return NULL;
    if (pr->code[0] != np->stages[0].code_addr || pr->code[1] != np->stages[1].code_addr) return NULL;
    if (memcmp(&pr->vkey, &vkey, sizeof vkey)) return NULL;
    return pr;
}

static float vs_f16_to_f32(uint16_t h) {
    uint32_t s = (uint32_t)(h >> 15) << 31, e = (h >> 10) & 0x1Fu, m = h & 0x3FFu, u;
    if (e == 0) {
        if (!m) u = s;
        else { e = 127 - 14; while (!(m & 0x400u)) { m <<= 1; e--; } u = s | (e << 23) | ((m & 0x3FFu) << 13); }
    } else if (e == 31) u = s | 0x7F800000u | (m << 13);
    else u = s | ((e + (127 - 15)) << 23) | (m << 13);
    return vs_u2f(u);
}

static bool read_vbuf_a0_xy_idx(int nattrib, const uint32_t *attrib, int nstream, const uint32_t stream[16][2],
                                const Range vbuf[16], const uint32_t vidx[6], uint32_t count, float out_xy[6][2]) {
    if (nattrib < 1 || count > 6) return false;
    uint32_t a = attrib[0], fmt = a & 0xFF, strm = (a >> 8) & 0x1Fu, off = a >> 13;
    if (strm >= (uint32_t)nstream || strm >= 16) return false;
    uint32_t stride = stream[strm][0], divisor = stream[strm][1];
    if (divisor != 0 || stride < 4) return false;
    uint32_t elem_sz = 0;
    switch (fmt) {
    case 0x16: case 0x22: case 0x2E: elem_sz = 8; break;  // RG32F / RGB32F / RGBA32F
    case 0x11: case 0x1D: case 0x29: elem_sz = 4; break;  // RG16F / RGB16F / RGBA16F
    case 0x13: case 0x1F: case 0x2B: elem_sz = 4; break;  // RG16_SNORM / RGB16_SNORM / RGBA16_SNORM
    case 0x0E: case 0x1A: case 0x26: elem_sz = 2; break;  // RG8_SNORM / RGB8_SNORM / RGBA8_SNORM
    default: return false;
    }
    uint64_t addr = vbuf[strm].addr, sz = vbuf[strm].size;
    if (!addr) return false;
    for (uint32_t i = 0; i < count; i++) {
        uint64_t voff = (uint64_t)vidx[i] * stride + off;
        if (voff + elem_sz > sz || !rt_in_guest(addr + voff, elem_sz)) return false;
#ifdef __ANDROID__
        if (bcopy_npend && bcopy_pending(addr + voff, addr + voff + elem_sz)) return false;
#endif
        const uint8_t *ptr = (const uint8_t *)(uintptr_t)(addr + voff);
        if (fmt == 0x16 || fmt == 0x22 || fmt == 0x2E) {
            memcpy(&out_xy[i][0], ptr, 4);
            memcpy(&out_xy[i][1], ptr + 4, 4);
        } else if (fmt == 0x11 || fmt == 0x1D || fmt == 0x29) {
            uint16_t h0, h1;
            memcpy(&h0, ptr, 2); memcpy(&h1, ptr + 2, 2);
            out_xy[i][0] = vs_f16_to_f32(h0);
            out_xy[i][1] = vs_f16_to_f32(h1);
        } else if (fmt == 0x13 || fmt == 0x1F || fmt == 0x2B) {
            int16_t s0, s1;
            memcpy(&s0, ptr, 2); memcpy(&s1, ptr + 2, 2);
            out_xy[i][0] = (float)s0 / 32767.0f;
            out_xy[i][1] = (float)s1 / 32767.0f;
        } else {
            int8_t s0 = (int8_t)ptr[0], s1 = (int8_t)ptr[1];
            out_xy[i][0] = (float)s0 / 127.0f;
            out_xy[i][1] = (float)s1 / 127.0f;
        }
        if (!isfinite(out_xy[i][0]) || !isfinite(out_xy[i][1])) return false;
    }
    return true;
}

static bool fs_tri_not_culled(float ax, float ay, float bx, float by, float cx, float cy,
                              uint8_t cull, bool front_ccw) {
    float det = (bx - ax) * (cy - ay) - (by - ay) * (cx - ax);
    if (fabsf(det) <= 1e-5f) return false;
    if (cull == 0) return true;
    if (cull != 1 && cull != 2) return false;
    float det_fb = -det;  // post-flip_y NDC + negative viewport height: clockwise in FB has det_fb > 0
    bool is_front = front_ccw ? (det_fb < 0.0f) : (det_fb > 0.0f);
    return cull == 1 ? !is_front : is_front;
}

static bool fs_tri_covers_pt(float ax, float ay, float bx, float by, float cx, float cy, float px, float py) {
    float d0 = (bx - ax) * (py - ay) - (by - ay) * (px - ax);
    float d1 = (cx - bx) * (py - by) - (cy - by) * (px - bx);
    float d2 = (ax - cx) * (py - cy) - (ay - cy) * (px - cx);
    const float eps = 1e-5f;
    return (d0 >= -eps && d1 >= -eps && d2 >= -eps) || (d0 <= eps && d1 <= eps && d2 <= eps);
}

static bool fs_pt_same(float ax, float ay, float bx, float by) {
    return fabsf(ax - bx) <= 1e-5f && fabsf(ay - by) <= 1e-5f;
}

static bool ndc_covers_fullscreen(uint32_t mode, uint32_t count, const float ndc[6][2], uint8_t cull, bool front_ccw) {
    static const float corners[4][2] = {{-1.0f, -1.0f}, {1.0f, -1.0f}, {1.0f, 1.0f}, {-1.0f, 1.0f}};
    if (count == 3) {
        if (mode != 4 && mode != 5 && mode != 6) return false;
        if (!fs_tri_not_culled(ndc[0][0], ndc[0][1], ndc[1][0], ndc[1][1], ndc[2][0], ndc[2][1], cull, front_ccw))
            return false;
        for (int c = 0; c < 4; c++)
            if (!fs_tri_covers_pt(ndc[0][0], ndc[0][1], ndc[1][0], ndc[1][1], ndc[2][0], ndc[2][1],
                                  corners[c][0], corners[c][1]))
                return false;
        return true;
    }
    int t[2][3];
    if (count == 4 && mode == 5) {
        t[0][0] = 0; t[0][1] = 1; t[0][2] = 2;
        t[1][0] = 2; t[1][1] = 1; t[1][2] = 3;
    } else if (count == 4 && (mode == 6 || mode == 7)) {
        t[0][0] = 0; t[0][1] = 1; t[0][2] = 2;
        t[1][0] = 0; t[1][1] = 2; t[1][2] = 3;
    } else if (count == 6 && mode == 4) {
        t[0][0] = 0; t[0][1] = 1; t[0][2] = 2;
        t[1][0] = 3; t[1][1] = 4; t[1][2] = 5;
    } else return false;
    for (int k = 0; k < 2; k++) {
        if (!fs_tri_not_culled(ndc[t[k][0]][0], ndc[t[k][0]][1], ndc[t[k][1]][0], ndc[t[k][1]][1],
                               ndc[t[k][2]][0], ndc[t[k][2]][1], cull, front_ccw))
            return false;
    }
    for (int c = 0; c < 4; c++) {
        bool hit = false;
        for (int k = 0; k < 2; k++)
            hit |= fs_tri_covers_pt(ndc[t[k][0]][0], ndc[t[k][0]][1], ndc[t[k][1]][0], ndc[t[k][1]][1],
                                    ndc[t[k][2]][0], ndc[t[k][2]][1], corners[c][0], corners[c][1]);
        if (!hit) return false;
    }
    // Verify the two triangles share a diagonal edge and lie on opposite sides of it (convex quad union -> zero seam gap).
    int shared[2], nshared = 0, opp0 = -1, opp1 = -1;
    for (int i = 0; i < 3; i++) {
        bool m = false;
        for (int j = 0; j < 3; j++)
            if (fs_pt_same(ndc[t[0][i]][0], ndc[t[0][i]][1], ndc[t[1][j]][0], ndc[t[1][j]][1])) { m = true; break; }
        if (m) { if (nshared < 2) shared[nshared++] = t[0][i]; }
        else opp0 = t[0][i];
    }
    if (nshared != 2 || opp0 < 0) return false;
    for (int j = 0; j < 3; j++) {
        if (!fs_pt_same(ndc[t[1][j]][0], ndc[t[1][j]][1], ndc[shared[0]][0], ndc[shared[0]][1]) &&
            !fs_pt_same(ndc[t[1][j]][0], ndc[t[1][j]][1], ndc[shared[1]][0], ndc[shared[1]][1])) {
            opp1 = t[1][j];
            break;
        }
    }
    if (opp1 < 0) return false;
    float ex = ndc[shared[1]][0] - ndc[shared[0]][0], ey = ndc[shared[1]][1] - ndc[shared[0]][1];
    float s0 = ex * (ndc[opp0][1] - ndc[shared[0]][1]) - ey * (ndc[opp0][0] - ndc[shared[0]][0]);
    float s1 = ex * (ndc[opp1][1] - ndc[shared[0]][1]) - ey * (ndc[opp1][0] - ndc[shared[0]][0]);
    return (s0 > 1e-5f && s1 < -1e-5f) || (s0 < -1e-5f && s1 > 1e-5f);
}

static bool render_off;
static void begin_pass_load_dont_care(const CmdRec *q, uint32_t pass_ncolor, VkRenderingAttachmentInfo ca[8],
                                      const uint32_t cw[8], const uint32_t ch[8], const bool bc_shadow[8],
                                      bool has_d, bool has_s) {
    if (render_off || pass_is_out || !pass_ncolor || pass_samples != 1 || !pass_w || !pass_h || pass_w == UINT32_MAX) return;
    uint32_t cand = 0;
    for (uint32_t ci = 0; ci < pass_ncolor && ci < 8; ci++) {
        NvnTexture *t = st.rt.color[ci];
        if (!t || !ca[ci].imageView || ca[ci].loadOp != VK_ATTACHMENT_LOAD_OP_LOAD || bc_shadow[ci]) continue;
        if (t->samples > 1 || keep_screen_active(t) || renderer_texture_presented(t)) continue;
        if (cw[ci] != pass_w || ch[ci] != pass_h) continue;
        cand |= 1u << ci;
    }
    if (!cand) return;

    NvnProgram *lprog = st.program;
    uint8_t lcolor_state[4], lds[8], lms[0x18], lpoly[4];
    memcpy(lcolor_state, st.color_state, 4);
    memcpy(lds, st.ds, 8);
    memcpy(lms, st.ms, 0x18);
    memcpy(lpoly, st.poly, 4);
    uint32_t lch = st.channel_mask;
    uint32_t lsm[2] = {st.stencil_mask[0], st.stencil_mask[1]};
#define LDC_FAIL(why) do { if (ldc_reject_log_on()) stat_ldc_rej[why]++; return; } while (0)
    bool ldepth_clamp = st.depth_clamp;
    bool lprim_restart = st.prim_restart;
    uint32_t lrestart_idx = st.restart_index;
    float lvp[4];
    memcpy(lvp, st.viewport[0], 16);
    int32_t lsc[4];
    memcpy(lsc, st.scissor[0], 16);
    int lnattrib = st.nattrib > 16 ? 16 : st.nattrib, lnstream = st.nstream > 16 ? 16 : st.nstream;
    uint32_t lattrib[16], lstream[16][2];
    memcpy(lattrib, st.attrib, sizeof lattrib);
    memcpy(lstream, st.stream, sizeof lstream);
    Range lvbuf[16];
    memcpy(lvbuf, st.vbuf, sizeof lvbuf);
    NvnDescPool *ltpool = st.tpool;
    uint64_t ltex[2][32];
    memcpy(ltex[0], st.tex[0], sizeof ltex[0]);
    memcpy(ltex[1], st.tex[1], sizeof ltex[1]);
    Range lubuf[2][18];
    memcpy(lubuf[0], st.ubuf[0], sizeof lubuf[0]);
    memcpy(lubuf[1], st.ubuf[1], sizeof lubuf[1]);
    bool ubuf_mutated = false;

    const CmdRec *first_draw = NULL;
    for (int k = 0; k < 256 && q && q->size; k++) {
        uint32_t op = q->op;
        if (op == CMD_DRAW_ARRAYS || op == CMD_DRAW_ELEMENTS) { first_draw = q; break; }
        if (op == CMD_END || op == CMD_JUMP || op == CMD_CALL || op == CMD_SET_RENDER_ENABLE ||
            op == CMD_SET_RENDER_ENABLE_COND || op == CMD_DISPATCH || op == CMD_DISPATCH_INDIRECT ||
            op == CMD_COPY_BUFFER_TO_BUFFER || op == CMD_COPY_BUFFER_TO_TEXTURE || op == CMD_COPY_TEXTURE_TO_BUFFER ||
            op == CMD_COPY_TEXTURE_TO_TEXTURE || op == CMD_DOWNSAMPLE || op == CMD_CLEAR_COLOR ||
            op == CMD_CLEAR_DEPTH_STENCIL || op == CMD_CLEAR_TEXTURE || op == CMD_CLEAR_BUFFER ||
            op == CMD_DISCARD_COLOR || op == CMD_DISCARD_DEPTH_STENCIL || op == CMD_DRAW_TEXTURE ||
            op == CMD_DRAW_ARRAYS_INDIRECT || op == CMD_DRAW_ELEMENTS_INDIRECT ||
            op == CMD_RESOLVE_DEPTH)
            break;
        const void *x = q->extra;
        if (op == CMD_BIND_PROGRAM) lprog = (NvnProgram *)(uintptr_t)q->x[0];
        else if (op == CMD_BIND_CHANNEL_MASK) memcpy(&lch, x, 4);
        else if (op == CMD_BIND_COLOR) memcpy(lcolor_state, x, 4);
        else if (op == CMD_BIND_DEPTH_STENCIL) memcpy(lds, x, 8);
        else if (op == CMD_BIND_MULTISAMPLE) memcpy(lms, x, 0x18);
        else if (op == CMD_BIND_POLYGON) memcpy(lpoly, x, 4);
        else if (op == CMD_SET_DEPTH_CLAMP) ldepth_clamp = q->x[0] != 0;
        else if (op == CMD_SET_PRIMITIVE_RESTART) { lprim_restart = q->x[0] != 0; lrestart_idx = (uint32_t)q->x[1]; }
        else if (op == CMD_SET_STENCIL && q->x[6] == 1) {
            if (q->x[0] & 1) lsm[0] = (uint32_t)q->x[1];
            if (q->x[0] & 2) lsm[1] = (uint32_t)q->x[1];
        } else if (op == CMD_SET_VIEWPORTS) {
            for (uint64_t i = 0; i < q->x[1] && q->x[0] + i < 16; i++)
                if (q->x[0] + i == 0) memcpy(lvp, (const uint8_t *)x + i * 16, 16);
        } else if (op == CMD_SET_SCISSORS) {
            for (uint64_t i = 0; i < q->x[1] && q->x[0] + i < 16; i++)
                if (q->x[0] + i == 0) memcpy(lsc, (const uint8_t *)x + i * 16, 16);
        } else if (op == CMD_BIND_VERTEX_ATTRIB) {
            lnattrib = (int)q->x[0] > 16 ? 16 : (int)q->x[0];
            memcpy(lattrib, x, (size_t)lnattrib * 4);
        } else if (op == CMD_BIND_VERTEX_STREAM) {
            lnstream = (int)q->x[0] > 16 ? 16 : (int)q->x[0];
            memcpy(lstream, x, (size_t)lnstream * 8);
        } else if (op == CMD_BIND_VERTEX_BUFFERS) {
            for (uint64_t i = 0; i < q->x[1] && q->x[0] + i < 16; i++)
                memcpy(&lvbuf[q->x[0] + i], (const uint8_t *)x + i * 16, 16);
        } else if (op == CMD_SET_TEXTURE_POOL) {
            ltpool = (NvnDescPool *)(uintptr_t)q->x[0];
        } else if (op == CMD_BIND_TEXTURES) {
            for (uint64_t i = 0; i < q->x[2] && q->x[1] + i < 32 && q->x[0] < 2; i++)
                memcpy(&ltex[q->x[0]][q->x[1] + i], (const uint8_t *)x + i * 8, 8);
        } else if (op == CMD_BIND_TEXTURES_DEFERRED) {
            if (rt_in_guest(q->x[3], q->x[2] * 8))
                for (uint64_t i = 0; i < q->x[2] && q->x[1] + i < 32 && q->x[0] < 2; i++)
                    memcpy(&ltex[q->x[0]][q->x[1] + i], (const uint8_t *)(uintptr_t)q->x[3] + i * 8, 8);
        } else if (op == CMD_BIND_UNIFORM_BUFFERS) {
            for (uint64_t i = 0; i < q->x[2] && q->x[1] + i < 18 && q->x[0] < 2; i++)
                memcpy(&lubuf[q->x[0]][q->x[1] + i], (const uint8_t *)x + i * 16, 16);
        } else if (op == CMD_UPDATE_UNIFORM_BUFFER) {
            ubuf_mutated = true;
        } else if (op == CMD_SET_RENDER_TARGETS) {
            if (!rt_matches_rec(q)) break;
        }
        q = (const CmdRec *)((const uint8_t *)q + q->size);
    }
    if (!first_draw) LDC_FAIL(LDC_REJ_NO_DRAW);

    uint32_t mode = (uint32_t)first_draw->x[0], count = (uint32_t)first_draw->x[2], inst = 1, vidx[6];
    if (first_draw->op == CMD_DRAW_ARRAYS) {
        uint32_t first = (uint32_t)first_draw->x[1];
        inst = (uint32_t)first_draw->x[4] ? (uint32_t)first_draw->x[4] : 1;
        if (inst != 1 || count < 3 || count > 6) LDC_FAIL(LDC_REJ_CNT_INST);
        for (uint32_t i = 0; i < count; i++) vidx[i] = first + i;
    } else {
        uint32_t itype = (uint32_t)first_draw->x[1];
        uint64_t iaddr = first_draw->x[3];
        int32_t base_vertex = (int32_t)first_draw->x[4];
        inst = (uint32_t)first_draw->x[6] ? (uint32_t)first_draw->x[6] : 1;
        if (inst != 1 || count < 3 || count > 6 || itype > 2 || !iaddr) LDC_FAIL(LDC_REJ_CNT_INST);
        uint32_t isz = itype == 0 ? 1u : itype == 1 ? 2u : 4u;
        uint64_t ibytes = (uint64_t)count * isz;
        if (!rt_in_guest(iaddr, ibytes)) LDC_FAIL(LDC_REJ_CNT_INST);
#ifdef __ANDROID__
        if (bcopy_npend && bcopy_pending(iaddr, iaddr + ibytes)) LDC_FAIL(LDC_REJ_CNT_INST);
#endif
        const uint8_t *ip = (const uint8_t *)(uintptr_t)iaddr;
        for (uint32_t i = 0; i < count; i++) {
            uint32_t raw;
            if (itype == 0) raw = ip[i];
            else if (itype == 1) { uint16_t u16; memcpy(&u16, ip + i * 2, 2); raw = u16; }
            else memcpy(&raw, ip + i * 4, 4);
            if (lprim_restart) {
                uint32_t rcmp = itype == 0 ? 0xFFu : itype == 1 ? (uint16_t)lrestart_idx : lrestart_idx;
                if (raw == rcmp) LDC_FAIL(LDC_REJ_CNT_INST);
            }
            int64_t vi = (int64_t)raw + (int64_t)base_vertex;
            if (vi < 0 || vi > 0x7FFFFFFFLL) LDC_FAIL(LDC_REJ_CNT_INST);
            vidx[i] = (uint32_t)vi;
        }
    }
    if (lpoly[2] == 1 || lms[0xC] != 0 || (lds[0] && has_d) || (lds[3] && has_s))
        LDC_FAIL(LDC_REJ_DS_POLY);  // wireframe / alpha-to-coverage / depth or stencil test

    Prog *pr = find_ready_program(lprog, lnattrib, lattrib, lds, lsm);
    if (!pr || !pr->vi || !pr->fi) LDC_FAIL(LDC_REJ_PROG_MISS);
    if (pr->fkey.fb_fetch_mask || pr->fi->fb_fetch_cand_mask || pr->fi->uses_discard)
        LDC_FAIL(LDC_REJ_FB_DISC);

    VsCovEnt cov;
    if (!vs_cov_lookup(pr, &cov)) LDC_FAIL(LDC_REJ_VS_COV);
    float ndc[6][2];
    if (cov.kind == VS_COV_VID_CONST) {
        for (uint32_t i = 0; i < count; i++) {
            if (vidx[i] >= 6) LDC_FAIL(LDC_REJ_VS_COV);
            const float *p = cov.vid_pos[vidx[i]];
            float w = p[3];
            if (!isfinite(w) || w <= 0.0f) LDC_FAIL(LDC_REJ_NDC);
            float zc = cov.depth_mode ? (p[2] + w) * 0.5f : p[2];
            if (!ldepth_clamp && (!isfinite(zc) || zc < 0.0f || zc > w)) LDC_FAIL(LDC_REJ_NDC);
            ndc[i][0] = p[0] / w;
            ndc[i][1] = p[1] / w;
        }
    } else if (cov.kind == VS_COV_ATTR0_AFFINE) {
        float xy[6][2];
        if (!read_vbuf_a0_xy_idx(lnattrib, lattrib, lnstream, lstream, lvbuf, vidx, count, xy))
            LDC_FAIL(LDC_REJ_VS_COV);
        float w = cov.cw;
        float zc = cov.depth_mode ? (cov.cz + w) * 0.5f : cov.cz;
        if (!ldepth_clamp && (!isfinite(zc) || zc < 0.0f || zc > w)) LDC_FAIL(LDC_REJ_NDC);
        for (uint32_t i = 0; i < count; i++) {
            ndc[i][0] = (xy[i][0] * cov.sx + cov.bx) / w;
            ndc[i][1] = (xy[i][1] * cov.sy + cov.by) / w;
        }
    } else LDC_FAIL(LDC_REJ_VS_COV);

    bool front_ccw = ((lpoly[1] == 1) != (pr->vkey.flip_y != 0)) != vk_flip_winding_on();
    if (!ndc_covers_fullscreen(mode, count, ndc, lpoly[0], front_ccw)) LDC_FAIL(LDC_REJ_NDC);

    // Exclude any slot whose texture/image is sampled by this draw (e.g. in-place feedback).
    const ShaderInfo *infos[2] = {pr->vi, pr->fi};
    for (int sg = 0; sg < 2; sg++) {
        for (int ti = 0; ti < infos[sg]->ntex && ti < 64; ti++) {
            if (infos[sg]->tex[ti].bindless && ubuf_mutated) LDC_FAIL(LDC_REJ_FEEDBACK);
            NvnTexEntry *e = shader_texture_entry_at(ltpool, lubuf[sg], ltex[sg], &infos[sg]->tex[ti]);
            if (!e || !e->tex) continue;
            for (uint32_t ci = 0; ci < pass_ncolor && ci < 8; ci++) {
                if ((cand & (1u << ci)) && (e->tex == st.rt.color[ci] || e->tex->addr == st.rt.color[ci]->addr))
                    cand &= ~(1u << ci);
            }
        }
    }
    if (!cand) LDC_FAIL(LDC_REJ_FEEDBACK);

    uint32_t applied = 0;
    for (uint32_t ci = 0; ci < pass_ncolor && ci < 8; ci++) {
        if (!(cand & (1u << ci))) continue;
        NvnTexture *t = st.rt.color[ci];
        if (lcolor_state[0] & (1u << ci)) continue;  // blending active on slot ci
        int nc = vk_format_components(rt_format(ci));
        uint32_t need_mask = nc >= 4 ? 0xFu : ((1u << nc) - 1u);
        if (((lch >> (ci * 4)) & need_mask) != need_mask) continue;
        if (((pr->fs_out_mask >> (ci * 4)) & need_mask) != need_mask) continue;
        if (lvp[2] <= 0.0f || lvp[3] <= 0.0f || lvp[0] > 0.0f || lvp[1] > 0.0f ||
            lvp[0] + lvp[2] < (float)t->width || lvp[1] + lvp[3] < (float)t->height)
            continue;
        if (lsc[2] <= 0 || lsc[3] <= 0 || lsc[0] > 0 || lsc[1] > 0 ||
            (int64_t)lsc[0] + lsc[2] < (int64_t)t->width || (int64_t)lsc[1] + lsc[3] < (int64_t)t->height)
            continue;
        ca[ci].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        stat_tile_load_dc++;
        applied++;
    }
    if (!applied && ldc_reject_log_on()) stat_ldc_rej[LDC_REJ_BLEND_MASK_VP]++;
#undef LDC_FAIL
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
    note_nonraster_write();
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
    note_nonraster_write();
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
    note_nonraster_write();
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
    // the destination's previous contents (or alias) are replaced whole; a destination that is itself the source of
    // aliases gets those resolved first
    alias_before_write(dst, d->aspect, "copy dst");
    src = alias_read(src);  // (a copy of an alias: of its source)
    s = src->backend;
    if (src == dst) return true;  // (copied back onto itself)
    if (naliases == (int)(sizeof aliases / sizeof aliases[0])) return false;
    if (revz_on() && src->format == 0x34 && dst->format == 0x34) d->is_revz = s->is_revz;
    aliases[naliases++] = (CopyAlias){src, dst, s->image, d->image, false};
    vk_view_gen++;
    stat_alias_made++;
    return true;
}

static uint64_t revz_stat_targets, revz_stat_vs_direct, revz_stat_vs_flip, revz_stat_fs_draws, revz_stat_cs_dispatches;

static bool revz_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("LARECOMP_REVZ");
        on = e && atoi(e) != 0;
    }
    return on != 0;
}

static bool revz_tex_is_revz(NvnTexture *t) {
    if (!revz_on() || !t || t->format != 0x34) return false;
    NvnTexture *at = alias_read(t);
    TexBackend *b = at->backend;
    if (!b) return false;
    if (b->is_revz) return true;
    if (at->width >= 640 && at->height >= 360) {
        b->is_revz = true;
        revz_stat_targets++;
        LOG("[revz] target %p %ux%u fmt=0x34 latched is_revz=1\n", (void *)at, at->width, at->height);
        return true;
    }
    return false;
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
    for (int i = nstale - 1; i >= 0; i--)  // a stale destination goes: nothing to do; its source goes: it catches up now
        if (stale[i].dst == t) stale[i] = stale[--nstale];
        else if (stale[i].src == t) { if (alias_valid(&stale[i])) { alias_copy(&stale[i], ((TexBackend *)stale[i].dst->backend)->aspect, "src freed"); stat_alias_late++; } stale[i] = stale[--nstale]; }
    if (naliases) alias_before_write(t, 0, "freed");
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
    bool writes = (st.ds[0] && st.ds[1]) || (st.ds[3] && ((st.stencil_mask[0] | st.stencil_mask[1]) & 0xFF));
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
    if (st.rt.depth && ((st.ds[0] && st.ds[1]) || (st.ds[3] && ((st.stencil_mask[0] | st.stencil_mask[1]) & 0xFF)))) w |= 1u << 8;
    return w;
}

static void resolve_feedback(Prog *pr, uint32_t draw_written, NvnTexEntry *const *frag_e, int nfrag_e) {
    nfeedback = 0;
    ninplace = 0;
    if (!st.rt.ncolor && !st.rt.depth) return;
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
    bool broke_here = false;
    ShaderInfo *infos[2] = {pr->vi, pr->fi};
    for (int sg = 0; sg < 2; sg++)
        for (int i = 0; i < infos[sg]->ntex; i++) {
            NvnTexEntry *e = (sg == 1 && frag_e && i < nfrag_e) ? frag_e[i] : shader_texture_entry(sg, &infos[sg]->tex[i]);
            if (!is_attachment_entry(e)) continue;
            NvnTexture *t = e->tex;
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
                if (!g_inplace_copy && bit && bit < 1u << 8 && AB("copy") != 1) {
                    // True hardware framebuffer fetch (subpassLoad + ROAA): reads current pixel directly from
                    // on-chip tile memory, ordered by rasterization-order attachment access. No pass break needed!
                    if (sg == 1 && i < 16 && (pr->fkey.fb_fetch_mask & (1u << i)) &&
                        !g_vk.dyn_render && g_vk.roaa_color && vk_roaa_for((uint32_t)st.rt.ncolor)) {
                        int att = pr->fkey.fb_fetch_att[i] & 7;
                        if (att < st.rt.ncolor && st.rt.color[att] == t) {
                            stat_feedback_reads++;
                            continue;
                        }
                    }
                    int si = -1;
                    for (int k = 0; k < 8; k++) if (snap_tex[k] == t) si = k;
                    if (si < 0 || !snap_ok[si]) {
                        static int inplace_nobreak = -1, inplace_barrier = -1;
                        if (inplace_nobreak < 0) {
                            const char *nb = getenv("LARECOMP_VK_INPLACE_NOBREAK");
                            inplace_nobreak = (nb ? atoi(nb) != 0 : 0) && !g_vk.dyn_render && vk_roaa_on();
                            inplace_barrier = env_flag("LARECOMP_VK_INPLACE_BARRIER", false);
                        }
                        bool nobreak = inplace_nobreak && vk_roaa_for((uint32_t)st.rt.ncolor);
                        if (in_pass && (!st.rt_dirty || broke_here) && (pass_written & bit)) {
                            if (!nobreak) {
                                if (!st.rt_dirty) st.rt_dirty = true, stat_inplace_breaks++, prof_dirty[0]++, broke_here = true;
                                break_hist_add(g_cur_fs_hash, (uint32_t)sg, (uint32_t)i, bit, t->format, (uint32_t)st.rt.ncolor, (draw_written & bit) != 0);
                            } else if (inplace_barrier && !broke_here) {
                                VkMemoryBarrier mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                                                      .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                                                      .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT};
                                vkCmdPipelineBarrier(vk_cmd(), VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                                     VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                                     VK_DEPENDENCY_BY_REGION_BIT, 1, &mb, 0, NULL, 0, NULL);
                            }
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
            if (!nosnap && si >= 0 && snap_ok[si] && existing) {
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
            note_nonraster_write();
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

// ================================================================== resource binding
static VkDescriptorBufferInfo ubo_span(VkSpan s, uint64_t size) {
    uint64_t max = g_vk.props.limits.maxUniformBufferRange;
    return (VkDescriptorBufferInfo){s.buf, s.off, size > max ? max : size};
}

// Per-submission shared all-zero UBO span: avoids per-draw copy_dedupe memcmp over zero-filled driver/unbound blocks.
static VkDescriptorBufferInfo ubo_zero_span(uint64_t size) {
    static struct { uint64_t seq, cap; VkSpan span; } uzero;
    if (size > 0x10000) {
        VkSpan s = vk_transient(size, 256);
        memset(s.ptr, 0, size);
        return ubo_span(s, size);
    }
    uint64_t seq = vk_pending_seq();
    if (uzero.seq != seq || uzero.cap < size) {
        uint64_t cap = size < 0x800 ? 0x800 : size;
        uzero.span = vk_transient(cap, 256);
        memset(uzero.span.ptr, 0, cap);
        uzero.seq = seq;
        uzero.cap = cap;
    }
    return ubo_span(uzero.span, size);
}

#ifdef __ANDROID__
// Constant buffers read in place (LARECOMP_UBO_DIRECT=1): with the guest heap placed in GPU memory (vk_heap_place) a
// constant buffer there can be bound as it is, at its offset in the heap buffer, instead of copied for every draw
// (~3 ms of a 60 fps frame in BOTW 1.8.2's world, ~8000 copies). Not the ones the game rewrites inside a command list
// (nvnCommandBufferUpdateUniformBuffer, about one per draw: a draw before the update must not see it, which only a
// copy keeps): their 256-byte blocks are marked when the update is recorded (cmdbuf.c), before the render thread
// translates that list, and stay copied.
enum { UBO_INLINE_SLOTS = 1 << 16 };
static _Atomic uint64_t ubo_inline[UBO_INLINE_SLOTS];  // block index + 1 (open addressing, never removed)
// (cbwin) beside each block, the bytes of it the updates wrote: first | end << 16 (the union of every update's)
static _Atomic uint32_t ubo_inline_span[UBO_INLINE_SLOTS];
static _Atomic uint32_t ubo_inline_gen;  // bumped when a block or its span grows (cbwin_rows' memo)
static int ubo_inline_slot(uint64_t blk) {  // its slot, -1 when not marked, -2 when the table is full
    for (uint32_t i = (uint32_t)(blk * 0x9E3779B97F4A7C15ull >> 48), n = 0; n < UBO_INLINE_SLOTS; i = (i + 1) & (UBO_INLINE_SLOTS - 1), n++) {
        uint64_t v = atomic_load_explicit(&ubo_inline[i], memory_order_acquire);
        if (!v) return -1;
        if (v == blk + 1) return (int)i;
    }
    return -2;
}
static bool ubo_inline_has(uint64_t blk) {
    return ubo_inline_slot(blk) != -1;  // (full: copy everything)
}
void vk_ubo_inline_mark(uint64_t addr, uint64_t size) {
    for (uint64_t blk = addr >> 8; size && blk <= (addr + size - 1) >> 8; blk++) {
        uint64_t lo = addr > blk << 8 ? addr - (blk << 8) : 0, hi = addr + size - (blk << 8);
        if (hi > 256) hi = 256;
        for (uint32_t i = (uint32_t)(blk * 0x9E3779B97F4A7C15ull >> 48), n = 0; n < UBO_INLINE_SLOTS; i = (i + 1) & (UBO_INLINE_SLOTS - 1), n++) {
            uint64_t v = atomic_load_explicit(&ubo_inline[i], memory_order_acquire);
            uint64_t z = 0;
            if (v != blk + 1 && !(!v && atomic_compare_exchange_strong(&ubo_inline[i], &z, blk + 1)) && z != blk + 1) continue;
            uint32_t s = atomic_load_explicit(&ubo_inline_span[i], memory_order_acquire), t;
            do {
                uint32_t a = s ? s & 0xFFFF : (uint32_t)lo, b = s ? s >> 16 : (uint32_t)hi;
                if (lo < a) a = (uint32_t)lo;
                if (hi > b) b = (uint32_t)hi;
                t = a | b << 16;
                if (t == s) break;
            } while (!atomic_compare_exchange_weak(&ubo_inline_span[i], &s, t));
            if (t != s) atomic_fetch_add(&ubo_inline_gen, 1);
            break;
        }
    }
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
// (#66) opt-in stretched 20:9 map (LARECOMP_WIDE_MAP=1); default 0 keeps the 2250x1080 map 1:1 unstretched
// (covers 94.8% of 20:9 width with exact marker/text alignment and zero oval distortion).
static bool wide_map_on(void) {
    static int on = -1;
    if (on < 0) on = getenv("LARECOMP_WIDE_MAP") && atoi(getenv("LARECOMP_WIDE_MAP")) != 0;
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

// Persistent compiler-constant (cb1) uniform cache: shader code_addr+const_offset is immutable per program load,
// so keeping it in device-visible persistent slabs eliminates per-submission GC_CONST transient copies (~10x/frame).
// LARECOMP_VK_PERSIST_CONST=0 disables.
#define CONST_TAB 4096
#define CONST_SLAB_SZ (2ull << 20)
#define CONST_SLABS 32
typedef struct { uint64_t addr, size, last_seq; uint8_t *copy; VkSpan span; int slab; } ConstEnt;
static ConstEnt const_tab[CONST_TAB];
static struct { VkBuffer buf; VmaAllocation mem; uint8_t *ptr; uint64_t used; bool noncoh; } const_slabs[CONST_SLABS];
static int const_nslabs;

static void const_cache_reset(void) {
    for (int i = 0; i < CONST_TAB; i++) free(const_tab[i].copy);
    memset(const_tab, 0, sizeof const_tab);
    for (int i = 0; i < const_nslabs; i++) vmaDestroyBuffer(g_vk.vma, const_slabs[i].buf, const_slabs[i].mem);
    memset(const_slabs, 0, sizeof const_slabs);
    const_nslabs = 0;
}

static bool const_slab_alloc(uint64_t size, VkSpan *out, int *slab_idx) {
    uint64_t al = g_vk.props.limits.minUniformBufferOffsetAlignment;
    if (al < 256) al = 256;
    for (int pass = 0; pass < 2; pass++) {
        if (const_nslabs > 0) {
            int idx = const_nslabs - 1;
            uint64_t off = (const_slabs[idx].used + al - 1) & ~(al - 1);
            if (off + size <= CONST_SLAB_SZ) {
                const_slabs[idx].used = off + size;
                *out = (VkSpan){const_slabs[idx].buf, off, const_slabs[idx].ptr + off};
                *slab_idx = idx;
                return true;
            }
        }
        if (const_nslabs >= CONST_SLABS) return false;
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = CONST_SLAB_SZ,
                                 .usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
                                      .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                                               VMA_ALLOCATION_CREATE_MAPPED_BIT};
        VmaAllocationInfo inf;
        VkBuffer buf;
        VmaAllocation mem;
        if (vmaCreateBuffer(g_vk.vma, &bi, &ai, &buf, &mem, &inf) != VK_SUCCESS || !inf.pMappedData) return false;
        VkMemoryPropertyFlags mf = 0;
        vmaGetMemoryTypeProperties(g_vk.vma, inf.memoryType, &mf);
        int idx = const_nslabs++;
        const_slabs[idx].buf = buf;
        const_slabs[idx].mem = mem;
        const_slabs[idx].ptr = inf.pMappedData;
        const_slabs[idx].used = 0;
        const_slabs[idx].noncoh = !(mf & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    }
    return false;
}

static bool const_cache_get_ex(uint64_t addr, uint64_t size, VkSpan *out, bool immutable) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("LARECOMP_VK_PERSIST_CONST"); on = !e || atoi(e) != 0; }
    static int imm_on = -1;
    if (imm_on < 0) { const char *e = getenv("LARECOMP_VK_CONST_MEMO"); imm_on = !e || atoi(e) != 0; }
    if (!on || !size || size > 65536) return false;
    const void *src = (const void *)(uintptr_t)addr;
    uint64_t h = (addr * 0x9E3779B97F4A7C15ull) ^ (size * 0xC2B2AE3D27D4EB4Full);
    uint32_t base = (uint32_t)(h ^ (h >> 32)) & (CONST_TAB - 1);
    uint64_t pend = vk_pending_seq();
    ConstEnt *slot = NULL;
    for (int p = 0; p < 8; p++) {
        ConstEnt *e = &const_tab[(base + p) & (CONST_TAB - 1)];
        if (e->addr == addr && e->size == size) {
            if ((immutable && imm_on) || !memcmp(e->copy, src, size)) { e->last_seq = pend; *out = e->span; return true; }
            slot = e;
            break;
        }
        if (!e->addr && !slot) slot = e;
    }
    if (!slot) return false;
    if (slot->addr == addr && slot->size == size && slot->copy && slot->span.ptr && slot->last_seq <= vk_completed_seq()) {
        memcpy(slot->span.ptr, src, size);
        if (const_slabs[slot->slab].noncoh)
            vmaFlushAllocation(g_vk.vma, const_slabs[slot->slab].mem, slot->span.off, size);
        memcpy(slot->copy, src, size);
        slot->last_seq = pend;
        *out = slot->span;
        return true;
    }
    VkSpan sp;
    int slab_idx = -1;
    if (!const_slab_alloc(size, &sp, &slab_idx)) return false;
    uint8_t *copy = slot->copy && slot->size == size ? slot->copy : malloc(size);
    if (!copy) return false;
    memcpy(sp.ptr, src, size);
    if (const_slabs[slab_idx].noncoh)
        vmaFlushAllocation(g_vk.vma, const_slabs[slab_idx].mem, sp.off, size);
    memcpy(copy, src, size);
    slot->addr = addr;
    slot->size = size;
    slot->last_seq = pend;
    slot->copy = copy;
    slot->span = sp;
    slot->slab = slab_idx;
    *out = sp;
    return true;
}

static __attribute__((unused)) bool const_cache_get(uint64_t addr, uint64_t size, VkSpan *out) {
    return const_cache_get_ex(addr, size, out, false);
}

#ifdef __ANDROID__
static bool ucache_lookup(uint64_t addr, uint64_t size, VkBuffer *buf, VkDeviceSize *off);
#endif

#ifdef __ANDROID__
static bool bcopy_ubo_patched(uint64_t addr, uint64_t size, VkDescriptorBufferInfo *out) {
    if (!bcopy_nupatch) return false;
    uint64_t pend = vk_pending_seq();
    uint64_t al = g_vk.props.limits.minUniformBufferOffsetAlignment;
    for (int i = bcopy_nupatch - 1; i >= 0; i--) {
        if (bcopy_upatch[i].seq != pend) continue;
        if (bcopy_upatch[i].addr <= addr && addr + size <= bcopy_upatch[i].addr + bcopy_upatch[i].size) {
            uint64_t off = bcopy_upatch[i].span.off + (addr - bcopy_upatch[i].addr);
            if (al && (off & (al - 1))) continue;
            *out = (VkDescriptorBufferInfo){bcopy_upatch[i].span.buf, off, size};
            return true;
        }
    }
    return false;
}
#endif

static bool ubo_direct(uint64_t addr, uint64_t size, VkDescriptorBufferInfo *out);
static void fd_note(int kind, uint64_t n);  // (LARECOMP_LOG_FRAMEDRAWS, below)

// TOTK's HUD out to the screen's edges (widescreen.c widescreen_hud_shift_143), by rows: a pane drawn right after one of
// the same shader and near it (a row of hearts, 40 of them reaching almost to the middle in the 100% save) moves as the
// first of its row did - by its own place, the hearts nearer the middle moved less and the row came apart.
// A pane reaching in towards the middle is part of a layout drawn about it, not of the HUD at the sides: the Quick
// Switch row (its slots at x -340 slide in to -190 - the left one sat apart, then jumped back), a quest banner's "Main
// Quest" header (600 wide at -320: away from its title), the material grids, wide dialog boxes. Only a pane whose
// inner edge is this far out (layout units) starts a moved row: LARECOMP_TOTK_HUD_INNER (0: by its centre, as before).
static float hud_inner_min(void) {
    static float v = -1.0f;
    if (v < 0.0f) {
        const char *e = getenv("LARECOMP_TOTK_HUD_INNER");
        v = e && *e ? (float)atof(e) : 400.0f;
        if (v < 0.0f) v = 0.0f;
    }
    return v;
}
// The panes drawn this frame and how far each moved: a text whose origin lies in one moves with it (the banner's header
// text with its bar), else by its own place as before
static struct { uint64_t frame; float l, r, d; } hud_recent[16];
static unsigned hud_recent_next;
static float hud_dx_143(float x, float w, float left) {  // (per shader: a heart's fill and frame may be drawn by turns)
    extern float widescreen_hud_shift_143(float x);
    static struct { uint64_t fs, frame; float x, d; } row[8];
    static unsigned next;
    uint64_t pf = renderer_present_count();
    int i = 0;
    while (i < 8 && row[i].fs != g_cur_fs_hash) i++;
    float d;
    if (i < 8 && row[i].frame == pf && fabsf(x - row[i].x) < 150.0f) d = row[i].d;
    else {
        float in = hud_inner_min();
        float inner = w > 0.0f ? fminf(fabsf(left), fabsf(left + w)) : fabsf(x);
        if (w > 0.0f && left < 0.0f && left + w > 0.0f) inner = 0.0f;  // (across the middle)
        d = in > 0.0f && w > 0.0f && inner < in ? 0.0f : widescreen_hud_shift_143(x);
    }
    if (i == 8) i = (int)(next++ & 7);
    row[i].fs = g_cur_fs_hash, row[i].frame = pf, row[i].x = x, row[i].d = d;
    if (w > 0.0f) {
        unsigned k = hud_recent_next++ & 15;
        hud_recent[k].frame = pf, hud_recent[k].l = left, hud_recent[k].r = left + w, hud_recent[k].d = d;
    }
    return d;
}
static float hud_text_dx_143(float x) {  // (x: the text's origin in layout units)
    if (hud_inner_min() > 0.0f) {
        uint64_t pf = renderer_present_count();
        for (unsigned j = 1; j <= 16; j++) {  // (the latest first)
            unsigned k = (hud_recent_next - j) & 15;
            if (hud_recent[k].frame == pf && x >= hud_recent[k].l && x <= hud_recent[k].r) return hud_recent[k].d;
        }
    }
    return hud_dx_143(x, 0.0f, 0.0f);
}
static VkDescriptorBufferInfo cbuf_info(int stage, ShaderInfo *si, int k, uint32_t gx, uint32_t gy, uint32_t gz) {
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
        if (compact && stage != 5 && size <= base) return ubo_zero_span(size);
        static struct { uint64_t seq, size; Range sbuf[16]; VkSpan span; } drv_sc[2];
        uint32_t ns = 0;
        uint64_t dseq = 0;
        if (compact && (stage == 0 || stage == 1)) {
            ns = (uint32_t)((size - base + 15) >> 4);
            if (ns > 16) ns = 16;
            dseq = vk_pending_seq();
            if (drv_sc[stage].seq == dseq && drv_sc[stage].size >= size &&
                !memcmp(drv_sc[stage].sbuf, st.sbuf[stage], ns * sizeof(Range)))
                return ubo_span(drv_sc[stage].span, size);
        }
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
        if (compact && (stage == 0 || stage == 1)) {
            VkSpan sp = vk_transient_copy(drv, size, 256);
            drv_sc[stage].seq = dseq;
            drv_sc[stage].size = size;
            memcpy(drv_sc[stage].sbuf, st.sbuf[stage], ns * sizeof(Range));
            drv_sc[stage].span = sp;
            return ubo_span(sp, size);
        }
        return ubo_span(copy_dedupe(stage == 5 ? DEDUPE_DRV_C : stage == 1 ? DEDUPE_DRV_F : DEDUPE_DRV_V, drv, size, 256), size);
    }
    if (k == 1) {  // compiler constants stored after the shader code
        NvnShaderStage *ss = &st.program->stages[stage];
        uint64_t size = ss->const_size ? ss->const_size : 16;
        if (size < si->cbuf_size[1]) size = si->cbuf_size[1];
        VkSpan csp;
        if (const_cache_get_ex(ss->code_addr + ss->const_offset, size, &csp, true)) return ubo_span(csp, size);
        return ubo_span(guest_copy(ss->code_addr + ss->const_offset, size, GC_CONST), size);  // (constant: shared per submission)
    }
    int idx = k - 3;  // cbuf_base
    Range r = (idx >= 0 && idx < 18) ? st.ubuf[stage][idx] : (Range){0, 0};
    uint64_t size = si->cbuf_size[k] ? si->cbuf_size[k] : 256;
    if (!r.addr) return ubo_zero_span(size);
    if ((si->cbuf_dynamic & (1u << k)) && r.size) size = r.size > 0x10000 ? 0x10000 : r.size;
    if (size > r.size && r.size) size = r.size;
    if (size < 16) size = 16;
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
    if (g_debug_frame && (pass_sx > 1.001f || pass_sy > 1.001f) && getenv("LARECOMP_SCAN_SIZES")) {
        // (diagnosis) LARECOMP_SCAN_SIZES=1 with LARECOMP_DEBUG_FRAME: in a scaled pass, every constant of every bound
        // buffer that equals a guest image size of the scene's chain or a tile/page size, or its reciprocal - the texel
        // grids a non-integer scene scale leaves behind (TOTK terrain seams, 2026-11-19). Once per fs/stage/cb/offset.
        static const float sizes[] = {1600, 896, 900, 800, 448, 450, 400, 224, 225, 200, 112, 100, 56, 260, 256, 5120, 2560, 1280, 640, 64, 128, 32};
        static uint64_t seen[4096];
        const float *f = (const float *)(uintptr_t)r.addr;
        uint64_t n = (size < 0x2000 ? size : 0x2000) / 4;
        for (uint64_t i = 0; i < n; i++) {
            float v = f[i];
            if (!(v > 0) || !isfinite(v)) continue;
            int hit = -1, rec = 0;
            for (int s = 0; s < (int)(sizeof sizes / sizeof *sizes) && hit < 0; s++) {
                if (v == sizes[s]) hit = s;
                else if (fabsf(v * sizes[s] - 1.0f) < 1e-5f) hit = s, rec = 1;
            }
            if (hit < 0 || (sizes[hit] <= 128 && !rec)) continue;  // (small integers alone: too common)
            uint64_t key = g_cur_fs_hash ^ ((uint64_t)stage << 60) ^ ((uint64_t)k << 52) ^ (i << 40);
            uint32_t sl = (uint32_t)(key * 0x9E3779B97F4A7C15ull >> 52);
            if (seen[sl] == key) continue;
            seen[sl] = key;
            uint64_t b = i & ~3ull;
            LOG("[scan] fs %016llx stage %d cb%d word %llu = %s%g | vec4 %g %g %g %g | pass s %.3f %.3f\n",
                (unsigned long long)g_cur_fs_hash, stage, k, (unsigned long long)i, rec ? "1/" : "", sizes[hit],
                b < n ? f[b] : 0, b + 1 < n ? f[b + 1] : 0, b + 2 < n ? f[b + 2] : 0, b + 3 < n ? f[b + 3] : 0, pass_sx, pass_sy);
        }
    }
    if (up_fix.sx > 0 && (stage == 0 || stage == 1)) {  // (a scaled scene's half-size upsample: up_fix - before the
        VkDescriptorBufferInfo d;                       //  in-place reads, which would bind the game's own values)
        if (stage == 0 ? up_patch(r.addr, size, &d) : up_patch_frag(r.addr, size, &d)) return d;
    }
    // snapshot: later CPU writes must not leak in. Shared by the draws of one submission binding the same range:
    // within a command list nothing writes guest memory (no inline UpdateUniformBuffer: that writes through below
    // and drops the shared copies).
    static int nonui_fast = -1;
    if (nonui_fast < 0) nonui_fast = env_flag("LARECOMP_CBUF_NONUI_FAST", true);
    if ((!nonui_fast || pass_is_out) && stage == 0 && idx == 0 && size >= 64) {
        // Widescreen: what the HUD's layouts draw through the widened camera moves out towards the screen's edge
        // (widescreen.c widescreen_hud_shift), in its own copy. nn::ui2d's panes: the layout camera's projection in
        // cb3[0..3], the pane's matrix in cb3[4..6] (its x at [4][3]); its text: one matrix, projection times the pane's,
        // whose origin (the text's start) shows where it is - its rows 0 plus a share of row 3 move it on the screen.
        extern float widescreen_hud_shift(float x);
        extern float widescreen_factor(void);
        extern bool widescreen_ui_centred(void);
        const float *f = (const float *)(uintptr_t)r.addr;
        {   // LARECOMP_LOG_UIPANE=1 (diagnosis): each fragment shader drawing into the final image, once: its first
            // vertex constants (the layout's projection rows, the pane's x)
            static int on = -1;
            if (on < 0) on = getenv("LARECOMP_LOG_UIPANE") != NULL;
            static uint64_t seen[256];
            static int nseen;
            if (on && nseen < 256) {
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
            if (lp && pf % lp == 0)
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
        if (g_game_version == 143 && size >= 0x80 && f[0] > 0 && f[1] == 0 &&
            f[2] == 0 && f[4] == 0 && f[12] == 0 && f[13] == 0 && f[14] == 0 && f[15] == 1.0f &&
            fabsf(fabsf(f[5]) / f[0] - 16.0f / 9.0f) < 0.01f) {
            extern bool widescreen_allowed(void);
            // The HUD (its texts are panes too: the clock, the coordinates): the minimap's disc - 288 units across at
            // 765, -360 - tells the minimap is on screen (widescreen.c widescreen_world_play), and with the on-screen
            // controls up the minimap group goes up to the top right (widescreen_hud_top: a pane's y, f[23], y up). Only
            // while that disc is drawn: a talk hides it, and its answers in that corner stay (BOTW's #200).
            extern float widescreen_hud_top(float x, float y);
            extern float widescreen_hud_top_x(float x, float y);
            extern void widescreen_minimap_seen(void);
            extern void widescreen_scope_seen(void);
            float dy = 0, dx_hud = 0;
            if (size >= 0x230) {
                if (g_cur_fs_hash == TOTK_MINIMAP_FS && f[19] > 600.0f && f[23] < -200.0f && f[132] > 200.0f) widescreen_minimap_seen();
                dy = widescreen_hud_top(f[19], f[23]);
                dx_hud = widescreen_hud_top_x(f[19], f[23]);
            }
            float g = widescreen_factor();
            if ((widescreen_allowed() && g > 1.001f) || dy != 0 || dx_hud != 0) {
                // Stage edits in L1-cached stack memory before one sequential write to Write-Combined transient ring
                // (avoids ARM64 WC read-modify-write stalls when patching UI projection/pane matrices).
                uint8_t stack_buf[1024];
                VkSpan c = {0};
                float *m = NULL;
                if (size <= sizeof stack_buf) {
                    memcpy(stack_buf, f, (size_t)size);
                    m = (float *)stack_buf;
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
                static uint64_t map_frame, map_clear_frame = ~0ull;
                uint64_t pf = renderer_present_count();
                bool is_map_terrain = size >= 0x230 && fabsf(f[132] - 2250.0f) < 0.5f && fabsf(f[133] - 1080.0f) < 0.5f &&
                                      fabsf(f[134] + 1125.0f) < 0.5f && fabsf(f[19]) < 1.0f;
                if (is_map_terrain) {
                    map_frame = pf;
                    if (!wide_map_on() && g > (2250.0f / 1920.0f) + 0.001f && map_clear_frame != pf &&
                        in_pass && pass_is_out && pass_ncolor > 0 && pass_w > 4 && pass_h > 0 &&
                        pass_color[0] != VK_FORMAT_UNDEFINED) {
                        map_clear_frame = pf;
                        uint32_t margin = (uint32_t)ceilf((pass_w - (float)pass_w * (2250.0f / 1920.0f) / g) * 0.5f) + 2u;
                        if (margin > pass_w / 2u) margin = pass_w / 2u;
                        VkClearAttachment ca = {
                            .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                            .colorAttachment = 0,
                            .clearValue.color.float32 = {0.0f, 0.0f, 0.0f, 1.0f}
                        };
                        VkClearRect cr[2] = {
                            {{{0, 0}, {margin, pass_h}}, 0, 1},
                            {{{(int32_t)(pass_w - margin), 0}, {margin, pass_h}}, 0, 1},
                        };
                        vkCmdClearAttachments(vk_cmd(), 1, &ca, 2, cr);
                    }
                }
                if (g > 1.001f && size >= 0x230 && fabsf(f[19] - 960.0f) < 1.0f && fabsf(f[132] - 710.0f) < 1.0f &&
                    fabsf(f[133] - 1080.0f) < 1.0f && fabsf(f[134] + 710.0f) < 1.0f)
                    g_totk_load_frame = pf;
                bool load_ui = g > 1.001f && g_totk_load_frame == pf;
                bool map = g > 1.001f && map_frame && pf - map_frame <= 1 && wide_map_on();
                bool full = size >= 0x230 && f[132] >= 1919.5f && fabsf(f[134] + f[132] * 0.5f) < 0.5f &&
                            (fabsf(f[19]) < 1.0f || f[132] * 0.5f - fabsf(f[19]) >= 959.5f) &&
                            (!is_map_terrain || wide_map_on());
                for (int i = 0; i < 4; i++) m[i] /= g;
                if (full) {
                    extern bool rt_movie_playing(void);
                    static int movie_stretch = -1;
                    if (movie_stretch < 0) movie_stretch = getenv("LARECOMP_MOVIE_STRETCH") != NULL;
                    if (movie_stretch || g_settings.aspect == ASPECT_STRETCH || !rt_movie_playing())
                        for (int i = 16; i < 20; i++) m[i] *= g;
                    else {
                        static int nlog;
                        if (nlog < 8) {
                            nlog++;
                            LOG("[movie] layout-wide pane kept 16:9: fs %016llx rect %.0fx%.0f\n", (unsigned long long)g_cur_fs_hash,
                                f[132], f[133]);
                        }
                    }
                } else if (map && size >= 0x230) {
                    bool past = fabsf(f[19]) < 1.0f && (f[134] < -960.5f || f[134] + f[132] > 960.5f);
                    if (past) for (int i = 16; i < 20; i++) m[i] *= g;
                    else m[19] = fabsf(f[19]) <= 960.0f ? f[19] * g : f[19] + copysignf(960.0f * (g - 1), f[19]);
                } else if (map) {
                    m[3] = f[3];  // (text: its origin where the spread layout puts it)
                } else if (load_ui) {
                    if (size >= 0x230) {
                        if (f[19] > 240.0f) m[19] += 960.0f * (g - 1.0f);
                    } else if (f[3] > 0.25f) {
                        m[3] += (g - 1.0f) / g;
                    }
                } else if (size >= 0x230 && g > 1.001f) {
                    // TOTK Purah Pad Scope (zoom): keep the 4 circular aperture quadrants (1364x540 + 556x540) and
                    // 4 outer mask panes (1557x243 + 363x837) UNSTRETCHED (1:1 circular aperture, zero oval distortion).
                    // Instead, clear the exposed 20:9 side strips outside +-960 with the exact Scope navy-black fill
                    // (#0B131E) via vkCmdClearAttachments before the first mask draw, and push the unstretched Zonai
                    // stone border strips (h=1080, x=+-960) flush to +-960*g for a true native 20:9 Scope frame.
                    static uint64_t scope_frame = ~0ull;
                    uint64_t pf = renderer_present_count();
                    bool scope_mask = fabsf(f[19]) < 1.0f && (
                        (fabsf(f[133] - 540.0f) < 1.0f && (
                            (fabsf(f[132] - 1364.0f) < 1.0f && (fabsf(f[134] + 960.0f) < 1.0f || fabsf(f[134] + 404.0f) < 1.0f)) ||
                            (fabsf(f[132] - 556.0f) < 1.0f && (fabsf(f[134] - 404.0f) < 1.0f || fabsf(f[134] + 960.0f) < 1.0f)))) ||
                        (fabsf(f[132] - 1557.0f) < 1.0f && fabsf(f[133] - 243.0f) < 1.0f) ||
                        (fabsf(f[132] - 363.0f) < 1.0f && fabsf(f[133] - 837.0f) < 1.0f));
                    if (scope_mask) {
                        if (scope_frame != pf) {
                            scope_frame = pf;
                            widescreen_scope_seen();
                            if (in_pass && pass_is_out && pass_ncolor > 0 && pass_w > 4 && pass_h > 0 &&
                                pass_color[0] != VK_FORMAT_UNDEFINED) {
                                uint32_t margin = (uint32_t)ceilf((pass_w - (float)pass_w / g) * 0.5f) + 2u;
                                if (margin > pass_w / 2u) margin = pass_w / 2u;
                                // TOTK's 1920x1080 output target (fmt 0x3f -> B10G11R11_UFLOAT / linear HDR, or SRGB)
                                // is in linear light before final sRGB encode; only plain 8-bit UNORM takes encoded bytes.
                                // Target display RGB (7, 14, 23) matches the outer Scope mask at +-960 with zero seam.
                                bool linear = pass_color[0] != VK_FORMAT_R8G8B8A8_UNORM &&
                                              pass_color[0] != VK_FORMAT_B8G8R8A8_UNORM;
                                VkClearAttachment ca = {
                                    .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                                    .colorAttachment = 0,
                                    .clearValue.color.float32 = {
                                        linear ? 0.002125f : 7.0f / 255.0f,
                                        linear ? 0.004391f : 14.0f / 255.0f,
                                        linear ? 0.008568f : 23.0f / 255.0f,
                                        1.0f
                                    }
                                };
                                VkClearRect cr[2] = {
                                    {{{0, 0}, {margin, pass_h}}, 0, 1},
                                    {{{(int32_t)(pass_w - margin), 0}, {margin, pass_h}}, 0, 1},
                                };
                                vkCmdClearAttachments(vk_cmd(), 1, &ca, 2, cr);
                            }
                        }
                    } else if (scope_frame == pf && fabsf(f[133] - 1080.0f) < 1.0f &&
                               ((fabsf(f[19] + 960.0f) < 1.0f && f[132] > 0.0f && f[132] <= 260.0f) ||
                                (fabsf(f[19] - 960.0f) < 1.0f && f[132] > 0.0f && f[132] <= 260.0f))) {
                        m[19] *= g;
                    } else if (f[19] < -200.0f && f[19] + f[134] < -960.5f &&
                               f[19] + f[134] + f[132] < -100.0f &&
                               f[133] > 0.0f && f[133] <= 120.0f && fabsf(f[16] - 1.0f) < 0.01f) {
                        // Left-bezel-docked slide-in banners (e.g. Quick Switch "By type / Sort (Y)"
                        // rect 655x76 + 650x8 borders + 8x72 left cap at x=-670, left=-997.5): extend
                        // left tail to -960*g so it docks cleanly to the 20:9 left edge while keeping
                        // the right end & text aligned and clear of the left virtual joystick.
                        float pad = 960.0f * (g - 1.0f);
                        if (f[132] >= 200.0f) {
                            m[132] += pad;
                            m[134] -= pad;
                        } else if (f[132] <= 32.0f) {
                            m[134] -= pad;
                        }
                    } else if (dx_hud == 0) {
                        float d = hud_dx_143(f[19], f[132], f[19] + f[134]);
                        m[19] += d;
                        static int hlog = -1;
                        if (hlog < 0) hlog = getenv("LARECOMP_LOG_HUDSHIFT") != NULL;
                        if (hlog) {  // (each pane shape once: shader, place, size)
                            static uint64_t seen[4096];
                            uint64_t key = g_cur_fs_hash ^ ((uint64_t)(int)f[19] << 20) ^ ((uint64_t)(int)f[23] << 34) ^
                                           ((uint64_t)(int)f[132] << 8) ^ ((uint64_t)(int)f[133] << 46) ^ 1;
                            uint64_t *s = &seen[(key * 0x9e3779b97f4a7c15ull) >> 52];
                            if (*s != key) {
                                *s = key;
                                LOG("[hudshift] frame %llu fs %016llx x %.1f y %.1f size %.0fx%.0f off %.1f %.1f d %.1f\n",
                                    (unsigned long long)renderer_present_count(), (unsigned long long)g_cur_fs_hash,
                                    f[19], f[23], f[132], f[133], f[134], f[135], d);
                            }
                        }
                    }
                } else if (dx_hud == 0 && g > 1.001f) {  // (the HUD out to the screen's edges while playing: widescreen_hud_shift_143)
                    m[3] += hud_text_dx_143(f[3] * 960.0f) / (960.0f * g);  // (text: its origin, in NDC)
                }
                m[19] += dx_hud;
                m[23] += dy;
                if (!c.ptr) c = vk_transient_copy(stack_buf, size, 256);
                return ubo_span(c, size);
            }
        }
        // TOTK 1.4.3 blurred text drop-shadow quad (fs 7234786660b77508, size 0x100): its 4x4 NDC transform sits
        // at f[8..23] instead of f[0..15] (row 0 = f[8..11] X, row 1 = f[12..15] Y, row 3 = 0 0 0 1). Narrow its X
        // row by g so blurred drop shadows align 1:1 directly behind their 16:9-narrowed text on 20:9 displays.
        if (g_game_version == 143 && g_cur_fs_hash == 0x7234786660b77508ull && size >= 0x60 &&
            f[12] == 0.0f && f[13] > 0.0f && f[13] < 1.9f && f[14] == 0.0f &&
            f[20] == 0.0f && f[21] == 0.0f && f[22] == 0.0f && f[23] == 1.0f) {
            extern bool widescreen_allowed(void);
            float g = widescreen_factor();
            if (widescreen_allowed() && g > 1.001f) {
                bool load_shadow = g_totk_load_frame == renderer_present_count() && f[11] > 0.25f;
                uint8_t stack_buf[512];
                VkSpan c = {0};
                float *m = NULL;
                if (size <= sizeof stack_buf) {
                    memcpy(stack_buf, f, (size_t)size);
                    m = (float *)stack_buf;
                } else {
                    c = vk_transient_copy(f, size, 256);
                    m = (float *)c.ptr;
                }
                for (int i = 8; i < 12; i++) m[i] /= g;
                if (load_shadow) m[11] += (g - 1.0f) / g;
                if (!c.ptr) c = vk_transient_copy(stack_buf, size, 256);
                return ubo_span(c, size);
            }
        }
        if (widescreen_ui_centred() && f[12] == 0 && f[13] == 0 && f[14] == -1.0f &&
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
    {
        VkDescriptorBufferInfo d;
        if (bcopy_ubo_patched(r.addr, size, &d)) return d;
        if (ubo_direct(r.addr, size, &d)) return d;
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
#ifdef __ANDROID__
    VkBuffer ub = VK_NULL_HANDLE;
    VkDeviceSize uo = 0;
    if (!dk && ucache_lookup(r.addr, size, &ub, &uo)) return ubo_span((VkSpan){ub, uo, NULL}, size);
    {
        static int ubo_hot_on = -1;
        if (ubo_hot_on < 0) ubo_hot_on = getenv("LARECOMP_LOG_UBO_HOT") && atoi(getenv("LARECOMP_LOG_UBO_HOT"));
        if (ubo_hot_on) {
            typedef struct {
                uint64_t mb, bytes, count, min_addr, max_end;
                uint32_t stg_mask, cb_mask, dk_mask;
            } UboBucket;
            static UboBucket bk[64];
            static int nbk;
            static uint64_t last_f = ~0ull, tot_bytes, tot_cnt, ov_bytes, ov_cnt;
            uint64_t mb = r.addr >> 20;
            int idx_b = -1;
            for (int i = 0; i < nbk; i++) {
                if (bk[i].mb == mb) { idx_b = i; break; }
            }
            if (idx_b < 0 && nbk < 64) {
                idx_b = nbk++;
                bk[idx_b] = (UboBucket){.mb = mb, .min_addr = r.addr, .max_end = r.addr + size};
            }
            if (idx_b >= 0) {
                UboBucket *b = &bk[idx_b];
                b->bytes += size;
                b->count++;
                if (r.addr < b->min_addr) b->min_addr = r.addr;
                if (r.addr + size > b->max_end) b->max_end = r.addr + size;
                if (stage < 32) b->stg_mask |= 1u << stage;
                if (k < 32) b->cb_mask |= 1u << k;
                b->dk_mask |= 1u << (dk & 1);
            } else {
                ov_bytes += size;
                ov_cnt++;
            }
            tot_bytes += size;
            tot_cnt++;
            uint64_t f = renderer_present_count();
            if (last_f == ~0ull) last_f = f;
            else if (f - last_f >= 240) {
                LOG("[ubo-hot] frame %llu (+%llu f): total %.2f MB (%llu copies) across %d 1MiB buckets (ov %.2f MB/%llu):\n",
                    (unsigned long long)f, (unsigned long long)(f - last_f), (double)tot_bytes / (1024.0 * 1024.0),
                    (unsigned long long)tot_cnt, nbk, (double)ov_bytes / (1024.0 * 1024.0), (unsigned long long)ov_cnt);
                for (int top = 0; top < 8 && top < nbk; top++) {
                    int best = top;
                    for (int j = top + 1; j < nbk; j++)
                        if (bk[j].bytes > bk[best].bytes) best = j;
                    if (best != top) { UboBucket tmp = bk[top]; bk[top] = bk[best]; bk[best] = tmp; }
                    const UboBucket *b = &bk[top];
                    uint32_t pf = nvn_pool_flags_at(b->min_addr, 4096);
                    LOG("[ubo-hot]   #%d mb=%#llx range=%llx..%llx %.2f MB (%llu copies, avg %.0f B) stg=%#x cb=%#x dk=%#x pf=%#x\n",
                        top, (unsigned long long)(b->mb << 20), (unsigned long long)b->min_addr,
                        (unsigned long long)b->max_end, (double)b->bytes / (1024.0 * 1024.0),
                        (unsigned long long)b->count, b->count ? (double)b->bytes / (double)b->count : 0.0,
                        b->stg_mask, b->cb_mask, b->dk_mask, pf);
                }
                nbk = 0;
                tot_bytes = tot_cnt = ov_bytes = ov_cnt = 0;
                last_f = f;
            }
        }
    }
#endif
    return ubo_span(guest_copy(r.addr, size, GC_UBO), size);
}

// Global memory (shader LDG/STG, maxwell_gmem_base = HEAP_BASE): the guest heap imported as a GPU buffer
// (VK_EXT_external_memory_host), zero-copy like metal.m's g_guest_buffer, so compute results land in guest
// memory. The import pins its pages, so it covers only the heap the game set up (SetHeapSize), made on first use.
// LARECOMP_VK_NO_GMEM=1: no import, reads return zero.
static VkBuffer gmem_buf;
static VkDeviceMemory gmem_mem;
static uint64_t gmem_size;
#ifdef __ANDROID__
static bool gmem_file;    // (placed through a shared file / the driver's map moved: Driver compatibility's heap_file)
static bool gmem_placed;  // (gmem_buf is the guest heap itself, usable as a uniform buffer: vk_heap_place)
#endif

// The heap in blocks (vk_heap_place, LARECOMP_VK_MEMFD_AHB=3: an Android hardware buffer per block, as Swap2-Native's
// pools - the POCO's gralloc refused one 2 GB buffer, and a Mali's has never been asked): each block its own VkBuffer
// and memory, mapped at its place in the heap. Shaders reach them by pointer (translate.c maxwell_gmem_chunk_shift);
// whatever else bound the heap buffer at a heap offset asks heap_at for the block, and a range across two blocks goes
// the other way (a copy). gmem_buf is then block 0's. hch_size 0: one buffer, gmem_buf, as before.
#define HCH_MAX 16
static struct { VkBuffer buf; VkDeviceMemory mem; uint64_t size; } hch[HCH_MAX];
static int hch_n;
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
static bool mali_gpu_buffer_copy(uint64_t src, uint64_t dst, uint64_t size);
static bool gpu_buffer_copy(uint64_t src, uint64_t dst, uint64_t size) {
    static int on = -1;
    if (on < 0) on = !getenv("LARECOMP_VK_GPU_BUFCOPY") || atoi(getenv("LARECOMP_VK_GPU_BUFCOPY"));
    bcopy_done_at = 0;  // (below: the GPU's progress asked afresh - an old answer would send the copy to the CPU's wait)
    if (bcopy_npend >= BCOPY_PEND) bcopy_pending(0, 0);  // (full: the done ones dropped first)
    if (!on || AB("bufcopy") == 0 || !size || bcopy_npend >= BCOPY_PEND) return false;
    if (bcopy_is_hot_dst(dst, size)) return false;
    if (!gmem_placed) return mali_gpu_buffer_copy(src, dst, size);
    uint64_t max_sz = gmem_mali_bda ? 65536 : 4096;
    if (size > max_sz) return false;
    if (src < HEAP_BASE || src + size > HEAP_BASE + gmem_size || dst < HEAP_BASE || dst + size > HEAP_BASE + gmem_size) return false;
    if (src < dst + size && dst < src + size) return false;
    if (bcopy_pending(src, src + size)) return false;
    VkBuffer sb, db;
    VkDeviceSize so, dof;
    if (!heap_at(src - HEAP_BASE, size, &sb, &so) || !heap_at(dst - HEAP_BASE, size, &db, &dof)) return false;  // (across blocks)
    if (gmem_mali_bda) mali_gpu_read_note(src - HEAP_BASE, size);
    vk_end_pass();
    VkCommandBuffer cb = vk_cmd();
    bufcopy_barrier(cb, true);
    VkBufferCopy c = {so, dof, size};
    vkCmdCopyBuffer(cb, sb, db, 1, &c);
    bufcopy_barrier(cb, false);
    note_nonraster_write();
    if (hch_size) vc_mark_gpu(dst - HEAP_BASE, dst + size - HEAP_BASE);
    uint64_t pend = vk_pending_seq();
    bcopy_pend[bcopy_npend].lo = dst; bcopy_pend[bcopy_npend].hi = dst + size;
    bcopy_pend[bcopy_npend++].seq = pend;
    if (mali_inv_mode() >= 1) mali_inv_queue(dst - HEAP_BASE, size, pend);
    guest_copy_invalidate(dst, dst + size);
    return true;
}

bool vk_mali_bda_active(void);
static bool sync_lag_active(void) {
    static int sl_env = -2;
    if (sl_env == -2) sl_env = getenv("LARECOMP_SYNC_LAG") ? atoi(getenv("LARECOMP_SYNC_LAG")) : -1;
    return sl_env >= 0 ? sl_env > 0 : g_settings.sync_lag;
}
static bool synclag_vamm_copy_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("LARECOMP_SYNCLAG_VAMM_COPY");
        on = e ? atoi(e) != 0 : 1;
    }
    return on && sync_lag_active();
}

static bool ubo_direct(uint64_t addr, uint64_t size, VkDescriptorBufferInfo *out) {
    // (its own "read" flag: unset, on stays -1 - the auto choice - and `on < 0` as the test read the environment again
    // on every draw: getenv + strncmp were ~15% of the render thread, the 40 fps limit, Find X8 simpleperf 2026-11-19)
    static int on = -1, static_on = -1, ring_on = -1;
    static bool on_read;
    if (!on_read) {
        const char *e = getenv("LARECOMP_UBO_DIRECT");
        on = e ? (atoi(e) != 0 ? 1 : 0) : -1;
        static_on = env_flag("LARECOMP_UBO_DIRECT_STATIC", false);  // TOTK puts 0 UBOs in CPU_NO_ACCESS pools; opt-in via =1
        ring_on = env_flag("LARECOMP_UBO_RING_DIRECT", true);
        on_read = true;
    }
    if (!gmem_placed || !gmem_buf || !size) return false;
    bool sl_on = sync_lag_active();
    extern int vk_ab(const char *what);
    int ab_ubo = AB("ubo");
    bool en = on == 1 || (on < 0 && gmem_mali_bda && !sl_on) || ab_ubo == 1;
    bool static_try = !en && on != 0 && ab_ubo != 0 && gmem_mali_bda && sl_on && static_on;
    extern bool rt_totk_dyn_ubo_ring_safe(uint64_t addr, uint64_t size);
    bool ring_try = !en && on != 0 && ab_ubo != 0 && gmem_mali_bda && sl_on && ring_on &&
                    rt_totk_dyn_ubo_ring_safe(addr, size);
    if ((!en && !static_try && !ring_try) || addr < HEAP_BASE || size > gmem_size ||
        addr - HEAP_BASE > gmem_size - size)
        return false;
    uint64_t off = addr - HEAP_BASE;
    if ((off & (g_vk.props.limits.minUniformBufferOffsetAlignment - 1)) || size > g_vk.props.limits.maxUniformBufferRange)
        return false;
    if (!ring_try) {
        static struct { uint64_t addr, size; uint32_t gen; uint8_t has; } ubo_in_memo[256];
        uint32_t gen = atomic_load_explicit(&ubo_inline_gen, memory_order_acquire);
        uint32_t mh = (uint32_t)(((addr >> 4) ^ size * 31) * 0x9E3779B97F4A7C15ull >> 56);
        if (ubo_in_memo[mh].addr == addr && ubo_in_memo[mh].size == size && ubo_in_memo[mh].gen == gen) {
            if (ubo_in_memo[mh].has) return false;
        } else {
            uint8_t has = 0;
            for (uint64_t blk = addr >> 8; blk <= (addr + size - 1) >> 8; blk++)
                if (ubo_inline_has(blk)) { has = 1; break; }
            ubo_in_memo[mh].addr = addr;
            ubo_in_memo[mh].size = size;
            ubo_in_memo[mh].gen = gen;
            ubo_in_memo[mh].has = has;
            if (has) return false;
        }
    }
    bool gpu_only_pool = false;
    if (!ring_try && static_try) {
        static struct { uint64_t addr, size; uint32_t pgen, pflags; bool valid; } ubo_pool_memo[256];
        uint32_t pgen = nvn_pool_table_generation();
        uint32_t mh = (uint32_t)(((addr >> 4) ^ size * 31) * 0x9E3779B97F4A7C15ull >> 56);
        uint32_t pflags;
        if (ubo_pool_memo[mh].valid && ubo_pool_memo[mh].addr == addr && ubo_pool_memo[mh].size == size &&
            ubo_pool_memo[mh].pgen == pgen) {
            pflags = ubo_pool_memo[mh].pflags;
        } else {
            uint32_t snap_gen = 0;
            pflags = nvn_pool_flags_at_gen(addr, size, &snap_gen);
            ubo_pool_memo[mh].addr = addr;
            ubo_pool_memo[mh].size = size;
            ubo_pool_memo[mh].pgen = snap_gen;
            ubo_pool_memo[mh].pflags = pflags;
            ubo_pool_memo[mh].valid = true;
        }
        if ((pflags & NVN_POOL_FLAG_CPU_MASK) != NVN_POOL_FLAG_CPU_NO_ACCESS) return false;
        gpu_only_pool = true;
    }
    // GPU-only (CPU_NO_ACCESS) pools have no direct CPU writes and inline/copy writes already note GPU reads.
    if (gmem_mali_bda && !gpu_only_pool) mali_gpu_read_note_cpu_only(off, size);
    VkBuffer hb;
    VkDeviceSize ho;
    if (!heap_at(off, size, &hb, &ho)) return false;
    if (gpu_only_pool) stat_ubo_static_hits++;
    else if (ring_try) stat_ubo_ring_hits++;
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
    *out = (VkDescriptorBufferInfo){hb, ho, size};
    return true;
}
static bool gmem_placed_(void) { return gmem_placed; }
static uint64_t cbwin_row_(uint64_t addr, uint64_t size) { return cbwin_rows(addr, size); }
#endif

static bool gmem_import(uint64_t size) {
    PFN_vkGetMemoryHostPointerPropertiesEXT props =
        (PFN_vkGetMemoryHostPointerPropertiesEXT)vkGetDeviceProcAddr(g_vk.dev, "vkGetMemoryHostPointerPropertiesEXT");
    VkMemoryHostPointerPropertiesEXT mp = {.sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    if (!props || props(g_vk.dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, (void *)(uintptr_t)HEAP_BASE, &mp) != VK_SUCCESS ||
        !mp.memoryTypeBits)
        return false;
    VkImportMemoryHostPointerInfoEXT imp = {.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
                                            .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
                                            .pHostPointer = (void *)(uintptr_t)HEAP_BASE};
    VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &imp, .allocationSize = size,
                               .memoryTypeIndex = (uint32_t)__builtin_ctz(mp.memoryTypeBits)};
    VkDeviceMemory mem;
    if (vkAllocateMemory(g_vk.dev, &ai, NULL, &mem) != VK_SUCCESS) return false;
    VkExternalMemoryBufferCreateInfo eb = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
                                           .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT};
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &eb, .size = size,
                             .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                      VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT};
    VkBuffer buf;
    if (vkCreateBuffer(g_vk.dev, &bi, NULL, &buf) != VK_SUCCESS) { vkFreeMemory(g_vk.dev, mem, NULL); return false; }
    vkBindBufferMemory(g_vk.dev, buf, mem, 0);
    if (gmem_buf) {  // the heap grew: the old import may still be in use by submitted work
        vk_rp_drain();  // (and by packets the replay thread hasn't recorded yet: replay.h)
        vk_wait_seq(submit_seq);
        vkDestroyBuffer(g_vk.dev, gmem_buf, NULL);
        vkFreeMemory(g_vk.dev, gmem_mem, NULL);
    }
    gmem_buf = buf;
    gmem_mem = mem;
    gmem_size = size;
    LOG("[vk] guest heap imported for shader global memory: %llu MB\n", (unsigned long long)(size >> 20));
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
static bool gaddr_write(uint64_t a, uint64_t base, uint64_t size);

// Turnip (VK_EXT_map_memory_placed): the guest heap *is* GPU memory. When the game sets its heap size (kernel.c
// SetHeapSize, before it writes there), host-visible device memory is mapped over the heap's range at HEAP_BASE itself
// (replacing the window's anonymous pages) and becomes the global memory buffer: shaders read and write the guest's
// own bytes, as with the desktop's import - no CPU copies (gcopy_prepare), and what a compute pass writes the next
// draw reads (the game's lighting: lights listed by compute, read by the fragment shaders). Freed on reset (vkFreeMemory
// unmaps it; runtime/main.c then remaps the whole window). LARECOMP_VK_NO_PLACED=1: off (CPU copies).
bool vk_heap_file_possible(void) { return g_vk.mem_fd; }  // (the start screen's Driver compatibility)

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

// The heap through an exported file asked for (the setting, or LARECOMP_VK_MEMFD) and possible here (vk_heap_place)
// Not with RADV unless forced: on the Xclipse 530 / 540 its exported memory, mapped at the heap's address, took a SIGBUS
// at the game's first access (its first malloc, atomics on that memory: #234, #383, #387); the setting is ignored there
// and said so, and CPU copies run (as they did with RADV and the setting off, #393).
bool vk_heap_file_asked(void) {
    const char *e = getenv("LARECOMP_VK_MEMFD");
    extern bool vk_driver_is_radv(void);
    if (!e && g_settings.heap_file && g_vk.mem_fd && vk_driver_is_radv()) {
        static int told;
        if (!told++) LOG("[vk] game memory through a shared file: on in the settings, but not with RADV (the game crashed at "
                         "its first access to it) - shader global memory through CPU copies\n");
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
#define NOT_PLACED() (gcopy_mode ? (plat_write_tracking_enable(ALIAS_BASE, ALIAS_BASE + ALIAS_SIZE), plat_write_tracking_enable(HEAP_BASE, HEAP_BASE + HEAP_MAX)) : (void)0, false)
    // Without placed maps, the same through an exported file (VK_KHR_external_memory_fd, a dma-buf) mapped at the heap's
    // address by mmap (BOTWRecompAndroid ed53b68, after legendszaonandroid's VULKAN_BACKEND.md, MIT; memfd_probe.c tests
    // it): Mali and Xclipse have neither the placed map nor the import, and their CPU copies with write tracking upload
    // hundreds of MB a frame (issues #13 #17 #19 #20). Off unless the start screen's Driver compatibility turns it on
    // (g_settings.heap_file); LARECOMP_VK_MEMFD=1 / 0: on / off whatever the setting. It wins over the placed map, and
    // LARECOMP_VK_NO_PLACED=1 then turns off only that one - with the alias region (alias_memory.c) and the pointer to
    // the heap (g_vk.bda, below) that come with it, as on a Mali.
    extern bool vk_heap_file_asked(void);
    bool memfd = vk_heap_file_asked(), no_placed = getenv("LARECOMP_VK_NO_PLACED") != NULL;
    if (g_settings.heap_file && !g_vk.mem_fd)
        LOG("[vk] shared-file memory unavailable: driver has no VK_KHR_external_memory_fd; using CPU copies\n");
    if (!memfd && (!g_vk.map_placed || no_placed)) return NOT_PLACED();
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
        if (!gmem_bda || !gaddr_write(gmem_bda, HEAP_BASE, HEAP_MAX)) {  // (no table for the shaders: none of it)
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
            if (vc_alias_on()) plat_write_tracking_enable(ALIAS_BASE, ALIAS_BASE + ALIAS_SIZE);
            if (!e || atoi(e)) plat_write_tracking_enable(HEAP_BASE, HEAP_BASE + HEAP_MAX);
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
    gmem_placed = true;
    gmem_file = memfd;
    gcopy_mode = false;
    gmem_bda = 0;
    if (bda && gmem_bda_wanted(size)) {
        VkBufferDeviceAddressInfo di = {.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = buf};
        uint64_t a = vkGetBufferDeviceAddress(g_vk.dev, &di);
        if (a && gaddr_write(a, HEAP_BASE, HEAP_MAX)) gmem_bda = a;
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
    if (gmem_mali_bda)
        return "\n\nThe GPU ran out of memory. Retry with LARECOMP_MALI_BDA_HEAP=0 to revert to CPU heap copies.";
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

// The heap's device address, guest base and size for the shaders (binding GMEM_BUFFER_INDEX:
// GHeapAddr { uvec2 a; uvec2 base; uvec2 size; }), in a small buffer of its own that lives as long as the device:
// a reset's or ASLR relocation's new heap only rewrites it so translated BDA shaders stay ASLR-invariant
static VkBuffer gaddr_buf;
static VmaAllocation gaddr_mem;
static bool gaddr_write(uint64_t a, uint64_t base, uint64_t size) {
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
    if (hch_size) {  // (the heap in blocks: block k's address less k blocks, so a heap-relative index reaches it; translate.c)
        for (int k = 0; k < HCH_MAX; k++) {
            int j = k < hch_n ? k : hch_n - 1;  // (past the heap's end: the last block's, as one buffer would)
            VkBufferDeviceAddressInfo di = {.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = hch[j].buf};
            uint64_t b = vkGetBufferDeviceAddress(g_vk.dev, &di);
            if (!b) return false;
            b -= (uint64_t)j * hch_size;
            ptr[k * 2] = (uint32_t)b;
            ptr[k * 2 + 1] = (uint32_t)(b >> 32);
        }
        ptr[32] = (uint32_t)base;
        ptr[33] = (uint32_t)(base >> 32);
        ptr[34] = (uint32_t)size;
        ptr[35] = (uint32_t)(size >> 32);
    } else {
        ptr[0] = (uint32_t)a;
        ptr[1] = (uint32_t)(a >> 32);
        ptr[2] = (uint32_t)base;
        ptr[3] = (uint32_t)(base >> 32);
        ptr[4] = (uint32_t)size;
        ptr[5] = (uint32_t)(size >> 32);
    }
    vmaFlushAllocation(g_vk.vma, gaddr_mem, 0, VK_WHOLE_SIZE);
    return true;
}

static VkDescriptorBufferInfo gaddr_info(void) { return (VkDescriptorBufferInfo){gaddr_buf, 0, hch_size ? 144 : 32}; }
static VkDescriptorBufferInfo ui_gaddr[2];  // per-draw immutable BDA snapshot for pass_is_out read-only LDG draws

static uint64_t vk_transient_bda(VkSpan sp) {
    if (!sp.buf || !g_vk.bda) return 0;
    if (active >= 0 && chunks[active].buf == sp.buf) return chunks[active].bda ? chunks[active].bda + sp.off : 0;
    for (int i = 0; i < nchunks; i++)
        if (chunks[i].buf == sp.buf) return chunks[i].bda ? chunks[i].bda + sp.off : 0;
    return 0;
}

// For UI/HUD/dialogue/mission/font draws (in pass_is_out OR sampling a linear CPU-written font glyph atlas
// flags & 0x10, including off-screen layout images) that read HEAP_BASE via BDA LDG (read-only), snapshot their
// bound sbuf span into vk_transient (HOST_COHERENT) + redirect GHeapAddr so Frame N draws never see partial/stale
// CPU lines. Spans > 64 KB (up to 2 MB) are memoized per submission (pend, lo, sz) to avoid redundant ring traffic.
static void ui_gmem_prepare(int stage, const ShaderInfo *si, bool ui_or_font, bool font_draw,
                            uint64_t draw_count, uint64_t draw_inst) {
    int sg = stage == 1 ? 1 : 0;
    ui_gaddr[sg] = (VkDescriptorBufferInfo){0};
    if (!gmem_mali_bda || !ui_or_font || !si || !si->uses_gmem || si->uses_gmem_store || !si->gmem_bda) return;
    static int on = -1;
    if (on < 0) on = env_flag("LARECOMP_UI_GMEM_SNAP", true);
    if (!on) return;
    // TOTK's nn::font binds st.sbuf[0][0].size = remaining NVN memory pool (~703 MB!) even though each draw reads
    // only ~1-32 KB of glyph structs from st.sbuf[0][0].addr. Clamp the snapshot window for font_draw to the actual
    // draw footprint (16-128 KB) so 100% of font draws snapshot cleanly AND avoid a 703 MB cache flush per submit!
    bool font_like = font_draw || (pass_is_out && stage == 0 && st.sbuf[0][0].addr && st.sbuf[0][0].size > (16ull << 20));
    uint64_t font_cap = 0;
    if (font_like) {
        uint64_t inst = draw_inst ? draw_inst : 1;
        uint64_t cnt = draw_count ? draw_count : 64;
        if (cnt > 65536) cnt = 65536;
        if (inst > 4096) inst = 4096;
        font_cap = (cnt + 16ull) * inst * 64ull;
        if (font_cap < 16384ull) font_cap = 16384ull;
        if (font_cap > 131072ull) font_cap = 131072ull;
    }
    uint32_t sbase = 0x110u + 0x100u * (stage == 1 ? 4u : 0u);
    int max_slot = 16;
    if (si->cbuf_size[0] > 0) {
        if (si->cbuf_size[0] <= sbase) max_slot = 0;
        else {
            uint32_t ns = (si->cbuf_size[0] - sbase + 15u) / 16u;
            if (ns < 16u) max_slot = (int)ns;
        }
    }
    if (font_like && stage == 0) {
        // TOTK nn::font vertex shaders only read cb0[17] (st.sbuf[0][0], ~384-1024 B of glyph descriptors).
        // Scanning slots 1..15 picks up stale 3D SSBO addresses hundreds of MB away in HEAP_BASE and blows past max_snap.
        max_slot = st.sbuf[0][0].addr ? 1 : 0;
    }
    uint64_t lo = ~0ull, hi = 0;
    for (int i = 0; i < max_slot; i++) {
        uint64_t a = st.sbuf[stage][i].addr, sz = st.sbuf[stage][i].size;
        if (!a || !sz || a < HEAP_BASE || a - HEAP_BASE >= gmem_size) continue;
        if (font_cap && sz > font_cap) sz = font_cap;
        if (sz > gmem_size - (a - HEAP_BASE)) sz = gmem_size - (a - HEAP_BASE);
        if (a < lo) lo = a;
        if (a + sz > hi) hi = a + sz;
    }
    // Check bound UBOs inside HEAP_BASE (first 256 B) for any embedded 64-bit HEAP_BASE pointers outside [lo, hi).
    bool outside_ptr = false;
    for (int i = 0; i < 18; i++) {
        uint64_t ua = st.ubuf[stage][i].addr, usz = st.ubuf[stage][i].size;
        if (!ua || usz < 8 || ua < HEAP_BASE || ua - HEAP_BASE >= gmem_size) continue;
        uint64_t lim = usz > 256 ? 256 : usz;
        if (lim > gmem_size - (ua - HEAP_BASE)) lim = gmem_size - (ua - HEAP_BASE);
        const uint8_t *q = (const uint8_t *)(uintptr_t)ua;
        for (uint64_t off_b = 0; off_b + 8 <= lim; off_b += 4) {
            uint64_t v = 0;
            memcpy(&v, q + off_b, 8);
            if (v >= HEAP_BASE && v < HEAP_BASE + gmem_size) {
                if (lo == ~0ull || v < lo || v >= hi) {
                    outside_ptr = true;
                    if (mali_heap_noncoherent && mali_bda_bound_flush) {
                        uint64_t off = v - HEAP_BASE;
                        uint64_t fsz = 16384ull;
                        if (fsz > gmem_size - off) fsz = gmem_size - off;
                        mali_gpu_read_note_cpu_only(off, fsz);
                    }
                }
            }
        }
    }
    bool snapped = false;
    uint64_t max_snap = font_like ? (2ull << 20) : (512ull << 10);
    if (!outside_ptr && lo < hi && hi - lo <= max_snap) {
        uint64_t sz = hi - lo;
        uint64_t pend = vk_pending_seq();
        static struct { uint64_t seq, lo, sz; VkDescriptorBufferInfo hdr; } memo[32];
        static int memo_next;
        if (!font_like && sz > 65536) {
            for (int m = 0; m < 32; m++) {
                if (memo[m].seq == pend && memo[m].lo == lo && memo[m].sz == sz) {
                    ui_gaddr[sg] = memo[m].hdr;
                    snapped = true;
                    break;
                }
            }
        }
        if (!snapped) {
            VkSpan data = vk_transient_copy((const void *)(uintptr_t)lo, sz, 256);
            uint64_t bda = vk_transient_bda(data);
            if (bda) {
                uint32_t hdr[8] = {(uint32_t)bda, (uint32_t)(bda >> 32), (uint32_t)lo, (uint32_t)(lo >> 32),
                                   (uint32_t)sz,  (uint32_t)(sz >> 32),  0,            0};
                VkSpan hs = vk_transient_copy(hdr, 32, 256);
                ui_gaddr[sg] = (VkDescriptorBufferInfo){hs.buf, hs.off, 32};
                snapped = true;
                if (!font_like && sz > 65536) {
                    memo[memo_next & 31] = (typeof(memo[0])){pend, lo, sz, ui_gaddr[sg]};
                    memo_next++;
                }
            }
        }
    }
    if (font_draw) {
        static int fblog = -1, nlog;
        if (fblog < 0) fblog = env_flag("LARECOMP_LOG_FONT_BDA", false);
        if (fblog && nlog < 8) {
            nlog++;
            uint32_t rw = st.rt.ncolor && st.rt.color[0] ? st.rt.color[0]->width : 0;
            uint32_t rh = st.rt.ncolor && st.rt.color[0] ? st.rt.color[0]->height : 0;
            LOG("[font-bda] stage %d out=%d rt=%ux%u cb0=%u ns=%d s0=%llx+%llu span=%llx+%llu outptr=%d snapped=%d\n",
                stage, pass_is_out ? 1 : 0, rw, rh, si->cbuf_size[0], max_slot,
                (unsigned long long)st.sbuf[stage][0].addr, (unsigned long long)st.sbuf[stage][0].size,
                (unsigned long long)(lo < hi ? lo : 0), (unsigned long long)(lo < hi ? hi - lo : 0),
                outside_ptr ? 1 : 0, snapped ? 1 : 0);
        }
    }
}

bool vk_mali_bda_heap_wanted(void) {
    const char *e = getenv("LARECOMP_MALI_BDA_HEAP");
    if (e) return atoi(e) != 0;
#ifdef __ANDROID__
    if (!g_vk.props.vendorID) return true;  // pre-init check from vk_prealloc_mali_heap(); confirmed after ui_window_init()
    return g_vk.props.vendorID == 0x13B5 && strstr(g_vk.props.deviceName, "G925") != NULL;
#else
    return false;
#endif
}

bool vk_mali_bda_active(void) {
#ifdef __ANDROID__
    return gmem_mali_bda;
#else
    return false;
#endif
}

static VkDeviceSize gmem_mem_size;
static VkDeviceSize gmem_atom = 64;

void vk_mali_heap_flush_all(void);

#define MALI_INV_MAX 2048
typedef struct { uint64_t lo, hi, seq; } MaliInv;
static MaliInv mali_inv[MALI_INV_MAX];
static int mali_inv_head, mali_inv_tail;
static _Atomic int mali_inv_pending;
static pthread_mutex_t mali_inv_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t mali_inv_retire_lock = PTHREAD_MUTEX_INITIALIZER;

static void mali_inv_ranges(const MaliInv *items, int cnt) {
    if (!mali_heap_noncoherent || !gmem_mem || !cnt) return;
    VkMappedMemoryRange mr[64];
    int n = 0;
    for (int i = 0; i < cnt; i++) {
        uint64_t off = items[i].lo, sz = items[i].hi - items[i].lo;
        if (!sz || off >= gmem_mem_size) continue;
        if (off + sz > gmem_mem_size) sz = gmem_mem_size - off;
        mr[n++] = (VkMappedMemoryRange){.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
                                        .memory = gmem_mem, .offset = off,
                                        .size = (off + sz == gmem_mem_size) ? VK_WHOLE_SIZE : sz};
        if (n == 64) { vkInvalidateMappedMemoryRanges(g_vk.dev, (uint32_t)n, mr); n = 0; }
    }
    if (n) vkInvalidateMappedMemoryRanges(g_vk.dev, (uint32_t)n, mr);
}

static void mali_inv_retire(uint64_t done) {
    if (!gmem_mali_bda || !mali_heap_noncoherent || !atomic_load_explicit(&mali_inv_pending, memory_order_acquire))
        return;
    pthread_mutex_lock(&mali_inv_retire_lock);
    for (;;) {
        MaliInv batch[64];
        int n = 0;
        pthread_mutex_lock(&mali_inv_lock);
        while (n < 64 && mali_inv_head != mali_inv_tail) {
            MaliInv *it = &mali_inv[mali_inv_head];
            if (it->seq > done) break;
            batch[n++] = *it;
            mali_inv_head = (mali_inv_head + 1) % MALI_INV_MAX;
        }
        atomic_store_explicit(&mali_inv_pending,
                              (mali_inv_tail - mali_inv_head + MALI_INV_MAX) % MALI_INV_MAX,
                              memory_order_release);
        pthread_mutex_unlock(&mali_inv_lock);
        if (!n) break;
        mali_inv_ranges(batch, n);
    }
    pthread_mutex_unlock(&mali_inv_retire_lock);
}

static int mali_inv_mode(void) {
    static int mode = -1;
    if (mode < 0) {
        const char *e = getenv("LARECOMP_MALI_BDA_INV");
        // Default 1: invalidate explicit GPU->CPU copy destinations (bcopy) only; blindly invalidating every bound
        // sbuf in note_gmem_store discards active CPU cache writes on shared arenas/read-only SSBOs (HOST_CACHED).
        mode = e ? atoi(e) : 1;
    }
    return mode;
}

static void mali_inv_queue(uint64_t off, uint64_t size, uint64_t seq) {
    if (!gmem_mali_bda || !mali_heap_noncoherent || !size || !gmem_mem) return;
    uint64_t atom = gmem_atom ? (uint64_t)gmem_atom : 64;
    uint64_t lo = off & ~(atom - 1);
    uint64_t hi = (off + size + atom - 1) & ~(atom - 1);
    if (hi > gmem_mem_size) hi = gmem_mem_size;
    if (hi <= lo) return;

    pthread_mutex_lock(&mali_inv_lock);
    if (mali_inv_head != mali_inv_tail) {
        int prev = (mali_inv_tail - 1 + MALI_INV_MAX) % MALI_INV_MAX;
        if (mali_inv[prev].seq == seq && lo <= mali_inv[prev].hi && hi >= mali_inv[prev].lo) {
            if (lo < mali_inv[prev].lo) mali_inv[prev].lo = lo;
            if (hi > mali_inv[prev].hi) mali_inv[prev].hi = hi;
            pthread_mutex_unlock(&mali_inv_lock);
            return;
        }
    }
    int next_tail = (mali_inv_tail + 1) % MALI_INV_MAX;
    if (next_tail == mali_inv_head) {
        MaliInv evict = mali_inv[mali_inv_head];
        mali_inv_head = (mali_inv_head + 1) % MALI_INV_MAX;
        pthread_mutex_unlock(&mali_inv_lock);
        if (evict.seq > vk_completed_seq()) {
            if (evict.seq > submit_seq) renderer_submit();
            vk_wait_seq(evict.seq);
        }
        mali_inv_ranges(&evict, 1);
        pthread_mutex_lock(&mali_inv_lock);
        next_tail = (mali_inv_tail + 1) % MALI_INV_MAX;
        if (next_tail == mali_inv_head) mali_inv_head = (mali_inv_head + 1) % MALI_INV_MAX;
    }
    mali_inv[mali_inv_tail] = (MaliInv){lo, hi, seq};
    mali_inv_tail = next_tail;
    atomic_store_explicit(&mali_inv_pending,
                          (mali_inv_tail - mali_inv_head + MALI_INV_MAX) % MALI_INV_MAX,
                          memory_order_release);
    pthread_mutex_unlock(&mali_inv_lock);
}

static void mali_flush_span(uint64_t off, uint64_t sz) {
    if (!gmem_mem || !sz) return;
    uint64_t atom = gmem_atom ? (uint64_t)gmem_atom : 64;
    uint64_t lo = off & ~(atom - 1);
    uint64_t hi = (off + sz + atom - 1) & ~(atom - 1);
    if (hi > gmem_mem_size) hi = gmem_mem_size;
    if (hi <= lo) return;
    VkMappedMemoryRange mr = {.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, .memory = gmem_mem,
                              .offset = lo, .size = (hi == gmem_mem_size) ? VK_WHOLE_SIZE : (hi - lo)};
    vkFlushMappedMemoryRanges(g_vk.dev, 1, &mr);
}

void vk_mali_heap_flush_all(void) {
    if (gmem_mali_bda && mali_heap_noncoherent && gmem_mem_size) mali_flush_span(0, gmem_mem_size);
}

#define MALI_FLUSH_ENTS 4096
static struct { uint64_t lo, hi; } mali_flush_ents[MALI_FLUSH_ENTS];
static int mali_nflush;
static struct { uint64_t seq, key; } mali_flush_seen[8192];
static uint32_t mali_flush_epoch;

static int mali_flush_cmp(const void *a, const void *b) {
    uint64_t x = ((const typeof(mali_flush_ents[0]) *)a)->lo;
    uint64_t y = ((const typeof(mali_flush_ents[0]) *)b)->lo;
    return x < y ? -1 : x > y;
}

static int mali_flush_compact(void) {
    if (mali_nflush <= 1) return mali_nflush;
    qsort(mali_flush_ents, (size_t)mali_nflush, sizeof mali_flush_ents[0], mali_flush_cmp);
    int out = 0;
    uint64_t cur_lo = mali_flush_ents[0].lo, cur_hi = mali_flush_ents[0].hi;
    for (int i = 1; i < mali_nflush; i++) {
        if (mali_flush_ents[i].lo <= cur_hi) {
            if (mali_flush_ents[i].hi > cur_hi) cur_hi = mali_flush_ents[i].hi;
        } else {
            mali_flush_ents[out].lo = cur_lo;
            mali_flush_ents[out++].hi = cur_hi;
            cur_lo = mali_flush_ents[i].lo;
            cur_hi = mali_flush_ents[i].hi;
        }
    }
    mali_flush_ents[out].lo = cur_lo;
    mali_flush_ents[out++].hi = cur_hi;
    mali_nflush = out;
    return out;
}

static void mali_flush_bound_now(void) {
    if (!mali_nflush || !gmem_mem) { mali_nflush = 0; return; }
    int n = mali_flush_compact();
    uint64_t t0 = plat_now_ns(), sum_b = 0, max_b = 0;
    VkMappedMemoryRange mr[64];
    int nr = 0;
    for (int i = 0; i < n; i++) {
        uint64_t cur_lo = mali_flush_ents[i].lo, cur_hi = mali_flush_ents[i].hi;
        if (cur_hi <= cur_lo) continue;
        uint64_t len = cur_hi - cur_lo;
        sum_b += len;
        if (len > max_b) max_b = len;
        mr[nr++] = (VkMappedMemoryRange){.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, .memory = gmem_mem,
                                         .offset = cur_lo, .size = (cur_hi == gmem_mem_size) ? VK_WHOLE_SIZE : len};
        if (nr == 64) { vkFlushMappedMemoryRanges(g_vk.dev, (uint32_t)nr, mr); nr = 0; }
    }
    if (nr) vkFlushMappedMemoryRanges(g_vk.dev, (uint32_t)nr, mr);
    uint64_t dt_ns = plat_now_ns() - t0;
    static uint64_t fl_cnt, fl_bytes, fl_ns, fl_max_b;
    fl_cnt++; fl_bytes += sum_b; fl_ns += dt_ns;
    if (max_b > fl_max_b) fl_max_b = max_b;
    static int mfl_log = -1;
    if (mfl_log < 0) mfl_log = env_flag("LARECOMP_LOG_MALI_FLUSH", false);
    if (mfl_log && fl_cnt % 600 == 0) {
        LOG("[mali-flush] 600 submits: %.1f MB total (max range %.1f MB), %.1f ms (%.3f ms/sub)\n",
            fl_bytes / (1024.0 * 1024.0), fl_max_b / (1024.0 * 1024.0), fl_ns / 1e6, fl_ns / 600e6);
        fl_bytes = 0; fl_ns = 0; fl_max_b = 0;
    }
    mali_nflush = 0;
    mali_flush_epoch++;
}

static void mali_gpu_read_note(uint64_t off, uint64_t size) {
    if (!gmem_mali_bda || !mali_heap_noncoherent || !mali_bda_bound_flush || !size || !gmem_mem) return;
    uint64_t atom = gmem_atom ? (uint64_t)gmem_atom : 64;
    uint64_t lo = off & ~(atom - 1);
    uint64_t hi = (off + size + atom - 1) & ~(atom - 1);
    if (hi > gmem_mem_size) hi = gmem_mem_size;
    if (hi <= lo) return;
    uint64_t pend = (vk_pending_seq() << 16) ^ mali_flush_epoch;
    uint64_t key = (lo >> 6) ^ (hi * 0x9E3779B97F4A7C15ull);
    uint32_t h = (uint32_t)(key ^ (key >> 32)) & 8191u;
    if (mali_flush_seen[h].seq == pend && mali_flush_seen[h].key == key) return;
    mali_flush_seen[h].seq = pend;
    mali_flush_seen[h].key = key;
    if (mali_nflush == MALI_FLUSH_ENTS && mali_flush_compact() >= MALI_FLUSH_ENTS - 256)
        mali_flush_bound_now();
    mali_flush_ents[mali_nflush].lo = lo;
    mali_flush_ents[mali_nflush++].hi = hi;
}

static void mali_note_inline_ptrs(const uint8_t *q, uint64_t lim, uint64_t start_off) {
    for (uint64_t off_b = start_off; off_b + 8 <= lim; off_b += 4) {
        uint64_t v = 0;
        memcpy(&v, q + off_b, 8);
        if ((v & 3ull) == 0 && v >= HEAP_BASE && v < HEAP_BASE + gmem_size) {
            uint64_t off = v - HEAP_BASE;
            uint64_t fsz = 524288ull;
            if (fsz > gmem_size - off) fsz = gmem_size - off;
            mali_gpu_read_note_cpu_only(off, fsz);
        }
    }
}

static void mali_note_sbufs(int stage, const ShaderInfo *si) {
    if (!gmem_mali_bda || !mali_heap_noncoherent || !mali_bda_bound_flush || (uint32_t)stage >= 6u) return;
    uint64_t pend = (vk_pending_seq() << 16) ^ mali_flush_epoch;
    uint64_t upend = pend ^ ((uint64_t)mali_ubuf_epoch << 24);
    if (mali_sbuf_pend[stage] != pend) {
        mali_sbuf_pend[stage] = pend;
        mali_sbuf_dirty[stage] = 0xFFFFu;
        mali_ubuf_dirty[stage] = 0x3FFFFu;
    }
    uint16_t sdirty = mali_sbuf_dirty[stage];
    mali_sbuf_dirty[stage] = 0;
    while (sdirty) {
        int i = __builtin_ctz(sdirty);
        sdirty &= (uint16_t)(sdirty - 1);
        uint64_t a = st.sbuf[stage][i].addr, sz = st.sbuf[stage][i].size;
        if (a >= HEAP_BASE && sz && a - HEAP_BASE < gmem_size) {
            uint64_t off = a - HEAP_BASE;
            if (sz > gmem_size - off) sz = gmem_size - off;
            if (sz > (16ull << 20)) {
                static int nbig;
                if (nbig < 8) {
                    nbig++;
                    LOG("[mali-big-sbuf] stage %d slot %d addr=%llx sz=%.1f MB\n",
                        stage, i, (unsigned long long)a, sz / (1024.0 * 1024.0));
                }
            }
            mali_gpu_read_note_cpu_only(off, sz);
        }
    }
    uint32_t active_ub = 0x3FFFFu;
    if (si) {
        active_ub = 0;
        for (int i = 0; i < 18; i++)
            if (si->cbuf_size[i] > 0 || (si->cbuf_dynamic & (1u << i))) active_ub |= 1u << i;
    }
    uint32_t udirty = mali_ubuf_dirty[stage] & active_ub;
    mali_ubuf_dirty[stage] &= ~udirty;
    while (udirty) {
        int i = __builtin_ctz(udirty);
        udirty &= udirty - 1;
        uint64_t ua = st.ubuf[stage][i].addr, usz = st.ubuf[stage][i].size;
        if (!ua || usz < 8) continue;
        uint64_t lim = usz;
        if (si && !(si->cbuf_dynamic & (1u << i)) && si->cbuf_size[i] < lim) lim = si->cbuf_size[i];
        if (lim > 4096) lim = 4096;
        if (lim < 8) continue;
        uint32_t h = (uint32_t)(((ua >> 4) * 2654435761u) ^ (ua >> 20)) & (MALI_UBUF_SEEN - 1);
        if (mali_ubuf_seen[h].pend == upend && mali_ubuf_seen[h].addr == ua && mali_ubuf_seen[h].lim >= lim) continue;
        mali_ubuf_seen[h].pend = upend;
        mali_ubuf_seen[h].addr = ua;
        mali_ubuf_seen[h].lim = lim;
        if (ua >= HEAP_BASE && ua - HEAP_BASE < gmem_size) {
            uint64_t uoff = ua - HEAP_BASE;
            uint64_t usz_c = usz > gmem_size - uoff ? gmem_size - uoff : usz;
            if (usz_c > 262144ull) usz_c = 262144ull;
            mali_gpu_read_note_cpu_only(uoff, usz_c);
        }
        if (rt_in_guest(ua, lim)) mali_note_inline_ptrs((const uint8_t *)(uintptr_t)ua, lim, 0);
    }
}

static void mali_heap_pre_submit_flush(void) {
    if (!gmem_mali_bda || !mali_heap_noncoherent || !gmem_mem) return;
    if (mali_bda_bound_flush) { mali_flush_bound_now(); return; }
    uint64_t hsz = kernel_heap_size();
    if (!hsz) return;
    uint64_t lim = (hsz + 0xFFFFull) & ~0xFFFFull;
    if (lim > gmem_size) lim = gmem_size;
    uint64_t atom = gmem_atom ? (uint64_t)gmem_atom : 64;
    static uint64_t m_pages[16384];
    const uint64_t chunk = 64ull << 20;
    uint32_t vc_g = 0;
    for (uint64_t base_off = 0; base_off < lim; base_off += chunk) {
        uint64_t csz = lim - base_off;
        if (csz > chunk) csz = chunk;
        uint64_t pg = 4096;
        int n = plat_written_pages(HEAP_BASE + base_off, csz, m_pages, 16384, &pg);
        if (n != 0) vc_note_heap_dirty(base_off, csz, m_pages, n, pg, &vc_g);
        if (n < 0 || n >= 16384) {
            mali_flush_span(base_off, csz);
            continue;
        }
        if (!n) continue;
        VkMappedMemoryRange mr[64];
        int nr = 0;
        uint64_t cur_lo = 0, cur_hi = 0;
        bool have = false;
        for (int i = 0; i < n; i++) {
            uint64_t po = (m_pages[i] - HEAP_BASE) & ~(atom - 1);
            uint64_t pe = ((m_pages[i] - HEAP_BASE + pg) + atom - 1) & ~(atom - 1);
            if (pe > gmem_mem_size) pe = gmem_mem_size;
            if (!have) { cur_lo = po; cur_hi = pe; have = true; continue; }
            if (po <= cur_hi + 4 * atom) {
                if (pe > cur_hi) cur_hi = pe;
            } else {
                mr[nr++] = (VkMappedMemoryRange){.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, .memory = gmem_mem,
                                                 .offset = cur_lo, .size = (cur_hi == gmem_mem_size) ? VK_WHOLE_SIZE : (cur_hi - cur_lo)};
                if (nr == 64) { vkFlushMappedMemoryRanges(g_vk.dev, (uint32_t)nr, mr); nr = 0; }
                cur_lo = po; cur_hi = pe;
            }
        }
        if (have && cur_hi > cur_lo) {
            mr[nr++] = (VkMappedMemoryRange){.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, .memory = gmem_mem,
                                             .offset = cur_lo, .size = (cur_hi == gmem_mem_size) ? VK_WHOLE_SIZE : (cur_hi - cur_lo)};
        }
        if (nr) vkFlushMappedMemoryRanges(g_vk.dev, (uint32_t)nr, mr);
    }
}

static bool mali_test_copy_1k(VkBuffer buf) {
    VkCommandBuffer cb = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                      .commandPool = g_vk.pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    if (vkAllocateCommandBuffers(g_vk.dev, &ai, &cb) != VK_SUCCESS) return false;
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    bool ok = false;
    if (vkBeginCommandBuffer(cb, &bi) == VK_SUCCESS) {
        vk_full_barrier(cb);
        VkBufferCopy cp = {0, 2048, 1024};
        vkCmdCopyBuffer(cb, buf, buf, 1, &cp);
        vk_full_barrier(cb);
        if (vkEndCommandBuffer(cb) == VK_SUCCESS) {
            VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
            if (vkQueueSubmit(g_vk.queue, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS && vkQueueWaitIdle(g_vk.queue) == VK_SUCCESS)
                ok = true;
        }
    }
    vkFreeCommandBuffers(g_vk.dev, g_vk.pool, 1, &cb);
    return ok;
}

bool vk_prealloc_mali_heap(uint64_t *base_out, uint64_t *size_out) {
    if (!vk_mali_bda_heap_wanted()) return false;
    extern void ui_window_init(void);
    mali_prealloc_busy = true;
    ui_window_init();
    mali_prealloc_busy = false;
    if (!vk_mali_bda_heap_wanted()) {
        plat_write_tracking_enable(ALIAS_BASE, ALIAS_BASE + ALIAS_SIZE);
        return false;
    }
    if (gmem_buf && gmem_mali_bda && gmem_mali_base) {
        g_heap_base = gmem_mali_base;
        g_heap_max = gmem_size;
        g_heap_relocated = true;
        *base_out = gmem_mali_base;
        *size_out = gmem_size;
        return true;
    }
    if (!g_vk.dev || !g_vk.bda) {
        LOG("[vk] Mali BDA heap: device or bufferDeviceAddress unavailable; falling back to CPU copies\n");
        plat_write_tracking_enable(ALIAS_BASE, ALIAS_BASE + ALIAS_SIZE);
        return false;
    }
    VkPhysicalDeviceMaintenance4Properties m4 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_4_PROPERTIES};
    VkPhysicalDeviceMaintenance3Properties m3 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_3_PROPERTIES, .pNext = &m4};
    VkPhysicalDeviceProperties2 p2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &m3};
    vkGetPhysicalDeviceProperties2(g_vk.phys, &p2);
    VkDeviceSize atom = g_vk.props.limits.nonCoherentAtomSize;
    if (atom < 64) atom = 64;
    uint64_t align = atom > 65536 ? (uint64_t)atom : 65536;
    uint64_t max_mb = getenv("LARECOMP_MALI_BDA_HEAP_MB") ? (uint64_t)strtoull(getenv("LARECOMP_MALI_BDA_HEAP_MB"), NULL, 10) : 0;
    uint64_t max_dev = 0xD0000000ull;
    if (m4.maxBufferSize && m4.maxBufferSize < max_dev) max_dev = m4.maxBufferSize;
    if (m3.maxMemoryAllocationSize && m3.maxMemoryAllocationSize < max_dev) max_dev = m3.maxMemoryAllocationSize;
    max_dev &= ~(align - 1);

    // Default to 2176 MB (TOTK SetHeapSize = 2144 MB + 32 MB headroom), saving ~1.16 GB of pinned RAM vs 3328 MB.
    uint64_t pref = max_mb >= 2144 ? (max_mb << 20) : 0x88000000ull;
    if (pref > 0xD0000000ull) pref = 0xD0000000ull;
    uint64_t cands[3] = {pref, 0x88000000ull, 0x86000000ull};
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(g_vk.phys, &mp);
    bool force_nc = getenv("LARECOMP_MALI_BDA_NONCOHERENT") && atoi(getenv("LARECOMP_MALI_BDA_NONCOHERENT")) != 0;

    uint64_t prev_sz = 0;
    for (int ci = 0; ci < 3; ci++) {
        uint64_t sz = cands[ci] <= max_dev ? cands[ci] : max_dev;
        if (sz < 0x86000000ull || sz == prev_sz) continue;
        prev_sz = sz;

        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = sz,
                                 .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                                          VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
                                          VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
                                          VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT};
        VkBuffer buf = VK_NULL_HANDLE;
        if (vkCreateBuffer(g_vk.dev, &bi, NULL, &buf) != VK_SUCCESS) continue;
        VkMemoryRequirements mr;
        vkGetBufferMemoryRequirements(g_vk.dev, buf, &mr);

        int type = -1;
        const VkMemoryPropertyFlags hv_hc = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
        for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
            VkMemoryPropertyFlags f = mp.memoryTypes[i].propertyFlags;
            if (!(mr.memoryTypeBits & (1u << i)) || (f & hv_hc) != hv_hc) continue;
            if (type < 0 || (f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) type = (int)i;
            if (f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) break;
        }
        if (type < 0) {
            for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
                VkMemoryPropertyFlags f = mp.memoryTypes[i].propertyFlags;
                if ((mr.memoryTypeBits & (1u << i)) && (f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) { type = (int)i; break; }
            }
        }
        if (type < 0) { vkDestroyBuffer(g_vk.dev, buf, NULL); continue; }

        VkMemoryAllocateFlagsInfo af = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
        VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &af,
                                   .allocationSize = mr.size, .memoryTypeIndex = (uint32_t)type};
        VkDeviceMemory mem = VK_NULL_HANDLE;
        void *p = NULL;
        if (vkAllocateMemory(g_vk.dev, &ai, NULL, &mem) != VK_SUCCESS ||
            vkBindBufferMemory(g_vk.dev, buf, mem, 0) != VK_SUCCESS ||
            vkMapMemory(g_vk.dev, mem, 0, VK_WHOLE_SIZE, 0, &p) != VK_SUCCESS || !p) {
            if (p) vkUnmapMemory(g_vk.dev, mem);
            vkDestroyBuffer(g_vk.dev, buf, NULL);
            if (mem) vkFreeMemory(g_vk.dev, mem, NULL);
            continue;
        }
        uint64_t base = (uint64_t)(uintptr_t)p;
        bool addr_ok = !(base & 0xFFFull) && (base + sz <= (1ull << 39)) &&
                       (base + sz <= GUEST_LO || base >= GUEST_STATIC_HI);
        VkBufferDeviceAddressInfo di = {.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = buf};
        uint64_t bda = addr_ok ? vkGetBufferDeviceAddress(g_vk.dev, &di) : 0;
        if (!addr_ok || !bda || !gaddr_write(bda, base, sz)) {
            LOG("[vk] Mali BDA heap: mapping %#llx (%llu MB) unusable (39bit/disjoint/bda), trying smaller\n",
                (unsigned long long)base, (unsigned long long)(sz >> 20));
            vkUnmapMemory(g_vk.dev, mem);
            vkDestroyBuffer(g_vk.dev, buf, NULL);
            vkFreeMemory(g_vk.dev, mem, NULL);
            continue;
        }

        // Probe 4 KB GPU roundtrip: check hardware IO-coherency first, else explicit flush/invalidate + mprotect.
        bool type_coherent = (mp.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
        bool io_coherent = false;
        volatile uint32_t *vsrc = (volatile uint32_t *)p;
        volatile uint32_t *vdst = (volatile uint32_t *)((uint8_t *)p + 2048);
        if (!force_nc) {
            static const uint32_t magics[2] = {0x5A3C96E1u, 0x1F2E3D4Cu};
            bool passed = true;
            for (int t = 0; t < 2 && passed; t++) {
                memset((uint8_t *)p + 2048, t ? 0x77 : 0xA5, 1024);
                (void)vdst[0];
                for (int k = 0; k < 256; k++) vsrc[k] = magics[t] ^ (uint32_t)k;
                __asm__ volatile("dmb ish" ::: "memory");
                if (!mali_test_copy_1k(buf)) { passed = false; break; }
                for (int k = 0; k < 256; k++)
                    if (vdst[k] != (magics[t] ^ (uint32_t)k)) { passed = false; break; }
            }
            io_coherent = passed && (type_coherent || (getenv("LARECOMP_MALI_BDA_TRUST_PROBE") && atoi(getenv("LARECOMP_MALI_BDA_TRUST_PROBE")) != 0));
            LOG("[vk] Mali BDA heap probe at %#llx (%llu MB): unassisted coherency %s (type_coherent=%d)\n",
                (unsigned long long)base, (unsigned long long)(sz >> 20), passed ? "PASS" : "FAIL", type_coherent);
        }

        bool ok = io_coherent;
        if (!io_coherent) {
            if (mprotect(p, 4096, PROT_READ) != 0 || mprotect(p, 4096, PROT_READ | PROT_WRITE) != 0) {
                LOG("[vk] Mali BDA heap: mprotect failed on %#llx (errno %d); falling back to CPU copies\n",
                    (unsigned long long)base, errno);
                vkUnmapMemory(g_vk.dev, mem);
                vkDestroyBuffer(g_vk.dev, buf, NULL);
                vkFreeMemory(g_vk.dev, mem, NULL);
                plat_write_tracking_enable(ALIAS_BASE, ALIAS_BASE + ALIAS_SIZE);
                return false;
            }
            VkDeviceSize rng_sz = (4096 + atom - 1) & ~(atom - 1);
            if (rng_sz > mr.size) rng_sz = VK_WHOLE_SIZE;
            VkMappedMemoryRange mrng = {.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, .memory = mem, .offset = 0, .size = rng_sz};
            memset((uint8_t *)p + 2048, 0x55, 1024);
            for (int k = 0; k < 256; k++) vsrc[k] = 0xDEADBEEFu ^ (uint32_t)k;
            VkResult fr = vkFlushMappedMemoryRanges(g_vk.dev, 1, &mrng);
            VkResult ir = VK_SUCCESS;
            if (fr == VK_SUCCESS && mali_test_copy_1k(buf)) {
                ir = vkInvalidateMappedMemoryRanges(g_vk.dev, 1, &mrng);
                if (ir == VK_SUCCESS) {
                    ok = true;
                    for (int k = 0; k < 256; k++)
                        if (vdst[k] != (0xDEADBEEFu ^ (uint32_t)k)) { ok = false; break; }
                }
            }
            if (!ok) {
                LOG("[vk] Mali BDA heap: GPU roundtrip failed at %#llx (atom=%llu rng=%llu fr=%d ir=%d src0=%#x dst0=%#x); falling back to CPU copies\n",
                    (unsigned long long)base, (unsigned long long)atom, (unsigned long long)rng_sz, fr, ir, vsrc[0], vdst[0]);
                vkUnmapMemory(g_vk.dev, mem);
                vkDestroyBuffer(g_vk.dev, buf, NULL);
                vkFreeMemory(g_vk.dev, mem, NULL);
                plat_write_tracking_enable(ALIAS_BASE, ALIAS_BASE + ALIAS_SIZE);
                return false;
            }
        }

        memset(p, 0, 4096);
        if (!io_coherent) {
            VkDeviceSize rng_sz = (4096 + atom - 1) & ~(atom - 1);
            if (rng_sz > mr.size) rng_sz = VK_WHOLE_SIZE;
            VkMappedMemoryRange mrng = {.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, .memory = mem,
                                        .offset = 0, .size = rng_sz};
            vkFlushMappedMemoryRanges(g_vk.dev, 1, &mrng);
        }

        g_heap_base = base;
        g_heap_max = sz;
        g_heap_relocated = true;
        plat_write_tracking_enable(ALIAS_BASE, ALIAS_BASE + ALIAS_SIZE);
        bool use_bound = false;
        uint64_t wt_pg = 0;
        if (!io_coherent) {
            const char *fe = getenv("LARECOMP_MALI_BDA_FLUSH");
            bool want_wt = fe && !strcmp(fe, "wt");
            bool want_hybrid = fe && !strcmp(fe, "hybrid");
            if (!want_wt && !want_hybrid) {
                use_bound = true;
            } else {
                plat_write_tracking_enable(base, base + sz);
                uint64_t one = 0;
                int pn = plat_written_pages(base, 4096, &one, 1, &wt_pg);
                if (pn < 0 || (wt_pg < 65536 && !want_hybrid && !want_wt)) {
                    if (pn >= 0) plat_write_prepare(base, wt_pg ? wt_pg : 4096);
                    use_bound = true;
                } else {
                    VkDeviceSize fsz = (wt_pg + atom - 1) & ~(atom - 1);
                    if (fsz > mr.size) fsz = VK_WHOLE_SIZE;
                    VkMappedMemoryRange mrng = {.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, .memory = mem,
                                                .offset = 0, .size = fsz};
                    vkFlushMappedMemoryRanges(g_vk.dev, 1, &mrng);
                    if (want_hybrid) use_bound = true;
                }
            }
        }

        gmem_buf = buf;
        gmem_mem = mem;
        gmem_size = sz;
        gmem_mem_size = mr.size;
        gmem_atom = atom;
        gmem_placed = true;
        gmem_mali_bda = true;
        gmem_mali_base = base;
        mali_heap_noncoherent = !io_coherent;
        mali_bda_bound_flush = use_bound;
        gcopy_mode = false;
        gwin_mode = false;
        gmem_bda = bda;
        *base_out = base;
        *size_out = sz;
        LOG("[vk] Mali BDA unified heap: %llu MB at %#llx (type %d flags %#x, %s, flush %s (%llu KB), bda %#llx, atom %llu)\n",
            (unsigned long long)(sz >> 20), (unsigned long long)base, type,
            (unsigned)mp.memoryTypes[type].propertyFlags,
            io_coherent ? "coherent" : "explicit flush+inv",
            io_coherent ? "none" : use_bound ? "bound" : "wt-coarse",
            (unsigned long long)(wt_pg >> 10),
            (unsigned long long)bda, (unsigned long long)atom);
        return true;
    }

    plat_write_tracking_enable(ALIAS_BASE, ALIAS_BASE + ALIAS_SIZE);
    return false;
}
#else
const char *vk_fatal_hint(VkResult r) { (void)r; return ""; }
#endif

static VkDescriptorBufferInfo gmem_info(void) {
    static int off = -1;
    if (off < 0) off = getenv("LARECOMP_VK_NO_GMEM") != NULL || !g_vk.host_import;
    uint64_t want = (kernel_heap_size() + 0xFFFF) & ~0xFFFFull;
    if (want > HEAP_MAX) want = HEAP_MAX;
    if (!off && want > gmem_size && !gmem_import(want)) {
        LOG("[vk] guest heap import failed (%llu MB): shader global memory reads return zero\n", (unsigned long long)(want >> 20));
        off = 1;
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
    if (gmem_buf && hch_size) {  // (the heap in blocks: no table - every access by pointer, gmem_w; a window of block 0 bound)
        gmap_tab[GMAP_MAX * 4] = 0;
        uint64_t reach = g_vk.props.limits.maxStorageBufferRange & ~3ull;
        gfast_win = (VkDescriptorBufferInfo){hch[0].buf, 0, hch[0].size < reach ? hch[0].size : reach};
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
#define GC_BACK_MAX 2048
typedef struct { const uint8_t *src; uint64_t addr, len, seq; uint8_t *shadow; const uint64_t *bseq; uint8_t *pre; } GcBack;
static GcBack gc_back[GC_BACK_MAX];
static int gc_nback;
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

static void gcopy_retire(uint64_t done) {
    pthread_mutex_lock(&gc_lock);
    int k = 0;
    for (int i = 0; i < gc_nback; i++) {
        if (gc_back[i].seq <= done) {
            if (!gc_back[i].shadow) {
                if (gc_back[i].pre) {
                    gcopy_back_changed((uint8_t *)(uintptr_t)gc_back[i].addr, gc_back[i].src, gc_back[i].pre, gc_back[i].len);
                    free(gc_back[i].pre);
                } else memcpy((void *)(uintptr_t)gc_back[i].addr, gc_back[i].src, gc_back[i].len);
                continue;
            }
            if (!gc_back[i].bseq) {  // exact sub-256B GPU buffer copy writeback: touch only [addr, addr + len)
                uint8_t *g = (uint8_t *)(uintptr_t)gc_back[i].addr, *sh = gc_back[i].shadow;
                const uint8_t *src = gc_back[i].src;
                ga_invalidate(src, gc_back[i].len);
                memcpy(g, src, gc_back[i].len);
                memcpy(sh, src, gc_back[i].len);
                continue;
            }
            // (the arena: 256 bytes at a time, what the GPU changed since the last upload - the shadow - and the CPU
            // didn't: a block the CPU wrote meanwhile stays the CPU's (gres_sync uploads it); copying whole ranges
            // back undid the CPU's writes made since, for good - wrong shadows while moving)
            uint8_t *g = (uint8_t *)(uintptr_t)gc_back[i].addr, *sh = gc_back[i].shadow;
            const uint8_t *src = gc_back[i].src;
            ga_invalidate(src, gc_back[i].len);
            for (uint64_t b = 0; b < gc_back[i].len; b += 256) {
                uint64_t n = gc_back[i].len - b < 256 ? gc_back[i].len - b : 256;
                // (a block the CPU's newer data was uploaded into after this submission: the shadow is that data
                // already while the slot may not have it yet - comparing them took the slot's older bytes for the
                // GPU's and wrote them over the CPU's: the game's allocator lists looped, the game hung)
                if (gc_back[i].bseq[b / 256] > gc_back[i].seq) continue;
                if (!memcmp(src + b, sh + b, n) || memcmp(g + b, sh + b, n)) continue;  // (GPU unchanged / CPU wrote)
                ga_back_block(g + b, src + b, sh + b, n);
                memcpy(sh + b, src + b, n);
            }
        } else gc_back[k++] = gc_back[i];
    }
    gc_nback = k;
    pthread_mutex_unlock(&gc_lock);
}

// CopyBufferToBuffer without placed memory (Mali, Xclipse: gpu_buffer_copy can't) is done by the CPU, and waited for
// every submission first (renderer_flush): ~1 a frame in TOTK's world, 22-37 ms each on a Mali-G925 - the GPU drained
// in the middle of the frame, 13-17 fps. The GPU only ever changes guest memory through the write-backs queued here
// (gc_back: shader stores, arena or copies) and the render targets' (wb_ent): once the finished ones have landed,
// a source none of the unfinished ones touch already holds its final bytes, and the copy needs no wait. The draws
// recorded before it took their own copies of what they read (gcopy_prepare, the caches), so writing dst now is safe.
// LARECOMP_BUFCOPY_WAIT=1: wait every time, as before.
static uint64_t stat_bc_nowait, stat_bc_early, stat_bc_wait, stat_bc_early_gap;
int bc_arena_of(uint64_t addr, uint64_t size);
// The submission the copy must wait for: 0 none, ~0 all (the old way). The newest write-back touching src or dst.
static uint64_t bufcopy_wait_seq(uint64_t src, uint64_t dst, uint64_t size) {
    static int always = -1;
    if (always < 0) always = getenv("LARECOMP_BUFCOPY_WAIT") && atoi(getenv("LARECOMP_BUFCOPY_WAIT"));
    if (always || AB("bcwait") == 1) return ~0ull;
    uint64_t done = vk_completed_seq();
    gcopy_retire(done);  // (what finished lands first, as after a wait)
    wb_apply(done);
    // (the source: not yet final; the destination: a write-back landing later would overwrite the copy)
    uint64_t lo[2] = {src, dst}, hi[2] = {src + size, dst + size}, need = 0;
    pthread_mutex_lock(&gc_lock);
    if (gc_nback >= GC_BACK_MAX) need = ~0ull;  // (full: a store's write-back may have been dropped - the old way)
    for (int i = 0; i < gc_nback && need != ~0ull; i++)
        for (int j = 0; j < 2; j++)
            if (gc_back[i].addr < hi[j] && lo[j] < gc_back[i].addr + gc_back[i].len && gc_back[i].seq > need) need = gc_back[i].seq;
    pthread_mutex_unlock(&gc_lock);
    pthread_mutex_lock(&wb_lock);
    for (int i = 0; i < WB_SLOTS && need != ~0ull; i++) {
        uint64_t wsz = wb_ent[i].guest_size ? wb_ent[i].guest_size : wb_ent[i].size;
        for (int j = 0; j < 2 && wb_ent[i].busy; j++)
            if (wb_ent[i].addr < hi[j] && lo[j] < wb_ent[i].addr + wsz && wb_ent[i].seq > need) need = wb_ent[i].seq;
    }
    pthread_mutex_unlock(&wb_lock);
    return need;
}
// Waits as little as the copy needs: nothing; the submission holding the write-back it depends on, when that one
// went to the GPU already (the work submitted after it isn't waited for: TOTK's 304-byte copy of what a compute
// shader stored early in the frame waited for the whole frame); else everything, as before (renderer_flush).
// LARECOMP_BUFCOPY_EARLY=0: no early wait (submit and wait all when anything is pending).
static void bufcopy_wait(uint64_t src, uint64_t dst, uint64_t size) {
    static int early = -1;
    if (early < 0) early = !getenv("LARECOMP_BUFCOPY_EARLY") || atoi(getenv("LARECOMP_BUFCOPY_EARLY"));
    uint64_t need = bufcopy_wait_seq(src, dst, size);
    if (!need) { stat_bc_nowait++; wait_why = NULL; }
    else if (early && need != ~0ull && need <= submit_seq) {
        stat_bc_early++;
        stat_bc_early_gap += submit_seq - need;
        wait_why = "buffer -> buffer copy (its writer)";
        vk_wait_seq(need);
        wb_apply(need);
    } else {
        stat_bc_wait++;
        if (stat_bc_wait <= 12)
            LOG("[bc-why] #%llu src=%llx dst=%llx sz=%llu need=%llu sub=%llu gc_nback=%d arena=%d\n",
                (unsigned long long)stat_bc_wait, (unsigned long long)src, (unsigned long long)dst,
                (unsigned long long)size, (unsigned long long)need, (unsigned long long)submit_seq,
                gc_nback, bc_arena_of(src, size));
        renderer_flush();
    }
    uint64_t n = stat_bc_nowait + stat_bc_early + stat_bc_wait;
    if (n % 600 == 0)
        LOG("[vk] buffer copies on the CPU: %llu without a wait, %llu waited for their writer (%.1f submissions before the "
            "last), %llu for everything\n", (unsigned long long)stat_bc_nowait, (unsigned long long)stat_bc_early,
            stat_bc_early ? (double)stat_bc_early_gap / stat_bc_early : 0.0, (unsigned long long)stat_bc_wait);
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
    uint64_t *bseq;  // (per 256 B)
    bool learned, stored;  // (made by gres_learn; a shader has stored into it: never let go)
    bool spare;            // (a learned window out of gl_learned: let go when the space runs out - ga_res_alloc)
    uint64_t dead_seq;     // (let go: its space reusable once that submission is done - ga_free)
} GaRes;
static GaRes ga_res[GA_NRES];
static int ga_nres;
// (diagnosis, bufcopy_needs_wait) the arena slot holding [addr, addr+size) whole: 2 stored into, 1 loads only, 0 none
int bc_arena_of(uint64_t addr, uint64_t size) {
    if (addr < HEAP_BASE) return 0;
    uint64_t lo = addr - HEAP_BASE, hi = lo + size;
    for (int i = 0; i < ga_nres; i++)
        if (ga_res[i].live && ga_res[i].lo <= lo && hi <= ga_res[i].hi) return ga_res[i].stored ? 2 : 1;
    return 0;
}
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
                                      VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
                                      VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT};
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
        if (!memcmp(g + b, e->shadow + b, 256)) { b += 256; continue; }
        uint64_t s0 = b;
        while (b < len && memcmp(g + b, e->shadow + b, 256)) b += 256;
        uint64_t n = b - s0;
        VkSpan sp = vk_transient(n, 256);
        memcpy(sp.ptr, g + s0, n);
        memcpy(e->shadow + s0, g + s0, n);
        for (uint64_t k = s0 / 256; k < (s0 + n + 255) / 256; k++) e->bseq[k] = pend;
        VkCommandBuffer up = vk_upload_cmd();
        if (up != barrier_cb) { vk_full_barrier(up); barrier_cb = up; }  // once per upload command buffer
        VkBufferCopy cp = {sp.off, e->off + s0, n};
        copy_buffer(up, sp.buf, ga_buf, 1, &cp);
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
        free(e->shadow), free(e->bseq);
        e->shadow = NULL, e->bseq = NULL;  // (its index free: gres_get)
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
        if (ga_res[i].live && ga_res[i].spare) ga_res[i].live = false, ga_res[i].dead_seq = vk_pending_seq();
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

// The live resident entry covering heap [lo, hi); create: else a new one for it (and any it overlaps)
static GaRes *gres_get(uint64_t lo, uint64_t hi, bool create) {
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
    if (no && in_pass) return NULL;  // (merging copies slot to slot: not inside a render pass - the draw is recorded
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
    GaRes *n = &ga_res[slot];
    gres_gen++;
    uint8_t *shadow = malloc(len);
    uint64_t *bseq = calloc((len + 255) / 256, sizeof *bseq);
    if (!shadow || !bseq) { free(shadow); free(bseq); if (slot == ga_nres - 1) ga_nres--; return NULL; }
    const uint8_t *g = (const uint8_t *)(uintptr_t)(HEAP_BASE + ulo);
    *n = (GaRes){ulo, uhi, at, renderer_present_count() + 1, shadow, true, bseq};  // (synced: this frame)
    memcpy(shadow, g, len);
    memcpy(ga_ptr + n->off, g, len);  // (a new slot: nothing on the GPU uses it yet)
    ga_wrote(n->off, len);
    if (no) {  // the overlapped slots may hold the GPU's results: into the new one, in GPU order
        VkCommandBuffer cb = vk_cmd();
        vk_full_barrier(cb);
        for (int k = 0; k < no; k++) {
            GaRes *e = &ga_res[over[k]];
            gres_sync(e);
            VkBufferCopy cp = {e->off, n->off + (e->lo - ulo), e->hi - e->lo};
            copy_buffer(cb, ga_buf, ga_buf, 1, &cp);
            n->stored |= e->stored;
            e->live = false, e->dead_seq = vk_pending_seq();  // (its space and index back once that's done: gres_reclaim)
        }
        vk_full_barrier(cb);
        dchain_after = false;  // (this barrier covers what a chained dispatch owed: from BOTWRecomp 7845d58)
    }
    return n;
}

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
#define GL_MAX 16
static GcRange gl_learned[GL_MAX];
static int gl_n;

static void gres_learn(uint32_t off) {
    for (int i = 0; i < gl_n; i++) if (gl_learned[i].lo <= off && off < gl_learned[i].hi) return;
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
    if (gl_n == GL_MAX) {  // (the oldest out - its window a spare, if only learning made it: ga_res_alloc)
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

// The table entries a load range takes (gres_prepare: its resident parts and the gaps between them, one each)
static int gres_need(uint64_t lo, uint64_t hi) {
    int n = 0;
    for (uint64_t at = lo; at < hi; n++) {
        GaRes *in = NULL;
        uint64_t next = hi;
        for (int k = 0; k < ga_nres; k++) {
            GaRes *e = &ga_res[k];
            if (!e->live) continue;
            if (e->lo <= at && at < e->hi) { in = e; break; }
            if (e->lo > at && e->lo < next) next = e->lo;
        }
        at = in ? (hi < in->hi ? hi : in->hi) : next;
    }
    return n;
}

static void gc_back_push_arena(const GaRes *e, uint64_t lo, uint64_t hi, uint64_t seq) {
    uint64_t addr = HEAP_BASE + lo, len = hi - lo;
    const uint8_t *src = ga_ptr + e->off + (lo - e->lo);
    pthread_mutex_lock(&gc_lock);
    for (int i = gc_nback - 1; i >= 0; i--) {
        if (gc_back[i].seq == seq && gc_back[i].shadow &&
            gc_back[i].addr <= addr && addr + len <= gc_back[i].addr + gc_back[i].len) {
            pthread_mutex_unlock(&gc_lock);
            return;
        }
    }
    if (gc_nback < GC_BACK_MAX)
        gc_back[gc_nback++] = (GcBack){src, addr, len, seq, e->shadow + (lo - e->lo), e->bseq + (lo - e->lo) / 256};
    pthread_mutex_unlock(&gc_lock);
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
    if (gmiss_log_on()) {  // the accesses outside the tables lately: learned (and logged with LARECOMP_GMISS)
        static uint64_t calls, last_frame;
        if (++calls % 256 == 0 && renderer_present_count() - last_frame >= 30) {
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
            gc_back_push_arena(e, lo, hi, vk_pending_seq());
            continue;
        }
        for (uint64_t at = lo; at < hi;) {  // loads: resident parts from their slots, the rest copied
            GaRes *in = NULL;
            uint64_t next = hi;
            for (int k = 0; k < ga_nres; k++) {
                GaRes *e = &ga_res[k];
                if (!e->live) continue;
                if (e->lo <= at && at < e->hi) { in = e; break; }
                if (e->lo > at && e->lo < next) next = e->lo;
            }
            if (in) {
                uint64_t end = hi < in->hi ? hi : in->hi;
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
    gc_nback = 0;  // (their shadow / bseq pointers and guest addresses belong to the boot being torn down)
    pthread_mutex_unlock(&gc_lock);
    for (int i = 0; i < ga_nres; i++) { free(ga_res[i].shadow); free(ga_res[i].bseq); }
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
    pthread_mutex_lock(&gc_lock);
    for (int i = 0; i < m; i++) {
        uint64_t len = r[i].hi - r[i].lo;
        memcpy((uint8_t *)gc_span.ptr + off, (const void *)(uintptr_t)(HEAP_BASE + r[i].lo), len);
        gmap_tab[i * 4 + 0] = (uint32_t)r[i].lo;
        gmap_tab[i * 4 + 1] = (uint32_t)len;
        gmap_tab[i * 4 + 2] = (uint32_t)(off >> 2);
        if (r[i].store && !gres_init() && gc_nback < 256) {
            // (the range as it is now, kept: gcopy_retire writes back only what the GPU changed from it - #401)
            static int whole = -1;
            if (whole < 0) whole = getenv("LARECOMP_GCOPY_WHOLE") && atoi(getenv("LARECOMP_GCOPY_WHOLE"));
            uint8_t *pre = whole ? NULL : malloc(len);
            if (pre) memcpy(pre, (const uint8_t *)gc_span.ptr + off, len);
            gc_back[gc_nback++] = (GcBack){(const uint8_t *)gc_span.ptr + off, HEAP_BASE + r[i].lo, len, seq, NULL, NULL, pre};
        }
        off += (len + 255) & ~255ull;
    }
    pthread_mutex_unlock(&gc_lock);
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
#define VC_TAB 16384                  // entries (open addressing)
#define VC_MAX_RANGE (64ull << 20)    // larger bound ranges: read in place
// Device-local bytes kept; the least recently used go first. 768 MB (1024 MB on >= 14 GB RAM), or a twelfth of the RAM on low-RAM devices (~280 MB on a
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
        b = (total_kb >= (14L << 20) && !vk_low_ram()) ? (1024ull << 20) : (768ull << 20);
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
typedef struct { uint64_t lo, hi, used_seq, frame, check_frame; uint32_t gen, epoch, pool_gen, pool_flags; uint16_t calm; bool gpu, pool_valid; VkBuffer buf; VmaAllocation mem; } VcEnt;
#define VC_KEEP_FRAMES 2
static VcEnt vc_tab[VC_TAB];
static uint32_t vc_pend[VC_TAB];  // entries the pending submission draws from (vc_flush brings them up to date)
static int vc_npend;
static uint32_t *vc_page_gen;  // per heap page: the generation of its last CPU write seen (vc_gen when observed)
static uint32_t *vc_page_chk;  // per heap page: generation of last vc_flush() hash check (avoids duplicate hashes in same flush)
static uint64_t *vc_page_hash; // per heap page: last observed 4 KB hash when OS write tracking is unavailable
static uint8_t *vc_page_gpu;   // per heap page: written by the GPU
#ifdef __ANDROID__
typedef _Atomic uint32_t vc_atomic_u32;
static _Atomic(vc_atomic_u32 *) vc_pool_write_gen;  // per HEAP_BASE 4 KB page: atomic write/flush epoch from guest threads
static _Atomic(vc_atomic_u32 *) vc_pool_chunk_gen;  // per 256 KB (64-page) chunk coarse flush epoch
static uint64_t vc_pool_write_npages;
static pthread_mutex_t vc_pool_write_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t *vc_page_pool_chk;  // render-thread snapshot of vc_pool_write_gen[hp] | 0x80000000u
static TexPoolSeqTracker vc_pool_seq = TEX_POOL_SEQ_INIT;

static vc_atomic_u32 *vc_pool_write_ensure(void) {
    vc_atomic_u32 *arr = atomic_load_explicit(&vc_pool_write_gen, memory_order_acquire);
    if (arr) return arr;
    pthread_mutex_lock(&vc_pool_write_lock);
    arr = atomic_load_explicit(&vc_pool_write_gen, memory_order_relaxed);
    if (!arr && HEAP_BASE && HEAP_MAX >= VC_PAGE) {
        uint64_t np = HEAP_MAX / VC_PAGE;
        uint64_t nc = (np + TEX_POOL_CHUNK_PAGES - 1u) >> TEX_POOL_CHUNK_SHIFT;
        vc_atomic_u32 *carr = calloc(nc, sizeof *carr);
        arr = calloc(np, sizeof *arr);
        if (arr && carr) {
            vc_pool_write_npages = np;
            atomic_store_explicit(&vc_pool_chunk_gen, carr, memory_order_release);
            atomic_store_explicit(&vc_pool_write_gen, arr, memory_order_release);
        } else {
            free(carr);
            free(arr);
            arr = NULL;
        }
    }
    pthread_mutex_unlock(&vc_pool_write_lock);
    return arr;
}

static void vc_pool_write_bump(uint64_t addr, uint64_t size) {
    if (!addr || !size || addr > UINT64_MAX - size || !HEAP_BASE || !HEAP_MAX) return;
    uint64_t hlo = HEAP_BASE, hhi = HEAP_BASE + HEAP_MAX;
    uint64_t end = addr + size;
    if (end <= hlo || addr >= hhi) return;
    uint64_t lo = addr > hlo ? addr - hlo : 0;
    uint64_t hi = (end < hhi ? end : hhi) - hlo;
    vc_atomic_u32 *arr = vc_pool_write_ensure();
    if (!arr || !vc_pool_write_npages) return;
    vc_atomic_u32 *carr = atomic_load_explicit(&vc_pool_chunk_gen, memory_order_acquire);
    uint64_t p0 = lo / VC_PAGE;
    uint64_t p1 = (hi + VC_PAGE - 1) / VC_PAGE;
    tex_pool_write_mark(&vc_pool_seq, arr, carr, vc_pool_write_npages, p0, p1);
}
#endif

void backend_pool_written(uint64_t addr, uint64_t size) {
#ifdef __ANDROID__
    if (!addr || !size || addr > UINT64_MAX - size) return;
    atomic_fetch_add_explicit(&stat_nvn_pool_flush_calls, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&stat_nvn_pool_flush_total, 1, memory_order_release);
    atomic_fetch_add_explicit(&stat_nvn_pool_flush_bytes, size, memory_order_relaxed);
    vc_pool_write_bump(addr, size);
#else
    (void)addr;
    (void)size;
#endif
}
#if defined(__ANDROID__) && defined(__aarch64__)
__attribute__((target("crc")))
static uint64_t vc_hash_page_crc32(const uint8_t *p) {
    uint32_t a = 0x243F6A88u, b = 0x13198A2Eu, c = 0xA4093822u, d = 0x082EFA98u;
    const uint64_t *w = (const uint64_t *)p;
    for (int i = 0; i < (int)(VC_PAGE / 32); i++, w += 4) {
        a = __crc32cd(a, w[0]);
        b = __crc32cd(b, w[1]);
        c = __crc32cd(c, w[2]);
        d = __crc32cd(d, w[3]);
    }
    // (the lanes are mixed with a multiply, not XORed: CRC is linear, so equal changes in two lanes - the shared
    // corners of a text / UI quad - cancelled in a ^ c and the page looked unchanged: stale buffers, flicker)
    uint64_t h0 = ((uint64_t)a << 32) | b, h1 = ((uint64_t)c << 32) | d;
    h1 *= 0x9E3779B97F4A7C15ull;
    h1 ^= h1 >> 29;
    return (h0 ^ h1) * 0xC2B2AE3D27D4EB4Full ^ h1;
}
#endif
static uint64_t vc_hash_page(const uint8_t *p) {
#if defined(__ANDROID__) && defined(__aarch64__)
    static int has_crc = -1;
    if (has_crc < 0) {
        has_crc = env_flag("LARECOMP_MALI_VCACHE_CRC", true) && ((getauxval(AT_HWCAP) & HWCAP_CRC32) != 0);
    }
    if (has_crc) return vc_hash_page_crc32(p);
#endif
    uint64_t a = 0x243F6A8885A308D3ull, b = 0x13198A2E03707344ull;
    uint64_t c = 0xA4093822299F31D0ull, d = 0x082EFA98EC4E6C89ull;
    const uint64_t *w = (const uint64_t *)p;
    for (int i = 0; i < (int)(VC_PAGE / 32); i++, w += 4) {
        a = (a ^ w[0]) * 0x9E3779B97F4A7C15ull;
        b = (b ^ w[1]) * 0xC2B2AE3D27D4EB4Full;
        c = (c ^ w[2]) * 0x165667B19E3779F9ull;
        d = (d ^ w[3]) * 0x85EBCA77C2B2AE63ull;
    }
    uint64_t h = (a ^ (a >> 29)) + (b ^ (b >> 31)) + (c ^ (c >> 27)) + (d ^ (d >> 33));
    return h ^ (h >> 30);
}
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
static uint64_t vc_total_pages;
#ifdef __ANDROID__
static void mali_gpu_read_note_cpu_only(uint64_t off, uint64_t size) {
    if (!gmem_mali_bda || !mali_heap_noncoherent || !mali_bda_bound_flush || !size || !gmem_mem) return;
    if (off >= gmem_mem_size) return;
    if (size > gmem_mem_size - off) size = gmem_mem_size - off;
    if (!vc_page_gpu || !vc_total_pages) { mali_gpu_read_note(off, size); return; }
    uint64_t end = off + size;
    uint64_t p0 = off / VC_PAGE, p1 = (end + VC_PAGE - 1) / VC_PAGE;
    uint64_t heap_pg_base = VC_HEAP_OFF / VC_PAGE;
    uint64_t run_lo = 0;
    bool in_run = false;
    for (uint64_t p = p0; p < p1; p++) {
        uint64_t idx = heap_pg_base + p;
        bool is_gpu = idx < vc_total_pages && vc_page_gpu[idx] != 0;
        if (!is_gpu) {
            if (!in_run) {
                run_lo = p == p0 ? off : p * VC_PAGE;
                in_run = true;
            }
        } else if (in_run) {
            uint64_t run_hi = p * VC_PAGE;
            if (run_hi > end) run_hi = end;
            if (run_hi > run_lo) mali_gpu_read_note(run_lo, run_hi - run_lo);
            in_run = false;
        }
    }
    if (in_run && end > run_lo) mali_gpu_read_note(run_lo, end - run_lo);
}
#endif
static bool pt_init(void) {
    if (pt_state >= 0) return pt_state;
    if (gcopy_mode && !g_vk.map_placed && !vk_heap_file_asked()) {
        plat_write_tracking_enable(ALIAS_BASE, ALIAS_BASE + ALIAS_SIZE);
        plat_write_tracking_enable(HEAP_BASE, HEAP_BASE + HEAP_MAX);
    }
    uint64_t pg = VC_PAGE, one;
    int n = -1;
    uint64_t probed_rel = 0;
#ifdef __ANDROID__
    n = plat_written_pages(ALIAS_BASE, VC_PAGE, &one, 1, &pg);
    if (n < 0 || pg != VC_PAGE) {
        n = plat_written_pages(HEAP_BASE, VC_PAGE, &one, 1, &pg);
        probed_rel = VC_HEAP_OFF;
    }
#else
    n = plat_written_pages(HEAP_BASE, VC_PAGE, &one, 1, &pg);
    probed_rel = 0;
#endif
    pt_state = n >= 0 && pg == VC_PAGE;
    if (!pt_state) { LOG("[vk] no page write tracking (%d, page %llu)\n", n, (unsigned long long)pg); return false; }
    vc_total_pages = vc_span_bytes() / VC_PAGE;
    vc_page_gen = calloc(vc_total_pages, sizeof *vc_page_gen);
    vc_page_gpu = calloc(vc_total_pages, 1);
    vc_page_gen[probed_rel / VC_PAGE] = ++vc_gen;  // (the probe took that first page's tracking)
    return true;
}

// Stamp heap dirty blocks consumed by non-texture callers (mali_heap_pre_submit_flush) so vk_pages_changed doesn't
// lose texture write tracking on shared wt[1] pages.
static void vc_note_heap_dirty(uint64_t base_off, uint64_t csz, const uint64_t *pages, int n, uint64_t pg, uint32_t *gen) {
    if (!vc_page_gen || !n) return;
    if (!*gen) *gen = ++vc_gen;
    uint32_t g = *gen;
    if (n < 0 || n >= 16384) {
        uint64_t lo = VC_HEAP_OFF + base_off, hi = VC_HEAP_OFF + base_off + csz;
        for (uint64_t p = lo / VC_PAGE; p < hi / VC_PAGE && p < vc_total_pages; p++) vc_page_gen[p] = g;
        return;
    }
    uint64_t step = pg >= VC_PAGE ? pg / VC_PAGE : 1;
    for (int k = 0; k < n; k++) {
        uint64_t p = (VC_HEAP_OFF + (pages[k] - HEAP_BASE)) / VC_PAGE;
        for (uint64_t s = 0; s < step && p + s < vc_total_pages; s++) vc_page_gen[p + s] = g;
    }
}

// Texture upload checks (textures.c): may guest memory [addr, addr + size) have changed since generation `since`?
// 0: no CPU write since, 1: written, -1: unknown (no tracking, outside the heap, or pages the GPU writes).
// *now: the generation to pass next time.
// When cvalid/cgen/cflags are provided, caches the NVN memory pool lookup across frames until the pool table changes.
int vk_pages_changed_cached(uint64_t addr, uint64_t size, uint32_t since, uint32_t *now,
                            uint32_t *cgen, uint32_t *cflags, bool *cvalid, bool allow_cached) {
    if (now) *now = 0;
    if (!size || !vc_in_heap(addr, size) || !pt_init()) return -1;
    uint64_t hlo = (addr - HEAP_BASE) & ~(VC_PAGE - 1), hhi = (addr - HEAP_BASE + size + VC_PAGE - 1) & ~(VC_PAGE - 1);
    static uint64_t pages[4096];
    uint64_t pg = VC_PAGE;
    int n = -1;
#ifdef __ANDROID__
    if (!(gmem_mali_bda && mali_bda_bound_flush))
        n = plat_written_pages(HEAP_BASE + hlo, hhi - hlo, pages, 4096, &pg);
#else
    n = plat_written_pages(HEAP_BASE + hlo, hhi - hlo, pages, 4096, &pg);
#endif
    if (n < 0) {
#ifdef __ANDROID__
        static int tex_nvn_pool_on = -1;
        // Off by default (v79): trusting pool CPU-access flags saves CPU hashing, but the Find X8 is GPU-bound at the
        // 40 fps cap; A/B grass 2x300 s: -0.4 fps / +5% CPU exec with it off, no temperature difference.
        if (tex_nvn_pool_on < 0) tex_nvn_pool_on = env_flag("LARECOMP_TEX_NVN_POOL", false);
        if (gmem_mali_bda && mali_bda_bound_flush && tex_nvn_pool_on) {
            vc_atomic_u32 *pw_arr = vc_pool_write_ensure();
            if (!pw_arr || !vc_pool_write_npages) return -1;
            uint32_t cur_pool_gen = nvn_pool_table_generation();
            uint32_t pflags = 0;
            if (cvalid && cgen && cflags) {
                if (!*cvalid || *cgen != cur_pool_gen) {
                    uint32_t snap_gen = 0;
                    *cflags = nvn_pool_flags_at_gen(addr, size, &snap_gen);
                    *cgen = snap_gen;
                    *cvalid = true;
                }
                pflags = *cflags;
            } else {
                pflags = nvn_pool_flags_at_gen(addr, size, NULL);
            }
            bool has_pool_flushes =
                atomic_load_explicit(&stat_nvn_pool_flush_total, memory_order_acquire) > 0;
            bool used_noaccess = false;
            vc_atomic_u32 *pw_chunks = atomic_load_explicit(&vc_pool_chunk_gen, memory_order_acquire);
            int r = tex_pool_pages_changed(
                &vc_pool_seq, pw_arr, pw_chunks, vc_pool_write_npages,
                vc_page_gpu, VC_HEAP_OFF / VC_PAGE, vc_total_pages,
                HEAP_BASE, HEAP_MAX, VC_PAGE,
                addr, size, since, now, pflags, has_pool_flushes, allow_cached, &used_noaccess);
            if (r == TEX_POOL_WATCH_CLEAN) {
                if (used_noaccess) atomic_fetch_add_explicit(&stat_tex_pool_skip_noaccess, 1, memory_order_relaxed);
                else atomic_fetch_add_explicit(&stat_tex_pool_skip_cached, 1, memory_order_relaxed);
            } else if (r == TEX_POOL_WATCH_DIRTY) {
                atomic_fetch_add_explicit(&stat_tex_pool_dirty_hits, 1, memory_order_relaxed);
            }
            return r;
        }
#else
        (void)cgen;
        (void)cflags;
        (void)cvalid;
        (void)allow_cached;
#endif
        return -1;
    }
    uint64_t lo = VC_HEAP_OFF + hlo, hi = VC_HEAP_OFF + hhi;
    uint32_t g = ++vc_gen;
    if (n >= 4096) {
        for (uint64_t p = lo / VC_PAGE; p < hi / VC_PAGE && p < vc_total_pages; p++) vc_page_gen[p] = g;
    } else {
        uint64_t step = pg >= VC_PAGE ? pg / VC_PAGE : 1;
        for (int k = 0; k < n; k++) {
            uint64_t p = (VC_HEAP_OFF + (pages[k] - HEAP_BASE)) / VC_PAGE;
            for (uint64_t s = 0; s < step && p + s < vc_total_pages; s++) vc_page_gen[p + s] = g;
        }
    }
#ifdef __ANDROID__
    if (gmem_mali_bda && mali_heap_noncoherent && !mali_bda_bound_flush && n > 0) {
        // plat_written_pages cleared the wt dirty bit for the entire pg-sized (512 KB) block(s) touched; flush the
        // full blocks so adjacent UBO/VBO/SSBO data in the same coarse block isn't left unflushed to GPU DRAM.
        if (n >= 4096) {
            uint64_t f_lo = hlo & ~(pg - 1), f_hi = (hhi + pg - 1) & ~(pg - 1);
            mali_flush_span(f_lo, f_hi - f_lo);
        } else {
            uint64_t cur_lo = (pages[0] - HEAP_BASE) & ~(pg - 1), cur_hi = cur_lo + pg;
            for (int k = 1; k < n; k++) {
                uint64_t po = (pages[k] - HEAP_BASE) & ~(pg - 1), pe = po + pg;
                if (po <= cur_hi) {
                    if (pe > cur_hi) cur_hi = pe;
                } else {
                    mali_flush_span(cur_lo, cur_hi - cur_lo);
                    cur_lo = po;
                    cur_hi = pe;
                }
            }
            mali_flush_span(cur_lo, cur_hi - cur_lo);
        }
    }
#endif
    if (now) *now = g;
    int changed = 0;
    for (uint64_t p = lo / VC_PAGE; p < hi / VC_PAGE && p < vc_total_pages; p++) {
        if (vc_page_gpu[p]) return -1;
        if (vc_page_gen[p] > since) changed = 1;
    }
    return changed;
}

int vk_pages_changed(uint64_t addr, uint64_t size, uint32_t since, uint32_t *now) {
    return vk_pages_changed_cached(addr, size, since, now, NULL, NULL, NULL, true);
}

uint32_t vk_pool_flush_seq(void) {
#ifdef __ANDROID__
    return atomic_load_explicit(&vc_pool_seq.seq, memory_order_acquire);
#else
    return 0;
#endif
}

// Heap pages [lo, hi) (offsets) written by the GPU: never cached from now on.
static void vc_mark_gpu(uint64_t lo, uint64_t hi) {
    if (!pt_init()) return;
    static int logn = -1;  // (LARECOMP_LOG_VC_GPU=1: the first ranges newly taken as GPU-written, heap offsets)
    if (logn < 0) logn = getenv("LARECOMP_LOG_VC_GPU") ? 40 : 0;
    lo += VC_HEAP_OFF, hi += VC_HEAP_OFF;  // (heap offsets -> the page tables')
    uint64_t fresh = 0;
    for (uint64_t p = lo / VC_PAGE; p < (hi + VC_PAGE - 1) / VC_PAGE && p < vc_total_pages; p++) fresh += !vc_page_gpu[p], vc_page_gpu[p] = 1;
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
    atomic_store(&g_gmem_store_seq, vk_pending_seq());
    note_nonraster_write();
    for (int i = 0; i < 16; i++) {
        uint64_t a = st.sbuf[stage][i].addr, sz = st.sbuf[stage][i].size;
        if (a >= HEAP_BASE && sz && a - HEAP_BASE < HEAP_MAX) {
            if (sz > HEAP_MAX - (a - HEAP_BASE)) sz = HEAP_MAX - (a - HEAP_BASE);
            guest_copy_invalidate(a, a + sz);
        }
    }
#ifdef __ANDROID__
    if (gmem_mali_bda && mali_heap_noncoherent && mali_inv_mode() >= 2) {
        uint64_t pend = vk_pending_seq();
        for (int i = 0; i < 16; i++) {
            uint64_t a = st.sbuf[stage][i].addr, sz = st.sbuf[stage][i].size;
            if (a >= HEAP_BASE && sz && a - HEAP_BASE < gmem_size) {
                uint64_t off = a - HEAP_BASE;
                if (sz > gmem_size - off) sz = gmem_size - off;
                mali_inv_queue(off, sz, pend);
            }
        }
    }
#endif
    vtx_hazard = true;  // (the next pass's vertex stage may read it: begin_pass's barrier)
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
            if (n > 0 && vc_page_gpu && !vc_page_gpu[vc_to_rel(a) / VC_PAGE]) {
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
        if (!vc_on) LOG("[vk] vertex cache off (LARECOMP_VK_VCACHE=0)\n");
        if (vc_on && !pt_init()) {
            LOG("[vk] vertex cache off: no page write tracking\n");
            vc_on = 0;
        }
    }
#ifdef __ANDROID__
    bool cpu_fill = !gmem_buf && gcopy_mode;  // (Qualcomm's driver: filled from the CPU - vc_flush)
    // (the heap in blocks, no placed maps for the physical memory region: that region's ranges filled from the CPU, by
    // the write tracking turned on for it alone - vk_heap_place; the heap's as with any placed heap)
    bool alias_fill = gmem_buf && hch_size;
#else
    bool cpu_fill = false, alias_fill = false;
#endif
    if (!vc_on || (!gmem_buf && !cpu_fill) || !size) return false;
    if (size > VC_MAX_RANGE) { prof_vc_why[0] += size; return false; }
#ifdef __ANDROID__
    bool in_heap = (!gmem_mali_bda || mali_bda_vcache_on()) && addr >= HEAP_BASE &&
                   size <= (gmem_buf ? gmem_size : HEAP_MAX) &&
                   addr - HEAP_BASE <= (gmem_buf ? gmem_size : HEAP_MAX) - size;
    bool in_alias = (cpu_fill || gmem_mali_bda || alias_fill) && vc_alias_on() && vc_in_alias(addr, size);
#else
    bool in_heap = addr >= HEAP_BASE && size <= (gmem_buf ? gmem_size : HEAP_MAX) &&
                   addr - HEAP_BASE <= (gmem_buf ? gmem_size : HEAP_MAX) - size;
    bool in_alias = false;
#endif
    if (!in_heap && !in_alias) { prof_vc_why[1] += size; return false; }
    uint64_t rel = vc_to_rel(addr);
    uint64_t lo = rel & ~(VC_PAGE - 1), hi = (rel + size + VC_PAGE - 1) & ~(VC_PAGE - 1);
    uint64_t pend = vk_pending_seq(), frame = renderer_present_count();
    uint64_t h = (lo * 0x9E3779B97F4A7C15ull) ^ (hi * 0xC2B2AE3D27D4EB4Full);
    uint32_t slot = (uint32_t)(h ^ (h >> 32)) & (VC_TAB - 1), free_slot = ~0u, old_slot = ~0u;
    VcEnt *e = NULL;
    for (int probe = 0; probe < 32; probe++, slot = (slot + 1) & (VC_TAB - 1)) {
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
                                 .usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                          VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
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
    *off = rel - lo;
    return true;
}

#ifdef __ANDROID__
static bool ucache_range_hazard(uint64_t addr, uint64_t size) {
    uint64_t end = addr + size;
    if (bcopy_npend && bcopy_pending(addr, end)) return true;
    for (uint64_t blk = addr >> 8; blk <= (end - 1) >> 8; blk++)
        if (ubo_inline_has(blk)) return true;
    if (vc_page_gpu) {
        if (end > ALIAS_BASE && addr < ALIAS_BASE + ALIAS_SIZE) {
            uint64_t lo = addr >= ALIAS_BASE ? addr - ALIAS_BASE : 0;
            uint64_t hi = (end <= ALIAS_BASE + ALIAS_SIZE ? end : ALIAS_BASE + ALIAS_SIZE) - ALIAS_BASE;
            for (uint64_t p = lo / VC_PAGE; p <= (hi - 1) / VC_PAGE && p < vc_total_pages; p++)
                if (vc_page_gpu[p]) return true;
        }
        if (HEAP_BASE && end > HEAP_BASE && addr < HEAP_BASE + HEAP_MAX) {
            uint64_t lo = VC_HEAP_OFF + (addr >= HEAP_BASE ? addr - HEAP_BASE : 0);
            uint64_t hi = VC_HEAP_OFF + ((end <= HEAP_BASE + HEAP_MAX ? end : HEAP_BASE + HEAP_MAX) - HEAP_BASE);
            for (uint64_t p = lo / VC_PAGE; p <= (hi - 1) / VC_PAGE && p < vc_total_pages; p++)
                if (vc_page_gpu[p]) return true;
        }
    }
    if (gres_state == 1 && end > HEAP_BASE && addr < HEAP_BASE + HEAP_MAX) {
        uint64_t hlo = addr >= HEAP_BASE ? addr - HEAP_BASE : 0, hhi = end - HEAP_BASE;
        for (int i = 0; i < ga_nres; i++)
            if (ga_res[i].live && ga_res[i].lo < hhi && hlo < ga_res[i].hi) return true;
    }
    bool hit = false;
    pthread_mutex_lock(&gc_lock);
    for (int i = 0; i < gc_nback && !hit; i++)
        if (gc_back[i].addr < end && addr < gc_back[i].addr + gc_back[i].len) hit = true;
    pthread_mutex_unlock(&gc_lock);
    if (hit) return true;
    pthread_mutex_lock(&wb_lock);
    for (int i = 0; i < WB_SLOTS && !hit; i++) {
        if (!wb_ent[i].busy) continue;
        uint64_t wsz = wb_ent[i].guest_size ? wb_ent[i].guest_size : wb_ent[i].size;
        if (wb_ent[i].addr < end && addr < wb_ent[i].addr + wsz) hit = true;
    }
    pthread_mutex_unlock(&wb_lock);
    return hit;
}

static bool ucache_lookup(uint64_t addr, uint64_t size, VkBuffer *buf, VkDeviceSize *off) {
    static int on = -1;
    static uint64_t min_sz = 0;
    if (on < 0) {
        const char *e = getenv("LARECOMP_VK_UBO_CACHE");
        on = e ? atoi(e) != 0 : 0;
        const char *em = getenv("LARECOMP_VK_UBO_CACHE_MIN");
        min_sz = em && atol(em) > 0 ? (uint64_t)atol(em) : (g_vk.props.vendorID == 0x13B5 ? 1024 : 512);
    }
    if (!on || !size || size < min_sz) return false;
    bool bda_ok = gmem_mali_bda && mali_bda_vcache_on() && gmem_buf && sync_lag_active();
    if ((!bda_ok && (gmem_placed || !gcopy_mode)) || !pt_init()) return false;
    uint64_t align = g_vk.props.limits.minUniformBufferOffsetAlignment;
    if (align && (addr & (align - 1))) return false;
    if (ucache_range_hazard(addr, size)) return false;
    return vcache_lookup(addr, size, buf, off);
}

static bool bcopy_ga_span(uint64_t addr, uint64_t size, int kind, VkSpan *out) {
    if (!gcopy_mode || gres_state != 1 || addr < HEAP_BASE || !size) return false;
    uint64_t off = addr - HEAP_BASE;
    for (int i = 0; i < ga_nres; i++) {
        GaRes *e = &ga_res[i];
        if (!e->live || e->lo > off || off + size > e->hi) continue;
        uint64_t buf_off = e->off + (off - e->lo);
        if (kind == GC_VTX || !(buf_off % g_vk.props.limits.minUniformBufferOffsetAlignment)) {
            *out = (VkSpan){ga_buf, buf_off, (void *)(uintptr_t)addr};
            return true;
        }
        static int nlog;
        if (nlog++ < 8)
            LOG("[vk] uniforms at %llx read before a Mali GPU buffer copy into them lands (offset not aligned)\n",
                (unsigned long long)addr);
        return false;
    }
    return false;
}

static bool mali_gpu_buffer_copy(uint64_t src, uint64_t dst, uint64_t size) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("LARECOMP_MALI_GPU_BUFCOPY");
        on = e ? atoi(e) != 0 : (g_vk.props.vendorID == 0x13B5);
    }
    if (!on || !gcopy_mode || !gres_init() || gmem_placed || !size || size > 65536 || bcopy_npend >= BCOPY_PEND) return false;
    if (bcopy_is_hot_dst(dst, size)) return false;
    if (src < HEAP_BASE || src + size > HEAP_BASE + HEAP_MAX || dst < HEAP_BASE || dst + size > HEAP_BASE + HEAP_MAX) return false;
    if (src < dst + size && dst < src + size) return false;
    if (!bc_arena_of(src, size)) {
        static int nskip;
        if (nskip++ < 12) LOG("[bc-gpu-skip] no-arena src=%llx dst=%llx sz=%llu\n",
                              (unsigned long long)src, (unsigned long long)dst, (unsigned long long)size);
        return false;
    }

    uint64_t done = vk_completed_seq();
    gcopy_retire(done);
    wb_apply(done);

    uint64_t c_lo[2] = {src, dst}, c_hi[2] = {src + size, dst + size};
    pthread_mutex_lock(&gc_lock);
    bool gc_bad = gc_nback >= GC_BACK_MAX;
    for (int i = 0; i < gc_nback && !gc_bad; i++) {
        if (gc_back[i].shadow) continue;  // (arena slot: GPU order on ga_buf stays valid)
        for (int j = 0; j < 2; j++)
            if (gc_back[i].addr < c_hi[j] && c_lo[j] < gc_back[i].addr + gc_back[i].len) gc_bad = true;
    }
    pthread_mutex_unlock(&gc_lock);
    if (gc_bad) {
        static int nskip;
        if (nskip++ < 12) LOG("[bc-gpu-skip] gc-bad src=%llx dst=%llx sz=%llu nback=%d\n",
                              (unsigned long long)src, (unsigned long long)dst, (unsigned long long)size, gc_nback);
        return false;
    }

    bool wb_bad = false;
    pthread_mutex_lock(&wb_lock);
    for (int i = 0; i < WB_SLOTS && !wb_bad; i++) {
        if (!wb_ent[i].busy) continue;
        uint64_t wsz = wb_ent[i].guest_size ? wb_ent[i].guest_size : wb_ent[i].size;
        for (int j = 0; j < 2; j++)
            if (wb_ent[i].addr < c_hi[j] && c_lo[j] < wb_ent[i].addr + wsz) wb_bad = true;
    }
    pthread_mutex_unlock(&wb_lock);
    if (wb_bad) {
        static int nskip;
        if (nskip++ < 12) LOG("[bc-gpu-skip] wb-bad src=%llx dst=%llx sz=%llu\n",
                              (unsigned long long)src, (unsigned long long)dst, (unsigned long long)size);
        return false;
    }

    vk_end_pass();
    uint64_t src_off = src - HEAP_BASE, dst_off = dst - HEAP_BASE;
    uint64_t lo_d = dst_off & ~255ull, hi_d = (dst_off + size + 255) & ~255ull;
    GaRes *D = gres_get(lo_d, hi_d, true);
    if (!D) return false;
    GaRes *S = NULL;
    for (int i = 0; i < ga_nres; i++) {
        if (ga_res[i].live && ga_res[i].lo <= src_off && src_off + size <= ga_res[i].hi) { S = &ga_res[i]; break; }
    }
    if (!S) return false;
    gres_sync(S);
    if (D != S) gres_sync(D);

    VkCommandBuffer cb = vk_cmd();
    bufcopy_barrier(cb, true);
    VkBufferCopy cp = {S->off + (src_off - S->lo), D->off + (dst_off - D->lo), size};
    vkCmdCopyBuffer(cb, ga_buf, ga_buf, 1, &cp);
    bufcopy_barrier(cb, false);
    note_nonraster_write();

    uint64_t pend = vk_pending_seq();
    D->stored = true;
    if (!(dst & 255ull) && !(size & 255ull)) {
        uint64_t b0 = (dst_off - D->lo) / 256, b1 = (dst_off + size - 1 - D->lo) / 256;
        for (uint64_t b = b0; b <= b1; b++) D->bseq[b] = pend;
        gc_back_push_arena(D, lo_d, hi_d, pend);
    } else {
        pthread_mutex_lock(&gc_lock);
        if (gc_nback < GC_BACK_MAX)
            gc_back[gc_nback++] = (GcBack){ga_ptr + D->off + (dst_off - D->lo), dst, size, pend,
                                           D->shadow + (dst_off - D->lo), NULL};
        pthread_mutex_unlock(&gc_lock);
    }
    bcopy_pend[bcopy_npend].lo = dst;
    bcopy_pend[bcopy_npend].hi = dst + size;
    bcopy_pend[bcopy_npend++].seq = pend;
    vc_mark_gpu(dst_off, dst_off + size);
    guest_copy_invalidate(dst, dst + size);
    return true;
}

static void vc_flush_if_pend_overlaps(uint64_t addr, uint64_t size) {
    if (!vc_npend || !size) return;
    uint64_t end = addr + size;
    if (end > ALIAS_BASE && addr < ALIAS_BASE + ALIAS_SIZE) {
        uint64_t lo = addr >= ALIAS_BASE ? addr - ALIAS_BASE : 0;
        uint64_t hi = (end <= ALIAS_BASE + ALIAS_SIZE ? end : ALIAS_BASE + ALIAS_SIZE) - ALIAS_BASE;
        for (int i = 0; i < vc_npend; i++) {
            VcEnt *e = &vc_tab[vc_pend[i]];
            if (e->buf && e->lo < hi && lo < e->hi) { renderer_submit(); return; }
        }
    }
    if (HEAP_BASE && end > HEAP_BASE && addr < HEAP_BASE + HEAP_MAX) {
        uint64_t lo = VC_HEAP_OFF + (addr >= HEAP_BASE ? addr - HEAP_BASE : 0);
        uint64_t hi = VC_HEAP_OFF + ((end <= HEAP_BASE + HEAP_MAX ? end : HEAP_BASE + HEAP_MAX) - HEAP_BASE);
        for (int i = 0; i < vc_npend; i++) {
            VcEnt *e = &vc_tab[vc_pend[i]];
            if (e->buf && e->lo < hi && lo < e->hi) { renderer_submit(); return; }
        }
    }
}

static void ga_cpu_write_invalidate(uint64_t addr, uint64_t size) {
    if (gres_state != 1 || !size || addr + size <= HEAP_BASE || addr >= HEAP_BASE + HEAP_MAX) return;
    uint64_t lo = addr >= HEAP_BASE ? addr - HEAP_BASE : 0;
    uint64_t hi = addr + size - HEAP_BASE;
    for (int i = 0; i < ga_nres; i++)
        if (ga_res[i].live && ga_res[i].lo < hi && lo < ga_res[i].hi) ga_res[i].checked = 0;
}

static void bcopy_presync_arena(void) {
    if (!bcopy_npend || gres_state != 1 || gmem_buf) return;
    uint64_t frame = renderer_present_count() + 1;
    for (int i = 0; i < ga_nres && bcopy_npend; i++) {
        GaRes *e = &ga_res[i];
        if (!e->live || e->checked == frame || !bcopy_pending(HEAP_BASE + e->lo, HEAP_BASE + e->hi)) continue;
        const uint8_t *g = (const uint8_t *)(uintptr_t)(HEAP_BASE + e->lo);
        uint64_t len = e->hi - e->lo;
        for (uint64_t b = 0; b < len && bcopy_npend; b += 256) {
            if (!memcmp(g + b, e->shadow + b, 256)) continue;
            uint64_t ba = HEAP_BASE + e->lo + b;
            if (bcopy_pending(ba, ba + 256)) { wait_why = "bcopy (presync arena)"; bcopy_sync_cpu(ba, ba + 256); }
        }
        gres_sync(e);
    }
}

static bool bcopy_ubo_prepare_gpu(uint64_t addr, uint64_t size) {
    static int mode = -2;
    if (mode == -2) {
        const char *e = getenv("LARECOMP_MALI_BCOPY_UBO_GPU");
        // Default -1: run only when !in_pass so Mali tile passes are never broken mid-pass (breaking passes with
        // ALL_COMMANDS barriers regressed SyncWait from 9.8 ms/f to 32.4 ms/f on w6_gcopy_opt_roaa).
        mode = e ? atoi(e) : -1;
    }
    if (!mode || (mode < 0 && in_pass)) return false;
    if (!gcopy_mode || gres_state != 1 || gmem_buf || !bcopy_npend || !size || size > 65536) return false;
    uint64_t al = g_vk.props.limits.minUniformBufferOffsetAlignment;
    if (al && (addr & (al - 1))) return false;
    uint64_t pend = vk_pending_seq();
    for (int i = 0; i < bcopy_nupatch; i++)
        if (bcopy_upatch[i].seq == pend && bcopy_upatch[i].addr <= addr &&
            addr + size <= bcopy_upatch[i].addr + bcopy_upatch[i].size)
            return true;

    VkBufferCopy cps[BCOPY_PEND];
    int nc = 0;
    for (int i = 0; i < bcopy_npend; i++) {
        if (bcopy_pend[i].hi <= addr || bcopy_pend[i].lo >= addr + size) continue;
        uint64_t ov_lo = bcopy_pend[i].lo > addr ? bcopy_pend[i].lo : addr;
        uint64_t ov_hi = bcopy_pend[i].hi < addr + size ? bcopy_pend[i].hi : addr + size;
        if (ov_lo < HEAP_BASE || ov_hi > HEAP_BASE + HEAP_MAX) return false;
        uint64_t o_lo = ov_lo - HEAP_BASE, o_hi = ov_hi - HEAP_BASE;
        GaRes *D = NULL;
        for (int g = 0; g < ga_nres; g++) {
            if (ga_res[g].live && ga_res[g].lo <= o_lo && o_hi <= ga_res[g].hi) { D = &ga_res[g]; break; }
        }
        if (!D) return false;
        cps[nc++] = (VkBufferCopy){D->off + (o_lo - D->lo), ov_lo - addr, ov_hi - ov_lo};
    }
    if (!nc) return false;

    VkSpan sp = vk_transient_copy((const void *)(uintptr_t)addr, size, 256);
    for (int i = 0; i < nc; i++) cps[i].dstOffset += sp.off;
    vk_end_pass();
    VkCommandBuffer cb = vk_cmd();
    VkMemoryBarrier2 pre = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                            .srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                            .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_SHADER_WRITE_BIT,
                            .dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                            .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT};
    VkDependencyInfo pre_di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &pre};
    vkCmdPipelineBarrier2(cb, &pre_di);
    vkCmdCopyBuffer(cb, ga_buf, sp.buf, (uint32_t)nc, cps);
    VkMemoryBarrier2 post = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                             .srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                             .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
                             .dstStageMask = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
                                             VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                             .dstAccessMask = VK_ACCESS_2_UNIFORM_READ_BIT};
    VkDependencyInfo post_di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &post};
    vkCmdPipelineBarrier2(cb, &post_di);
    note_nonraster_write();

    if (bcopy_nupatch == BCOPY_UBO_PATCHES || (bcopy_nupatch && bcopy_upatch[0].seq != pend)) bcopy_nupatch = 0;
    bcopy_upatch[bcopy_nupatch++] = (typeof(bcopy_upatch[0])){addr, size, pend, sp};
    return true;
}

static void bcopy_draw_prepare(const CmdRec *r, bool indexed) {
    if (indexed && bcopy_npend) {
        uint32_t itype = (uint32_t)r->x[1], isz = itype == 0 ? 1 : itype == 1 ? 2 : 4;
        uint64_t iaddr = r->x[3], ib_sz = (uint64_t)(uint32_t)r->x[2] * isz;
        bool gpu_ib = gmem_buf && iaddr >= HEAP_BASE && ib_sz <= gmem_size && iaddr - HEAP_BASE <= gmem_size - ib_sz;
        if (!gpu_ib && iaddr && ib_sz) { wait_why = "bcopy (index buffer)"; bcopy_sync_cpu(iaddr, iaddr + ib_sz); }
    }
    if (!bcopy_npend || gmem_buf) return;
    bcopy_presync_arena();
    for (int s = 0; s < 2; s++) {
        for (int i = 0; i < 18 && bcopy_npend; i++) {
            uint64_t a = st.ubuf[s][i].addr, sz = st.ubuf[s][i].size;
            if (!a || !sz || !bcopy_pending(a, a + sz)) continue;
            VkSpan sp;
            if (!bcopy_ga_span(a, sz, GC_UBO, &sp) && !bcopy_ubo_prepare_gpu(a, sz)) {
                wait_why = "bcopy (UBO)";
                bcopy_sync_cpu(a, a + sz);
            }
        }
    }
    for (int s = 0; s < 16 && bcopy_npend; s++) {
        uint64_t a = st.vbuf[s].addr, sz = st.vbuf[s].size;
        if (!a || !sz || !bcopy_pending(a, a + sz)) continue;
        VkSpan sp;
        if (sz > VC_MAX_RANGE || !bcopy_ga_span(a, sz, GC_VTX, &sp)) { wait_why = "bcopy (vertex stream)"; bcopy_sync_cpu(a, a + sz); }
    }
}
#endif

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
        bool in_alias = lo < VC_HEAP_OFF;
        int j = i + 1;
        for (; j < vc_npend && (vc_tab[vc_pend[j]].lo < VC_HEAP_OFF) == in_alias &&
               vc_tab[vc_pend[j]].lo <= hi + 64 * VC_PAGE; j++)
            if (vc_tab[vc_pend[j]].hi > hi) hi = vc_tab[vc_pend[j]].hi;
        uint64_t pg = VC_PAGE;
        int n = -1;
#ifdef __ANDROID__
        if (!(!in_alias && gmem_mali_bda && mali_bda_bound_flush))
            n = plat_written_pages(vc_to_addr(lo), hi - lo, pages, 4096, &pg);
#else
        n = plat_written_pages(vc_to_addr(lo), hi - lo, pages, 4096, &pg);
#endif
        prof_vc_queries++;
        if (n < 0 || n >= 4096) {
#ifdef __ANDROID__
            static int vc_hash_on = -1, vc_calm_on = -1, pool_trust_on = -1, trust_cached_on = -1;
            if (vc_hash_on < 0) {
                const char *he = getenv("LARECOMP_MALI_VCACHE_HASH");
                vc_hash_on = he ? atoi(he) != 0 : 1;
                // Off by default (v78): a buffer calm for 16 frames was not hashed again in the same frame, and a
                // CPU_CACHED pool's pages were trusted until the game flushed them. Both let a vertex buffer the game
                // rewrites (streamed LOD meshes in reused pool memory) be drawn from its old copy: a far sky island
                // drawn flattened into a streak for 4 frames (Find X8, 2026-12-01). mamcjr's #114 review names the same
                // holes (pool Initialize/Finalize/MapVirtual don't bump the epoch, aliases, the same-frame skip).
                vc_calm_on = env_flag("LARECOMP_MALI_VCACHE_CALM", false);
                pool_trust_on = env_flag("LARECOMP_NVN_POOL_TRUST", false);  // (v79: off, see LARECOMP_TEX_NVN_POOL)
                trust_cached_on = env_flag("LARECOMP_NVN_POOL_TRUST_CACHED", false);
                LOG("[vk] vertex cache: calm skip %s, pool trust %s, CPU_CACHED pool trust %s\n", vc_calm_on ? "on" : "off",
                    pool_trust_on ? "on" : "off", pool_trust_on && trust_cached_on ? "on" : "off");
            }
            if (n < 0 && !in_alias && gmem_mali_bda && mali_bda_bound_flush && vc_hash_on) {
                if (!vc_page_hash && vc_total_pages) vc_page_hash = calloc(vc_total_pages, sizeof *vc_page_hash);
                if (!vc_page_chk && vc_total_pages) vc_page_chk = calloc(vc_total_pages, sizeof *vc_page_chk);
                vc_atomic_u32 *pw_arr = pool_trust_on ? vc_pool_write_ensure() : NULL;
                if (pool_trust_on && pw_arr && !vc_page_pool_chk && vc_pool_write_npages)
                    vc_page_pool_chk = calloc(vc_pool_write_npages, sizeof *vc_page_pool_chk);
                bool has_pool_flushes =
                    atomic_load_explicit(&stat_nvn_pool_flush_calls, memory_order_relaxed) > 0;
                if (vc_page_hash) {
                    uint64_t cur_frame = renderer_present_count();
                    uint64_t heap_pg_base = VC_HEAP_OFF / VC_PAGE;
                    uint32_t cur_pool_gen = (pool_trust_on && pw_arr && vc_page_pool_chk) ? nvn_pool_table_generation() : 0;
                    for (int k = i; k < j; k++) {
                        VcEnt *ve = &vc_tab[vc_pend[k]];
                        uint32_t pflags = 0;
                        if (pool_trust_on && pw_arr && vc_page_pool_chk) {
                            if (!ve->pool_valid || ve->pool_gen != cur_pool_gen) {
                                uint32_t snap_gen = 0;
                                ve->pool_flags = nvn_pool_flags_at_gen(vc_to_addr(ve->lo), ve->hi - ve->lo, &snap_gen);
                                ve->pool_gen = snap_gen;
                                ve->pool_valid = true;
                            }
                            pflags = ve->pool_flags;
                        }
                        uint32_t cpu_access = pflags & NVN_POOL_FLAG_CPU_MASK;
                        bool trust_noaccess = (cpu_access == NVN_POOL_FLAG_CPU_NO_ACCESS) && ve->gen != 0;
                        bool trust_cached = trust_cached_on && (cpu_access == NVN_POOL_FLAG_CPU_CACHED) && ve->gen != 0 && has_pool_flushes;
                        bool trust_entry = trust_noaccess || trust_cached;
                        bool same_frame = (ve->check_frame == cur_frame);
                        if (!trust_entry && vc_calm_on && ve->gen && ve->calm >= 16 && same_frame) continue;
                        uint64_t p0 = ve->lo / VC_PAGE, p1 = ve->hi / VC_PAGE;
                        bool any_dirty = false;
                        for (uint64_t p = p0; p < p1 && p < vc_total_pages; p++) {
                            if (vc_page_gen[p] == g) { any_dirty = true; continue; }
                            uint64_t hp = p >= heap_pg_base ? p - heap_pg_base : ~0ull;
                            bool have_hp = pw_arr && vc_page_pool_chk && hp < vc_pool_write_npages;
                            uint32_t pw = have_hp ? atomic_load_explicit(&pw_arr[hp], memory_order_acquire) : 0;
                            uint32_t tag = (pw & 0x7FFFFFFFu) | 0x80000000u;
                            if (trust_entry && have_hp && vc_page_pool_chk[hp] == tag &&
                                (!vc_page_gpu || !vc_page_gpu[p])) {
                                if (trust_noaccess) stat_vc_skip_noaccess++;
                                else stat_vc_skip_cached++;
                                continue;
                            }
                            if (vc_page_chk && vc_page_chk[p] == g) continue;
                            uint64_t h = vc_hash_page((const uint8_t *)(uintptr_t)vc_to_addr(p * VC_PAGE));
                            if (vc_page_chk) vc_page_chk[p] = g;
                            if (have_hp) vc_page_pool_chk[hp] = tag;
                            if (!vc_page_gen[p] || vc_page_hash[p] != h) {
                                vc_page_hash[p] = h;
                                vc_page_gen[p] = g;
                                any_dirty = true;
                            }
                        }
                        ve->check_frame = cur_frame;
                        if (any_dirty) ve->calm = 0;
                        else if (!same_frame && ve->calm < 65535) ve->calm++;
                    }
                } else {
                    for (uint64_t p = lo / VC_PAGE; p < hi / VC_PAGE && p < vc_total_pages; p++) vc_page_gen[p] = g;
                }
            } else
#endif
            {
                for (uint64_t p = lo / VC_PAGE; p < hi / VC_PAGE && p < vc_total_pages; p++) vc_page_gen[p] = g;
            }
#ifdef __ANDROID__
            if (!in_alias && gmem_mali_bda && mali_heap_noncoherent && !mali_bda_bound_flush) {
                uint64_t hlo = (lo - VC_HEAP_OFF) & ~(pg - 1), hhi = ((hi - VC_HEAP_OFF) + pg - 1) & ~(pg - 1);
                mali_flush_span(hlo, hhi - hlo);
            }
#endif
        } else {
            uint64_t step = pg >= VC_PAGE ? pg / VC_PAGE : 1;
            for (int k = 0; k < n; k++) {
                uint64_t p = vc_to_rel(pages[k]) / VC_PAGE;
                for (uint64_t s = 0; s < step && p + s < vc_total_pages; s++) vc_page_gen[p + s] = g;
#ifdef __ANDROID__
                if (!in_alias && gmem_mali_bda && mali_heap_noncoherent && !mali_bda_bound_flush)
                    mali_flush_span(pages[k] - HEAP_BASE, pg);
#endif
            }
        }
        if (n > 0) prof_vc_scan_pages += (uint64_t)n;
        i = j;
    }
    prof_vc_scan_ns += SDL_GetTicksNS() - t0;
    VkCommandBuffer cb = VK_NULL_HANDLE;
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
        if (nc && !cb) cb = vk_upload_cmd();
#ifdef __ANDROID__
        // Under sync_lag=1, the game CPU can begin Frame N+1 and overwrite dynamic vertex/index pages in HEAP_BASE
        // (such as dialogue/mission text quads) while Frame N's GPU copy from gmem_buf is still queued. Snapshot
        // dirty heap pages on the CPU into vk_transient instead (zero overhead on static world buffers where nc == 0).
        static int vc_synclag_snap = -1;
        if (vc_synclag_snap < 0) vc_synclag_snap = env_flag("LARECOMP_VC_SYNCLAG_SNAP", true);
        if (nc && gmem_buf && e->lo >= VC_HEAP_OFF && !(vc_synclag_snap && synclag_vamm_copy_on())) {
#else
        if (nc && gmem_buf && e->lo >= VC_HEAP_OFF) {  // (heap entries only: logical rel -> heap buffer offset)
#endif
#ifdef __ANDROID__
            static int flush_coal = -1;
            if (flush_coal < 0) {
                const char *fe = getenv("LARECOMP_MALI_FLUSH_COALESCE");
                flush_coal = !fe || atoi(fe) != 0;
            }
#endif
            for (int k = 0; k < nc; k++) {
                cp[k].srcOffset -= VC_HEAP_OFF;
#ifdef __ANDROID__
                if (gmem_mali_bda && mali_heap_noncoherent && mali_bda_bound_flush) {
                    if (flush_coal) mali_gpu_read_note(cp[k].srcOffset, cp[k].size);
                    else mali_flush_span(cp[k].srcOffset, cp[k].size);
                }
#endif
            }
            heap_copy(cb, e->buf, (uint32_t)nc, cp, true);
        }
        else if (nc) {  // (copy mode or ALIAS_BASE with relocated heap: written pages go through the upload ring)
            uint64_t tot = 0, o = 0;
            for (int k = 0; k < nc; k++) tot += cp[k].size;
            VkSpan sp = vk_transient(tot, 256);
            for (int k = 0; k < nc; k++) {
                memcpy((uint8_t *)sp.ptr + o, (const void *)(uintptr_t)vc_to_addr(cp[k].srcOffset), cp[k].size);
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
static bool guest_direct(uint64_t addr, uint64_t size, VkBuffer *buf, VkDeviceSize *off) {
    static int copy = -1;
    if (copy < 0) copy = getenv("LARECOMP_VK_COPY_VERTICES") != NULL;
#ifdef __ANDROID__
    if (!copy && !synclag_vamm_copy_on() && vk_vamm_buffer(addr, size, buf, off)) return true;
#endif
    if (copy) return false;
#ifdef __ANDROID__
    if (gmem_mali_bda && vc_in_alias(addr, size)) return vcache_lookup(addr, size, buf, off);
    if (gcopy_mode && !gmem_buf) return vcache_lookup(addr, size, buf, off);  // (heap or physical memory region; else copied)
    if (hch_size && addr < HEAP_BASE) return vcache_lookup(addr, size, buf, off);  // (the heap in blocks: the region below)
#endif
    if (addr < HEAP_BASE) return false;
    if (addr + size > HEAP_BASE + gmem_size && kernel_heap_size() != gmem_tried) { gmem_tried = kernel_heap_size(); gmem_info(); }
    if (!gmem_buf || addr + size > HEAP_BASE + gmem_size) return false;
    if (hch_size) return heap_at(addr - HEAP_BASE, size, buf, off);
#ifdef __ANDROID__
    uint64_t bp0 = prof_vc_bypass;
    if ((!gmem_mali_bda || mali_bda_vcache_on()) && vcache_lookup(addr, size, buf, off)) return true;
    bool gpu_bypass = (prof_vc_bypass != bp0);
    if (synclag_vamm_copy_on() && !gpu_bypass) return false;
#else
    if (vcache_lookup(addr, size, buf, off)) return true;
#endif
    *buf = gmem_buf;
    *off = addr - HEAP_BASE;
#ifdef __ANDROID__
    if (gmem_mali_bda && !gpu_bypass) mali_gpu_read_note(*off, size);
#endif
    return true;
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
typedef struct {
    VkDescriptorSetLayout layout;
    const ShaderInfo *si;
    uint64_t seq, code, const_off;
    uint64_t ub_h1, ub_h2, tex_h1, tex_h2;
    Range ubuf[18], sbuf[16];
    bool has_r0, has_tint;
    float r0[4], tint[8], mw;
    int ntex;
} SetMemoKey;
static struct { bool valid; SetMemoKey k; VkDescriptorSet ds; uint32_t ndyn, dyn[MAX_BIND]; } set_memo[2][8];
static uint8_t set_memo_rr[2], set_memo_mru[2];
#ifdef __ANDROID__
static void set_memo_invalidate_range(uint64_t lo, uint64_t hi) {
    for (int sg = 0; sg < 2; sg++) {
        for (int w = 0; w < 8; w++) {
            if (!set_memo[sg][w].valid) continue;
            const SetMemoKey *mk = &set_memo[sg][w].k;
            const ShaderInfo *msi = mk->si;
            bool hit = false;
            uint32_t um = (msi->cbuf_mask >> 3) & 0x7FFFu;
            for (; um && !hit; um &= um - 1) {
                int ui = __builtin_ctz(um);
                if (mk->ubuf[ui].addr && mk->ubuf[ui].addr < hi &&
                    lo < mk->ubuf[ui].addr + mk->ubuf[ui].size)
                    hit = true;
            }
            if (!hit && (msi->uses_gmem || msi->cbuf_size[0] > (sg == 1 ? 0x510u : 0x110u))) {
                for (int si_i = 0; si_i < 16 && !hit; si_i++)
                    if (mk->sbuf[si_i].addr && mk->sbuf[si_i].addr < hi &&
                        lo < mk->sbuf[si_i].addr + mk->sbuf[si_i].size)
                        hit = true;
            }
            if (hit) set_memo[sg][w].valid = false;
        }
    }
}
#endif

void vk_exec_reset(void) {
    jobs_drain();
    g_sync_shaders = -1;  // (LARECOMP_SYNC_SHADERS / "Wait for shaders": read again for the game that starts next)
#ifdef __ANDROID__
    prewarm_reset();
#endif
#ifdef __ANDROID__
    vk_vamm_reset();
#endif
    const_cache_reset();
    bcopy_npend = 0;
    gpu_nonraster_pending = false;
    memset(mali_sbuf_pend, 0, sizeof mali_sbuf_pend);
    memset(mali_sbuf_dirty, 0, sizeof mali_sbuf_dirty);
    memset(mali_ubuf_dirty, 0, sizeof mali_ubuf_dirty);
    memset(mali_ubuf_seen, 0, sizeof mali_ubuf_seen);
#ifdef __ANDROID__
    bcopy_nupatch = 0;
    mali_nflush = 0;
    mali_ubuf_epoch = 0;
    for (int w = 0; w < 8; w++) set_memo[0][w].valid = set_memo[1][w].valid = false;
    set_memo_mru[0] = set_memo_mru[1] = 0;
    memset(bcopy_hot, 0, sizeof bcopy_hot);
    pthread_mutex_lock(&gc_lock);
    gc_nback = 0;
    pthread_mutex_unlock(&gc_lock);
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
        prog_cache_generation++;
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
#ifdef __ANDROID__
    if (!gmem_mali_bda && gmem_buf) {
        vkDestroyBuffer(g_vk.dev, gmem_buf, NULL);
        vkFreeMemory(g_vk.dev, gmem_mem, NULL);
        gmem_buf = VK_NULL_HANDLE;
        gmem_mem = VK_NULL_HANDLE;
    }
    gwin_mode = false;
    gfast_win = (VkDescriptorBufferInfo){0};
    if (!gmem_mali_bda) {
        gmem_size = gmem_tried = 0;
        gmem_bda = 0;
        gcopy_mode = !g_vk.host_import && !getenv("LARECOMP_VK_NO_GCOPY");  // (until the next heap is placed: vk_heap_place)
    } else {
        gmem_tried = 0;
        if (gmem_bda) gaddr_write(gmem_bda, HEAP_BASE, HEAP_MAX);
        mali_inv_head = mali_inv_tail = 0;
        atomic_store_explicit(&mali_inv_pending, 0, memory_order_release);
    }
    gres_reset();  // (the arena's resident ranges: keyed by the old heap's addresses)
#else
    if (gmem_buf) {
        vkDestroyBuffer(g_vk.dev, gmem_buf, NULL);
        vkFreeMemory(g_vk.dev, gmem_mem, NULL);
        gmem_buf = VK_NULL_HANDLE;
        gmem_mem = VK_NULL_HANDLE;
    }
    gmem_size = gmem_tried = 0;
#endif
    g_inplace_copy = -1;  // (the next boot reads the setting again: resolve_feedback)
    for (int i = 0; i < VC_TAB; i++)  // (the vertex cache: copies of the old pages)
        if (vc_tab[i].buf) vmaDestroyBuffer(g_vk.vma, vc_tab[i].buf, vc_tab[i].mem);
    memset(vc_tab, 0, sizeof vc_tab);
    vc_npend = 0;
    vc_free_dead(true);
    vc_bytes = 0;
    if (vc_page_gpu) memset(vc_page_gpu, 0, vc_total_pages);
#ifdef __ANDROID__
    if (vc_page_pool_chk && vc_pool_write_npages) memset(vc_page_pool_chk, 0, vc_pool_write_npages * sizeof *vc_page_pool_chk);
#endif
    vc_epoch++;
    st_defaults();
}

static void texture_info_resolved(int stage, ShaderInfo *si, int i, uint64_t h, NvnTexEntry *e,
                                  VkDescriptorImageInfo *out, float sc[2], uint32_t wh[2]) {
    ShaderTexture *st_ = &si->tex[i];
    VkImageView view = VK_NULL_HANDLE;
    VkSampler smp = VK_NULL_HANDLE;
    uint32_t tsc = (uint32_t)(h >> 20) & 0xFFF;
    sc[0] = sc[1] = 1;
    wh[0] = wh[1] = 0;
    VkFormat tfmt = VK_FORMAT_UNDEFINED;
    NvnTexture *bound = e ? e->tex : NULL;  // (the texture, for the sampler below)
    if (bound) {
        if ((e->tex->flags & 0x10) && g_game_version == 143) {
            uint64_t f = renderer_present_count();
            if (text_hold_frame != f) {
                text_hold_frame = f;
                static uint64_t holds;  // (LARECOMP_LOG_TEXT_HOLD=1: how far into the frame the first such draw came)
                static int log = -1;
                if (log < 0) log = getenv("LARECOMP_LOG_TEXT_HOLD") != NULL;
                if (log && holds++ % 120 == 0)
                    LOG("[text-hold] frame %llu: chunks held from draw %llu of the frame (%ux%u fmt %#x)\n", (unsigned long long)f,
                        (unsigned long long)stat_draws, e->tex->width, e->tex->height, e->tex->format);
            }
        }
        {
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
            if (e->tex == scene_up.t && stage == 1) { view = scene_up_view(e); sc[0] = scene_up.sx; sc[1] = scene_up.sy; }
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
        }
    }
    if (bound && bound->backend) tfmt = ((TexBackend *)bound->backend)->format;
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

static void texture_info(int stage, ShaderInfo *si, int i, VkDescriptorImageInfo *out, float sc[2], uint32_t wh[2]) {
    uint64_t h = shader_texture_handle(stage, &si->tex[i]);
    uint32_t tic = (uint32_t)(h & 0xFFFFF);
    NvnTexEntry *e = (h && st.tpool && tic < (uint32_t)st.tpool->count) ? &((NvnTexEntry *)st.tpool->entries)[tic] : NULL;
    texture_info_resolved(stage, si, i, h, e, out, sc, wh);
}

// Writes the descriptor set of one stage. gx..gz: compute group counts (driver constants).
// pre_ii: texture descriptors already resolved by the caller (draw: fragment textures, needed earlier for the
// viewport decision), or NULL.
static float g_mirror_w;  // mirror mode's composite: its render target width (rscale[65].x; 0 otherwise)

// is_ubo() defined above descriptor_plan()

static bool set_memo_on(void) {
    static int on = -1;
    if (on < 0) on = !getenv("LARECOMP_SET_MEMO") || atoi(getenv("LARECOMP_SET_MEMO")) != 0;
    return on && AB("setmemo") != 0;
}

static inline void build_write_descs(const VkBindingInfo *binds, const uint8_t *slot_bidx, const DescTplSlot *slots,
                                     int n, VkDescriptorSet ds, VkWriteDescriptorSet *w) {
    for (int i = 0; i < n; i++) {
        const VkBindingInfo *b = &binds[slot_bidx[i]];
        bool is_img = is_img_desc(b->type);
        w[i] = (VkWriteDescriptorSet){
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = b->binding,
            .descriptorCount = 1, .descriptorType = b->type,
            .pImageInfo = is_img ? &slots[i].i : NULL,
            .pBufferInfo = is_img ? NULL : &slots[i].b,
        };
    }
}

static VkDescriptorSet stage_set_build(Prog *p, VkDescriptorSetLayout layout, uint32_t set, int stage, ShaderInfo *si, const float *rscale_row0,
                                       const float tint[8], uint32_t gx, uint32_t gy, uint32_t gz, const VkDescriptorImageInfo *pre_ii,
                                       uint32_t *dyn, uint32_t *ndyn);

// dyn / ndyn: the set's dynamic uniform buffer offsets, in binding order (its bindings of that type: compile_program)
static VkDescriptorSet stage_set(Prog *p, VkDescriptorSetLayout layout, uint32_t set, int stage, ShaderInfo *si, const float *rscale_row0,
                                 const float tint[8], uint32_t gx, uint32_t gy, uint32_t gz, const VkDescriptorImageInfo *pre_ii,
                                 uint32_t *dyn, uint32_t *ndyn) {
#ifdef __ANDROID__
    int sg = stage == 1 ? 1 : 0;
    bool memo = (stage == 0 || stage == 1) && set_memo_on() && !g_debug_frame && up_fix.sx <= 0 && dyn && ndyn &&
                (si->ntex == 0 || pre_ii != NULL) && !pass_is_out && !ui_gaddr[sg].buffer;
    uint64_t mseq = 0, mcode = 0, mcoff = 0;
    uint64_t ub_h1 = 0, ub_h2 = 0, tex_h1 = 0, tex_h2 = 0;
    int nt = 0, free_way = -1;
    uint32_t umask = 0;
    bool cmp_sbuf = false;
    bool has_r0 = rscale_row0 != NULL, has_tint = tint != NULL;
    if (memo) {
        nt = si->ntex < 64 ? si->ntex : 64;
        mseq = vk_pending_seq() ^ ((uint64_t)gcopy_gen << 40);
        if (st.program) mcode = st.program->stages[stage].code_addr, mcoff = st.program->stages[stage].const_offset;
        umask = (si->cbuf_mask >> 3) & 0x7FFFu;
        cmp_sbuf = si->uses_gmem || si->cbuf_size[0] > (stage == 1 ? 0x510u : 0x110u);
#define SM_MIX(a, b, v) do { uint64_t v_ = (uint64_t)(v); (a) = ((a) ^ v_) * 0x100000001B3ull; (a) ^= (a) >> 29; \
                             (b) = ((b) + v_) * 0xFF51AFD7ED558CCDull; (b) ^= (b) >> 33; } while (0)
        ub_h1 = 0xCBF29CE484222325ull;
        ub_h2 = 0x9E3779B97F4A7C15ull;
        for (uint32_t um = umask; um; um &= um - 1) {
            int ui = __builtin_ctz(um);
            SM_MIX(ub_h1, ub_h2, st.ubuf[stage][ui].addr);
            SM_MIX(ub_h1, ub_h2, st.ubuf[stage][ui].size ^ ((uint64_t)ui << 48));
        }
        if (cmp_sbuf) {
            for (int si_i = 0; si_i < 16; si_i++) {
                SM_MIX(ub_h1, ub_h2, st.sbuf[stage][si_i].addr);
                SM_MIX(ub_h1, ub_h2, st.sbuf[stage][si_i].size);
            }
        }
        if (nt > 0 && pre_ii) {
            tex_h1 = 0xD6E8FEB86659FD93ull;
            tex_h2 = 0xA5A3564E27F8862Dull;
            for (int ti = 0; ti < nt; ti++) {
                uint64_t sc64;
                memcpy(&sc64, tex_sc[sg][ti], sizeof sc64);
                SM_MIX(tex_h1, tex_h2, sc64);
                SM_MIX(tex_h1, tex_h2, (uintptr_t)pre_ii[ti].sampler);
                SM_MIX(tex_h1, tex_h2, (uintptr_t)pre_ii[ti].imageView);
                SM_MIX(tex_h1, tex_h2, (uint64_t)pre_ii[ti].imageLayout);
            }
        }
#undef SM_MIX
        int mru = set_memo_mru[sg] & 7;
        for (int wi = 0; wi < 8; wi++) {
            int way = (mru + wi) & 7;
            if (!set_memo[sg][way].valid || set_memo[sg][way].k.seq != mseq) {
                if (free_way < 0) free_way = way;
                continue;
            }
            const SetMemoKey *mk = &set_memo[sg][way].k;
            if (mk->layout != layout || mk->si != si || mk->code != mcode || mk->const_off != mcoff ||
                mk->ntex != nt || mk->mw != g_mirror_w || mk->has_r0 != has_r0 || mk->has_tint != has_tint ||
                mk->ub_h1 != ub_h1 || mk->ub_h2 != ub_h2 || mk->tex_h1 != tex_h1 || mk->tex_h2 != tex_h2 ||
                (has_r0 && memcmp(mk->r0, rscale_row0, sizeof mk->r0)) ||
                (has_tint && memcmp(mk->tint, tint, sizeof mk->tint)))
                continue;
            stat_memo_hits++;
            set_memo_mru[sg] = (uint8_t)way;
            *ndyn = set_memo[sg][way].ndyn;
            memcpy(dyn, set_memo[sg][way].dyn, set_memo[sg][way].ndyn * sizeof *dyn);
            return set_memo[sg][way].ds;
        }
        stat_memo_miss++;
    }
    VkDescriptorSet ds = stage_set_build(p, layout, set, stage, si, rscale_row0, tint, gx, gy, gz, pre_ii, dyn, ndyn);
    if (memo && !cbw_patch[sg].m[0] && *ndyn <= MAX_BIND) {
        int pick = free_way >= 0 ? free_way : (set_memo_rr[sg]++ & 7);
        SetMemoKey *mk = &set_memo[sg][pick].k;
        mk->layout = layout;
        mk->si = si;
        mk->seq = mseq;
        mk->code = mcode;
        mk->const_off = mcoff;
        mk->ub_h1 = ub_h1;
        mk->ub_h2 = ub_h2;
        mk->tex_h1 = tex_h1;
        mk->tex_h2 = tex_h2;
        for (uint32_t um = umask; um; um &= um - 1) {
            int ui = __builtin_ctz(um);
            mk->ubuf[ui] = st.ubuf[stage][ui];
        }
        if (cmp_sbuf) memcpy(mk->sbuf, st.sbuf[stage], sizeof mk->sbuf);
        mk->has_r0 = has_r0;
        mk->has_tint = has_tint;
        if (has_r0) memcpy(mk->r0, rscale_row0, sizeof mk->r0);
        if (has_tint) memcpy(mk->tint, tint, sizeof mk->tint);
        mk->mw = g_mirror_w;
        mk->ntex = nt;
        set_memo[sg][pick].valid = true;
        set_memo[sg][pick].ds = ds;
        set_memo[sg][pick].ndyn = *ndyn;
        memcpy(set_memo[sg][pick].dyn, dyn, *ndyn * sizeof *dyn);
        set_memo_mru[sg] = (uint8_t)pick;
    }
    return ds;
#else
    return stage_set_build(p, layout, set, stage, si, rscale_row0, tint, gx, gy, gz, pre_ii, dyn, ndyn);
#endif
}

static VkDescriptorSet stage_set_build(Prog *p, VkDescriptorSetLayout layout, uint32_t set, int stage, ShaderInfo *si, const float *rscale_row0,
                                       const float tint[8], uint32_t gx, uint32_t gy, uint32_t gz, const VkDescriptorImageInfo *pre_ii,
                                       uint32_t *dyn, uint32_t *ndyn) {
#ifdef __ANDROID__
    VkDescriptorSet ds = VK_NULL_HANDLE;  // (allocated at the end, unless this submission already wrote the same set)
    static int planned = -1;
    if (planned < 0) planned = env_flag("LARECOMP_VK_DESCRIPTOR_PLAN", true);
    const DescriptorPlan *plan = &p->descriptor_plans[set];
#else
    VkDescriptorSet ds = vk_alloc_set(layout);
#endif
    DescTplSlot slots[MAX_BIND];
    uint8_t slot_bidx[MAX_BIND];
    int n = 0;
    int sg = stage == 1 ? 1 : 0;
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
        uint8_t bidx = planned ? plan->regular[i] : (uint8_t)i;
        VkBindingInfo *b = &p->binds[bidx];
        if (!planned && b->set != set) continue;
#else
    for (int i = 0; i < p->nbinds; i++) {
        uint8_t bidx = (uint8_t)i;
        VkBindingInfo *b = &p->binds[i];
        if (b->set != set) continue;
#endif
        if (b->type == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT && b->binding >= 32) {
            int ti = (int)b->binding - 32;
            int att = ti < 16 ? (p->fkey.fb_fetch_att[ti] & 7) : 0;
            VkImageView iv = (att < (int)pass_ncolor && pass_color_view[att]) ? pass_color_view[att] : vk_dummy_view(TEXTYPE_2D);
            slots[n].i = (VkDescriptorImageInfo){VK_NULL_HANDLE, iv, VK_IMAGE_LAYOUT_GENERAL};
            if (ti < 64) {
                tex_sc[sg][ti][0] = pass_sx; tex_sc[sg][ti][1] = pass_sy;
                tex_wh[sg][ti][0] = pass_w; tex_wh[sg][ti][1] = pass_h;
            }
        } else if (b->type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER && b->binding >= 32) {
            int ti = (int)b->binding - 32;
            float sc[2]; uint32_t wh[2];
            if (ti < si->ntex && pre_ii && ti < 64) { slots[n].i = pre_ii[ti]; sc[0] = tex_sc[sg][ti][0]; sc[1] = tex_sc[sg][ti][1]; wh[0] = tex_wh[sg][ti][0]; wh[1] = tex_wh[sg][ti][1]; }
            else if (ti < si->ntex) { uint64_t tt_ = prof > 0 ? plat_now_ns() : 0; texture_info(stage, si, ti, &slots[n].i, sc, wh); if (prof > 0) prof_set_tex += plat_now_ns() - tt_; }
            else { slots[n].i = (VkDescriptorImageInfo){vk_default_sampler(true), vk_dummy_view(TEXTYPE_2D), VK_IMAGE_LAYOUT_GENERAL}; sc[0] = sc[1] = 1; wh[0] = wh[1] = 0; }
            if (ti < 64) {
                tex_sc[sg][ti][0] = sc[0]; tex_sc[sg][ti][1] = sc[1];
                tex_wh[sg][ti][0] = wh[0]; tex_wh[sg][ti][1] = wh[1];
            }
        } else if (is_ubo(b->type) && b->binding < 17) {
            uint64_t tc_ = prof > 0 ? plat_now_ns() : 0;
            slots[n].b = cbuf_info(stage, si, (int)b->binding, gx, gy, gz);
            if (prof > 0) prof_cbuf += plat_now_ns() - tc_;
        } else if (b->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) {
#ifdef __ANDROID__
            if (b->binding == GMISS_BUFFER_INDEX) slots[n].b = gmiss_info();
            else if (b->binding == GMEM_BUFFER_INDEX && si->gmem_bda)
                slots[n].b = (stage <= 1 && ui_gaddr[sg].buffer) ? ui_gaddr[sg] : gaddr_info();  // (the heap's address or UI snapshot)
            else
#endif
            slots[n].b = b->binding == GFAST_BUFFER_INDEX ? gfast_info() : gmem_info();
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
        slot_bidx[n] = bidx;
        n++;
    }
    uint64_t td_ = prof > 0 ? plat_now_ns() : 0;
#ifdef __ANDROID__
    int deferred_count = planned ? plan->ndeferred : p->nbinds;
    for (int i = 0; i < deferred_count; i++) {
        uint8_t bidx = planned ? plan->deferred[i] : (uint8_t)i;
        VkBindingInfo *b = &p->binds[bidx];
        if (!planned && (b->set != set || !is_ubo(b->type) ||
            (b->binding != 18 && b->binding != 19 && b->binding != GMAP_BUFFER_INDEX && b->binding != CBPATCH_BUFFER_INDEX))) continue;
#else
    for (int i = 0; i < p->nbinds; i++) {
        uint8_t bidx = (uint8_t)i;
        VkBindingInfo *b = &p->binds[i];
        if (b->set != set || !is_ubo(b->type) ||
            (b->binding != 18 && b->binding != 19 && b->binding != GMAP_BUFFER_INDEX && b->binding != CBPATCH_BUFFER_INDEX)) continue;
#endif
        if (b->binding == CBPATCH_BUFFER_INDEX) {  // the rows cbwin_bind took for this stage (its cbuf_info calls: above)
            slots[n].b = ubo_span(copy_dedupe(sg ? DEDUPE_CBP_F : DEDUPE_CBP_V, &cbw_patch[sg], sizeof cbw_patch[sg], 256),
                                  sizeof cbw_patch[sg]);
        } else if (b->binding == GMAP_BUFFER_INDEX) {  // (compute) this dispatch's fast-copy table: gfast_prepare
#ifdef __ANDROID__
            slots[n].b = ubo_span(gmap_copy(), sizeof gmap_tab);
#else
            slots[n].b = ubo_span(vk_transient_copy(gmap_tab, sizeof gmap_tab, 256), sizeof gmap_tab);
#endif
        } else if (b->binding == 18) {
#ifdef __ANDROID__
            // 4-entry per-stage cache for rscale: avoids rebuilding/comparing the 1 KB table when alternating 1/2/3-tex shaders.
            static struct { uint64_t seq; int nt; float r0[4], mw; float sc[64][2]; VkSpan span; } rl[2][4];
            static uint8_t rl_rr[2];
            int nt = si->ntex < 64 ? si->ntex : 64;
            float r0[4] = {1, 1, 0, 0};
            if (rscale_row0) memcpy(r0, rscale_row0, 16);
            uint64_t rseq = vk_pending_seq();
            if (AB("rscache") != 0) {
                int rhit = -1;
                for (int ri = 0; ri < 4; ri++) {
                    if (rl[sg][ri].seq == rseq && rl[sg][ri].nt == nt && rl[sg][ri].mw == g_mirror_w &&
                        !memcmp(rl[sg][ri].r0, r0, sizeof r0) &&
                        !memcmp(rl[sg][ri].sc, tex_sc[sg], (size_t)nt * sizeof rl[sg][ri].sc[0])) {
                        rhit = ri;
                        break;
                    }
                }
                if (rhit >= 0) {
                    slots[n].b = ubo_span(rl[sg][rhit].span, sizeof rs);
                    slot_bidx[n] = bidx;
                    n++;
                    continue;
                }
            }
            memset(rs, 0, sizeof rs);
            rs[0][0] = rs[0][1] = 1;  // ([65]: mirror mode, renderer.m)
            if (rscale_row0) memcpy(rs[0], rscale_row0, 16);
            rs[65][0] = g_mirror_w;
#endif
            for (int t = 0; t < si->ntex && t < 64; t++) { rs[1 + t][0] = tex_sc[sg][t][0]; rs[1 + t][1] = tex_sc[sg][t][1]; }
            VkSpan rspan = copy_dedupe(sg ? DEDUPE_RSCALE_F : DEDUPE_RSCALE_V, rs, sizeof rs, 256);
#ifdef __ANDROID__
            int rpick = -1;
            for (int ri = 0; ri < 4; ri++) if (rl[sg][ri].seq != rseq) { rpick = ri; break; }
            if (rpick < 0) rpick = rl_rr[sg]++ & 3;
            rl[sg][rpick].seq = rseq, rl[sg][rpick].nt = nt, rl[sg][rpick].mw = g_mirror_w, rl[sg][rpick].span = rspan;
            memcpy(rl[sg][rpick].r0, r0, sizeof r0);
            memcpy(rl[sg][rpick].sc, tex_sc[sg], (size_t)nt * sizeof rl[sg][rpick].sc[0]);
#endif
            slots[n].b = ubo_span(rspan, sizeof rs);
        } else {
            if (!tint) slots[n].b = ubo_zero_span(32);
            else slots[n].b = ubo_span(copy_dedupe(DEDUPE_TINT, tint, 32, 256), 32);
        }
        slot_bidx[n] = bidx;
        n++;
    }
#ifdef __ANDROID__
    bool plan_exact = planned && n == plan->nregular + plan->ndeferred;
    if (plan_exact) {
        for (int d = 0; d < plan->ndyn; d++) {
            uint8_t k = plan->dyn_slot[d];
            if (dyn) dyn[d] = (uint32_t)slots[k].b.offset;
            slots[k].b.offset = 0;
        }
        if (ndyn) *ndyn = (uint32_t)plan->ndyn;
    } else
#endif
    {   // dynamic uniform buffers: their offsets out of the set (in binding order), the descriptors at offset 0
        uint32_t nd = 0, bind[MAX_BIND];
        for (int i = 0; i < n; i++) {
            const VkBindingInfo *b = &p->binds[slot_bidx[i]];
            if (b->type != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) continue;
            uint32_t k = nd++;
            while (k > 0 && bind[k - 1] > b->binding) { bind[k] = bind[k - 1]; if (dyn) dyn[k] = dyn[k - 1]; k--; }
            bind[k] = b->binding;
            if (dyn) dyn[k] = (uint32_t)slots[i].b.offset;
            slots[i].b.offset = 0;
        }
        if (ndyn) *ndyn = nd;
    }
#ifdef __ANDROID__
    // Draws of one material in a row write the same set over and over (same buffers / offsets / views / samplers): a
    // set written this submission with the same contents (two independent 64-bit hashes of them) is bound again
    // instead of allocating and writing another. Sets live as long as the submission's pools. LARECOMP_NO_SET_CACHE=1: off.
    {
        static int off = -1;
        if (off < 0) off = getenv("LARECOMP_NO_SET_CACHE") != NULL;
        uint64_t th_ = prof > 0 ? plat_now_ns() : 0;
        if (prof > 0) prof_set_def += th_ - td_;
        uint64_t h1 = (uint64_t)(uintptr_t)layout * 0x9E3779B97F4A7C15ull, h2 = (uint64_t)(uintptr_t)layout ^ 0xC2B2AE3D27D4EB4Full;
#define DS_MIX(v) do { uint64_t v_ = (uint64_t)(v); h1 = (h1 ^ v_) * 0x100000001B3ull; h1 ^= h1 >> 29; \
                       h2 = (h2 + v_) * 0xFF51AFD7ED558CCDull; h2 ^= h2 >> 33; } while (0)
        for (int i = 0; i < n; i++) {
            bool is_img;
            if (plan_exact) {
                is_img = plan->is_img[i] != 0;
            } else {
                const VkBindingInfo *b = &p->binds[slot_bidx[i]];
                DS_MIX(b->binding | (uint64_t)b->type << 32);
                is_img = is_img_desc(b->type);
            }
            if (is_img) { DS_MIX((uintptr_t)slots[i].i.sampler); DS_MIX((uintptr_t)slots[i].i.imageView); DS_MIX(slots[i].i.imageLayout); }
            else { DS_MIX((uintptr_t)slots[i].b.buffer); DS_MIX(slots[i].b.offset); DS_MIX(slots[i].b.range); }
        }
#undef DS_MIX
        // 4-way set-associative descriptor set cache (2048 sets x 4 ways = 8192 entries)
        static struct { uint64_t seq, h1, h2; VkDescriptorSet ds; } cache[2048][4];
        static uint8_t cache_rr[2048];
        uint64_t seq = vk_pending_seq();
        if (prof > 0) prof_set_hash += plat_now_ns() - th_;
        uint32_t cset = (uint32_t)(h1 ^ (h1 >> 32)) & 2047u;
        int free_way = -1;
        if (!off) {
            for (int way = 0; way < 4; way++) {
                if (cache[cset][way].seq == seq) {
                    if (cache[cset][way].h1 == h1 && cache[cset][way].h2 == h2) {
                        prof_set_hits++;
                        return cache[cset][way].ds;
                    }
                } else if (free_way < 0) free_way = way;
            }
        }
        prof_set_miss++;
        uint64_t tw_ = prof > 0 ? plat_now_ns() : 0;
        ds = vk_alloc_set(layout);
        if (n) {
            VkDescriptorUpdateTemplate tpl = plan_exact && set < 2 ? p->desc_tpl[set] : VK_NULL_HANDLE;
            if (tpl) {
                vkUpdateDescriptorSetWithTemplate(g_vk.dev, ds, tpl, slots);
            } else {
                VkWriteDescriptorSet w[MAX_BIND];
                build_write_descs(p->binds, slot_bidx, slots, n, ds, w);
                vkUpdateDescriptorSets(g_vk.dev, (uint32_t)n, w, 0, NULL);
            }
        }
        if (prof > 0) prof_dsw += plat_now_ns() - tw_;
        int pick = free_way >= 0 ? free_way : (cache_rr[cset]++ & 3);
        cache[cset][pick].seq = seq, cache[cset][pick].h1 = h1, cache[cset][pick].h2 = h2, cache[cset][pick].ds = ds;
        return ds;
    }
#else
    if (n) {
        VkWriteDescriptorSet w[MAX_BIND];
        build_write_descs(p->binds, slot_bidx, slots, n, ds, w);
        vkUpdateDescriptorSets(g_vk.dev, (uint32_t)n, w, 0, NULL);
    }
    return ds;
#endif
}

// ================================================================== compute
typedef struct { Prog p; ShaderInfo *si; VkPipeline pipe; uint32_t local[3]; uint64_t code_addr; uint64_t cs_key_hash, cs_spv_hash; } CsProg;

static void build_compute(void *arg) {
    CsProg *cp = arg;
    if (atomic_load_explicit(&jobs_abort, memory_order_acquire)) { signal_build_done(&cp->p.state, 2); return; }  // (jobs_drain)
    size_t n = 0;
#ifdef __ANDROID__
    uint32_t *spv = vk_glsl_to_spirv_ex(cp->si->msl, STAGE_COMPUTE, "cs", &n, &cp->cs_spv_hash);
#else
    uint32_t *spv = vk_glsl_to_spirv(cp->si->msl, STAGE_COMPUTE, "cs", &n);
#endif
    if (!spv) { signal_build_done(&cp->p.state, 2); return; }
    cp->p.nbinds = vk_reflect(spv, n, cp->p.binds, MAX_BIND);
    VkShaderModule m = vk_module(spv, n);
    if (!m) {
        free(spv);
        signal_build_done(&cp->p.state, 2);
        return;
    }
    cp->p.layout = make_layout(&cp->p, 1, VK_SHADER_STAGE_COMPUTE_BIT, 0);
    VkSpecializationMapEntry me[3] = {{0, 0, 4}, {1, 4, 4}, {2, 8, 4}};
    VkSpecializationInfo spec = {3, me, 12, cp->local};
    VkComputePipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                      .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main",
                                                .pSpecializationInfo = &spec},
                                      .layout = cp->p.layout};
    uint64_t fp = vk_fp_host("vkCreateComputePipelines");
    VkResult r = vkCreateComputePipelines(g_vk.dev, g_vk.pcache, 1, &ci, NULL, &cp->pipe);
    vk_fp_put(fp);
    atomic_fetch_add(&stat_compiles, 1);
    if (r == VK_SUCCESS) {
        atomic_fetch_add(&live_cpipes, 1);
#ifdef __ANDROID__
        aot_cs_record(cp->cs_key_hash, cp->cs_spv_hash, cp->local, cp->si);
#endif
    }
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
    if (!cp->p.aot_borrowed) {
        if (cp->p.layout) vkDestroyPipelineLayout(g_vk.dev, cp->p.layout, NULL);
#ifdef __ANDROID__
        if (cp->p.desc_tpl[0]) vkDestroyDescriptorUpdateTemplate(g_vk.dev, cp->p.desc_tpl[0], NULL);
#endif
        if (cp->p.set_layout[0]) vkDestroyDescriptorSetLayout(g_vk.dev, cp->p.set_layout[0], NULL);
    }
    maxwell_free(cp->si);  // (cp->p.vi: the same)
    free(cp);
}

// Growable by code address (BOTWRecomp 848e08c): the fixed 256 entries made every dispatch past them translate and
// compile its program again, and leak it.
static CsProg *compute_program(NvnProgram *np) {
    NvnShaderStage *ss = &np->stages[5];
    if (!ss->code_addr) return NULL;
    VkObjectEntry *entry = vk_object_slot(&compute_cache, ss->code_addr);
    if (entry->object) return entry->object;
    CsProg *cp = calloc(1, sizeof *cp);
    cp->code_addr = ss->code_addr;
    entry->object = cp;
    for (int i = 0; i < 3; i++) {
        cp->local[i] = ss->control ? *(const uint32_t *)(ss->control + 0x748 + 4 * i) : 1;
        if (!cp->local[i]) cp->local[i] = 1;
    }
#ifdef __ANDROID__
    MwTransCfg cfg;
    trans_cfg_get(&cfg);
    trans_cfg_apply(&cfg);
    const uint8_t *cs_code = (const uint8_t *)(uintptr_t)(ss->code_addr + ss->code_skip);
    size_t cs_cmax = (ss->const_offset ? ss->const_offset : 0x10000) - ss->code_skip;
    cp->cs_key_hash = aot_cs_key_hash(cs_code, cs_cmax, cp->local, true);
    if (aot_cs_take(cp->cs_key_hash, &cp->si, &cp->pipe, &cp->p.layout, &cp->p.set_layout[0],
                    cp->p.binds, &cp->p.nbinds, &cp->p.descriptor_plans[0], &cp->p.desc_tpl[0])) {
        cp->p.vi = cp->si;
        cp->p.aot_borrowed = true;
        atomic_fetch_add(&live_cpipes, 1);
        stat_aot_cs++;
        atomic_store(&cp->p.state, 1);
        return cp;
    }
#endif
    ShaderKey k = {0};
    k.glsl = 1;
#ifdef __ANDROID__
    {   // Keep the cached binary lookup for graphics and Turnip; Qualcomm rejects it in large compute shaders.
        extern bool vk_driver_is_qualcomm(void);
        k.gmem_linear_lookup = vk_driver_is_qualcomm();
    }
#endif
    cp->si = maxwell_translate((const uint8_t *)(uintptr_t)(ss->code_addr + ss->code_skip),
                               (ss->const_offset ? ss->const_offset : 0x10000) - ss->code_skip, STAGE_COMPUTE, &k);
    cp->p.vi = cp->si;
    if (!cp->si->msl) {
        LOG("[compute] translate failed: %s (code %llx)\n", cp->si->error, (unsigned long long)ss->code_addr);
        atomic_store(&cp->p.state, 2);
        return cp;
    }
    save_glsl(cp->si->msl, ss->code_addr, "cs");
    run_job_ex(build_compute, cp, menu_close_wait_active());
    return cp;
}

static CsProg *compute_program_with_revz(NvnProgram *np, uint32_t revz_mask) {
    if (!revz_mask) return compute_program(np);
    NvnShaderStage *ss = &np->stages[5];
    if (!ss->code_addr) return NULL;
    uint64_t slot_key = ss->code_addr ^ (((uint64_t)revz_mask | (1ull << 32)) * 0x9E3779B97F4A7C15ull) ^ (1ull << 63);
    VkObjectEntry *entry = vk_object_slot(&compute_cache, slot_key);
    if (entry->object) return entry->object;
    CsProg *cp = calloc(1, sizeof *cp);
    cp->code_addr = ss->code_addr;
    entry->object = cp;
    for (int i = 0; i < 3; i++) {
        cp->local[i] = ss->control ? *(const uint32_t *)(ss->control + 0x748 + 4 * i) : 1;
        if (!cp->local[i]) cp->local[i] = 1;
    }
#ifdef __ANDROID__
    MwTransCfg cfg;
    trans_cfg_get(&cfg);
    trans_cfg_apply(&cfg);
#endif
    ShaderKey k = {0};
    k.glsl = 1;
    k.revz_read_mask = revz_mask;
#ifdef __ANDROID__
    {   extern bool vk_driver_is_qualcomm(void);
        k.gmem_linear_lookup = vk_driver_is_qualcomm();
    }
#endif
    cp->si = maxwell_translate((const uint8_t *)(uintptr_t)(ss->code_addr + ss->code_skip),
                               (ss->const_offset ? ss->const_offset : 0x10000) - ss->code_skip, STAGE_COMPUTE, &k);
    cp->p.vi = cp->si;
    if (!cp->si->msl) {
        LOG("[compute] revz translate failed (mask %#x): %s (code %llx)\n",
            revz_mask, cp->si->error, (unsigned long long)ss->code_addr);
        atomic_store(&cp->p.state, 2);
        return cp;
    }
    run_job_ex(build_compute, cp, true);
    return cp;
}

typedef struct {
    uint64_t code;
    uint32_t cbuf_mask;
    uint8_t valid, writes_w;
    int8_t bank;
    int16_t off;
} RevzVsCache;
static RevzVsCache g_revz_vs_cache[2048];

// (vk_exec_reset) every compute program not still building freed, the index emptied
static int compute_reset(void) {
    memset(g_revz_vs_cache, 0, sizeof g_revz_vs_cache);
    revz_stat_targets = revz_stat_vs_direct = revz_stat_vs_flip = revz_stat_fs_draws = revz_stat_cs_dispatches = 0;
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

// Reversed-Z Phase 1.5 diagnostic census (LARECOMP_REVZ_PROBE=1, default off).
// Completely inert when env is unset; captures one 120-frame window after world 3DViewInfo marks appear.
static bool revz_probe_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("LARECOMP_REVZ_PROBE");
        on = e && atoi(e) != 0;
    }
    return on != 0;
}

typedef struct {
    uint64_t vs_code, fs_hash;
    uint32_t fmt, w, h, ds_key;
    uint32_t draws, n_marked, n_orig, n_other, n_novp;
    int32_t ncolor;
    int16_t bank, off;
    uint8_t depth_clamp, bias_on;
    float min_dr, max_dr, sample_b;
} RevzDepthEnt;

typedef struct {
    uint64_t sh, vs_code;
    uint32_t fmt, w, h, cnt;
    uint8_t stage, slot, shadow, is_img;
} RevzSampEnt;

static struct {
    bool active, dumped;
    uint64_t start_frame;
    uint32_t total_draws, total_marked, total_orig, total_other, total_novp;
    int ndepth, nsamp;
    RevzDepthEnt depth[512];
    RevzSampEnt samp[256];
} g_revz_probe;

static int revz_check_rows(const float *r2, const float *r3, const float *origs, const float *markeds, int nmarks,
                           float *out_b) {
    float d3 = r3[0] * r3[0] + r3[1] * r3[1] + r3[2] * r3[2];
    if (!(d3 > 1e-4f && d3 < 1e8f)) return 0;
    float a = -(r2[0] * r3[0] + r2[1] * r3[1] + r2[2] * r3[2]) / d3;
    if (!(a < -0.95f && a > -1.15f)) return 0;
    float rx = r2[0] + a * r3[0], ry = r2[1] + a * r3[1], rz = r2[2] + a * r3[2];
    if (rx * rx + ry * ry + rz * rz >= 1e-4f * d3) return 0;
    float b = r2[3] + a * r3[3];
    if (!isfinite(b)) return 0;
    *out_b = b;
    for (int j = 0; j < nmarks; j++) {
        if (fabsf(b - markeds[j]) < fabsf(markeds[j]) * 0.0015f) return 1;
        if (fabsf(b - origs[j]) < fabsf(origs[j]) * 0.0015f) return 2;
    }
    return (b < -0.01f && b > -50.0f) ? 3 : 0;
}

static int revz_classify_ubuf(const ShaderInfo *vi, const float *origs, const float *markeds, int nmarks,
                              int *out_bank, int *out_off, float *out_b) {
    int best_cls = 0, best_bank = -1, best_off = 0;
    float best_b = 0.0f;
    if (!vi) return 0;
    for (int k = 0; k < 9; k++) {
        if (!((vi->cbuf_mask >> (k + 3)) & 1)) continue;
        const Range *u = &st.ubuf[0][k];
        if (!u->addr || u->size < 64) continue;
        uint32_t limit = (uint32_t)(u->size < 4096 ? u->size : 4096);
        const uint8_t *base = (const uint8_t *)(uintptr_t)u->addr;
        for (uint32_t off = 0; off + 64 <= limit; off += 16) {
            float m[16];
            memcpy(m, base + off, sizeof m);
            float b = 0.0f;
            int cls = revz_check_rows(&m[8], &m[12], origs, markeds, nmarks, &b);
            if (!cls) {
                float cm_r2[4] = {m[2], m[6], m[10], m[14]};
                float cm_r3[4] = {m[3], m[7], m[11], m[15]};
                cls = revz_check_rows(cm_r2, cm_r3, origs, markeds, nmarks, &b);
            }
            if (cls == 1) {
                *out_bank = k + 3; *out_off = (int)off; *out_b = b;
                return 1;
            }
            if (cls && (!best_cls || cls < best_cls)) {
                best_cls = cls; best_bank = k + 3; best_off = (int)off; best_b = b;
            }
        }
    }
    *out_bank = best_bank; *out_off = best_off; *out_b = best_b;
    return best_cls;
}

static void revz_record_sampler(uint8_t stage, uint64_t sh, uint64_t vs_code, int slot, const NvnTexture *t,
                                bool shadow, bool is_img) {
    for (int i = 0; i < g_revz_probe.nsamp; i++) {
        RevzSampEnt *e = &g_revz_probe.samp[i];
        if (e->stage == stage && e->sh == sh && e->vs_code == vs_code && e->slot == (uint8_t)slot &&
            e->fmt == t->format && e->w == t->width && e->h == t->height &&
            e->shadow == (uint8_t)shadow && e->is_img == (uint8_t)is_img) {
            e->cnt++;
            return;
        }
    }
    if (g_revz_probe.nsamp >= (int)(sizeof g_revz_probe.samp / sizeof *g_revz_probe.samp)) return;
    RevzSampEnt *e = &g_revz_probe.samp[g_revz_probe.nsamp++];
    *e = (RevzSampEnt){
        .sh = sh, .vs_code = vs_code, .fmt = t->format, .w = t->width, .h = t->height,
        .cnt = 1, .stage = stage, .slot = (uint8_t)slot, .shadow = (uint8_t)shadow, .is_img = (uint8_t)is_img,
    };
}

static void revz_log_depth_ent(const RevzDepthEnt *e) {
    LOG("[revz-probe] D vs=%llx fs=%016llx fmt=%#x %ux%u nc=%d ds=%u/%u/%u fdepth=%d bias=%d clamp=%d dr=%.2f..%.2f cnt=%u M=%u O=%u X=%u N=%u cb%d+0x%x b=%.4f\n",
        (unsigned long long)e->vs_code, (unsigned long long)e->fs_hash, e->fmt, e->w, e->h, e->ncolor,
        e->ds_key & 1u, (e->ds_key >> 1) & 1u, (e->ds_key >> 2) & 0xFu, (e->ds_key >> 6) & 1u,
        e->bias_on, e->depth_clamp, e->min_dr, e->max_dr, e->draws,
        e->n_marked, e->n_orig, e->n_other, e->n_novp, e->bank, (unsigned)e->off, e->sample_b);
}

static void revz_probe_maybe_dump(uint64_t frame) {
    if (!g_revz_probe.active || g_revz_probe.dumped || frame < g_revz_probe.start_frame + 120) return;
    g_revz_probe.dumped = true;
    LOG("[revz-probe] SUMMARY START frames=%llu..%llu depth_entries=%d sampler_entries=%d\n",
        (unsigned long long)g_revz_probe.start_frame, (unsigned long long)frame,
        g_revz_probe.ndepth, g_revz_probe.nsamp);
    LOG("[revz-probe] TOTALS draws=%u marked=%u orig=%u other=%u novp=%u\n",
        g_revz_probe.total_draws, g_revz_probe.total_marked, g_revz_probe.total_orig,
        g_revz_probe.total_other, g_revz_probe.total_novp);
    bool printed[512] = {0};
    for (int i = 0; i < g_revz_probe.ndepth; i++) {
        const RevzDepthEnt *e = &g_revz_probe.depth[i];
        if (e->n_orig > 0 || e->n_novp > 0 || (e->ds_key & 64)) {
            printed[i] = true;
            revz_log_depth_ent(e);
        }
    }
    for (int k = 0; k < 40; k++) {
        int best = -1;
        for (int i = 0; i < g_revz_probe.ndepth; i++) {
            if (printed[i]) continue;
            if (best < 0 || g_revz_probe.depth[i].draws > g_revz_probe.depth[best].draws) best = i;
        }
        if (best < 0) break;
        printed[best] = true;
        revz_log_depth_ent(&g_revz_probe.depth[best]);
    }
    for (int i = 0; i < g_revz_probe.nsamp; i++) {
        const RevzSampEnt *e = &g_revz_probe.samp[i];
        LOG("[revz-probe] S stage=%c sh=%016llx vs=%llx t%u fmt=%#x %ux%u shdw=%u img=%u cnt=%u\n",
            (char)e->stage, (unsigned long long)e->sh, (unsigned long long)e->vs_code, e->slot,
            e->fmt, e->w, e->h, e->shadow, e->is_img, e->cnt);
    }
    LOG("[revz-probe] SUMMARY END\n");
}

static bool revz_check_p23_rows(const float *r2, const float *r3, const float *p23s, int np23) {
    float d3 = r3[0] * r3[0] + r3[1] * r3[1] + r3[2] * r3[2];
    if (!(d3 > 1e-4f && d3 < 1e8f)) return false;
    float a = -(r2[0] * r3[0] + r2[1] * r3[1] + r2[2] * r3[2]) / d3;
    if (!(a > 1e-7f && a < 0.08f)) return false;
    float rx = r2[0] + a * r3[0], ry = r2[1] + a * r3[1], rz = r2[2] + a * r3[2];
    if (rx * rx + ry * ry + rz * rz >= 1e-4f * d3) return false;
    float b = r2[3] + a * r3[3];
    if (!isfinite(b)) return false;
    for (int j = 0; j < np23; j++)
        if (fabsf(b - p23s[j]) <= fabsf(p23s[j]) * 0.005f) return true;
    return false;
}

static bool revz_mat_is_revz(const float *m, const float *p23s, int np23) {
    if (revz_check_p23_rows(&m[8], &m[12], p23s, np23)) return true;
    float cm_r2[4] = {m[2], m[6], m[10], m[14]};
    float cm_r3[4] = {m[3], m[7], m[11], m[15]};
    return revz_check_p23_rows(cm_r2, cm_r3, p23s, np23);
}

static bool revz_ubuf_has_revz_vp(RevzVsCache *vc, uint32_t cbuf_mask) {
    extern int rt_totk_revz_active_p23s(float *out, int max_n);
    float p23s[4];
    int np23 = rt_totk_revz_active_p23s(p23s, 4);
    if (np23 <= 0) return false;
    if (vc && vc->bank >= 3 && vc->bank <= 11 && vc->off >= 0) {
        const Range *hu = &st.ubuf[0][vc->bank - 3];
        if (hu->addr && (uint64_t)vc->off + 64 <= hu->size) {
            float m[16];
            memcpy(m, (const uint8_t *)(uintptr_t)hu->addr + vc->off, sizeof m);
            if (revz_mat_is_revz(m, p23s, np23)) return true;
        }
    }
    if (!cbuf_mask) return false;
    for (int k = 0; k < 9; k++) {
        if (!((cbuf_mask >> (k + 3)) & 1)) continue;
        const Range *u = &st.ubuf[0][k];
        if (!u->addr || u->size < 64) continue;
        uint32_t limit = (uint32_t)(u->size < 4096 ? u->size : 4096);
        const uint8_t *base = (const uint8_t *)(uintptr_t)u->addr;
        for (uint32_t off = 0; off + 64 <= limit; off += 16) {
            float m[16];
            memcpy(m, base + off, sizeof m);
            if (revz_mat_is_revz(m, p23s, np23)) {
                if (vc) { vc->bank = (int8_t)(k + 3); vc->off = (int16_t)off; }
                return true;
            }
        }
    }
    return false;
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
    CsProg *cp = compute_program(st.program);
    static int wait_cs = -1;
    if (wait_cs < 0) {
        const char *e = getenv("LARECOMP_WAIT_COMPUTE");
        bool mali_g925 = g_vk.props.vendorID == 0x13B5 && strstr(g_vk.props.deviceName, "G925") != NULL;
        wait_cs = e ? atoi(e) != 0 : mali_g925;
    }
    if (cp && (menu_close_wait_active() || wait_cs)) wait_built_job(&cp->p.state, NULL, cp, cp->code_addr);
    else if (cp) wait_built_budget(&cp->p.state);  // (a skipped dispatch: lighting / particles missing that frame)
    if (!cp || atomic_load(&cp->p.state) != 1) { stat_skipped++; return; }
    if (revz_on()) {
        uint32_t cs_rm = 0;
        for (int i = 0; i < cp->si->ntex && i < 32; i++) {
            if (cp->si->tex[i].shadow) continue;
            NvnTexture *t = shader_texture_object(5, &cp->si->tex[i]);
            if (t && revz_tex_is_revz(t)) cs_rm |= (1u << i);
        }
        if (cs_rm) {
            cp = compute_program_with_revz(st.program, cs_rm);
            if (cp && (menu_close_wait_active() || wait_cs)) wait_built_job(&cp->p.state, NULL, cp, cp->code_addr);
            else if (cp) wait_built_budget(&cp->p.state);
            if (!cp || atomic_load(&cp->p.state) != 1) { stat_skipped++; return; }
            revz_stat_cs_dispatches++;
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
    if (bcopy_npend) bcopy_presync_arena();
    vk_bc_shadows_resolve(NULL, NULL, NULL, 0);  // (BC textures drawn into: decoded before anything outside a pass reads them)
#endif
    VkCommandBuffer cb = vk_cmd_rp();  // (the barrier, binds and dispatch: packets for the replay thread while rp_on)
    bool gc = gcopy_dchain();  // (copy mode: the barrier owed by a chained dispatch is carried on, from BOTWRecomp 7845d58)
    bool chained = dchain && cb == dchain_cb && dchain_ok();
    bool heap_barrier = false, narrow = true;
#ifdef __ANDROID__
    heap_barrier = gmem_mali_bda && chained && dchain_after;
    if (heap_barrier) {
        static int narrow_compute = -1, inter_bar = -1;
        if (narrow_compute < 0) narrow_compute = env_flag("LARECOMP_VK_DCHAIN_COMPUTE_BARRIER", true);
        if (inter_bar < 0) inter_bar = env_flag("LARECOMP_VK_DCHAIN_INTER_BARRIER", true);
        narrow = narrow_compute != 0;
        if (!inter_bar) heap_barrier = false;
    }
#endif
    bool owe_after = (gc || (gmem_mali_bda && narrow)) && chained && dchain_after;
    if (chained && narrow) {
        stat_dchained++;
        if (heap_barrier)
            rpMemBarrier(cb, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                         VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                         VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                         VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_UNIFORM_READ_BIT);
    } else {
        rpFullBarrier(cb);
    }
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
    if (revz_probe_on() && g_revz_probe.active && !g_revz_probe.dumped) {
        revz_probe_maybe_dump(renderer_present_count());
        if (!g_revz_probe.dumped) {
            for (int i = 0; i < cp->si->ntex; i++) {
                NvnTexture *t = shader_texture_object(5, &cp->si->tex[i]);
                if (t && renderer_format_is_depth(t->format))
                    revz_record_sampler('C', st.program->stages[5].code_addr, 0, i, t,
                                        cp->si->tex[i].shadow != 0, cp->si->tex[i].is_image != 0);
            }
        }
    }
#ifdef __ANDROID__
    if (gmem_mali_bda && cp->si->uses_gmem) mali_note_sbufs(5, cp->si);
    if (gcopy_mode && cp->si->uses_gmem_map) gcopy_prepare(1u << 5, cp->si->uses_gmem_store);
    else
#endif
    if (cp->si->uses_gmem_map) gfast_prepare(cb);
    VkDescriptorSet ds = stage_set(&cp->p, cp->p.set_layout[0], 0, 5, cp->si, NULL, NULL, gx, gy, gz, NULL, NULL, NULL);
    rpCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, cp->pipe);
    rpCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, cp->p.layout, 0, 1, &ds, 0, NULL);
    rpCmdDispatch(cb, gx, gy, gz);
    vtx_hazard = true;  // (a later pass's vertex stage may read what it wrote: begin_pass)
    if (cp->si->uses_gmem_map && cp->si->uses_gmem_store) gfast_finish(cb);
#ifdef __ANDROID__
    if ((gc || gmem_mali_bda) && (cp->si->uses_gmem_store || cs_writes_image(cp->si))) {  // (owes one barrier after it; at once if the buffer changed)
        if (vk_cmd_rp() == cb) dchain_after = true;
        else rpFullBarrier(vk_cmd_rp());
    }
#endif
    if (cp->si->uses_gmem_store) vc_mark_sbufs(5), note_gmem_store(5);
    fd_note(2, (uint64_t)gx * gy * gz);
    stat_dispatches++;
    g_cum_dispatches++;
    note_world_activity();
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
    static int n;
    NvnTexture *t = st.rt.ncolor ? st.rt.color[0] : st.rt.depth;
    if (!t || t->width < 640 || n >= 40) return;
    n++;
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
    note_nonraster_write();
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
// LARECOMP_LOG_FRAMEDRAWS=1 (diagnosis: one-frame dropouts): one line per presented frame - the draws the game sent
// (sub), the ones issued to Vulkan (iss) and their vertices, per render target (WxH/format, 'd' depth-only), and the
// dispatches - to tell a frame the game drew less in from one drawn the same but showing wrong.
static int fd_on = -1;
static uint64_t fd_frame = ~0ull;
static struct { uint32_t w, h, fmt, sub, iss; uint64_t v; } fd_tab[24];
static int fd_n;
static uint32_t fd_cs;
static uint64_t fd_cs_groups;
static void fd_flush(void) {
    if (fd_frame == ~0ull) return;
    char b[2048];
    uint32_t sub = 0, iss = 0;
    uint64_t v = 0;
    for (int i = 0; i < fd_n; i++) sub += fd_tab[i].sub, iss += fd_tab[i].iss, v += fd_tab[i].v;
    int n = snprintf(b, sizeof b, "[fd] f=%llu sub=%u iss=%u v=%llu cs=%u/%llu |", (unsigned long long)fd_frame, sub, iss,
                     (unsigned long long)v, fd_cs, (unsigned long long)fd_cs_groups);
    for (int i = 0; i < fd_n && n < (int)sizeof b - 64; i++)
        n += snprintf(b + n, sizeof b - n, " %ux%u/%x:%u/%u/%llu", fd_tab[i].w, fd_tab[i].h, fd_tab[i].fmt, fd_tab[i].sub,
                      fd_tab[i].iss, (unsigned long long)fd_tab[i].v);
    LOG("%s\n", b);
    fd_n = 0, fd_cs = 0, fd_cs_groups = 0;
}
static void fd_note(int kind, uint64_t n) {  // (0: a draw sent, 1: issued with n vertices, 2: a dispatch of n groups)
    if (fd_on < 0) fd_on = getenv("LARECOMP_LOG_FRAMEDRAWS") != NULL;
    if (!fd_on) return;
    uint64_t f = renderer_present_count();
    if (f != fd_frame) { fd_flush(); fd_frame = f; }
    if (kind == 2) { fd_cs++, fd_cs_groups += n; return; }
    NvnTexture *t = st.rt.ncolor && st.rt.color[0] ? st.rt.color[0] : st.rt.depth;
    uint32_t w = t ? t->width : 0, h = t ? t->height : 0, fmt = t ? (t->format | (st.rt.ncolor && st.rt.color[0] ? 0 : 0xd00)) : 0;
    int i = 0;
    while (i < fd_n && !(fd_tab[i].w == w && fd_tab[i].h == h && fd_tab[i].fmt == fmt)) i++;
    if (i == fd_n) {
        if (fd_n == 24) i = 23;
        else fd_tab[fd_n++] = (typeof(fd_tab[0])){w, h, fmt, 0, 0, 0};
    }
    if (kind == 0) fd_tab[i].sub++;
    else fd_tab[i].iss++, fd_tab[i].v += n;
}
// (diagnosis) LARECOMP_DRAWSIG_WH=<w>x<h>[:<w>x<h>...] with LARECOMP_DEBUG_DIR: every draw into a target of that size,
// one line in <dir>/drawsig.txt - frame, pass counter, shaders, CmdRec words, and per bound vertex-stage cbuf / vertex
// stream / storage buffer its address, size and an FNV hash of its first 512 bytes as the CPU sees them now (to tell a
// draw whose data differs in a bad frame from one whose data is the same)
static uint64_t ds_hash(uint64_t addr, uint64_t size) {
    if (!addr) return 0;
    const uint8_t *p = (const uint8_t *)(uintptr_t)addr;
    uint64_t n = size < 512 ? size : 512, h = 1469598103934665603ull;
    for (uint64_t i = 0; i < n; i++) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}
static bool vs_listed(const char *list, uint64_t vs) {  // (hex code addresses, ':' or ',' between them)
    for (const char *q = list; q && *q;) {
        unsigned long long a = strtoull(q, NULL, 16);
        if (a && a == vs) return true;
        q = strpbrk(q, ",:");
        if (q) q++;
    }
    return false;
}
// (diagnosis) LARECOMP_SKIP_VS=<hex>[:<hex>...]: draws with those vertex shaders (code address) are skipped - to see what
// they draw by its absence. LARECOMP_DRAWSIG_VS=<hex>[:...]: drawsig also writes their vertex-stage cbufs' first 48 floats
static bool drawsig(Prog *pr, CmdRec *r, bool indexed) {
    static const char *skip = (const char *)1;
    if (skip == (const char *)1) skip = getenv("LARECOMP_SKIP_VS");
    if (skip && st.program && vs_listed(skip, st.program->stages[0].code_addr)) { stat_skipped++; return true; }
    static int on = -1;
    static FILE *fp;
    static const char *wh;
    if (on < 0) {
        wh = getenv("LARECOMP_DRAWSIG_WH");
        on = wh && getenv("LARECOMP_DEBUG_DIR");
        if (on) {
            char path[1024];
            snprintf(path, sizeof path, "%s/drawsig.txt", getenv("LARECOMP_DEBUG_DIR"));
            fp = fopen(path, "w");
            if (!fp) on = 0;
            LOG("[drawsig] %s: %s\n", path, fp ? "writing" : "failed");
        }
    }
    if (!on) return false;
    const NvnTexture *t0 = st.rt.ncolor && st.rt.color[0] ? st.rt.color[0] : st.rt.depth;
    if (!t0) return false;
    bool m = false;
    for (const char *q = wh; q && *q && !m;) {
        unsigned mw = 0, mh = 0;
        if (sscanf(q, "%ux%u", &mw, &mh) == 2 && mw == t0->width && mh == t0->height) m = true;
        q = strpbrk(q, ",:");
        if (q) q++;
    }
    if (!m) return false;
    static uint64_t last_f = ~0ull;
    uint64_t f = renderer_present_count();
    if (f != last_f) { if (last_f != ~0ull) fflush(fp); last_f = f; }
    fprintf(fp, "%llu %llu %c vs=%llx fs=%llx x=%llx,%llx,%llx,%llx,%llx,%llx,%llx,%llx", (unsigned long long)f,
            (unsigned long long)stat_passes, indexed ? 'e' : 'a', (unsigned long long)st.program->stages[0].code_addr,
            (unsigned long long)st.program->stages[1].code_addr, (unsigned long long)r->x[0], (unsigned long long)r->x[1],
            (unsigned long long)r->x[2], (unsigned long long)r->x[3], (unsigned long long)r->x[4], (unsigned long long)r->x[5],
            (unsigned long long)r->x[6], (unsigned long long)r->x[7]);
    for (int c = 3; c < 18; c++) {
        if (!((pr->vi->cbuf_mask >> c) & 1)) continue;
        Range u = st.ubuf[0][c - 3];
        fprintf(fp, " c%d=%llx/%u/%016llx", c, (unsigned long long)u.addr, (unsigned)u.size,
                (unsigned long long)ds_hash(u.addr, u.size));
    }
    for (int s = 0; s < 16; s++)
        if ((pr->vi->attr_mask || s < 2) && st.vbuf[s].addr && s < 4)
            fprintf(fp, " v%d=%llx/%llu/%016llx", s, (unsigned long long)st.vbuf[s].addr, (unsigned long long)st.vbuf[s].size,
                    (unsigned long long)ds_hash(st.vbuf[s].addr, st.vbuf[s].size));
    for (int k = 0; k < 4; k++)
        if (st.sbuf[0][k].addr)
            fprintf(fp, " s%d=%llx/%llu/%016llx", k, (unsigned long long)st.sbuf[0][k].addr,
                    (unsigned long long)st.sbuf[0][k].size, (unsigned long long)ds_hash(st.sbuf[0][k].addr, st.sbuf[0][k].size));
    static const char *dvs = (const char *)1;
    if (dvs == (const char *)1) dvs = getenv("LARECOMP_DRAWSIG_VS");
    if (dvs && vs_listed(dvs, st.program->stages[0].code_addr))
        for (int c = 3; c < 18; c++) {
            if (!((pr->vi->cbuf_mask >> c) & 1) || !st.ubuf[0][c - 3].addr) continue;
            const float *u = (const float *)(uintptr_t)st.ubuf[0][c - 3].addr;
            fprintf(fp, " |c%d", c);
            for (int k = 0; k < 48 && k * 4 < (int)st.ubuf[0][c - 3].size; k++) fprintf(fp, " %.6g", u[k]);
        }
    fputc('\n', fp);
    return false;
}
static void draw_(CmdRec *r, bool indexed) {
    fd_note(0, 0);
    if (prof) prof_tp_ = SDL_GetTicksNS();
    if (!st.program) { stat_skipped++; return; }
    // Compute fragment-shader hash early (O(1) memoized) so verified 1:1 framebuffer-fetch shaders can select
    // their subpassLoad ShaderKey variant before get_program().
    static uint64_t last_fs, last_hash;
    uint64_t fs = st.program->stages[1].code_addr;
    if (fs != last_fs) {
        last_fs = fs;
#ifdef __ANDROID__
        static struct { uint64_t addr, hash, seq; uint8_t code[0x200]; } fsh[1024];
        const void *code = (const void *)(uintptr_t)(fs + 0x30);
        unsigned i = (unsigned)((fs * 0x9E3779B97F4A7C15ull) >> 54);
        uint64_t cur_seq = vk_pending_seq() ^ ((uint64_t)prog_cache_generation << 48);
        if (!fs) last_hash = 0;
        else if (fsh[i].addr == fs && fsh[i].seq == cur_seq) last_hash = fsh[i].hash;
        else if (fsh[i].addr == fs && !memcmp(fsh[i].code, code, 0x200)) { fsh[i].seq = cur_seq; last_hash = fsh[i].hash; }
        else {
            last_hash = hmix(1469598103934665603ull, code, 0x200);
            fsh[i].addr = fs; fsh[i].hash = last_hash; fsh[i].seq = cur_seq;
            memcpy(fsh[i].code, code, 0x200);
        }
#else
        last_hash = fs ? hmix(1469598103934665603ull, (const void *)(uintptr_t)(fs + 0x30), 0x200) : 0;
#endif
    }
    ShaderKey vkey = {0}, fkey = {0};
    vkey.glsl = fkey.glsl = 1;
    vkey.flip_y = fkey.flip_y = nvn_window_origin() == 0;
    vkey.depth_minus_one = nvn_depth_mode() == 0;
    {
        static uint64_t c_vi_gen;
        static int c_nattr;
        static uint8_t c_ak[32];
        if (c_vi_gen != vi_gen || c_nattr != st.nattrib) {
            c_vi_gen = vi_gen;
            c_nattr = st.nattrib;
            for (int i = 0; i < c_nattr; i++) c_ak[i] = (uint8_t)attr_kind(st.attrib[i] & 0xFF);
        }
        if (c_nattr > 0) memcpy(vkey.attr_kind, c_ak, (size_t)c_nattr);
    }
    {
        static bool c_rt_valid;
        static uint8_t c_rk[8];
        static int c_rn;
        if (!in_pass || st.rt_dirty || !c_rt_valid || c_rn != st.rt.ncolor) {
            c_rn = st.rt.ncolor;
            for (int i = 0; i < c_rn; i++)
                c_rk[i] = st.rt.color[i] ? (uint8_t)rt_kind_key(rt_format(i)) : 0;
            c_rt_valid = in_pass && !st.rt_dirty;
        }
        if (c_rn > 0) memcpy(fkey.rt_kind, c_rk, (size_t)c_rn);
    }
#ifdef __ANDROID__
    if (gmiss_log_on())  // (copy mode: early depth tests for the shaders that log misses - ShaderKey)
        fkey.no_ds_write = !st.rt.depth || !((st.ds[0] && st.ds[1]) || (st.ds[3] && ((st.stencil_mask[0] | st.stencil_mask[1]) & 0xFF)));
#endif
    // The fragment shader's NVN control byte +0x718, in the 0x880-byte sections (TOTK's; the size word at +0x20 says
    // 0x7cc..0x87f in BOTW's shorter ones): its early-Z-force flag - the Switch tests depth before such a shader runs.
    // Without it the material shaders, which store a per-tile flag, test depth late, and an EQUAL test after the
    // depth prepass can miss by an ulp (MacNativeGames' docs/how-it-works.md, "Early fragment tests"). LARECOMP_NO_EARLY_Z=1: off
    fkey.early_z = prog_early_z(st.program);
    bool keep = false, urg = false;  // keep: wait synchronously; urg: prioritize workers + bounded budget wait
    {   // (the same targets as the previous draw, same frame: their answer again - reading 6 texture objects a draw
        // showed up)
        static NvnTexture *kc[8], *kd;
        static int kn = -1;
        static bool kkeep, kurg;
        static uint64_t kframe = ~0ull;
        uint64_t frame = renderer_present_count();
        if (kn != st.rt.ncolor || memcmp(kc, st.rt.color, sizeof kc) || kd != st.rt.depth || kframe != frame) {
            kn = st.rt.ncolor;
            memcpy(kc, st.rt.color, sizeof kc);
            kd = st.rt.depth;
            kframe = frame;
            kkeep = !st.rt.depth && st.rt.ncolor && wait_no_depth();
            kurg = false;
            // On G925 give depth-tested scene draws urgent worker priority without unbounded stalls.
            NvnTexture *scene = kn > 0 ? kc[0] : kd;
            if (kd && scene && g_vk.props.vendorID == 0x13B5 && strstr(g_vk.props.deviceName, "G925") &&
                (vk_texture_scale_group(scene) == RS_SCENE ||
                 (scene->width == 800 && scene->height == 448) || (scene->width == 1600 && scene->height == 896) ||
                 (scene->width == 960 && scene->height == 540) || (scene->width == 1920 && scene->height == 1080) ||
                 (scene->width == 800 && scene->height == 800) || (scene->width == 896 && scene->height == 896) ||
                 (scene->width == 1024 && scene->height == 1024)))
                kurg = true;
            for (int i = 0; i < st.rt.ncolor; i++) {  // (every target: rt_one_off records each one's frame)
                bool once = rt_one_off(st.rt.color[i], frame);
                kkeep |= rt_is_persistent(st.rt.color[i]) | (once && !st.rt.depth);
            }
        }
        keep = kkeep;
        urg = kurg;
    }
    keep |= menu_close_wait_active();
    bool rt_revz = revz_on() && st.rt.depth && revz_tex_is_revz(st.rt.depth);
    RevzVsCache *revz_vc = NULL;
    if (revz_on()) {
        uint64_t vs_code_addr = st.program->stages[0].code_addr;
        if (vs_code_addr) {
            revz_vc = &g_revz_vs_cache[(vs_code_addr ^ (vs_code_addr >> 11)) & 2047];
            if (revz_vc->code != vs_code_addr) {
                memset(revz_vc, 0, sizeof *revz_vc);
                revz_vc->code = vs_code_addr;
                revz_vc->bank = -1;
            }
            if (rt_revz) {
                if (revz_vc->valid) {
                    if (revz_vc->writes_w == 0) vkey.revz_vs = 2;
                    else vkey.revz_vs = revz_ubuf_has_revz_vp(revz_vc, revz_vc->cbuf_mask) ? 1 : 2;
                } else {
                    vkey.revz_vs = 1;
                }
            }
        }
    }
    Prog *pr = get_program(st.program, &vkey, &fkey, (keep || urg) && urgent_builds_on());  // (after keep: a waited-on program's jobs go first)
    if (pr && keep) wait_built_job(&pr->state, &pr->urgent, pr, pr->code[1]);
    else if (pr) wait_built_budget(&pr->state);
    if (!pr || atomic_load(&pr->state) != 1) { stat_skipped++; skip_note("shader"); return; }
    // Automatic mathematically-proven 1:1 framebuffer fetch (subpassLoad + selective ROAA):
    // When this shader's VS+FS were statically proven to read texture slot(s) at exact 1:1 current pixel
    // (fi->fb_fetch_cand_mask) AND those slot(s) currently bind active color attachment(s), transparently switch
    // to its subpassLoad variant (zero hardcoded hashes, works across the entire game, zero skipped draws while warming).
    // (single-sampled passes only: a multisampled target would need subpassInputMS)
    if (pr->fi->fb_fetch_cand_mask && vk_fb_fetch_on() && vk_roaa_for((uint32_t)st.rt.ncolor) &&
        (!in_pass || st.rt_dirty || pass_samples == 1)) {
        static int copy_env = -1;
        if (copy_env < 0) copy_env = getenv("LARECOMP_FEEDBACK_COPY") != NULL;
        if (!copy_env && g_inplace_copy <= 0) {
            uint16_t fm = 0;
            uint8_t fatt[16] = {0};
            uint16_t cand = pr->fi->fb_fetch_cand_mask;
            for (int ti = 0; ti < 16 && ti < pr->fi->ntex; ti++) {
                if (!(cand & (1u << ti))) continue;
                NvnTexEntry *e = shader_texture_entry(1, &pr->fi->tex[ti]);
                if (!is_attachment_entry(e)) continue;
                NvnTexture *t = e->tex;
                int att = -1, cnt = 0;
                for (int k = 0; k < st.rt.ncolor; k++)
                    if (st.rt.color[k] == t) { att = k; cnt++; }
                if (cnt == 1 && att >= 0 && !fetch_entry_exact(e, att)) {
                    static int nlog;  // (the first few: a view the proven 1:1 read can't take as an input attachment)
                    if (nlog++ < 8) {
                        const uint8_t *sw = e->has_view && (e->view.setmask & 8) ? e->view.swizzle : t->swizzle;
                        LOG("[vk] fb fetch: t%d of fs %016llx not exact (levels %u layers %u view %d mask %#x fmt %#x/%#x samples %u sw %u%u%u%u)\n",
                            ti, (unsigned long long)last_hash, t->levels, t->layout.layers, e->has_view, e->has_view ? e->view.setmask : 0,
                            e->has_view && (e->view.setmask & 4) ? e->view.format : t->format, rt_format(att), t->samples,
                            sw[0], sw[1], sw[2], sw[3]);
                    }
                    continue;
                }
                if (cnt == 1 && att >= 0) {
                    if (in_pass && !st.rt_dirty && ((pass_dup_null | pass_detached) & (1u << att))) {
                        if (det_on() && det_with_fbfetch_on() && (pass_detached & (1u << att))) {
                            det_note(pass_key, (uint8_t)(1u << att));
                            stat_det_miss++;
                        }
                        continue;
                    }
                    fm |= (uint16_t)(1u << ti);
                    fatt[ti] = (uint8_t)att;
                }
            }
            if (fm) {
                Prog *fp;
                if (pr->fetch.program && pr->fetch.generation == prog_cache_generation &&
                    pr->fetch.mask == fm && !memcmp(pr->fetch.attachment, fatt, sizeof fatt)) {
                    fp = pr->fetch.program;
                    prog_used(fp);
                } else {
                    ShaderKey ffk = fkey;
                    ffk.fb_fetch_mask = fm;
                    memcpy(ffk.fb_fetch_att, fatt, sizeof ffk.fb_fetch_att);
                    fp = get_program(st.program, &vkey, &ffk, keep);
                    if (fp) {
                        if (keep) wait_built_job(&fp->state, &fp->urgent, fp, fp->code[1]);
                        else wait_built_budget(&fp->state);
                        if (atomic_load_explicit(&fp->state, memory_order_acquire) == 1) {
                            pr->fetch.program = fp;
                            pr->fetch.generation = prog_cache_generation;
                            pr->fetch.mask = fm;
                            memcpy(pr->fetch.attachment, fatt, sizeof fatt);
                        }
                    }
                }
                if (fp && atomic_load(&fp->state) == 1) pr = fp;
            }
        }
    }
    uint64_t frag_h[64];
    NvnTexEntry *frag_e[64];
    int fntex = 0;
    {   // fragment-shader hash: interior backdrop detection (widescreen), skip lists, item twinkle (renderer.m)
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
    // Resolve fragment texture handles and pool entries once after pr is finalized (shared across backdrop check,
    // keep-screen, feedback resolution, font check, fii[] descriptor population, and upsample fix).
    fntex = (pr->fi && pr->fi->ntex > 0) ? (pr->fi->ntex < 64 ? pr->fi->ntex : 64) : 0;
    if (fntex > 0) {
        const NvnTexEntry *tpool_ent = st.tpool ? (const NvnTexEntry *)st.tpool->entries : NULL;
        uint32_t tpool_cnt = st.tpool ? (uint32_t)st.tpool->count : 0;
        for (int ti = 0; ti < fntex; ti++) {
            uint64_t h = shader_texture_handle_at(st.ubuf[1], st.tex[1], &pr->fi->tex[ti]);
            frag_h[ti] = h;
            uint32_t tic = (uint32_t)(h & 0xFFFFF);
            frag_e[ti] = (h && tpool_ent && tic < tpool_cnt) ? (NvnTexEntry *)&tpool_ent[tic] : NULL;
        }
    }
    if (revz_on()) {
        if (revz_vc && pr->vi) {
            revz_vc->cbuf_mask = pr->vi->cbuf_mask;
            revz_vc->writes_w = pr->vi->writes_pos_w ? 1 : 0;
            revz_vc->valid = 1;
        }
        if (!rt_revz && st.rt.depth && st.rt.depth->format == 0x34 && st.rt.depth->width >= 200 &&
            revz_vc && revz_vc->writes_w && revz_ubuf_has_revz_vp(revz_vc, revz_vc->cbuf_mask)) {
            NvnTexture *at = alias_read(st.rt.depth);
            TexBackend *db = at->backend;
            if (db && !db->is_revz) {
                db->is_revz = true;
                revz_stat_targets++;
                LOG("[revz] target %p %ux%u fmt=0x34 dynamic is_revz=1 (vs=%llx)\n",
                    (void *)at, at->width, at->height, (unsigned long long)revz_vc->code);
            }
            rt_revz = true;
        }
        uint8_t want_vs = 0;
        if (rt_revz) {
            if (pr->vi && !pr->vi->writes_pos_w) want_vs = 2;
            else want_vs = (revz_vc && revz_ubuf_has_revz_vp(revz_vc, revz_vc->cbuf_mask)) ? 1 : 2;
        }
        bool want_rf = rt_revz && pr->fi && (pr->fi->writes_depth || pr->fi->reads_frag_z);
        uint32_t want_rm = 0;
        for (int ti = 0; ti < fntex && ti < 32; ti++) {
            if (pr->fi->tex[ti].shadow) continue;
            NvnTexture *t = frag_e[ti] ? frag_e[ti]->tex : NULL;
            if (t && revz_tex_is_revz(t)) want_rm |= (1u << ti);
        }
        if (want_vs != pr->vkey.revz_vs || want_rf != pr->fkey.revz_frag || want_rm != pr->fkey.revz_read_mask) {
            ShaderKey rvk = vkey, rfk = fkey;
            rvk.revz_vs = want_vs;
            rfk.fb_fetch_mask = pr->fkey.fb_fetch_mask;
            memcpy(rfk.fb_fetch_att, pr->fkey.fb_fetch_att, sizeof rfk.fb_fetch_att);
            rfk.revz_frag = want_rf;
            rfk.revz_read_mask = want_rm;
            Prog *rp = get_program(st.program, &rvk, &rfk, (keep || urg) && urgent_builds_on());
            if (rp && keep) wait_built_job(&rp->state, &rp->urgent, rp, rp->code[1]);
            else if (rp) wait_built_budget(&rp->state);
            if (!rp || atomic_load(&rp->state) != 1) { stat_skipped++; skip_note("shader"); return; }
            pr = rp;
        }
        if (want_vs == 1) revz_stat_vs_direct++;
        else if (want_vs == 2) revz_stat_vs_flip++;
        if (want_rf || want_rm) revz_stat_fs_draws++;
        static bool logged_stats;
        if (!logged_stats && revz_stat_vs_direct > 0 && renderer_present_count() >= 240) {
            logged_stats = true;
            LOG("[revz] stats: targets=%llu vs_direct=%llu vs_flip=%llu fs_revz=%llu cs_revz=%llu\n",
                (unsigned long long)revz_stat_targets, (unsigned long long)revz_stat_vs_direct,
                (unsigned long long)revz_stat_vs_flip, (unsigned long long)revz_stat_fs_draws,
                (unsigned long long)revz_stat_cs_dispatches);
        }
    }
    {   // Widescreen: a menu's layout pane that shows a picture of the world (the blurred world behind the pause
        // menu: a copy of the scene, a target widened to the window's shape) widens with it - drawn in the middle
        // 16:9 part, its sides were black
        extern bool widescreen_ui_centred(void);
        g_wide_backdrop = false;
        g_off_layout = false;  // (nn::ui2d's pane: its x at cb3[19], in layout units from the middle)
        if (widescreen_ui_centred()) {
            NvnTexture *rt = st.rt.ncolor ? st.rt.color[0] : NULL, *t;
            bool rt_out = (in_pass && !st.rt_dirty) ? pass_is_out : (rt && vk_texture_scale_group(rt) == RS_OUT);
            if (rt_out) {
                float sx, sy;
                if (fntex > 0 && frag_e[0] && (t = frag_e[0]->tex) && t->target == 1) {
                    renderer_texture_scale(t, &sx, &sy);
                    g_wide_backdrop = sx > sy * 1.01f;
                }
                const Range *u = &st.ubuf[0][0];
                if (u->addr && u->size >= 0x230) {
                    const float *f = (const float *)(uintptr_t)u->addr;
                    g_off_layout = f[12] == 0 && f[13] == 0 && f[14] == -1.0f && f[15] == 0 && fabsf(f[19]) > 640.0f;
                }
            }
        }
    }
    if (revz_probe_on() && !g_revz_probe.dumped) {
        extern int rt_totk_revz_probe_marks(float *orig_out, float *marked_out, int max_n);
        float origs[4], markeds[4];
        int nmarks = rt_totk_revz_probe_marks(origs, markeds, 4);
        uint64_t frame = renderer_present_count();
        if (!g_revz_probe.active && nmarks > 0 && st.rt.depth && st.rt.depth->format == 0x34) {
            g_revz_probe.active = true;
            g_revz_probe.start_frame = frame;
        }
        if (g_revz_probe.active) revz_probe_maybe_dump(frame);
        if (g_revz_probe.active && !g_revz_probe.dumped) {
            if (st.rt.depth && (st.rt.depth->format == 0x34 || (st.rt.depth->width >= 400 && st.rt.depth->height >= 200)) &&
                (st.ds[0] || st.ds[1])) {
                int bank = -1, off = 0;
                float b = 0.0f;
                int cls = revz_classify_ubuf(pr->vi, origs, markeds, nmarks, &bank, &off, &b);
                uint64_t vs_code = st.program->stages[0].code_addr;
                uint32_t fmt = st.rt.depth->format, w = st.rt.depth->width, h = st.rt.depth->height;
                int32_t nc = st.rt.ncolor;
                bool bias_on = st.poly_offset[0] != 0.0f || st.poly_offset[1] != 0.0f;
                uint32_t ds_key = (st.ds[0] ? 1u : 0u) | (st.ds[1] ? 2u : 0u) | ((uint32_t)(st.ds[2] & 0xFu) << 2) |
                                  ((pr->fi && pr->fi->writes_depth) ? 64u : 0u) | (bias_on ? 128u : 0u);
                RevzDepthEnt *ent = NULL;
                for (int i = 0; i < g_revz_probe.ndepth; i++) {
                    RevzDepthEnt *e = &g_revz_probe.depth[i];
                    if (e->vs_code == vs_code && e->fs_hash == last_hash && e->fmt == fmt &&
                        e->w == w && e->h == h && e->ncolor == nc && e->ds_key == ds_key) {
                        ent = e;
                        break;
                    }
                }
                if (!ent && g_revz_probe.ndepth < (int)(sizeof g_revz_probe.depth / sizeof *g_revz_probe.depth)) {
                    ent = &g_revz_probe.depth[g_revz_probe.ndepth++];
                    *ent = (RevzDepthEnt){
                        .vs_code = vs_code, .fs_hash = last_hash, .fmt = fmt, .w = w, .h = h,
                        .ds_key = ds_key, .ncolor = nc, .bank = (int16_t)bank, .off = (int16_t)off,
                        .min_dr = st.depth_range[0][0], .max_dr = st.depth_range[0][1], .sample_b = b,
                    };
                }
                g_revz_probe.total_draws++;
                if (cls == 1) g_revz_probe.total_marked++;
                else if (cls == 2) g_revz_probe.total_orig++;
                else if (cls == 3) g_revz_probe.total_other++;
                else g_revz_probe.total_novp++;
                if (ent) {
                    ent->draws++;
                    if (cls == 1) ent->n_marked++;
                    else if (cls == 2) ent->n_orig++;
                    else if (cls == 3) ent->n_other++;
                    else ent->n_novp++;
                    if (ent->bank < 0 && bank >= 0) {
                        ent->bank = (int16_t)bank; ent->off = (int16_t)off; ent->sample_b = b;
                    }
                    if (st.depth_clamp) ent->depth_clamp = 1;
                    if (bias_on) ent->bias_on = 1;
                    if (st.depth_range[0][0] < ent->min_dr) ent->min_dr = st.depth_range[0][0];
                    if (st.depth_range[0][1] > ent->max_dr) ent->max_dr = st.depth_range[0][1];
                }
            }
            for (int ti = 0; ti < fntex; ti++) {
                NvnTexture *t = frag_e[ti] ? frag_e[ti]->tex : NULL;
                if (t && renderer_format_is_depth(t->format))
                    revz_record_sampler('F', last_hash, st.program->stages[0].code_addr, ti, t,
                                        pr->fi->tex[ti].shadow != 0, pr->fi->tex[ti].is_image != 0);
            }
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
    if (drawsig(pr, r, indexed)) return;
    if (g_debug_frame) debug_draw(pr, r, indexed);
    rec_draw(pr);
    if (keep_screen_on() && st.rt.ncolor && st.rt.color[0] && !(st.color_state[0] & 1) && (st.channel_mask & 0xF) == 0xF &&
        st.viewport[0][0] == 0 && st.viewport[0][1] == 0 && st.viewport[0][2] >= (float)st.rt.color[0]->width &&
        st.viewport[0][3] >= (float)st.rt.color[0]->height &&
        ((in_pass && !st.rt_dirty) ? pass_is_out : (vk_texture_scale_group(st.rt.color[0]) == RS_OUT))) {
        // (the scene onto the screen: opaque, all of it, from a 3D scene image - keep_screen_skip)
        for (int i = 0; i < pr->fi->ntex; i++) {
            NvnTexture *t = i < fntex ? (frag_e[i] ? frag_e[i]->tex : NULL) : shader_texture_object(1, &pr->fi->tex[i]);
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
    uint8_t fb_read_mask = 0;
    if (pr->fkey.fb_fetch_mask) {
        for (int ti = 0; ti < 16; ti++)
            if (pr->fkey.fb_fetch_mask & (1u << ti))
                fb_read_mask |= (uint8_t)(1u << (pr->fkey.fb_fetch_att[ti] & 7));
    }
    resolve_feedback(pr, draw_w, frag_e, fntex);
    scene_upscale(pr, r);
    if (snap_any) {
        snap_reason = "draw-depthwrite";
        if (st.rt.depth && st.ds[0] && st.ds[1]) {
            bool fb = false;
            for (int k = 0; k < nfeedback; k++) fb |= feedback_tex[k] == st.rt.depth;
            for (int k = 0; k < ninplace; k++) fb |= inplace_tex[k] == st.rt.depth;
            if (fb) snapshots_mark_fb_dirty(st.rt.depth);
            else snapshots_invalidate(st.rt.depth);
        }
    }
    if (in_pass && !st.rt_dirty && (draw_w & pass_detached))  // (a color target left out of the pass: det_tab learns it and restarts pass so this draw isn't lost for 1 frame)
        det_note(pass_key, (uint8_t)(draw_w & 0xFF)), st.rt_dirty = true, stat_det_miss++;
    if (in_pass && (draw_w & pass_dup_null)) st.rt_dirty = true, prof_dirty[2]++;  // (writes a slot begin_pass left unbound)
    if (snap_any) {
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
    }
    if (in_pass && pass_noatt) {
        uint32_t nw, nh;
        noatt_dims(&nw, &nh);
        if (nw > pass_w || nh > pass_h) st.rt_dirty = true;
    }
#ifdef __ANDROID__
    if (gmem_mali_bda) {
        ui_gaddr[0] = (VkDescriptorBufferInfo){0};
        ui_gaddr[1] = (VkDescriptorBufferInfo){0};
    }
    if (gcopy_mode && (pr->vi->uses_gmem_store || pr->fi->uses_gmem_store) && (pr->vi->uses_gmem_map || pr->fi->uses_gmem_map))
        gres_premerge((pr->vi->uses_gmem_map ? 1u : 0u) | (pr->fi->uses_gmem_map ? 2u : 0u));  // (before the pass opens)
    if (bcopy_npend) bcopy_draw_prepare(r, indexed);
#endif
    {   // (depth the pass only reads: depth_none_on) a draw writing depth into a pass that won't store it ends it first
        bool writes_depth = st.ds[0] && st.ds[1];
        if (in_pass && pass_dnone && writes_depth) st.rt_dirty = true, stat_dnone_split++, dnone_note_split(st.rt.depth);
        pass_open_dw = writes_depth;
        // (pass barriers held to fragment work: a vertex stage reading GPU-written textures or memory another pass or
        // dispatch may have just written begins its pass behind a full barrier - ending one held to fragment work)
        if (frag_barrier_on() && (pr->vi->ntex > 0 || pr->vi->uses_gmem)) {
            bool vs_haz = pr->vi->uses_gmem;
            for (int ti = 0; !vs_haz && ti < pr->vi->ntex; ti++) {
                NvnTexture *t = shader_texture_object(0, &pr->vi->tex[ti]);
                if (t && t->backend && ((TexBackend *)t->backend)->gpu_owned) vs_haz = true;
            }
            if (vs_haz) {
                uint64_t dk = (in_pass && !st.rt_dirty) ? pass_key : det_key();
                if (dk) det_note_vs(dk);
                if (in_pass && pass_frag_only && !st.rt_dirty) st.rt_dirty = true, stat_frag_restarts++;
                pass_vs_reads_next = true;
            }
        }
        pass_open_reads_dirty = false;
        if (pass_elide_on() && pass_ndirty_tex > 0) {
            bool rd = pr->vi->uses_gmem || pr->fi->uses_gmem;
            for (int ti = 0; !rd && ti < pr->fi->ntex; ti++) {
                NvnTexture *t = shader_texture_object(1, &pr->fi->tex[ti]);
                if (t && pass_dirty_has_tex(t)) rd = true;
            }
            for (int ti = 0; !rd && ti < pr->vi->ntex; ti++) {
                NvnTexture *t = shader_texture_object(0, &pr->vi->tex[ti]);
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
        if (in_pass && !st.rt_dirty && (fb_read_mask & (pass_detached | pass_dup_null))) {
            det_note(pass_key, fb_read_mask);
            st.rt_dirty = true;
            stat_det_miss++;
        }
        pass_open_fb_reads = fb_read_mask;
        begin_pass();
        pass_open_reads_dirty = false;
        pass_open_fb_reads = 0;
        pass_open_dw = -1;
        if (fb_read_mask) {
            det_note(pass_key, fb_read_mask);
            pass_fb_reads |= fb_read_mask;
            ps_fb_fetch = 1;
        }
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
    bool front_ccw = (ccw != vkey.flip_y) != vk_flip_winding_on();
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
    // ---- vertex input state (dynamic via VK_EXT_vertex_input_dynamic_state when supported, else baked in PipeKey)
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
    if (g_vk.dyn_vtx_input && (cur_vi.gen != vi_gen || cur_vi.attr_mask != pr->vi->attr_mask))
        vk_build_dyn_vi(pr->vi->attr_mask, st.nattrib, st.attrib, st.nstream, st.stream, g_vk.divisor, dyn_vi_fmt, &cur_vi, vi_gen);
    bool hit = reuse && !pipeline_dirty && last_pipeline &&
               last_pipeline->k.prog == pr && last_pipeline->k.topo_class == cls && last_pipeline->k.prim_restart == pre_key &&
               (g_vk.eds || !memcmp(&last_pipeline->k.fx, &fx, sizeof fx));
    Pipe *pp = hit ? last_pipeline : NULL;
    if (!hit || verify) {
        PipeKey k;
        memset(&k, 0, sizeof k);
        k.prog = pr;
        k.prim_restart = pre_key;
        k.roaa_color = pr->fkey.fb_fetch_mask != 0 ? 1 : 0;
        k.fx = fx;
        k.ncolor = pass_ncolor;
        memcpy(k.color, pass_color, k.ncolor * sizeof k.color[0]);
        k.depth = pass_depth;
        k.stencil = pass_stencil;
        k.samples = pass_samples;
        if (!g_vk.dyn_vtx_input) {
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
            for (int s = 0; s < 16; s++) {
                if (!(k.used_streams & (1u << s))) continue;
                k.stride[s] = s < st.nstream ? st.stream[s][0] : 0;
                k.divisor[s] = s < st.nstream && k.stride[s] ? st.stream[s][1] : 0;
                if (k.divisor[s] > 1 && !g_vk.divisor) k.divisor[s] = 1;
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
        k.no_fragment = fs_elide(&k, pr->fi);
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
            VkPipeline pre = aot_take_pipeline(pr->vs_spv_hash, pr->fs_spv_hash, pipe_pod_hash(&k));
            if (pre) {
                pp->pipe = pre;
                atomic_fetch_add(&live_gpipes, 1);
                atomic_store(&pp->state, 1);
                stat_aot_hits++;
            } else {
                if (prewarm_enabled()) prewarm_record(&k);
                schedule_pipeline_build(pp, keep, urg);
            }
#else
            schedule_pipeline_build(pp, keep, urg);
#endif
        } else if (pp->evicted) {  // (destroyed by pipe_evict: built again)
            pp->evicted = false;
            schedule_pipeline_build(pp, keep, urg);
        } else if (pp->retry_s && g_exec_s >= pp->retry_s && atomic_load(&pp->state) == 2) {  // (out of memory before)
            static int nlog;
            if (nlog++ < 20) LOG("[vk] graphics pipeline vs %llx fs %llx: built again (out of memory before)\n",
                                 (unsigned long long)pp->k.prog->code[0], (unsigned long long)pp->k.prog->code[1]);
            pp->retry_s = 0;
            atomic_store(&pp->state, 0);
            schedule_pipeline_build(pp, keep, urg);
        }
        // Verification rebuilds the original key to detect missing invalidations during later device tests.
        if (hit && memcmp(&k, &last_pipeline->k, sizeof k)) {
            LOG("[vk] pipeline reuse: stale key detected\n");
            abort();
        }
        last_pipeline = pp;
        pipeline_dirty = false;
    }
#ifdef __ANDROID__
    if (pp->prewarmed) prewarm_first_draw(pp);
#endif
    if (keep) wait_built_job(&pp->state, NULL, pp, pp->k.prog ? pp->k.prog->code[1] : 0);
    else wait_built_budget(&pp->state);
    if (atomic_load(&pp->state) != 1) {
        if (g_debug_frame) LOG("[draw]   skipped: pipeline %s\n", atomic_load(&pp->state) ? "failed" : "still building");
        stat_skipped++;
        skip_note("pipeline");
        return;
    }
    ss_enabled();
    if (ss_need(SS_PIPE, ss.pipe == pp->pipe)) { ss.pipe = pp->pipe; stat_pipe_binds++; rpCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pp->pipe); }
    pp->used_s = g_exec_s, pp->seq = vk_pending_seq();
    uint64_t prof_td_ = prof ? SDL_GetTicksNS() : 0;
    if (prof) prof_key += prof_td_ - prof_tk_;

    if (g_vk.dyn_vtx_input && ss_need(SS_VTXIN, ss.vi_gen == vi_gen && ss.vi_mask == cur_vi.attr_mask)) {
        ss.vi_gen = vi_gen;
        ss.vi_mask = cur_vi.attr_mask;
        rpCmdSetVertexInputEXT(cb, cur_vi.nb, cur_vi.vb, cur_vi.na, cur_vi.va);
    }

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
#ifdef __ANDROID__
    // Smart Lossless VRS (VK_KHR_fragment_shading_rate): NEVER touches UI/HUD (RS_OUT), G-buffer, depth-only passes,
    // half-res shadow/lighting buffers (which made tree shadows blocky at 2x2), or tiny glyph/LUT targets.
    // Tier 1 (LARECOMP_VRS=1, default on G925): 2x2 ONLY on full-res single-target depth-tested non-depth-writing
    // transparent particles/smoke/fog/fire (alpha/additive blend on full-res RS_SCENE).
    // Tier 2 (opt-in LARECOMP_VRS=2 or thermal notch >= 1): 2x1 horizontal half-rate on single-target non-depth-write
    // full-res post/lighting passes. LARECOMP_VRS=0: off.
    if (g_vk.fsr_pipe && vkCmdSetFragmentShadingRateKHR) {
        static int vrs_mode = -1;
        if (vrs_mode < 0) { const char *ve = getenv("LARECOMP_VRS"); vrs_mode = ve ? atoi(ve) : 1; }
        uint32_t vw = 1, vh = 1;
        if (vrs_mode > 0 && !pass_is_out && pass_ncolor == 1 && pass_w >= 1600 && pass_h >= 800 && st.rt.color[0]) {
            NvnTexture *t0 = st.rt.color[0];
            if (vk_texture_scale_group(t0) == RS_SCENE && t0->width >= 1200) {
                bool blend0 = (st.color_state[0] & 1) != 0;
                uint8_t srcC = st.blend[0][1], dstC = st.blend[0][2];  // NVN: 2=ONE, 5=SRC_ALPHA, 6=ONE_MINUS_SRC_ALPHA
                bool particle_blend = blend0 && (srcC == 5 || srcC == 2) && (dstC == 6 || dstC == 2);
                if (st.rt.depth && dt && !dw && particle_blend) {
                    vw = 2, vh = 2;  // 3D transparent particles / smoke / fog / fire (depth-tested, no depth write)
                } else if (!dw && vrs_mode >= 2) {
                    vw = 2, vh = 1;  // aggressive opt-in mode: horizontal half-rate on full-res single-target passes
                }
            }
        }
        if (vw > 1 || vh > 1) stat_vrs_draws++;
        if (ss_need(SS_VRS, ss.vrs_w == vw && ss.vrs_h == vh)) {
            ss.vrs_w = vw, ss.vrs_h = vh;
            VkExtent2D fsz = {vw, vh};
            VkFragmentShadingRateCombinerOpKHR comb[2] = {
                VK_FRAGMENT_SHADING_RATE_COMBINER_OP_KEEP_KHR,
                VK_FRAGMENT_SHADING_RATE_COMBINER_OP_KEEP_KHR,
            };
            vkCmdSetFragmentShadingRateKHR(cb, &fsz, comb);
        }
    }
#endif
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
        if (rt_revz && on) { f[0] = -f[0]; f[1] = -f[1]; f[2] = -f[2]; }
        if (equal_tol) { f[1] += rt_revz ? 8 : -8; on = true; }  // (see the EQUAL comment above: a few depth ulps nearer)
        if (g_vk.eds2 && ss_need(SS_DBE, ss.dbe == (VkBool32)on)) { ss.dbe = on; rpCmdSetDepthBiasEnable(cb, on); }
        if (ss_need(SS_DB, !memcmp(ss.db, f, sizeof f))) { memcpy(ss.db, f, sizeof f); rpCmdSetDepthBias(cb, f[1], f[2], f[0]); }
    }

    // ---- textures first (their scales feed the widescreen decision and the rscale table), then the viewport
    float *vp = st.viewport[0];
    float zn = st.depth_range[0][0], zf = st.depth_range[0][1];
    vp_sx = pass_sx; vp_sy = pass_sy; vp_ox = 0; vp_oy = 0;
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
    if (cbw_patch[0].m[0]) memset(&cbw_patch[0], 0, sizeof cbw_patch[0]);
    if (cbw_patch[1].m[0]) memset(&cbw_patch[1], 0, sizeof cbw_patch[1]);
    static int ui_vtx_snap = -1;
    if (ui_vtx_snap < 0) ui_vtx_snap = env_flag("LARECOMP_UI_VTX_SNAP", true);
    bool font_draw = false;
#ifdef __ANDROID__
    if (pass_ncolor == 1 && g_game_version == 143 && fntex > 0 && fntex <= 8 &&
        ((!pass_is_out && ui_vtx_snap) || (gmem_mali_bda && (pr->vi->uses_gmem || pr->fi->uses_gmem)))) {
        for (int i = 0; i < fntex; i++) {
            NvnTexture *ft = frag_e[i] ? frag_e[i]->tex : NULL;
            if (ft && (ft->flags & 0x10)) { font_draw = true; break; }
        }
    }
    if (gmem_mali_bda) {
        if (pass_is_out || font_draw) {
            uint64_t dcnt = (uint32_t)r->x[2];
            uint64_t dinst = indexed ? (uint32_t)r->x[6] : (uint32_t)r->x[4];
            if (pr->vi->uses_gmem) ui_gmem_prepare(0, pr->vi, true, font_draw, dcnt, dinst);
            if (pr->fi->uses_gmem) ui_gmem_prepare(1, pr->fi, true, font_draw, dcnt, dinst);
        }
        if (pr->vi->uses_gmem && !ui_gaddr[0].buffer) mali_note_sbufs(0, pr->vi);
        if (pr->fi->uses_gmem && !ui_gaddr[1].buffer) mali_note_sbufs(1, pr->fi);
    }
#endif
    VkDescriptorImageInfo vii[16];
    const VkDescriptorImageInfo *vpre = NULL;
    if (pr->vi->ntex > 0 && pr->vi->ntex <= 16) {
        uint64_t tvx_ = prof > 0 ? plat_now_ns() : 0;
        for (int i = 0; i < pr->vi->ntex; i++) {
            float sc[2]; uint32_t wh[2];
            texture_info(0, pr->vi, i, &vii[i], sc, wh);
            tex_sc[0][i][0] = sc[0]; tex_sc[0][i][1] = sc[1];
            tex_wh[0][i][0] = wh[0]; tex_wh[0][i][1] = wh[1];
        }
        if (prof > 0) prof_set_tex += plat_now_ns() - tvx_;
        vpre = vii;
    }
    VkDescriptorSet vset = stage_set(pr, pr->set_layout[0], 0, 0, pr->vi, NULL, NULL, 0, 0, 0, vpre, dyn, &ndv);
    PROF_ADD(prof_sets);
    VkDescriptorImageInfo fii[64];
    uint64_t prof_tx_ = prof ? SDL_GetTicksNS() : 0;
    for (int i = 0; i < fntex; i++) {
        if (i < 16 && (pr->fkey.fb_fetch_mask & (1u << i))) {
            int att = pr->fkey.fb_fetch_att[i] & 7;
            VkImageView iv = (att < (int)pass_ncolor && pass_color_view[att]) ? pass_color_view[att] : vk_dummy_view(TEXTYPE_2D);
            fii[i] = (VkDescriptorImageInfo){VK_NULL_HANDLE, iv, VK_IMAGE_LAYOUT_GENERAL};
            tex_sc[1][i][0] = pass_sx; tex_sc[1][i][1] = pass_sy; tex_wh[1][i][0] = pass_w; tex_wh[1][i][1] = pass_h;
            continue;
        }
        float sc[2]; uint32_t wh[2];
        texture_info_resolved(1, pr->fi, i, frag_h[i], frag_e[i], &fii[i], sc, wh);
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
        NvnTexture *gt = gs >= 0 && gs < fntex && fabsf(tex_sc[1][gs][0] - pass_sx) < 0.01f * pass_sx &&
                         fabsf(tex_sc[1][gs][1] - pass_sy) < 0.01f * pass_sy && frag_e[gs] ? frag_e[gs]->tex : NULL;
        // Only patch genuine sub-resolution upsamples (e.g. 800x448 -> 1600x896, 400x224 -> 800x448):
        // same-size/downsample passes (1600x896 -> 1600x896) share 1/gt == 1/rt, so patching u_inv_rt
        // scales gl_FragCoord-based UVs a second time and produces a ghosted shifted overlay (e.g. cutscenes).
        TexBackend *gb = (gt && gt->width && gt->height &&
                          gt->width < st.rt.color[0]->width && gt->height < st.rt.color[0]->height) ? gt->backend : NULL;
        if (gb && gt->width && gt->height) {
            up_fix.gw = st.rt.color[0]->width, up_fix.gh = st.rt.color[0]->height;
            up_fix.sx = (float)gb->width / (float)gt->width, up_fix.sy = (float)gb->height / (float)gt->height;
            up_fix.tw = gt->width, up_fix.th = gt->height, up_fix.aw = gb->width, up_fix.ah = gb->height;
            ndv = 0;  // (the vertex set again, with its constants patched)
            if (cbw_patch[0].m[0]) memset(&cbw_patch[0], 0, sizeof cbw_patch[0]);
            if (cbw_patch[1].m[0]) memset(&cbw_patch[1], 0, sizeof cbw_patch[1]);
            vset = stage_set(pr, pr->set_layout[0], 0, 0, pr->vi, NULL, NULL, 0, 0, 0, vpre, dyn, &ndv);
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
    VkDescriptorSet fset = stage_set(pr, pr->set_layout[1], 1, 1, pr->fi, rs0, NULL, 0, 0, 0, fii, dyn + ndv, &ndf);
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
    if (pr->vi->uses_gmem_store) vc_mark_sbufs(0), note_gmem_store(0);
    if (pr->fi->uses_gmem_store) vc_mark_sbufs(1), note_gmem_store(1);
    if (!gpu_nonraster_pending) {
        for (int i = 0; i < pr->vi->ntex; i++) if (pr->vi->tex[i].is_image) { note_nonraster_write(); break; }
        for (int i = 0; !gpu_nonraster_pending && i < pr->fi->ntex; i++) if (pr->fi->tex[i].is_image) note_nonraster_write();
    }

    uint64_t prof_t2_ = prof ? SDL_GetTicksNS() : 0;
    // ---- indices (copied; the largest index bounds the vertex data copied below)
    uint32_t first = 0, count = (uint32_t)r->x[2], inst, base_inst, max_index = 0;
    int32_t base_vertex = 0;
    VkSpan ib = {0};
    VkIndexType itype_vk = VK_INDEX_TYPE_UINT32;
    uint32_t icount = 0;
    bool use_index = indexed || !native;
    bool snap_ui = ui_vtx_snap && (pass_is_out || font_draw);  // snapshot UI/dialogue/mission/off-screen font vertices & indices at draw() time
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
            if (!snap_ui && iaddr % isz == 0 && guest_direct(iaddr, (uint64_t)count * isz, &ib.buf, &ib.off)) {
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
    uint32_t v_used_streams = g_vk.dyn_vtx_input ? cur_vi.used_streams : pp->k.used_streams;
    uint32_t v_attr_mask = g_vk.dyn_vtx_input ? cur_vi.attr_mask : pp->k.attr_mask;
    const uint32_t *v_stride = g_vk.dyn_vtx_input ? cur_vi.stride : pp->k.stride;
    const uint32_t *v_divisor = g_vk.dyn_vtx_input ? cur_vi.divisor : pp->k.divisor;
    for (int s = 0; s < 17; s++) {
        if (!(v_used_streams & (1u << s))) continue;
        VkSpan sp;
        if (s == ZERO_BINDING) {
            static const float zero[4] = {0, 0, 0, 1};
            sp = vk_transient_copy(zero, 16, 16);
        } else {
            Range v = st.vbuf[s];
            VkBuffer dbuf;
            VkDeviceSize doff;
            // A draw that reads past the stream's bound size (BOTW's lens streaks: a 4-vertex strip over 16-byte
            // streams, one vertex's worth, the corners from the vertex index) reads zeros there on the Switch; bound
            // directly, the heap past the stream (the next buffers' data) bent the quad into a hard-edged band.
            uint64_t reach = 0;
            if (v_stride[s] && !use_index)
                reach = v_divisor[s] ? ((uint64_t)base_inst + inst + v_divisor[s] - 1) / v_divisor[s] * v_stride[s]
                                     : ((uint64_t)first + count) * v_stride[s];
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
                if (on && use_index && v_stride[s] && !v_divisor[s] && v.size && nlog < 60) {
                    uint32_t m = 0;
                    if (scan_src) {
                        if (scan_isz == 2) { const uint16_t *q = scan_src; for (uint32_t i = 0; i < icount; i++) if (q[i] > m && q[i] != (uint16_t)scan_restart) m = q[i]; }
                        else { const uint32_t *q = scan_src; for (uint32_t i = 0; i < icount; i++) if (q[i] > m && q[i] != scan_restart) m = q[i]; }
                        m += base_vertex > 0 ? (uint32_t)base_vertex : 0;
                    } else m = max_index ? max_index - 1 : 0;
                    if ((uint64_t)(m + 1) * v_stride[s] > v.size) {
                        nlog++;
                        LOG("[vk] vertex reach: fs %016llx stream %d stride %u size %llu: index %u reads to %llu (frame %llu)\n",
                            (unsigned long long)g_cur_fs_hash, s, v_stride[s], (unsigned long long)v.size, m,
                            (unsigned long long)(m + 1) * v_stride[s], (unsigned long long)renderer_present_count());
                    }
                }
            }
            if (!snap_ui && v.addr && v.size && guest_direct(v.addr, v.size, &dbuf, &doff)) {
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
            uint64_t stride = v_stride[s], need;
            if (!stride) need = 256;
            else if (v_divisor[s]) need = ((uint64_t)base_inst + inst + v_divisor[s] - 1) / v_divisor[s] * stride + 256;
            else need = (uint64_t)max_index * stride + 256;
            if (v.size && need > v.size) need = v.size;
            if (!v.addr) { static const uint8_t zero[256]; sp = vk_transient_copy(zero, 256, 16); }
            else {
#ifdef __ANDROID__
                // The bound stream may cover an entire pool and cross placed
                // chunks. The range actually reached by this draw can still fit.
                static int vc_large = -1, copy_vtx = -1;
                if (vc_large < 0) {
                    const char *e = getenv("LARECOMP_VC_LARGE_STREAM");
                    vc_large = !e || atoi(e) != 0;
                    copy_vtx = getenv("LARECOMP_VK_COPY_VERTICES") != NULL;
                }
                uint64_t rneed = need ? need : 16;
                uint64_t vbp0 = prof_vc_bypass;
                if (!snap_ui && !synclag_vamm_copy_on() && vk_vamm_buffer(v.addr, rneed, &dbuf, &doff))
                    sp = (VkSpan){dbuf, doff, NULL};
                else if (!snap_ui && vc_large && !copy_vtx && !(bcopy_npend && bcopy_pending(v.addr, v.addr + rneed)) &&
                         vcache_lookup(v.addr, rneed, &dbuf, &doff))
                    sp = (VkSpan){dbuf, doff, NULL};
                else if (prof_vc_bypass != vbp0 && gmem_buf && v.addr >= HEAP_BASE && rneed <= gmem_size &&
                         v.addr - HEAP_BASE <= gmem_size - rneed &&
                         (hch_size ? heap_at(v.addr - HEAP_BASE, rneed, &dbuf, &doff)
                                   : (dbuf = gmem_buf, doff = v.addr - HEAP_BASE, true)))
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
                if (v_attr_mask >> i & 1) {
                    uint32_t a = i < st.nattrib ? st.attrib[i] : 0;
                    int sb = (int)pp->k.attr_bind[i];
                    if (g_vk.dyn_vtx_input)
                        for (uint32_t j = 0; j < cur_vi.na; j++)
                            if (cur_vi.va[j].location == (uint32_t)i) sb = (int)cur_vi.va[j].binding;
                    n += snprintf(b + n, sizeof b - n, " a%d:%02x@s%d+%u/%u", i, a & 0xFF, sb, a >> 13,
                                  sb < 16 ? v_stride[sb] : 0);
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
    if (!use_index) rpCmdDraw(cb, count, inst, first, base_inst);
    else rpCmdDrawIndexed(cb, icount, inst, 0, base_vertex, base_inst);
    if (g_debug_frame) pick_after_draw();
    pass_written |= draw_w;
    fd_note(1, (uint64_t)(use_index ? icount : count) * (inst ? inst : 1));
    stat_draws++;
    ps_draws++;
    cum_draws++;
    note_world_activity();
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
                g_dump_sampled = (TexBackend *)b;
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
    renderer_mark_gpu_owned(t);
    if (b->aspect == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) return;
    if (b->astc_bw) {  // (blocks would need the CPU decode: not seen in the game yet)
        static int nlog;
        if (nlog++ < 5) LOG("[vk] buffer -> ASTC texture copy skipped (%ux%u)\n", t->width, t->height);
        return;
    }
    bool array = b->layers > 1 && b->depth == 1;
    uint32_t hb = ((uint32_t)rg[4] + fi->bh - 1) / fi->bh, wb = ((uint32_t)rg[3] + fi->bw - 1) / fi->bw;
    uint32_t out_bpb = fi->bpb == 3 ? 4 : fi->bpb;
    uint32_t nz = (uint32_t)rg[5];
#ifdef __ANDROID__
    if (bcopy_npend && nz && hb && wb) {
        uint64_t src_span = (uint64_t)(nz - 1) * img + (uint64_t)(hb - 1) * row + (uint64_t)wb * fi->bpb;
        wait_why = "bcopy (tex upload)";
        bcopy_sync_cpu(src, src + src_span);
    }
#endif
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    note_nonraster_write();
    uint64_t out_row = (uint64_t)wb * out_bpb;
    VkSpan s = vk_transient(out_row * hb * nz, 16);
    for (uint32_t z = 0; z < nz; z++)
        for (uint32_t y = 0; y < hb; y++) {
            const uint8_t *sr = (const uint8_t *)(uintptr_t)(src + (uint64_t)z * img + (uint64_t)y * row);
            uint8_t *dr = (uint8_t *)s.ptr + ((uint64_t)z * hb + y) * out_row;
            if (out_bpb == fi->bpb) memcpy(dr, sr, out_row);
            else for (uint32_t x = 0; x < wb; x++) { memcpy(dr + x * 4, sr + x * 3, 3); dr[x * 4 + 3] = 255; }
        }
    VkBufferImageCopy c = {.bufferOffset = s.off, .bufferRowLength = wb * fi->bw, .bufferImageHeight = hb * fi->bh,
                           .imageSubresource = {b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : b->aspect,
                                                (uint32_t)level, array ? (uint32_t)rg[2] : 0, array ? nz : 1},
                           .imageOffset = {rg[0], rg[1], array ? 0 : rg[2]},
                           .imageExtent = {(uint32_t)rg[3], (uint32_t)rg[4], array ? 1 : nz}};
    vkCmdCopyBufferToImage(cb, s.buf, b->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    note_nonraster_write();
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
    note_nonraster_write();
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
    uint64_t total = img * nz;
    VkSpan out = vk_readback(total);
    VkBufferImageCopy c = {.bufferOffset = out.off, .bufferRowLength = (uint32_t)(row / fi->bpb) * fi->bw,
                           .bufferImageHeight = (uint32_t)(img / row) * fi->bh,
                           .imageSubresource = {b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : b->aspect,
                                                (uint32_t)level, array ? (uint32_t)rg[2] : 0, array ? nz : 1},
                           .imageOffset = {rg[0], rg[1], array ? 0 : rg[2]},
                           .imageExtent = {(uint32_t)rg[3], (uint32_t)rg[4], array ? 1 : nz}};
    vkCmdCopyImageToBuffer(cb, srcimg, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &c);
    wait_why = "texture -> buffer readback";
    renderer_flush();  // the CPU may read the result right after the fence
    vk_readback_ready(total);
    memcpy((void *)(uintptr_t)dst, out.ptr, total);
#ifdef __ANDROID__
    vc_pool_write_bump(dst, total);
    if (gmem_mali_bda && total && dst >= HEAP_BASE && dst - HEAP_BASE < gmem_size) {
        uint64_t uoff = dst - HEAP_BASE, flen = total;
        if (flen > gmem_size - uoff) flen = gmem_size - uoff;
        mali_gpu_read_note(uoff, flen);
    }
#endif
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
    if (dl_on == 2) renderer_flush();  // (LARECOMP_VK_DEVLOST_TRACE=2: each copy its own submission, waited on)
    gp_mark(vk_cmd(), "copy texture %ux%u -> %ux%u", st_->width, st_->height, dt->width, dt->height);
    dl_note("copy texture %ux%u f%#x -> %ux%u f%#x (%p -> %p)", st_->width, st_->height, st_->format, dt->width, dt->height,
            dt->format, (void *)st_, (void *)dt);
    TexBackend *s = vk_tex(st_, false), *d = vk_tex(dt, true);
    if (revz_on() && st_->format == 0x34 && dt->format == 0x34 && d) {
        TexBackend *sb = alias_read(st_)->backend;
        d->is_revz = sb ? sb->is_revz : (s && s->is_revz);
    }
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
    note_nonraster_write();
    VkImageAspectFlags sa = s->aspect, da = d->aspect;
    if (s->samples > 1 && d->samples == 1 && sw == dw && sh == dh && s->format == d->format && !(sa & VK_IMAGE_ASPECT_DEPTH_BIT)) {
        VkImageResolve rv = {.srcSubresource = {sa, slv, sly, 1}, .srcOffset = {sx0, sy0, 0}, .dstSubresource = {da, dlv, dly, 1},
                             .dstOffset = {dx0, dy0, 0}, .extent = {(uint32_t)sw, (uint32_t)sh, 1}};
        vkCmdResolveImage(cb, s->image, VK_IMAGE_LAYOUT_GENERAL, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rv);
        return;
    }
    if (s->samples != d->samples) return;
    if (sw == dw && sh == dh && s->format == d->format) {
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

static VkPipeline present_pipeline_a(VkFormat fmt, bool alpha) {  // alpha: the texture's own (debug pass dumps)
    static struct { VkFormat f; bool a; VkPipeline p; } cache[6];
    for (int i = 0; i < 6; i++) if (cache[i].p && cache[i].f == fmt && cache[i].a == alpha) return cache[i].p;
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
         .module = vk_builtin_shader(alpha ? "present_a.frag" : "present.frag"), .pName = "main"}};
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
    for (int i = 0; i < 6; i++) if (!cache[i].p) { cache[i].f = fmt; cache[i].a = alpha; cache[i].p = p; break; }
    return p;
}
static VkPipeline present_pipeline(VkFormat fmt) { return present_pipeline_a(fmt, false); }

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

// Hardware textureLod + textureGather SGSR1 on Mali-G925 (replaces 20 texelFetch + clamp + mix per pixel);
// UseEdgeDirection (LARECOMP_SGSR1_EDGE=1) smooths diagonal aliasing along edges while preserving sharpness.
static const char *sgsr1_shader(void) {
    static int mode = -1;  // 0 = software, 1 = hw isotropic, 2 = hw edge-directed
    if (mode < 0) {
        bool mali_g925 = g_vk.props.vendorID == 0x13B5 && strstr(g_vk.props.deviceName, "G925") != NULL;
        int hw = env_flag("LARECOMP_SGSR1_HW", mali_g925);
        int edge = hw ? env_flag("LARECOMP_SGSR1_EDGE", mali_g925) : 0;
        mode = !hw ? 0 : edge ? 2 : 1;
        LOG("[post] sgsr1 sampler: %s\n",
            mode == 2 ? "hardware + edge-direction" : mode == 1 ? "hardware (isotropic)" : "software (texelFetch)");
    }
    return mode == 2 ? "sgsr1_hw_edge.frag" : mode == 1 ? "sgsr1_hw.frag" : "sgsr1.frag";
}

// The view the present samples: the game image, or its anti-aliased / upscaled version. ow x oh: the whole image's
// size in the window (its crop is drawn into the viewport).
static VkImageView post_process(VkCommandBuffer cb, TexBackend *b, double ow_d, double oh_d) {
    VkImageView v = raw_view(b);
    bool smaa = g_settings.antialias == AA_SMAA, fxaa = g_settings.antialias == AA_FXAA;
    uint32_t ow = (uint32_t)lround(ow_d), oh = (uint32_t)lround(oh_d);
    if (ow > 16384) ow = 16384;
    if (oh > 16384) oh = 16384;
    bool fsr = (g_settings.upscaler == UPSCALE_FSR1 || g_settings.upscaler == UPSCALE_SGSR1) &&
               (ow > b->width + 1 || oh > b->height + 1);  // (an upscale only)
    // The final image (scene already upscaled, and the HUD) below the window - Output resolution 1080p / Auto on a
    // 1440-line screen: the present's own bilinear sampling, whichever upscaler is chosen. FSR 1's two passes ran here
    // again over the whole window (~3 ms of the Adreno 830's frame at 3200x1440), and SGSR 1's one took 1.9 ms against
    // bilinear's 0.14, with no difference to see in the HUD or the scene at a scale of 1.33 (POCO F7 Ultra, 2026-10-26):
    // the scene had its own upscale already. LARECOMP_PRESENT_UPSCALE=sgsr: SGSR 1, =setting: the chosen one (A/B).
    static int pmode = -1;
    if (pmode < 0) {
        const char *e = getenv("LARECOMP_PRESENT_UPSCALE");
        pmode = !e ? UPSCALE_BILINEAR : !strcmp(e, "sgsr") ? UPSCALE_SGSR1 : !strcmp(e, "setting") ? 99 : UPSCALE_BILINEAR;
    }
    int up = pmode == 99 ? g_settings.upscaler : pmode;
    if (pmode == UPSCALE_BILINEAR) fsr = false;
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
        post_pass(cb, sgsr1_shader(), si, 1, o, ps, false);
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
    if (!on || (mode != UPSCALE_FSR1 && mode != UPSCALE_SGSR1)) return;
    NvnTexture *rt = st.rt.ncolor ? st.rt.color[0] : NULL;
    if (!rt || r->x[2] > 6 || !pr->fi->ntex || (st.color_state[0] & 1)) return;
    const float *vp = st.viewport[0];
    if (vp[2] < rt->width * 0.9f || vp[3] < rt->height * 0.9f) return;  // (a composite fills the full output target)
    bool rt_out = (in_pass && !st.rt_dirty) ? pass_is_out : (vk_texture_scale_group(rt) == RS_OUT);
    if (!rt_out) return;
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
        if (ow <= b->width + 1 && oh <= b->height + 1) return;  // (at its size in the final image already)
        VkFormatProperties fp;
        vkGetPhysicalDeviceFormatProperties(g_vk.phys, b->format, &fp);
        if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) continue;
        vk_end_pass();
        VkCommandBuffer cb = vk_cmd();
        float iw = (float)b->width, ih = (float)b->height;
        static const VkComponentMapping id = {0};
        VkImageView in[3] = {vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D, b->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT)};
        TexBackend *o = post_image(6, ow, oh, b->format);
        static int scene_fxaa = -1;
        if (scene_fxaa < 0) scene_fxaa = env_flag("LARECOMP_SCENE_FXAA", false);
        bool do_fxaa = scene_fxaa && mode == UPSCALE_SGSR1 && g_settings.antialias == AA_OFF;
        if (do_fxaa) {
            TexBackend *aa = post_image(5, b->width, b->height, b->format);
            float pf[8] = {1.0f / iw, 1.0f / ih, iw, ih, iw, ih};
            gp_mark(cb, "scene fxaa %ux%u", b->width, b->height);
            post_pass(cb, "fxaa.frag", in, 1, aa, pf, false);
            vk_full_barrier(cb);
            in[0] = post_view(aa);
        }
        gp_mark(cb, "scene upscale %ux%u -> %ux%u: %s", b->width, b->height, ow, oh, mode == UPSCALE_SGSR1 ? "sgsr1" : "easu");
        if (mode == UPSCALE_SGSR1) {
            float ps[8] = {1.0f / iw, 1.0f / ih, iw, ih, (float)ow, (float)oh};
            post_pass(cb, sgsr1_shader(), in, 1, o, ps, false);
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
        scene_up.t = t;
        scene_up.img = o;
        scene_up.view = post_view(o);
        scene_up.sx = (float)ow / (float)t->width;
        scene_up.sy = (float)oh / (float)t->height;
        static uint32_t lw, lh, low, loh;
        static int lmode = -1;
        if (b->width != lw || b->height != lh || ow != low || oh != loh || mode != lmode)
            LOG("[post] scene %ux%u -> %s%s %ux%u (format %d)\n", b->width, b->height, do_fxaa ? "fxaa+" : "",
                mode == UPSCALE_SGSR1 ? "sgsr1" : "fsr1", ow, oh, b->format);
        lw = b->width; lh = b->height; low = ow; loh = oh; lmode = mode;
        return;
    }
}

// Inside the window image's rendering (device.c vk_frame_begin): the game image into (vx, vy, vw, vh).
void vk_present_draw(VkCommandBuffer cb, TexBackend *b, float vx, float vy, float vw, float vh, const float pv[8]) {
    if (!b || !b->image || (b->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT)) return;
    VkImageView src = post_process(cb, b, pv[6] > 0 ? vw / pv[6] : vw, pv[7] > 0 ? vh / pv[7] : vh);
    VkPipeline p = present_pipeline(g_vk.sc_format);
    VkDescriptorSet ds = vk_alloc_set(present_set_layout);
    VkDescriptorImageInfo ii = {vk_default_sampler(true), src, VK_IMAGE_LAYOUT_GENERAL};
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
    VkViewport full = {0, 0, (float)g_vk.sc_extent.width, (float)g_vk.sc_extent.height, 0, 1};
    vkCmdSetViewport(cb, 0, 1, &full);
}

// Screenshot of a game texture (presented crop applied to build/frame_* shots), via the present shader into RGBA8.
// (debug frame, LARECOMP_DEBUG_RAW_PASSES=1) a color target's texels as they are, level 0 / layer 0: <path>.raw, its
// Vulkan format and size in the log - the PNGs clip HDR values at 1
static void save_texture_raw(TexBackend *b, const char *path) {
    uint32_t bpp = 0;
    switch (b->format) {
    case VK_FORMAT_R16G16B16A16_SFLOAT: bpp = 8; break;
    case VK_FORMAT_R32G32B32A32_SFLOAT: bpp = 16; break;
    case VK_FORMAT_B10G11R11_UFLOAT_PACK32: case VK_FORMAT_R32_SFLOAT: case VK_FORMAT_R16G16_SFLOAT:
    case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_A2B10G10R10_UNORM_PACK32: bpp = 4; break;
    case VK_FORMAT_R16_SFLOAT: bpp = 2; break;
    default: return;
    }
    if (!(b->aspect & VK_IMAGE_ASPECT_COLOR_BIT) || b->samples > 1) return;
    vk_end_pass();
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    note_nonraster_write();
    uint64_t size = (uint64_t)b->width * b->height * bpp;
    VkSpan out = vk_readback(size);
    VkBufferImageCopy c = {.bufferOffset = out.off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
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
    note_nonraster_write();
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
    VkPipeline p = present_pipeline_a(VK_FORMAT_R8G8B8A8_UNORM, strstr(path, "pass_") != NULL);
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
// every 0.5 ms of translation instead of LARECOMP_VK_CHUNK_US). -1: not under test.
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
        // (nor on a Mali: a tiler, where a pass split stores every tile and loads it back - a Find X8 ran as fast and
        // ~5 C cooler on the skin, ~10 C on the CPU, without the splits, android/autotest.sh)
        split = e ? atol(e) : vk_driver_is_qualcomm() || g_vk.props.vendorID == 0x13B5 ? 0 : 3000;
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
static bool render_enable_on(void) {
    static int on = -1;
    if (on < 0) on = getenv("LARECOMP_NO_RENDER_ENABLE") == NULL;
    return on;
}

static void exec_list(uint64_t handle, int depth) {
    int prev_depth = g_exec_depth;
    g_exec_depth = depth;
    uint64_t p = handle;
    for (int guard = 0; guard < 10000000; guard++) {
        CmdRec *r = (CmdRec *)(uintptr_t)p;
        void *x = r->extra;
        g_cur_rec = r;
        if (nlclear && r->op != CMD_CLEAR_COLOR && r->op != CMD_CLEAR_DEPTH_STENCIL && r->op != CMD_DISCARD_COLOR) nlclear = 0;  // (begin_pass's, used up)
        if (r->op < CMD_COUNT) op_counts[r->op]++;
        if (render_off && (r->op == CMD_DRAW_ARRAYS || r->op == CMD_DRAW_ELEMENTS || r->op == CMD_DRAW_ARRAYS_INDIRECT ||
                           r->op == CMD_DRAW_ELEMENTS_INDIRECT || r->op == CMD_DRAW_TEXTURE || r->op == CMD_CLEAR_COLOR ||
                           r->op == CMD_DISCARD_COLOR || r->op == CMD_CLEAR_DEPTH_STENCIL || r->op == CMD_CLEAR_TEXTURE)) {
            static int log = -1;  // (LARECOMP_LOG_RENDER_ENABLE: how many draws and clears were left out, every 120 frames)
            static uint64_t ndraw, nclear, at;
            if (log < 0) log = getenv("LARECOMP_LOG_RENDER_ENABLE") != NULL;
            bool clr = r->op == CMD_CLEAR_COLOR || r->op == CMD_DISCARD_COLOR || r->op == CMD_CLEAR_DEPTH_STENCIL || r->op == CMD_CLEAR_TEXTURE;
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
            if (dchain_after) {
                static int dchain_cs_bar = -1;
                if (dchain_cs_bar < 0) {
                    const char *e = getenv("LARECOMP_VK_DCHAIN_COMPUTE_BARRIER");
                    dchain_cs_bar = e ? atoi(e) : (g_vk.props.vendorID == 0x13B5 ? 1 : 0);
                }
                if (dchain_cs_bar) {
                    rpMemBarrier(vk_cmd_rp(), VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                 VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                                 VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT | VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT |
                                 VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT |
                                 VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT | VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT,
                                 VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT);
                } else {
                    rpFullBarrier(vk_cmd_rp());
                }
                note_nonraster_write();
            }
            dchain_after = false;
        }
        switch (r->op) {
        case CMD_SET_RENDER_ENABLE: render_off = render_enable_on() && r->x[0] == 0; break;
        case CMD_SET_RENDER_ENABLE_COND: {  // (mode, counters address)
            const uint64_t *v = (const uint64_t *)(uintptr_t)r->x[1];
            render_off = false;
            if (!render_enable_on() || !rt_in_guest((uint64_t)(uintptr_t)v, 32)) break;
#ifdef __ANDROID__
            if (bcopy_npend && bcopy_pending(r->x[1], r->x[1] + 32)) {
                vk_end_pass();
                wait_why = "bcopy (render cond)";
                bcopy_sync_cpu(r->x[1], r->x[1] + 32);
            }
#endif
            bool eq = v[0] == v[2];
            render_off = r->x[0] == 0 ? !eq : eq;
            static int log = -1, nlog;
            if (log < 0) log = getenv("LARECOMP_LOG_RENDER_ENABLE") != NULL;
            if (log && nlog++ < 60)
                LOG("[vk] frame %llu: render enable if %s: %llx vs %llx -> %s\n", (unsigned long long)renderer_present_count(),
                    r->x[0] == 0 ? "equal" : "not equal", (unsigned long long)v[0], (unsigned long long)v[2], render_off ? "off" : "on");
            break;
        }
        case CMD_END: g_exec_depth = prev_depth; return;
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
            bool chg = n != st.nattrib || memcmp(st.attrib, x, n * 4) != 0;
            if (chg) vi_gen++;
            if (!g_vk.dyn_vtx_input) pipeline_dirty |= chg;
            st.nattrib = n;
            memcpy(st.attrib, x, n * 4);
            break;
        }
        case CMD_BIND_VERTEX_STREAM: {
            int n = (int)r->x[0] > 16 ? 16 : (int)r->x[0];
            bool chg = n != st.nstream || memcmp(st.stream, x, n * 8) != 0;
            if (chg) vi_gen++;
            if (!g_vk.dyn_vtx_input) pipeline_dirty |= chg;
            st.nstream = n;
            memcpy(st.stream, x, n * 8);
            break;
        }
        case CMD_BIND_VERTEX_BUFFERS:
            for (uint64_t i = 0; i < r->x[1] && r->x[0] + i < 16; i++) memcpy(&st.vbuf[r->x[0] + i], (uint8_t *)x + i * 16, 16);
            break;
        case CMD_BIND_UNIFORM_BUFFERS:
            for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 18 && r->x[0] < 6; i++) {
                uint64_t slot = r->x[1] + i;
                const uint8_t *src = (const uint8_t *)x + i * 16;
                if (memcmp(&st.ubuf[r->x[0]][slot], src, 16) != 0) {
                    memcpy(&st.ubuf[r->x[0]][slot], src, 16);
                    mali_ubuf_dirty[r->x[0]] |= (uint32_t)(1u << slot);
                }
            }
            break;
        case CMD_BIND_STORAGE_BUFFERS:
            for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 16 && r->x[0] < 6; i++) {
                uint64_t slot = r->x[1] + i;
                const uint8_t *src = (const uint8_t *)x + i * 16;
                if (memcmp(&st.sbuf[r->x[0]][slot], src, 16) != 0) {
                    memcpy(&st.sbuf[r->x[0]][slot], src, 16);
                    mali_sbuf_dirty[r->x[0]] |= (uint16_t)(1u << slot);
                }
            }
            break;
        case CMD_BIND_TEXTURES:
            for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 32 && r->x[0] < 6; i++)
                memcpy(&st.tex[r->x[0]][r->x[1] + i], (uint8_t *)x + i * 8, 8);
            break;
        case CMD_BIND_TEXTURES_DEFERRED:  // (stage, first, count, handles): the handles as they are now
            if (rt_in_guest(r->x[3], r->x[2] * 8))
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
            rt_mark_bound();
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
        case CMD_SET_COPY_STRIDES: st.copy_row_stride = r->x[0]; st.copy_image_stride = r->x[1]; break;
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
        case CMD_DISCARD_COLOR: {
            if (keep_discard_on()) break;
            int index = (int)r->x[0];
            if (in_pass && !st.rt_dirty && index >= 0 && index < 8 && (pass_c_discarded & (1u << index))) break;
            if (index >= 0 && index < st.rt.ncolor && st.rt.color[index]) {
                snap_reason = "discard-color";
                snapshots_invalidate(NULL);
                alias_before_write(st.rt.color[index], 0, "clear");
                clear(index, 0, x, 0xF, false, 0, false, 0, 0);
            }
            break;
        }
        case CMD_DISCARD_DEPTH_STENCIL:
            break;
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
            rt_mark_bound();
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
#ifdef __ANDROID__
            if (bcopy_npend && sz && bcopy_pending(dst, dst + sz)) {
                vk_end_pass();
                wait_why = "bcopy (ubo update)";
                bcopy_sync_cpu(dst, dst + sz);
            }
#endif
            if (ct_on()) LOG("[ct] ubo-update %llx + %llx size %llx%s\n", (unsigned long long)r->x[0], (unsigned long long)r->x[2],
                             (unsigned long long)sz, sz && memcmp((const void *)(uintptr_t)dst, x, sz) ? "" : " (same)");
            if (sz && memcmp((const void *)(uintptr_t)dst, x, sz)) {
#ifdef __ANDROID__
                vk_ubo_inline_mark(dst, sz);
                vc_flush_if_pend_overlaps(dst, sz);
#endif
                memcpy((void *)(uintptr_t)dst, x, sz);
#ifdef __ANDROID__
                vc_pool_write_bump(dst, sz);
                if (gmem_mali_bda && dst >= HEAP_BASE && dst - HEAP_BASE < gmem_size) {
                    uint64_t uoff = dst - HEAP_BASE, flen = sz;
                    if (flen > gmem_size - uoff) flen = gmem_size - uoff;
                    mali_gpu_read_note(uoff, flen);
                }
                if (sz >= 8 && gmem_mali_bda && mali_heap_noncoherent && mali_bda_bound_flush) {
                    uint64_t start_off = (4u - (dst & 3u)) & 3u;
                    uint64_t scan_lim = sz > 4096 ? 4096 : sz;
                    mali_note_inline_ptrs((const uint8_t *)x, scan_lim, start_off);
                    mali_ubuf_epoch++;
                }
                ga_cpu_write_invalidate(dst, sz);
#endif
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
            static uint32_t seen;
            if (type < 32 && !(seen & (1u << type))) { seen |= 1u << type; LOG("[nvn] ReportCounter type %u\n", type); }
            int mode = vk_counter_mode();
            static uint64_t frame_seen = ~0ull, frame_ts;
            extern uint64_t vk_frame_counter(void);
            if (mode == 1 && vk_frame_counter() != frame_seen) { frame_seen = vk_frame_counter(); frame_ts = ns_to_gpu_ticks(plat_now_ns()); }
            if (!out) break;
            if (!rt_in_guest((uint64_t)(uintptr_t)out, 16)) {  // (not guest memory)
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
        case CMD_COPY_BUFFER_TO_TEXTURE: copy_buffer_to_texture(r->x[0], x); break;
        case CMD_COPY_TEXTURE_TO_BUFFER: copy_texture_to_buffer(x, r->x[3]); break;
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
#ifdef __ANDROID__
            if (gcopy_mode) bufcopy_wait(r->x[0], r->x[1], r->x[2]);
            else
#endif
                renderer_flush();
#ifdef __ANDROID__
            vc_flush_if_pend_overlaps(r->x[1], r->x[2]);
#endif
            memmove((void *)(uintptr_t)r->x[1], (void *)(uintptr_t)r->x[0], r->x[2]);
#ifdef __ANDROID__
            vc_pool_write_bump(r->x[1], r->x[2]);
            if (gmem_mali_bda && r->x[2] && r->x[1] >= HEAP_BASE && r->x[1] - HEAP_BASE < gmem_size) {
                uint64_t uoff = r->x[1] - HEAP_BASE, flen = r->x[2];
                if (flen > gmem_size - uoff) flen = gmem_size - uoff;
                mali_gpu_read_note(uoff, flen);
            }
            ga_cpu_write_invalidate(r->x[1], r->x[2]);
#endif
            guest_copy_invalidate(r->x[1], r->x[1] + r->x[2]);
            break;
        default: break;
        }
        p += r->size;
    }
    g_exec_depth = prev_depth;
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
    gcopy_list_seq++;  // new nvnQueueSubmitCommands: start fresh intra-list guest_copy epoch (safe across mid-list chunks)
    static int log_lists = -1;  // LARECOMP_LOG_LISTS=1: the command lists of one frame in 120 (draws, passes, time)
    if (log_lists < 0) log_lists = getenv("LARECOMP_LOG_LISTS") != NULL;
    uint64_t ll_d = stat_draws, ll_p = stat_passes, ll_t = log_lists ? plat_now_ns() : 0;
    exec_list(handle, 0);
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
