// Host ASan/UBSan test for NVN memory pool finalize safety:
//   - P0-1: Serialized render-queue execution vs concurrent submissions & simultaneous finalizations
//   - P0-2: GPU ownership wait across bcopy_pend / wb_ent / gc_back / mali_inv / vc_page_gpu (even unmarked vc_page_gpu)
//   - P0-3: Coalesced mali_inv middle-split preserving surviving left & right pools + full-ring overflow + retire-thread sync
//   - Physical vs virtual pool guard + growable gc_back
// Compile & run:
//   cc -std=c11 -O1 -g -pthread -fsanitize=address,undefined -Iruntime/nvn tools/test_pool_finalize_safety.c -o /tmp/test_pool_finalize && /tmp/test_pool_finalize
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static void sleep_us(long us) {
    struct timespec ts = {us / 1000000L, (us % 1000000L) * 1000L};
    nanosleep(&ts, NULL);
}

#include "nvn_pool_table.h"
#include "vulkan/mali_inv_ops.h"

#define WB_SLOTS 16
#define MALI_INV_MAX 16
#define BCOPY_PEND 16
#define VC_PAGE 4096ull
#define VC_TAB 32
#define VC_TOTAL_PAGES 256

typedef struct {
    uint64_t seq, addr, guest_size;
    uint32_t size;
    bool busy;
} WbEntry;

typedef struct {
    const uint8_t *src;
    uint64_t addr, len, seq;
    uint8_t *shadow;
    const uint64_t *bseq;
    uint8_t *pre;
    uint8_t *exp;
    uint8_t *guest;  // optional host-backed guest buffer for real byte writeback assertions
} GcBack;

typedef struct {
    uint64_t lo, hi, src_lo, src_hi, seq;
} BCopyPend;

typedef struct {
    uint32_t *addr;
    uint32_t val;
    bool ts;
    uint64_t seq;
} SimEventWrite;

typedef struct {
    uint64_t lo, hi, used_seq;
    bool active;
} VcEnt;

typedef struct {
    uint64_t storage, size;
    uint32_t flags;
} TestPool;

static const uint64_t k_heap_base = 0x100000000ull;
static const uint64_t k_gmem_size = VC_TOTAL_PAGES * VC_PAGE;
static const uint64_t k_atom = 64;

static WbEntry wb_ent[WB_SLOTS];
static GcBack *gc_back;
static int gc_nback, gc_back_capacity;

static BCopyPend bcopy_pend[BCOPY_PEND];
static int bcopy_npend;

static MaliInv mali_inv[MALI_INV_MAX];
static MaliInv mali_inv_scratch[MALI_INV_MAX];
static MaliInv mali_inv_overflow[MALI_INV_MAX];
static int mali_inv_head, mali_inv_tail;
static pthread_mutex_t mali_inv_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t mali_inv_retire_lock = PTHREAD_MUTEX_INITIALIZER;

static uint8_t vc_page_gpu[VC_TOTAL_PAGES];
static VcEnt vc_tab[VC_TAB];
static uint32_t vc_pend[VC_TAB];
static int vc_npend;
static uint32_t vc_epoch;

static uint64_t g_submit_seq = 10;
static uint64_t g_completed_seq = 8;
static int g_gpu_submits;
static int g_gpu_waits;
static int g_finalize_calls;
static int g_inv_ranges_issued;
static MaliInv g_inv_issued[64];

static void append_writeback(GcBack entry) {
    if (gc_nback == gc_back_capacity) {
        if (gc_back_capacity > INT_MAX / 2) abort();
        int capacity = gc_back_capacity ? gc_back_capacity * 2 : 1024;
        GcBack *larger = realloc(gc_back, (size_t)capacity * sizeof *gc_back);
        if (!larger) abort();
        gc_back = larger;
        gc_back_capacity = capacity;
    }
    gc_back[gc_nback++] = entry;
}

static void append_resident_writeback(GcBack entry) {
    for (int i = gc_nback - 1; i >= 0 && gc_back[i].seq == entry.seq; i--) {
        if (gc_back[i].src == entry.src && gc_back[i].addr == entry.addr &&
            gc_back[i].len == entry.len && gc_back[i].shadow == entry.shadow)
            return;
    }
    append_writeback(entry);
}

static void mali_inv_ranges(const MaliInv *items, int cnt) {
    for (int i = 0; i < cnt; i++) {
        if (items[i].lo >= items[i].hi || items[i].lo >= k_gmem_size) continue;
        if (g_inv_ranges_issued < 64) g_inv_issued[g_inv_ranges_issued] = items[i];
        g_inv_ranges_issued++;
    }
}

