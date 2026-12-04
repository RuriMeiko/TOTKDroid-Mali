// Host ASan/UBSan test for NVN memory pool finalize safety (physical vs virtual pool guard,
// wb_ent / gc_back / mali_inv / vc_page_gpu / vc_tab cancellation, and growable gc_back).
// Compile & run:
//   cc -std=c11 -O1 -g -fsanitize=address,undefined -Iruntime/nvn tools/test_pool_finalize_safety.c -o /tmp/test_pool_finalize && /tmp/test_pool_finalize
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nvn_pool_table.h"

#define WB_SLOTS 16
#define MALI_INV_MAX 16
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
} GcBack;

typedef struct {
    uint64_t lo, hi, seq;
} MaliInv;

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

static MaliInv mali_inv[MALI_INV_MAX];
static int mali_inv_head, mali_inv_tail;

static uint8_t vc_page_gpu[VC_TOTAL_PAGES];
static VcEnt vc_tab[VC_TAB];
static uint32_t vc_pend[VC_TAB];
static int vc_npend;
static uint32_t vc_epoch;

static uint64_t g_submit_seq = 10;
static uint64_t g_completed_seq = 8;
static int g_async_drains;
static int g_gpu_waits;
static int g_finalize_calls;
static int g_inv_ranges_issued;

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
        g_inv_ranges_issued++;
    }
}

static void backend_pool_finalize(uint64_t addr, uint64_t size) {
    if (!addr || !size || addr > UINT64_MAX - size) return;
    g_finalize_calls++;
    uint64_t end = addr + size;
    g_async_drains++;

    for (int i = 0; i < WB_SLOTS; i++) {
        if (!wb_ent[i].busy) continue;
        uint64_t wsz = wb_ent[i].guest_size ? wb_ent[i].guest_size : wb_ent[i].size;
        if (wb_ent[i].addr < end && addr < wb_ent[i].addr + wsz) wb_ent[i].busy = false;
    }

    int gk = 0;
    for (int i = 0; i < gc_nback; i++) {
        if (gc_back[i].len && gc_back[i].addr < end && addr < gc_back[i].addr + gc_back[i].len) {
            free(gc_back[i].pre);
            continue;
        }
        gc_back[gk++] = gc_back[i];
    }
    gc_nback = gk;

    if (end > k_heap_base && addr < k_heap_base + k_gmem_size) {
        uint64_t off_lo = addr > k_heap_base ? addr - k_heap_base : 0;
        uint64_t off_hi = (end < k_heap_base + k_gmem_size ? end : k_heap_base + k_gmem_size) - k_heap_base;
        uint64_t inv_lo = off_lo & ~(k_atom - 1);
        uint64_t inv_hi = (off_hi + k_atom - 1) & ~(k_atom - 1);
        for (int idx = mali_inv_head; idx != mali_inv_tail; idx = (idx + 1) % MALI_INV_MAX) {
            MaliInv *it = &mali_inv[idx];
            if (it->lo >= it->hi || it->lo >= inv_hi || inv_lo >= it->hi) continue;
            if (inv_lo <= it->lo && inv_hi >= it->hi) {
                it->lo = it->hi = 0;
            } else if (inv_lo <= it->lo) {
                it->lo = inv_hi;
            } else if (inv_hi >= it->hi) {
                it->hi = inv_lo;
            } else {
                it->lo = it->hi = 0;
            }
        }
    }

    if (end > k_heap_base && addr < k_heap_base + k_gmem_size) {
        uint64_t rlo = addr >= k_heap_base ? addr - k_heap_base : 0;
        uint64_t rhi = (end <= k_heap_base + k_gmem_size ? end : k_heap_base + k_gmem_size) - k_heap_base;
        if (rlo < rhi) {
            bool gpu_dirty = false;
            for (uint64_t p = rlo / VC_PAGE; p <= (rhi - 1) / VC_PAGE && p < VC_TOTAL_PAGES; p++) {
                if (vc_page_gpu[p]) { gpu_dirty = true; break; }
            }
            if (gpu_dirty) {
                if (g_completed_seq < g_submit_seq) {
                    g_gpu_waits++;
                    g_completed_seq = g_submit_seq;
                }
                for (uint64_t p = rlo / VC_PAGE; p <= (rhi - 1) / VC_PAGE && p < VC_TOTAL_PAGES; p++)
                    vc_page_gpu[p] = 0;
                vc_epoch++;
            }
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
}

static void simulate_nvnMemoryPoolFinalize(NvnPoolTable *tab, TestPool *p) {
    if (!p) return;
    if (p->storage && p->size && !(p->flags & NVN_POOL_FLAG_VIRTUAL))
        backend_pool_finalize(p->storage, p->size);
    nvn_pool_table_remove(tab, p);
}

static void test_physical_vs_virtual_and_cancellations(void) {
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

    // Populate wb_ent: [0] overlaps pool_a (using guest_size), [1] is non-overlapping in pool_b.
    wb_ent[0] = (WbEntry){.seq = 10, .addr = pool_a + 0x2000, .guest_size = 0x400, .size = 0x100, .busy = true};
    wb_ent[1] = (WbEntry){.seq = 10, .addr = pool_b + 0x1000, .guest_size = 0x400, .size = 0x100, .busy = true};

    // Populate gc_back: [0] overlaps pool_a with heap-allocated pre, [1] in pool_b with heap-allocated pre.
    uint8_t dummy[16] = {0};
    uint8_t *pre0 = malloc(64);
    uint8_t *pre1 = malloc(64);
    memset(pre0, 0xAA, 64);
    memset(pre1, 0xBB, 64);
    append_writeback((GcBack){.src = dummy, .addr = pool_a + 0x1000, .len = 64, .seq = 10, .pre = pre0});
    append_writeback((GcBack){.src = dummy, .addr = pool_b + 0x1000, .len = 64, .seq = 10, .pre = pre1});

    // Populate mali_inv with ring wrap-around:
    //  - idx 14: completely inside pool_a -> becomes 0,0
    //  - idx 15: overlaps left edge of pool_a [0xE000, 0x12000) -> shrunk to [0xE000, 0x10000)
    //  - idx 0:  overlaps right edge of pool_a [0x1E000, 0x24000) -> shrunk to [0x20000, 0x24000)
    //  - idx 1:  spans across pool_a [0x8000, 0x28000) -> zeroed (0,0)
    //  - idx 2:  non-overlapping in pool_b [0x41000, 0x42000) -> untouched
    mali_inv_head = 14;
    mali_inv_tail = 3;
    mali_inv[14] = (MaliInv){0x11000, 0x12000, 10};
    mali_inv[15] = (MaliInv){0x0E000, 0x12000, 10};
    mali_inv[0]  = (MaliInv){0x1E000, 0x24000, 10};
    mali_inv[1]  = (MaliInv){0x08000, 0x28000, 10};
    mali_inv[2]  = (MaliInv){0x41000, 0x42000, 10};

    // Populate vc_page_gpu and vc_tab for pool_a and pool_b.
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
    assert(g_async_drains == 0);
    assert(wb_ent[0].busy && wb_ent[1].busy);
    assert(gc_nback == 2);
    assert(mali_inv[14].lo == 0x11000 && mali_inv[14].hi == 0x12000);
    assert(vc_page_gpu[0x10000 / VC_PAGE] == 1);
    assert(vc_tab[0].active && vc_npend == 2);

    // 2. Finalizing PHYSICAL pool_a MUST drain, cancel overlapping entries, wait for vc_page_gpu, and preserve pool_b.
    uint32_t epoch0 = vc_epoch;
    simulate_nvnMemoryPoolFinalize(&tab, &phys_a);
    assert(g_finalize_calls == 1);
    assert(g_async_drains == 1);
    assert(g_gpu_waits == 1);
    assert(g_completed_seq == g_submit_seq);
    assert(!wb_ent[0].busy);
    assert(wb_ent[1].busy);
    assert(gc_nback == 1 && gc_back[0].addr == pool_b + 0x1000 && gc_back[0].pre == pre1);

    assert(mali_inv[14].lo == 0 && mali_inv[14].hi == 0);
    assert(mali_inv[15].lo == 0x0E000 && mali_inv[15].hi == 0x10000);
    assert(mali_inv[0].lo == 0x20000 && mali_inv[0].hi == 0x24000);
    assert(mali_inv[1].lo == 0 && mali_inv[1].hi == 0);
    assert(mali_inv[2].lo == 0x41000 && mali_inv[2].hi == 0x42000);

    // Verify mali_inv_ranges skips zeroed/inverted entries and only issues the 3 surviving ones.
    MaliInv batch[5] = {mali_inv[14], mali_inv[15], mali_inv[0], mali_inv[1], mali_inv[2]};
    mali_inv_ranges(batch, 5);
    assert(g_inv_ranges_issued == 3);

    assert(vc_page_gpu[0x10000 / VC_PAGE] == 0);
    assert(vc_page_gpu[0x40000 / VC_PAGE] == 1);
    assert(vc_epoch == epoch0 + 1);
    assert(!vc_tab[0].active);
    assert(vc_tab[1].active);
    assert(vc_npend == 1 && vc_pend[0] == 1);

    // Clean up remaining allocations cleanly for ASan leak check.
    simulate_nvnMemoryPoolFinalize(&tab, &phys_b);
    assert(gc_nback == 0);
    assert(!wb_ent[1].busy);
    assert(vc_page_gpu[0x40000 / VC_PAGE] == 0);
    assert(!vc_tab[1].active && vc_npend == 0);
    nvn_pool_table_destroy(&tab);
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
    test_physical_vs_virtual_and_cancellations();
    test_growable_writeback_queue();
    printf("test_pool_finalize_safety: all passed\n");
    return 0;
}