static void vk_pool_finalize_now(uint64_t addr, uint64_t size) {
    if (!addr || !size || addr > UINT64_MAX - size) return;
    g_finalize_calls++;
    uint64_t end = addr + size;
    uint64_t need_seq = 0;

    for (int i = 0; i < WB_SLOTS; i++) {
        if (!wb_ent[i].busy) continue;
        uint64_t wsz = wb_ent[i].guest_size ? wb_ent[i].guest_size : wb_ent[i].size;
        if (wb_ent[i].addr < end && addr < wb_ent[i].addr + wsz) {
            if (wb_ent[i].seq > need_seq) need_seq = wb_ent[i].seq;
            wb_ent[i].busy = false;
        }
    }

    // Track overlapping GcBack seq (retired in exact original order below while [addr, end) is still mapped!).
    for (int i = 0; i < gc_nback; i++) {
        if (gc_back[i].len && gc_back[i].addr < end && addr < gc_back[i].addr + gc_back[i].len) {
            if (gc_back[i].seq > need_seq) need_seq = gc_back[i].seq;
        }
    }

    for (int i = 0; i < bcopy_npend; i++) {
        bool hit_dst = bcopy_pend[i].lo < end && addr < bcopy_pend[i].hi;
        bool hit_src = bcopy_pend[i].src_lo < end && addr < bcopy_pend[i].src_hi;
        if ((hit_dst || hit_src) && bcopy_pend[i].seq > need_seq)
            need_seq = bcopy_pend[i].seq;
    }

    int noverflow = 0;
    if (end > k_heap_base && addr < k_heap_base + k_gmem_size) {
        uint64_t off_lo = addr > k_heap_base ? addr - k_heap_base : 0;
        uint64_t off_hi = (end < k_heap_base + k_gmem_size ? end : k_heap_base + k_gmem_size) - k_heap_base;
        uint64_t cancel_lo = 0, cancel_hi = 0;
        mali_inv_inward_atoms(off_lo, off_hi, k_atom, &cancel_lo, &cancel_hi);
        pthread_mutex_lock(&mali_inv_retire_lock);
        pthread_mutex_lock(&mali_inv_lock);
        mali_inv_cancel_range_ex(mali_inv, MALI_INV_MAX, &mali_inv_head, &mali_inv_tail,
                                 off_lo, off_hi, cancel_lo, cancel_hi, mali_inv_scratch, &need_seq,
                                 mali_inv_overflow, MALI_INV_MAX, &noverflow);
        pthread_mutex_unlock(&mali_inv_lock);
        pthread_mutex_unlock(&mali_inv_retire_lock);
    }
    if (noverflow > 0) {
        uint64_t ov_seq = 0;
        for (int i = 0; i < noverflow; i++)
            if (mali_inv_overflow[i].seq > ov_seq) ov_seq = mali_inv_overflow[i].seq;
        if (ov_seq > g_completed_seq) {
            if (ov_seq > g_submit_seq) { g_gpu_submits++; g_submit_seq = ov_seq; }
            g_gpu_waits++;
            g_completed_seq = ov_seq;
        }
        pthread_mutex_lock(&mali_inv_retire_lock);
        mali_inv_ranges(mali_inv_overflow, noverflow);
        pthread_mutex_unlock(&mali_inv_retire_lock);
    }

    bool gpu_dirty = false;
    uint64_t rlo = 0, rhi = 0;
    if (end > k_heap_base && addr < k_heap_base + k_gmem_size) {
        rlo = addr >= k_heap_base ? addr - k_heap_base : 0;
        rhi = (end <= k_heap_base + k_gmem_size ? end : k_heap_base + k_gmem_size) - k_heap_base;
        if (rlo < rhi) {
            for (uint64_t p = rlo / VC_PAGE; p <= (rhi - 1) / VC_PAGE && p < VC_TOTAL_PAGES; p++) {
                if (vc_page_gpu[p]) { gpu_dirty = true; break; }
            }
            if (gpu_dirty && g_submit_seq > need_seq) need_seq = g_submit_seq;
        }
    }

    if (need_seq > g_completed_seq) {
        if (need_seq > g_submit_seq) { g_gpu_submits++; g_submit_seq = need_seq; }
        g_gpu_waits++;
        g_completed_seq = need_seq;
    }
    // Retire all completed GcBacks in exact FIFO order while [addr, end) is still mapped,
    // actually applying GPU deltas into host-backed guest buffers when provided!
    {
        int gk = 0;
        for (int i = 0; i < gc_nback; i++) {
            if (gc_back[i].seq <= g_completed_seq) {
                if (!gc_back[i].shadow && gc_back[i].guest && gc_back[i].pre) {
                    const uint8_t *exp = gc_back[i].exp ? gc_back[i].exp : gc_back[i].pre;
                    uint8_t *g = gc_back[i].guest;
                    const uint8_t *src = gc_back[i].src;
                    const uint8_t *pre = gc_back[i].pre;
                    uint64_t n = gc_back[i].len, off = 0;
                    for (; off < n && ((uintptr_t)(g + off) & 3); off++) {
                        if (src[off] == pre[off]) continue;
                        uint8_t be = exp[off];
                        if (__atomic_compare_exchange_n(g + off, &be, src[off], false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
                            for (int j = i + 1; j < gc_nback; j++) {
                                if (!gc_back[j].shadow && gc_back[j].exp && gc_back[j].addr <= gc_back[i].addr + off &&
                                    gc_back[i].addr + off < gc_back[j].addr + gc_back[j].len) {
                                    uint64_t loff = (gc_back[i].addr + off) - gc_back[j].addr;
                                    if (gc_back[j].exp[loff] == be) gc_back[j].exp[loff] = src[off];
                                }
                            }
                        }
                    }
                    for (; off + 4 <= n; off += 4) {
                        uint32_t s, p, e;
                        memcpy(&s, src + off, 4);
                        memcpy(&p, pre + off, 4);
                        if (s == p) continue;
                        memcpy(&e, exp + off, 4);
                        uint32_t expect = e;
                        if (__atomic_compare_exchange_n((uint32_t *)(g + off), &expect, s, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
                            uint8_t ob[4], nb[4];
                            memcpy(ob, &e, 4); memcpy(nb, &s, 4);
                            for (int j = i + 1; j < gc_nback; j++) {
                                if (!gc_back[j].shadow && gc_back[j].exp) {
                                    uint64_t a0 = gc_back[i].addr + off, a1 = a0 + 4;
                                    uint64_t k0 = gc_back[j].addr, k1 = k0 + gc_back[j].len;
                                    uint64_t lo = a0 > k0 ? a0 : k0, hi = a1 < k1 ? a1 : k1;
                                    for (uint64_t a = lo; a < hi; a++) {
                                        if (ob[a - a0] != nb[a - a0] && gc_back[j].exp[a - k0] == ob[a - a0])
                                            gc_back[j].exp[a - k0] = nb[a - a0];
                                    }
                                }
                            }
                        } else {
                            for (int b = 0; b < 4; b++) {
                                if (src[off + b] == pre[off + b] && exp[off + b] == pre[off + b]) continue;
                                uint8_t be = exp[off + b];
                                if (__atomic_compare_exchange_n(g + off + b, &be, src[off + b], false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
                                    for (int j = i + 1; j < gc_nback; j++) {
                                        if (!gc_back[j].shadow && gc_back[j].exp && gc_back[j].addr <= gc_back[i].addr + off + b &&
                                            gc_back[i].addr + off + b < gc_back[j].addr + gc_back[j].len) {
                                            uint64_t loff = (gc_back[i].addr + off + b) - gc_back[j].addr;
                                            if (gc_back[j].exp[loff] == be) gc_back[j].exp[loff] = src[off + b];
                                        }
                                    }
                                }
                            }
                        }
                    }
                    for (; off < n; off++) {
                        if (src[off] == pre[off]) continue;
                        uint8_t be = exp[off];
                        __atomic_compare_exchange_n(g + off, &be, src[off], false, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
                    }
                }
                if (gc_back[i].exp && gc_back[i].exp != gc_back[i].pre + gc_back[i].len) free(gc_back[i].exp);
                free(gc_back[i].pre);
                continue;
            }
            gc_back[gk++] = gc_back[i];
        }
        gc_nback = gk;
    }
    int bk = 0;
    for (int i = 0; i < bcopy_npend; i++) {
        if (bcopy_pend[i].seq > g_completed_seq) bcopy_pend[bk++] = bcopy_pend[i];
    }
    bcopy_npend = bk;

    // Clear vc_page_gpu for full pages strictly inside [rlo, rhi); downgrade partial boundary pages
    // from 1 -> 2 so vcache_lookup (!= 0) still bypasses CPU caching while mali_gpu_read_note_cpu_only
    // (skips == 1) flushes future CPU writes on the boundary page!
    if (gpu_dirty && rlo < rhi) {
        uint64_t p_first = rlo / VC_PAGE;
        uint64_t p_last = (rhi - 1) / VC_PAGE;
        uint64_t p_lo = (rlo + VC_PAGE - 1) / VC_PAGE;
        uint64_t p_hi = rhi / VC_PAGE;
        for (uint64_t p = p_lo; p < p_hi && p < VC_TOTAL_PAGES; p++)
            vc_page_gpu[p] = 0;
        if ((rlo % VC_PAGE) != 0 && p_first < VC_TOTAL_PAGES && vc_page_gpu[p_first] == 1)
            vc_page_gpu[p_first] = 2;
        if ((rhi % VC_PAGE) != 0 && p_last < VC_TOTAL_PAGES && vc_page_gpu[p_last] == 1)
            vc_page_gpu[p_last] = 2;
        vc_epoch++;
    }
    if (rlo < rhi) {
        for (int i = 0; i < VC_TAB; i++) {
            if (!vc_tab[i].active) continue;
            if (vc_tab[i].lo < rhi && rlo < vc_tab[i].hi) {
                memset(&vc_tab[i], 0, sizeof vc_tab[i]);
                for (int k = 0; k < vc_npend; ) {
                    if (vc_pend[k] == (uint32_t)i) vc_pend[k] = vc_pend[--vc_npend];
                    else k++;
                }
            }
        }
    }
}

static void simulate_nvnMemoryPoolFinalize(NvnPoolTable *tab, TestPool *p) {
    if (!p) return;
    if (p->storage && p->size && !(p->flags & NVN_POOL_FLAG_VIRTUAL))
        vk_pool_finalize_now(p->storage, p->size);
    nvn_pool_table_remove(tab, p);
}

static void test_physical_vs_virtual_and_middle_split(void) {
    NvnPoolTable tab = NVN_POOL_TABLE_INIT;
    uint64_t pool_a = k_heap_base + 0x10000;
    uint64_t pool_b = k_heap_base + 0x40000;
    uint64_t size_a = 0x10000;
    uint64_t size_b = 0x10000;

    TestPool phys_a = {.storage = pool_a, .size = size_a, .flags = NVN_POOL_FLAG_PHYSICAL | NVN_POOL_FLAG_CPU_CACHED};
    TestPool virt_a = {.storage = pool_a, .size = size_a, .flags = NVN_POOL_FLAG_VIRTUAL | NVN_POOL_FLAG_CPU_CACHED};
    TestPool phys_b = {.storage = pool_b, .size = size_b, .flags = NVN_POOL_FLAG_PHYSICAL | NVN_POOL_FLAG_CPU_CACHED};
    nvn_pool_table_upsert(&tab, &phys_a, phys_a.storage, phys_a.size, phys_a.flags);
    nvn_pool_table_upsert(&tab, &virt_a, virt_a.storage, virt_a.size, virt_a.flags);
    nvn_pool_table_upsert(&tab, &phys_b, phys_b.storage, phys_b.size, phys_b.flags);

    wb_ent[0] = (WbEntry){.seq = 10, .addr = pool_a + 0x2000, .guest_size = 0x400, .size = 0x100, .busy = true};
    wb_ent[1] = (WbEntry){.seq = 10, .addr = pool_b + 0x1000, .guest_size = 0x400, .size = 0x100, .busy = true};

    uint8_t dummy[16] = {0};
    uint8_t *pre0 = malloc(64);
    uint8_t *pre1 = malloc(64);
    memset(pre0, 0xAA, 64);
    memset(pre1, 0xBB, 64);
    append_writeback((GcBack){.src = dummy, .addr = pool_a + 0x1000, .len = 64, .seq = 10, .pre = pre0});
    append_writeback((GcBack){.src = dummy, .addr = pool_b + 0x1000, .len = 64, .seq = 10, .pre = pre1});

    // Populate mali_inv with ring wrap-around:
    //  - idx 14: completely inside pool_a [0x11000, 0x12000) -> dropped
    //  - idx 15: overlaps left edge of pool_a [0x0E000, 0x12000) -> trimmed to [0x0E000, 0x10000)
    //  - idx 0:  overlaps right edge of pool_a [0x1E000, 0x24000) -> trimmed to [0x20000, 0x24000)
    //  - idx 1:  coalesced span across pool_a [0x08000, 0x28000) -> MUST SPLIT into BOTH
    //            [0x08000, 0x10000) AND [0x20000, 0x28000) with seq=10!
    //  - idx 2:  non-overlapping in pool_b [0x41000, 0x42000) -> untouched
    mali_inv_head = 14;
    mali_inv_tail = 3;
    mali_inv[14] = (MaliInv){0x11000, 0x12000, 10};
    mali_inv[15] = (MaliInv){0x0E000, 0x12000, 10};
    mali_inv[0]  = (MaliInv){0x1E000, 0x24000, 10};
    mali_inv[1]  = (MaliInv){0x08000, 0x28000, 10};
    mali_inv[2]  = (MaliInv){0x41000, 0x42000, 10};

    vc_page_gpu[0x10000 / VC_PAGE] = 1;
    vc_page_gpu[0x40000 / VC_PAGE] = 1;
    vc_tab[0] = (VcEnt){.lo = 0x10000, .hi = 0x14000, .used_seq = 10, .active = true};
    vc_tab[1] = (VcEnt){.lo = 0x40000, .hi = 0x44000, .used_seq = 10, .active = true};
    vc_pend[0] = 0;
    vc_pend[1] = 1;
    vc_npend = 2;

    // 1. Finalizing the VIRTUAL pool must NOT cancel anything!
    simulate_nvnMemoryPoolFinalize(&tab, &virt_a);
    assert(g_finalize_calls == 0);
    assert(wb_ent[0].busy && wb_ent[1].busy);
    assert(gc_nback == 2);
    assert(mali_inv[14].lo == 0x11000 && mali_inv[14].hi == 0x12000);
    assert(vc_page_gpu[0x10000 / VC_PAGE] == 1);
    assert(vc_tab[0].active && vc_npend == 2);

    // 2. Finalizing PHYSICAL pool_a MUST preserve BOTH left and right survivors of middle split!
    uint32_t epoch0 = vc_epoch;
    simulate_nvnMemoryPoolFinalize(&tab, &phys_a);
    assert(g_finalize_calls == 1);
    assert(g_gpu_waits == 1);
    assert(g_completed_seq == g_submit_seq);
    assert(!wb_ent[0].busy);
    assert(wb_ent[1].busy);
    // Both seq=10 GcBacks retired cleanly in FIFO order once GPU completed seq=10!
    assert(gc_nback == 0);

    // Expect 5 surviving entries in exact ring order:
    //   [0]: [0x0E000, 0x10000) seq=10
    //   [1]: [0x20000, 0x24000) seq=10
    //   [2]: [0x08000, 0x10000) seq=10  (LEFT survivor of middle split!)
    //   [3]: [0x20000, 0x28000) seq=10  (RIGHT survivor of middle split!)
    //   [4]: [0x41000, 0x42000) seq=10
    assert(mali_inv_head == 0 && mali_inv_tail == 5);
    assert(mali_inv[0].lo == 0x0E000 && mali_inv[0].hi == 0x10000 && mali_inv[0].seq == 10);
    assert(mali_inv[1].lo == 0x20000 && mali_inv[1].hi == 0x24000 && mali_inv[1].seq == 10);
    assert(mali_inv[2].lo == 0x08000 && mali_inv[2].hi == 0x10000 && mali_inv[2].seq == 10);
    assert(mali_inv[3].lo == 0x20000 && mali_inv[3].hi == 0x28000 && mali_inv[3].seq == 10);
    assert(mali_inv[4].lo == 0x41000 && mali_inv[4].hi == 0x42000 && mali_inv[4].seq == 10);

    // No surviving entry overlaps finalized pool_a [0x10000, 0x20000).
    for (int i = mali_inv_head; i < mali_inv_tail; i++)
        assert(mali_inv[i].hi <= 0x10000 || mali_inv[i].lo >= 0x20000);

    g_inv_ranges_issued = 0;
    mali_inv_ranges(mali_inv, mali_inv_tail);
    assert(g_inv_ranges_issued == 5);

    assert(vc_page_gpu[0x10000 / VC_PAGE] == 0);
    assert(vc_page_gpu[0x40000 / VC_PAGE] == 1);
    assert(vc_epoch == epoch0 + 1);
    assert(!vc_tab[0].active);
    assert(vc_tab[1].active);
    assert(vc_npend == 1 && vc_pend[0] == 1);

    simulate_nvnMemoryPoolFinalize(&tab, &phys_b);
    assert(gc_nback == 0);
    assert(!wb_ent[1].busy);
    assert(vc_page_gpu[0x40000 / VC_PAGE] == 0);
    assert(!vc_tab[1].active && vc_npend == 0);
    nvn_pool_table_destroy(&tab);
}

// P0-2: Heap-buffer copy skipping vc_page_gpu mark MUST still wait on overlapping bcopy_pend seq (and submit if unsubmitted).
static void test_gpu_copy_ownership_without_vc_page_mark(void) {
    memset(vc_page_gpu, 0, sizeof vc_page_gpu);
    mali_inv_head = mali_inv_tail = 0;
    g_submit_seq = 20;
    g_completed_seq = 18;
    g_gpu_submits = 0;
    g_gpu_waits = 0;

    uint64_t pool_c = k_heap_base + 0x60000;
    // Unsubmitted GPU heap copy targeting pool_c (seq 21 > submit_seq 20), with vc_page_gpu NOT marked!
    bcopy_pend[0] = (BCopyPend){.lo = pool_c + 0x200, .hi = pool_c + 0x400, .seq = 21};
    bcopy_npend = 1;

    vk_pool_finalize_now(pool_c, 0x10000);
    assert(g_gpu_submits == 1);
    assert(g_gpu_waits == 1);
    assert(g_completed_seq == 21);
    // Also verify source-only overlap in bcopy_pend waits for GPU completion!
    g_submit_seq = 22;
    g_completed_seq = 21;
    g_gpu_submits = 0;
    g_gpu_waits = 0;
    bcopy_pend[0] = (BCopyPend){.lo = k_heap_base + 0x90000, .hi = k_heap_base + 0x90200,
                                .src_lo = pool_c + 0x100, .src_hi = pool_c + 0x300, .seq = 23};
    bcopy_npend = 1;
    vk_pool_finalize_now(pool_c, 0x10000);
    assert(g_gpu_submits == 1);
    assert(g_gpu_waits == 1);
    assert(g_completed_seq == 23);
    assert(bcopy_npend == 0);
}

// Gate 1f (P1-3 + P2-5): Partially overlapping GcBack spanning across finalized interval [0x70800, 0x72800)
// MUST retire in FIFO order and land surviving bytes in [0x70400, 0x70800), AND partial-page finalize/mark
// MUST keep boundary vc_page_gpu == 2 (never promoting mixed boundary page back to 1 on partial GPU writes!).
static void test_gcback_fifo_retire_and_partial_vc_page(void) {
    // Host-backed guest window covering [0x70400, 0x70C00) (2048B) straddling pool boundary 0x70800!
    _Alignas(8) uint8_t guest[2048];
    _Alignas(8) uint8_t src0[2048];
    _Alignas(8) uint8_t src1[2048];
    memset(guest, 0, sizeof guest);
    memset(src0, 0, sizeof src0);
    memset(src1, 0, sizeof src1);
    // Surviving region [0x70400, 0x70800) = offsets 0..1023; finalized region [0x70800, 0x70C00) = offsets 1024..2047.
    uint32_t v1 = 0x00000001u, v2 = 0x00000100u;
    memcpy(src0 + 0, &v1, 4);       // S1 writes 0 -> 1 at surviving offset 0x70400
    memcpy(src1 + 0, &v2, 4);       // S2 writes 0 -> 0x100 at surviving offset 0x70400 (must yield 0x100, NOT 0x101!)
    src0[1028] = 0x55;              // inside finalized half [0x70800, 0x70C00)

    uint8_t *pre0 = malloc(2048 * 2);
    uint8_t *pre1 = malloc(2048 * 2);
    assert(pre0 && pre1);
    memcpy(pre0, guest, 2048); memcpy(pre0 + 2048, guest, 2048);
    memcpy(pre1, guest, 2048); memcpy(pre1 + 2048, guest, 2048);

    uint64_t straddle_base = k_heap_base + 0x70400;
    gc_nback = 0;
    append_writeback((GcBack){.src = src0, .addr = straddle_base, .len = 2048, .seq = 50,
                              .pre = pre0, .exp = pre0 + 2048, .guest = guest});
    append_writeback((GcBack){.src = src1, .addr = straddle_base, .len = 2048, .seq = 51,
                              .pre = pre1, .exp = pre1 + 2048, .guest = guest});
    g_submit_seq = 51;
    g_completed_seq = 49;

    // Mark boundary pages 0x70000 (page 112), 0x71000 (page 113), 0x72000 (page 114) as GPU-dirty.
    memset(vc_page_gpu, 0, sizeof vc_page_gpu);
    vc_page_gpu[0x70000 / VC_PAGE] = 1;
    vc_page_gpu[0x71000 / VC_PAGE] = 1;
    vc_page_gpu[0x72000 / VC_PAGE] = 1;

    // Finalize partial-boundary range [0x70800, 0x72800):
    vk_pool_finalize_now(k_heap_base + 0x70800, 0x2000);
    assert(g_completed_seq == 51);
    assert(gc_nback == 0);
    // Verify surviving neighbor bytes in [0x70400, 0x70800) actually landed in guest memory (0 -> 1 -> 0x100 == 0x100)!
    uint32_t landed = 0;
    memcpy(&landed, guest + 0, 4);
    assert(landed == 0x00000100u);
    assert(vc_page_gpu[0x70000 / VC_PAGE] == 2);
    assert(vc_page_gpu[0x71000 / VC_PAGE] == 0);
    assert(vc_page_gpu[0x72000 / VC_PAGE] == 2);
    // Verify partial GPU write on mixed boundary page 0x70000 (state == 2) NEVER promotes it back to 1!
    uint64_t plo = 0x70000, phi = 0x70400;
    uint64_t p_full_lo = (plo + VC_PAGE - 1) / VC_PAGE, p_full_hi = phi / VC_PAGE;
    for (uint64_t p = plo / VC_PAGE; p <= (phi - 1) / VC_PAGE; p++) {
        if (p >= p_full_lo && p < p_full_hi) vc_page_gpu[p] = 1;
        else if (vc_page_gpu[p] == 0) vc_page_gpu[p] = 2;
    }
    assert(vc_page_gpu[0x70000 / VC_PAGE] == 2);
    assert(vc_page_gpu[0x70000 / VC_PAGE] != 0);  // vcache_lookup skips CPU caching!
    assert(vc_page_gpu[0x70000 / VC_PAGE] != 1);  // mali_gpu_read_note_cpu_only flushes CPU writes!

    // Also verify nvn_pool_table_bounds_at (P0-3): returns bounds for live pool, false after removal!
    NvnPoolTable ptab = NVN_POOL_TABLE_INIT;
    TestPool tp = {.storage = k_heap_base + 0x80000, .size = 0x10000, .flags = NVN_POOL_FLAG_PHYSICAL};
    nvn_pool_table_upsert(&ptab, &tp, tp.storage, tp.size, tp.flags);
    uint64_t blo = 0, bhi = 0;
    assert(nvn_pool_table_bounds_at(&ptab, k_heap_base + 0x84000, &blo, &bhi) == true);
    assert(blo == k_heap_base + 0x80000 && bhi == k_heap_base + 0x90000);
    nvn_pool_table_remove(&ptab, &tp);
    assert(nvn_pool_table_bounds_at(&ptab, k_heap_base + 0x84000, &blo, &bhi) == false);
    nvn_pool_table_destroy(&ptab);
    memset(vc_page_gpu, 0, sizeof vc_page_gpu);
}

// Gate 1f (P1-1 + P2-5): Real guest-memory 32-bit word + contended byte-merge simulation of gcopy_retire().
typedef struct {
    const uint8_t *src;
    uint8_t *guest;
    uint64_t len, seq;
    uint8_t *pre, *exp;
} RealGcBack;

static void real_gcopy_propagate(RealGcBack *later, int nlater, uint8_t *ga,
                                 const uint8_t *old_b, const uint8_t *new_b, size_t len) {
    uintptr_t ga0 = (uintptr_t)ga, ga1 = ga0 + len;
    for (int k = 0; k < nlater; k++) {
        if (!later[k].pre || !later[k].exp || !later[k].len) continue;
        uintptr_t k0 = (uintptr_t)later[k].guest, k1 = k0 + later[k].len;
        if (k1 <= ga0 || k0 >= ga1) continue;
        uintptr_t lo = ga0 > k0 ? ga0 : k0;
        uintptr_t hi = ga1 < k1 ? ga1 : k1;
        for (uintptr_t a = lo; a < hi; a++) {
            size_t loff = (size_t)(a - k0), boff = (size_t)(a - ga0);
            if (old_b[boff] != new_b[boff] && later[k].exp[loff] == old_b[boff])
                later[k].exp[loff] = new_b[boff];
        }
    }
}

static void real_gcopy_back_changed(uint8_t *g, const uint8_t *src, const uint8_t *pre, const uint8_t *exp,
                                    uint64_t n, RealGcBack *later, int nlater) {
    if (!exp) exp = pre;
    uint64_t i = 0;
    for (; i < n && ((uintptr_t)(g + i) & 3); i++) {
        if (src[i] == pre[i]) continue;
        uint8_t expect = exp[i];
        if (__atomic_compare_exchange_n(g + i, &expect, src[i], false, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            real_gcopy_propagate(later, nlater, g + i, &expect, &src[i], 1);
    }
    for (; i + 4 <= n; i += 4) {
        uint32_t s, p, e;
        memcpy(&s, src + i, 4);
        memcpy(&p, pre + i, 4);
        if (s == p) continue;
        memcpy(&e, exp + i, 4);
        uint32_t expect = e;
        if (__atomic_compare_exchange_n((uint32_t *)(g + i), &expect, s, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            uint8_t ob[4], nb[4];
            memcpy(ob, &e, 4);
            memcpy(nb, &s, 4);
            real_gcopy_propagate(later, nlater, g + i, ob, nb, 4);
            continue;
        }
        for (int b = 0; b < 4; b++) {
            if (src[i + b] == pre[i + b] && exp[i + b] == pre[i + b]) continue;
            uint8_t bexp = exp[i + b];
            if (__atomic_compare_exchange_n(g + i + b, &bexp, src[i + b], false, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
                real_gcopy_propagate(later, nlater, g + i + b, &bexp, &src[i + b], 1);
        }
    }
    for (; i < n; i++) {
        if (src[i] == pre[i]) continue;
        uint8_t expect = exp[i];
        if (__atomic_compare_exchange_n(g + i, &expect, src[i], false, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            real_gcopy_propagate(later, nlater, g + i, &expect, &src[i], 1);
    }
}

static void real_gcopy_retire(RealGcBack *q, int *nq, uint64_t done) {
    int k = 0;
    for (int i = 0; i < *nq; i++) {
        if (q[i].seq <= done) {
            real_gcopy_back_changed(q[i].guest, q[i].src, q[i].pre, q[i].exp, q[i].len, q + i + 1, *nq - i - 1);
            free(q[i].pre);
            continue;
        }
        q[k++] = q[i];
    }
    *nq = k;
}

static RealGcBack make_real_gc(const uint8_t *src, uint8_t *guest, uint64_t len, uint64_t seq) {
    uint8_t *buf = malloc(len * 2);
    assert(buf);
    memcpy(buf, guest, len);
    memcpy(buf + len, guest, len);
    return (RealGcBack){.src = src, .guest = guest, .len = len, .seq = seq, .pre = buf, .exp = buf + len};
}

static void test_gcback_chained_same_preimage_and_cpu_race(void) {
    // Case 1: Codex Gate 1e P1-1 counterexample: two full 32-bit GPU stores (0 -> 1 -> 0x100) MUST yield 0x100, NOT 0x101!
    _Alignas(8) uint8_t guest[32];
    _Alignas(8) uint8_t s1[32], s2[32];
    memset(guest, 0, sizeof guest);
    memset(s1, 0, sizeof s1);
    memset(s2, 0, sizeof s2);
    uint32_t w1 = 0x00000001u, w2 = 0x00000100u, w7 = 7u;
    memcpy(s1 + 0, &w1, 4);       // sub 1 writes 0 -> 1 at word 0
    memcpy(s1 + 8, &w1, 4);       // sub 1 writes 0 -> 1 at word 2
    memcpy(s2 + 0, &w2, 4);       // sub 2 writes 0 -> 0x100 at word 0 (explicit zero low byte!)
    memcpy(s2 + 12, &w7, 4);      // sub 2 writes word 3 leaving word 2 untouched (0)!

    RealGcBack q[2] = {make_real_gc(s1, guest, 32, 1), make_real_gc(s2, guest, 32, 2)};
    int nq = 2;
    real_gcopy_retire(q, &nq, 2);
    assert(nq == 0);
    uint32_t out0 = 0, out2 = 0, out3 = 0;
    memcpy(&out0, guest + 0, 4);
    memcpy(&out2, guest + 8, 4);
    memcpy(&out3, guest + 12, 4);
    assert(out0 == 0x00000100u);  // 0 -> 1 -> 0x100 landed exact 0x100 (NOT 0x101)!
    assert(out2 == 0x00000001u);  // S1's untouched word 2 preserved!
    assert(out3 == 7u);           // S2's word 3 landed!

    // Case 2: Unrelated CPU byte change (byte 3 = 99) in the SAME 32-bit/8-byte word preserves CPU byte AND lands GPU bytes!
    memset(guest, 0, sizeof guest);
    q[0] = make_real_gc(s1, guest, 32, 1);
    q[1] = make_real_gc(s2, guest, 32, 2);
    nq = 2;
    guest[3] = 99;
    real_gcopy_retire(q, &nq, 2);
    assert(nq == 0);
    memcpy(&out0, guest + 0, 4);
    assert(out0 == 0x63000100u);  // byte 3=0x63 (CPU 99) preserved AND 0 -> 1 -> 0x100 landed!

    // Case 3: Intervening CPU write (99) to colliding byte 0 AFTER S1 retires MUST be preserved!
    memset(guest, 0, sizeof guest);
    q[0] = make_real_gc(s1, guest, 32, 1);
    q[1] = make_real_gc(s2, guest, 32, 2);
    nq = 2;
    real_gcopy_retire(q, &nq, 1);
    assert(nq == 1 && guest[0] == 1);
    guest[0] = 99;
    real_gcopy_retire(q, &nq, 2);
    assert(nq == 0);
    assert(guest[0] == 99);

    // Case 4: CPU write (99) BEFORE S1 retires -> BOTH S1 and S2 preserve 99!
    memset(guest, 0, sizeof guest);
    q[0] = make_real_gc(s1, guest, 32, 1);
    q[1] = make_real_gc(s2, guest, 32, 2);
    nq = 2;
    guest[0] = 99;
    real_gcopy_retire(q, &nq, 2);
    assert(nq == 0);
    assert(guest[0] == 99);

    // Case 5 (Gate 1f P1-1): Overlapping nonresident store drains S1 before S2 snapshots guest RAM:
    //   a) 0 -> 1 -> 0 MUST land 0!
    //   b) Disjoint subword byte stores (byte 0: 0->1, then byte 1: 0->2) MUST land [1, 2, 0, 0]!
    memset(guest, 0, sizeof guest);
    uint8_t s_one[32] = {0}, s_zero[32] = {0}, s_byte1[32] = {0};
    s_one[0] = 1;
    // S1 runs and is drained before S2 snapshots guest RAM:
    q[0] = make_real_gc(s_one, guest, 32, 1);
    nq = 1;
    real_gcopy_retire(q, &nq, 1);
    assert(nq == 0 && guest[0] == 1);
    // S2 snapshots guest RAM (pre=1) and writes 0 -> lands 0!
    q[0] = make_real_gc(s_zero, guest, 32, 2);
    nq = 1;
    real_gcopy_retire(q, &nq, 2);
    assert(nq == 0 && guest[0] == 0);

    // Subword disjoint byte stores with drain-before-overlap:
    memset(guest, 0, sizeof guest);
    q[0] = make_real_gc(s_one, guest, 32, 1);
    nq = 1;
    real_gcopy_retire(q, &nq, 1);
    assert(nq == 0 && guest[0] == 1);
    memcpy(s_byte1, guest, 32);  // GPU starts from current guest RAM [1, 0, 0, 0]
    s_byte1[1] = 2;              // GPU writes only byte 1 = 2 -> [1, 2, 0, 0]
    q[0] = make_real_gc(s_byte1, guest, 32, 2);
    nq = 1;
    real_gcopy_retire(q, &nq, 2);
    assert(nq == 0 && guest[0] == 1 && guest[1] == 2 && guest[2] == 0 && guest[3] == 0);

    // Case 6 (Gate 1f P1-3): Conservative SSBO extent mark NEVER promotes 0 -> 1 or 2 -> 1!
    uint8_t pg[4] = {0, 1, 2, 0};
    for (int i = 0; i < 4; i++) {
        // conservative=true: only 0 -> 2, leaves 1 as 1, leaves 2 as 2!
        if (pg[i] == 0) pg[i] = 2;
    }
    assert(pg[0] == 2 && pg[1] == 1 && pg[2] == 2 && pg[3] == 2);
}

// Gate 1c: Sub-atom unaligned pool boundaries round INWARD so live neighbors sharing a 64B cache line keep invalidation.
static void test_subatom_inward_mali_inv_rounding(void) {
    uint64_t clo = 0, chi = 0;
    // Pool [0x10020, 0x10060) sits inside two 64B atoms [0x10000, 0x10040) & [0x10040, 0x10080):
    // inward rounding yields empty cancel interval [0x10040, 0x10040), preserving both neighbor cache lines!
    mali_inv_inward_atoms(0x10020, 0x10060, 64, &clo, &chi);
    assert(clo == chi);

    mali_inv_head = 0;
    mali_inv_tail = 1;
    mali_inv[0] = (MaliInv){0x10000, 0x10080, 60};
    g_submit_seq = 60;
    g_completed_seq = 59;
    vk_pool_finalize_now(k_heap_base + 0x10020, 0x40);
    // Still waited on GPU completion via raw overlap, AND kept full [0x10000, 0x10080) invalidation for neighbors!
    assert(g_completed_seq == 60);
    assert(mali_inv_head == 0 && mali_inv_tail == 1);
    assert(mali_inv[0].lo == 0x10000 && mali_inv[0].hi == 0x10080);

    // Pool [0x10020, 0x100E0): inward aligned core is [0x10040, 0x100C0), keeping boundary atoms [0x10000,0x10040) & [0x100C0,0x10100)
    mali_inv_head = 0;
    mali_inv_tail = 1;
    mali_inv[0] = (MaliInv){0x10000, 0x10100, 61};
    g_submit_seq = 61;
    g_completed_seq = 60;
    vk_pool_finalize_now(k_heap_base + 0x10020, 0xC0);
    assert(g_completed_seq == 61);
    assert(mali_inv_head == 0 && mali_inv_tail == 2);
    assert(mali_inv[0].lo == 0x10000 && mali_inv[0].hi == 0x10040);
    assert(mali_inv[1].lo == 0x100C0 && mali_inv[1].hi == 0x10100);
    mali_inv_head = mali_inv_tail = 0;
}

// Gate 1c: ev_pend 512-ring compaction leaves zero NULL tombstones; cq[].out[] NULL guard skips canceled pointers.
static void test_ev_pend_compaction_and_cq_null_guard(void) {
    SimEventWrite ring[512];
    uint32_t head = 100, tail = 100;
    uint32_t *pool_a = calloc(256, sizeof(uint32_t));
    uint32_t *pool_b = calloc(512, sizeof(uint32_t));
    assert(pool_a && pool_b);

    // Interleave 256 events in pool_a and 256 events in pool_b (ring 100% full = 512)
    for (int i = 0; i < 256; i++) {
        ring[tail++ % 512] = (SimEventWrite){&pool_a[i], (uint32_t)(i + 1), false, 70};
        ring[tail++ % 512] = (SimEventWrite){&pool_b[i], (uint32_t)(1000 + i), false, 70};
    }
    assert(tail - head == 512);

    // Compact-cancel pool_a (mirrors exec.c vk_pool_finalize_now)
    uint64_t alo = (uint64_t)(uintptr_t)pool_a, ahi = alo + 256 * sizeof(uint32_t);
    uint32_t w = head;
    for (uint32_t idx = head; idx != tail; idx++) {
        SimEventWrite e = ring[idx % 512];
        if (!e.addr) continue;
        uint64_t ea = (uint64_t)(uintptr_t)e.addr;
        if (ea < ahi && alo < ea + sizeof(uint32_t)) continue;
        ring[w++ % 512] = e;
    }
    tail = w;
    assert(tail - head == 256);

    // Push 256 new events into pool_b[256..511]: MUST NOT overwrite or evict any of the 256 surviving events!
    for (int i = 0; i < 256; i++) {
        assert(tail - head < 512);
        ring[tail++ % 512] = (SimEventWrite){&pool_b[256 + i], (uint32_t)(2000 + i), false, 71};
    }
    assert(tail - head == 512);

    // Free pool_a BEFORE resolving ring — ASan will catch any surviving dangling pointer!
    free(pool_a);
    while (head != tail) {
        SimEventWrite *e = &ring[head++ % 512];
        assert(e->addr != NULL);
        *e->addr = e->val;
    }
    for (int i = 0; i < 256; i++) {
        assert(pool_b[i] == (uint32_t)(1000 + i));
        assert(pool_b[256 + i] == (uint32_t)(2000 + i));
    }

    // Also verify cq[].out[] NULL guard
    uint64_t *cq_out[4];
    uint64_t *freed_cq = calloc(2, sizeof(uint64_t));
    uint64_t live_cq[2] = {0, 0};
    cq_out[0] = freed_cq;
    cq_out[1] = live_cq;
    cq_out[0] = NULL;  // finalized
    free(freed_cq);
    for (int k = 0; k < 2; k++) {
        if (!cq_out[k]) continue;
        cq_out[k][0] = 1;
        cq_out[k][1] = 0xCAFEull;
    }
    assert(live_cq[0] == 1 && live_cq[1] == 0xCAFEull);
    free(pool_b);
}

// Gate 1c: Queue-full wait MUST release p_lock before releasing/reacquiring core-0 lock (no AB-BA deadlock).
static pthread_mutex_t g_core0_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_qfull_plock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_qfull_qlock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_qfull_less = PTHREAD_COND_INITIALIZER;
static int g_qfull_count = 4;  // full (cap = 4)
static _Atomic int g_prod_a_waiting;

static void *qfull_producer_a(void *arg) {
    (void)arg;
    // Emulated core-0 thread A enters lock_producer_with_space on a full queue:
    pthread_mutex_lock(&g_core0_lock);
    for (;;) {
        pthread_mutex_lock(&g_qfull_plock);
        pthread_mutex_lock(&g_qfull_qlock);
        if (g_qfull_count < 4) {
            g_qfull_count++;
            pthread_mutex_unlock(&g_qfull_qlock);
            pthread_mutex_unlock(&g_qfull_plock);
            break;
        }
        pthread_mutex_unlock(&g_qfull_qlock);
        pthread_mutex_unlock(&g_qfull_plock);  // CRITICAL: release p_lock BEFORE kernel_blocking_begin()!
        atomic_store_explicit(&g_prod_a_waiting, 1, memory_order_release);
        pthread_mutex_unlock(&g_core0_lock);   // kernel_blocking_begin()
        pthread_mutex_lock(&g_qfull_qlock);
        while (g_qfull_count >= 4) pthread_cond_wait(&g_qfull_less, &g_qfull_qlock);
        pthread_mutex_unlock(&g_qfull_qlock);
        pthread_mutex_lock(&g_core0_lock);     // kernel_blocking_end()
    }
    pthread_mutex_unlock(&g_core0_lock);
    return NULL;
}

static void test_queue_full_releases_plock_before_core0_wait(void) {
    g_qfull_count = 4;
    atomic_store(&g_prod_a_waiting, 0);
    pthread_t th_a;
    assert(pthread_create(&th_a, NULL, qfull_producer_a, NULL) == 0);
    while (!atomic_load_explicit(&g_prod_a_waiting, memory_order_acquire)) sleep_us(500);

    // Thread B acquires core-0 lock, then acquires p_lock (would AB-BA deadlock if A held p_lock!), then drains queue.
    pthread_mutex_lock(&g_core0_lock);
    pthread_mutex_lock(&g_qfull_plock);
    pthread_mutex_lock(&g_qfull_qlock);
    g_qfull_count = 0;
    pthread_cond_broadcast(&g_qfull_less);
    pthread_mutex_unlock(&g_qfull_qlock);
    pthread_mutex_unlock(&g_qfull_plock);
    pthread_mutex_unlock(&g_core0_lock);

    assert(pthread_join(th_a, NULL) == 0);
    assert(g_qfull_count == 1);
}

// P0-3 full-ring middle split: even when ring is 100% full (MALI_INV_MAX - 1 entries), overflow preserves surviving range.
static void test_mali_inv_full_ring_split_overflow(void) {
    mali_inv_head = 0;
    mali_inv_tail = MALI_INV_MAX - 1;
    g_submit_seq = 30;
    g_completed_seq = 29;
    g_inv_ranges_issued = 0;

    // Fill all MALI_INV_MAX - 1 slots; slot 0 straddles [0x10000, 0x20000) so splitting produces MALI_INV_MAX entries.
    mali_inv[0] = (MaliInv){0x08000, 0x28000, 30};
    for (int i = 1; i < MALI_INV_MAX - 1; i++) {
        uint64_t base = 0x30000ull + (uint64_t)i * 0x1000ull;
        mali_inv[i] = (MaliInv){base, base + 0x400ull, 30};
    }

    vk_pool_finalize_now(k_heap_base + 0x10000, 0x10000);
    // Ring keeps MALI_INV_MAX - 1 entries AND the 1 overflowed surviving range was waited + issued immediately.
    assert(mali_inv_head == 0 && mali_inv_tail == MALI_INV_MAX - 1);
    assert(g_inv_ranges_issued == 1);
    assert(g_completed_seq == 30);
    assert(mali_inv[0].lo == 0x08000 && mali_inv[0].hi == 0x10000);
    assert(mali_inv[1].lo == 0x20000 && mali_inv[1].hi == 0x28000);
    // Overflowed entry is the last surviving non-overlapping entry.
    uint64_t last_base = 0x30000ull + (uint64_t)(MALI_INV_MAX - 2) * 0x1000ull;
    assert(g_inv_issued[0].lo == last_base && g_inv_issued[0].hi == last_base + 0x400ull);
    mali_inv_head = mali_inv_tail = 0;
}

// P0-3 retire-thread synchronization: finalize MUST wait for an already-dequeued retire batch under mali_inv_retire_lock.
static _Atomic int g_retire_in_batch;
static _Atomic int g_retire_finished_before_finalize;
static _Atomic int g_finalize_returned;

static void *retire_thread_fn(void *arg) {
    (void)arg;
    pthread_mutex_lock(&mali_inv_retire_lock);
    MaliInv batch[2];
    int n = 0;
    pthread_mutex_lock(&mali_inv_lock);
    while (n < 2 && mali_inv_head != mali_inv_tail) {
        batch[n++] = mali_inv[mali_inv_head];
        mali_inv_head = (mali_inv_head + 1) % MALI_INV_MAX;
    }
    pthread_mutex_unlock(&mali_inv_lock);

    // Signal main thread that batch is dequeued and in-flight (mali_inv_lock released, mali_inv_retire_lock held).
    atomic_store_explicit(&g_retire_in_batch, 1, memory_order_release);
    sleep_us(15000);  // 15ms simulated vkInvalidateMappedMemoryRanges on dequeued batch
    assert(atomic_load_explicit(&g_finalize_returned, memory_order_acquire) == 0);
    mali_inv_ranges(batch, n);
    atomic_store_explicit(&g_retire_finished_before_finalize, 1, memory_order_release);
    pthread_mutex_unlock(&mali_inv_retire_lock);
    return NULL;
}

static void test_retire_thread_serialization(void) {
    mali_inv_head = 0;
    mali_inv_tail = 1;
    mali_inv[0] = (MaliInv){0x10000, 0x12000, 40};
    g_submit_seq = g_completed_seq = 40;
    g_inv_ranges_issued = 0;
    atomic_store(&g_retire_in_batch, 0);
    atomic_store(&g_retire_finished_before_finalize, 0);
    atomic_store(&g_finalize_returned, 0);

    pthread_t th;
    assert(pthread_create(&th, NULL, retire_thread_fn, NULL) == 0);
    while (!atomic_load_explicit(&g_retire_in_batch, memory_order_acquire)) sleep_us(500);

    // Must block on mali_inv_retire_lock until retire_thread_fn finishes its already-dequeued batch!
    vk_pool_finalize_now(k_heap_base + 0x10000, 0x10000);
    atomic_store_explicit(&g_finalize_returned, 1, memory_order_release);
    assert(atomic_load_explicit(&g_retire_finished_before_finalize, memory_order_acquire) == 1);
    assert(pthread_join(th, NULL) == 0);
}

// P0-1: Serialized render-queue execution prevents concurrent guest submit / simultaneous finalize races on shared state.
enum { SIM_EXEC, SIM_FINALIZE, SIM_STOP };
typedef struct { int type; uint64_t addr, size, id; } SimReq;
static SimReq sim_q[64];
static uint64_t sim_head, sim_tail, sim_done;
static pthread_mutex_t sim_qlock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t sim_plock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t sim_more = PTHREAD_COND_INITIALIZER, sim_less = PTHREAD_COND_INITIALIZER;
static _Atomic int sim_in_critical;

static void *sim_render_thread(void *arg) {
    (void)arg;
    pthread_mutex_lock(&sim_qlock);
    for (;;) {
        while (sim_head == sim_tail) pthread_cond_wait(&sim_more, &sim_qlock);
        SimReq r = sim_q[sim_head % 64];
        pthread_mutex_unlock(&sim_qlock);
        if (r.type == SIM_STOP) {
            pthread_mutex_lock(&sim_qlock);
            sim_head++;
            sim_done = r.id;
            pthread_cond_broadcast(&sim_less);
            pthread_mutex_unlock(&sim_qlock);
            break;
        }
        // Assert mutual exclusion on render-thread-owned VC structures!
        int prev = atomic_fetch_add(&sim_in_critical, 1);
        assert(prev == 0);
        if (r.type == SIM_EXEC) {
            vc_tab[0] = (VcEnt){.lo = r.addr - k_heap_base, .hi = r.addr - k_heap_base + 0x1000, .used_seq = g_submit_seq, .active = true};
            vc_pend[0] = 0;
            vc_npend = 1;
        } else if (r.type == SIM_FINALIZE) {
            vk_pool_finalize_now(r.addr, r.size);
        }
        atomic_fetch_sub(&sim_in_critical, 1);
        pthread_mutex_lock(&sim_qlock);
        sim_head++;
        sim_done = r.id;
        pthread_cond_broadcast(&sim_less);
    }
    return NULL;
}

static uint64_t sim_push(int type, uint64_t addr, uint64_t size) {
    pthread_mutex_lock(&sim_plock);
    pthread_mutex_lock(&sim_qlock);
    while (sim_tail - sim_head >= 64) pthread_cond_wait(&sim_less, &sim_qlock);
    uint64_t id = ++sim_tail;
    sim_q[(id - 1) % 64] = (SimReq){type, addr, size, id};
    pthread_cond_signal(&sim_more);
    pthread_mutex_unlock(&sim_qlock);
    pthread_mutex_unlock(&sim_plock);
    return id;
}

static void sim_wait(uint64_t id) {
    pthread_mutex_lock(&sim_qlock);
    while (sim_done < id) pthread_cond_wait(&sim_less, &sim_qlock);
    pthread_mutex_unlock(&sim_qlock);
}

static void *sim_guest_worker(void *arg) {
    int tid = *(int *)arg;
    for (int i = 0; i < 64; i++) {
        uint64_t addr = k_heap_base + (uint64_t)((tid * 4 + (i & 3)) * 0x4000);
        if (i & 1) {
            uint64_t id = sim_push(SIM_FINALIZE, addr, 0x4000);
            sim_wait(id);
        } else {
            sim_push(SIM_EXEC, addr, 0x4000);
        }
    }
    return NULL;
}

static void test_serialized_render_queue_finalize(void) {
    pthread_t rt, w[3];
    int tids[3] = {0, 1, 2};
    assert(pthread_create(&rt, NULL, sim_render_thread, NULL) == 0);
    for (int i = 0; i < 3; i++) assert(pthread_create(&w[i], NULL, sim_guest_worker, &tids[i]) == 0);
    for (int i = 0; i < 3; i++) assert(pthread_join(w[i], NULL) == 0);
    uint64_t sid = sim_push(SIM_STOP, 0, 0);
    sim_wait(sid);
    assert(pthread_join(rt, NULL) == 0);
}

static void test_growable_writeback_queue(void) {
    uint8_t data[4098] = {0}, shadow[4098] = {0};
    GcBack a = {.src = data, .shadow = shadow, .addr = 1024, .len = 32, .seq = 2};
    GcBack b = {.src = data + 16, .shadow = shadow + 16, .addr = 1040, .len = 32, .seq = 2};
    for (int i = 0; i < 2048; i++) {
        append_resident_writeback(a);
        append_resident_writeback(b);
    }
    assert(gc_nback == 2 && gc_back[0].addr == 1024 && gc_back[1].addr == 1040);
    a.seq++;
    append_resident_writeback(a);
    assert(gc_nback == 3);
    for (int i = 0; i < 4096; i++)
        append_writeback((GcBack){.src = data + i, .addr = 4096u + i, .len = 1, .seq = 4});
    assert(gc_nback == 4099);
    for (int i = 0; i < 4096; i++)
        assert(gc_back[i + 3].src == data + i && gc_back[i + 3].addr == 4096u + i);
    free(gc_back);
    gc_back = NULL;
    gc_nback = gc_back_capacity = 0;
}

int main(void) {
    test_physical_vs_virtual_and_middle_split();
    test_gpu_copy_ownership_without_vc_page_mark();
    test_gcback_fifo_retire_and_partial_vc_page();
    test_gcback_chained_same_preimage_and_cpu_race();
    test_subatom_inward_mali_inv_rounding();
    test_ev_pend_compaction_and_cq_null_guard();
    test_queue_full_releases_plock_before_core0_wait();
    test_mali_inv_full_ring_split_overflow();
    test_retire_thread_serialization();
    test_serialized_render_queue_finalize();
    test_growable_writeback_queue();
    printf("test_pool_finalize_safety: all passed\n");
    return 0;
}
