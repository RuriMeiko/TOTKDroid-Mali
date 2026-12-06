// Monotonic wrap-safe page flush-sequence tracking for NVN memory-pool-backed textures.
// Shared between runtime/nvn/vulkan/exec.c and host unit tests (tools/test_tex_pool_watch.c).
#pragma once
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

#include "nvn_pool_table.h"

enum {
    TEX_POOL_WATCH_UNKNOWN = -1,
    TEX_POOL_WATCH_CLEAN   =  0,
    TEX_POOL_WATCH_DIRTY   =  1,
};

// Global 31-bit non-zero monotonic flush sequence tracker.
// Bit 31 is reserved for vc_flush()'s vc_page_pool_chk sentinel tag (0x80000000u),
// and value 0 in page_gen[] / since means "never flushed / no baseline yet".
typedef struct {
    _Atomic uint32_t alloc;   // next sequence allocator in [1, 0x7FFFFFFF]
    _Atomic uint32_t seq;     // highest published sequence in [1, 0x7FFFFFFF]
    _Atomic uint32_t active;  // number of in-flight tex_pool_write_mark() writers
} TexPoolSeqTracker;

#define TEX_POOL_SEQ_INIT { 1u, 1u, 0u }

// Allocate the next non-zero 31-bit sequence number, wrapping 0x7FFFFFFF -> 1 without emitting 0.
static inline uint32_t tex_pool_seq_next(TexPoolSeqTracker *tr) {
    for (;;) {
        uint32_t cur = atomic_load_explicit(&tr->alloc, memory_order_relaxed);
        uint32_t next = (cur + 1u) & 0x7FFFFFFFu;
        if (next == 0u) next = 1u;
        if (atomic_compare_exchange_weak_explicit(&tr->alloc, &cur, next, memory_order_acq_rel, memory_order_relaxed))
            return next;
    }
}

// Wrap-safe check: is `val` strictly newer than `since` in 31-bit non-zero modular order?
static inline bool tex_pool_seq_is_newer(uint32_t val, uint32_t since) {
    if (!val || !since) return false;
    uint32_t diff = (val - since) & 0x7FFFFFFFu;
    return diff != 0u && diff < 0x40000000u;
}

// Publish `seq` into `*slot` without letting a delayed concurrent writer regress a slightly newer sequence.
static inline void tex_pool_seq_store_max(_Atomic uint32_t *slot, uint32_t seq) {
    uint32_t cur = atomic_load_explicit(slot, memory_order_relaxed);
    for (;;) {
        if (cur == seq) break;
        if (cur != 0u) {
            uint32_t ahead = (cur - seq) & 0x7FFFFFFFu;
            if (ahead > 0u && ahead < 0x01000000u) break;
        }
        if (atomic_compare_exchange_weak_explicit(slot, &cur, seq, memory_order_release, memory_order_relaxed))
            break;
    }
}

// 64 pages (256 KB per chunk) coarse summary array for O(pages / 64) clean scans.
#define TEX_POOL_CHUNK_SHIFT 6u
#define TEX_POOL_CHUNK_PAGES (1ull << TEX_POOL_CHUNK_SHIFT)

// Stamp heap pages [p0, p1) with a single global monotonic sequence number.
static inline uint32_t tex_pool_write_mark(TexPoolSeqTracker *tr, _Atomic uint32_t *page_gen,
                                           _Atomic uint32_t *chunk_gen, uint64_t npages,
                                           uint64_t p0, uint64_t p1) {
    if (!tr || !page_gen || !npages) return 0u;
    if (p1 > npages) p1 = npages;
    if (p0 >= p1) return 0u;
    atomic_fetch_add_explicit(&tr->active, 1u, memory_order_acq_rel);
    uint32_t seq = tex_pool_seq_next(tr);
    for (uint64_t p = p0; p < p1; p++)
        tex_pool_seq_store_max(&page_gen[p], seq);
    if (chunk_gen) {
        uint64_t nchunks = (npages + TEX_POOL_CHUNK_PAGES - 1u) >> TEX_POOL_CHUNK_SHIFT;
        uint64_t c0 = p0 >> TEX_POOL_CHUNK_SHIFT;
        uint64_t c1 = ((p1 - 1u) >> TEX_POOL_CHUNK_SHIFT) + 1u;
        if (c1 > nchunks) c1 = nchunks;
        for (uint64_t c = c0; c < c1; c++)
            tex_pool_seq_store_max(&chunk_gen[c], seq);
    }
    tex_pool_seq_store_max(&tr->seq, seq);
    atomic_fetch_sub_explicit(&tr->active, 1u, memory_order_release);
    return seq;
}

// Check whether [addr, addr + size) may have been CPU-written/flushed since `since` using NVN pool flags.
// Returns TEX_POOL_WATCH_CLEAN (0), TEX_POOL_WATCH_DIRTY (1), or TEX_POOL_WATCH_UNKNOWN (-1) to fall back.
// When pool tracking applies, *now receives a valid baseline sequence (non-zero when quiescent).
static inline int tex_pool_pages_changed(
    const TexPoolSeqTracker *tr,
    const _Atomic uint32_t *page_gen, const _Atomic uint32_t *chunk_gen, uint64_t npages,
    const uint8_t *page_gpu, uint64_t gpu_page_base, uint64_t gpu_total_pages,
    uint64_t heap_base, uint64_t heap_max, uint64_t page_size,
    uint64_t addr, uint64_t size, uint32_t since, uint32_t *now,
    uint32_t pflags, bool has_pool_flushes, bool allow_cached,
    bool *used_noaccess_out) {
    if (now) *now = 0u;
    if (used_noaccess_out) *used_noaccess_out = false;
    if (!tr || !page_gen || !npages || !heap_base || !heap_max || !page_size || (page_size & (page_size - 1u)) != 0u)
        return TEX_POOL_WATCH_UNKNOWN;
    if (!addr || !size || addr < heap_base || addr - heap_base > heap_max || size > heap_max - (addr - heap_base))
        return TEX_POOL_WATCH_UNKNOWN;

    uint32_t cpu_access = pflags & NVN_POOL_FLAG_CPU_MASK;
    bool is_noaccess = (cpu_access == NVN_POOL_FLAG_CPU_NO_ACCESS);
    // Linear textures (t->flags & 0x10, e.g. font glyph cache) pass allow_cached=false so we never miss partial CPU writes.
    bool is_cached = (cpu_access == NVN_POOL_FLAG_CPU_CACHED) && has_pool_flushes && allow_cached;
    if (!is_noaccess && !is_cached)
        return TEX_POOL_WATCH_UNKNOWN;

    uint64_t mask = page_size - 1u;
    uint64_t hlo = (addr - heap_base) & ~mask;
    uint64_t hhi = (addr - heap_base + size + mask) & ~mask;
    uint64_t hp0 = hlo / page_size;
    uint64_t hp1 = hhi / page_size;
    if (hp1 > npages) hp1 = npages;
    if (hp0 >= hp1)
        return TEX_POOL_WATCH_UNKNOWN;

    if (page_gpu) {
        for (uint64_t hp = hp0; hp < hp1; hp++) {
            uint64_t gp = gpu_page_base + hp;
            if (gp < gpu_total_pages && page_gpu[gp] != 0u)
                return TEX_POOL_WATCH_UNKNOWN;
        }
    }

    uint32_t act0 = atomic_load_explicit(&tr->active, memory_order_acquire);
    uint32_t seq = atomic_load_explicit(&tr->seq, memory_order_acquire);
    uint32_t act1 = atomic_load_explicit(&tr->active, memory_order_acquire);
    if (!seq) seq = 1u;
    bool quiescent = (act0 == 0u && act1 == 0u);

    if (used_noaccess_out) *used_noaccess_out = is_noaccess;
    if (since == 0u) {
        if (now) *now = quiescent ? seq : 0u;
        return TEX_POOL_WATCH_UNKNOWN;
    }
    if (now) *now = quiescent ? seq : since;
    if (quiescent && since == seq)
        return TEX_POOL_WATCH_CLEAN;

    // Acquire loads above synchronize with completed writers; inside the loop use relaxed loads
    // and skip clean 256 KB (64-page) chunks in O(1) per chunk on ARM64 without per-page ldar barriers.
    uint64_t nchunks = (npages + TEX_POOL_CHUNK_PAGES - 1u) >> TEX_POOL_CHUNK_SHIFT;
    for (uint64_t hp = hp0; hp < hp1; ) {
        if (chunk_gen) {
            uint64_t chunk_end = (hp & ~(TEX_POOL_CHUNK_PAGES - 1u)) + TEX_POOL_CHUNK_PAGES;
            if (chunk_end > hp1) chunk_end = hp1;
            uint64_t c = hp >> TEX_POOL_CHUNK_SHIFT;
            if (c < nchunks) {
                uint32_t cval = atomic_load_explicit(&chunk_gen[c], memory_order_relaxed);
                if (!tex_pool_seq_is_newer(cval, since)) {
                    hp = chunk_end;
                    continue;
                }
                for (; hp < chunk_end; hp++) {
                    uint32_t val = atomic_load_explicit(&page_gen[hp], memory_order_relaxed);
                    if (tex_pool_seq_is_newer(val, since))
                        return TEX_POOL_WATCH_DIRTY;
                }
                continue;
            }
        }
        uint32_t val = atomic_load_explicit(&page_gen[hp], memory_order_relaxed);
        if (tex_pool_seq_is_newer(val, since))
            return TEX_POOL_WATCH_DIRTY;
        hp++;
    }
    return TEX_POOL_WATCH_CLEAN;
}

// v98: Range-exact flush check without requiring NVN pool flag trust.
// Returns false iff writers are quiescent AND zero 4 KB pages in [addr, addr + size) were marked
// by tex_pool_write_mark() with a sequence strictly newer than `since` (advancing *cur_seq_out = seq).
// Conservatively returns true whenever a writer is active, `since == 0`, or the range is outside the heap.
static inline bool tex_pool_range_flushed_since(
    const TexPoolSeqTracker *tr,
    const _Atomic uint32_t *page_gen, const _Atomic uint32_t *chunk_gen, uint64_t npages,
    uint64_t heap_base, uint64_t heap_max, uint64_t page_size,
    uint64_t addr, uint64_t size, uint32_t since, uint32_t *cur_seq_out) {
    if (!tr) {
        if (cur_seq_out) *cur_seq_out = 0u;
        return true;
    }
    uint32_t act0 = atomic_load_explicit(&tr->active, memory_order_acquire);
    uint32_t seq = atomic_load_explicit(&tr->seq, memory_order_acquire);
    uint32_t act1 = atomic_load_explicit(&tr->active, memory_order_acquire);
    if (!seq) seq = 1u;
    bool quiescent = (act0 == 0u && act1 == 0u);
    if (cur_seq_out) *cur_seq_out = seq;
    if (quiescent && since == seq)
        return false;
    if (!quiescent || !since || !page_gen || !npages || !heap_base || !heap_max || !page_size ||
        (page_size & (page_size - 1u)) != 0u || !addr || !size ||
        addr < heap_base || addr - heap_base > heap_max || size > heap_max - (addr - heap_base))
        return true;

    uint64_t mask = page_size - 1u;
    uint64_t hlo = (addr - heap_base) & ~mask;
    uint64_t hhi = (addr - heap_base + size + mask) & ~mask;
    uint64_t hp0 = hlo / page_size;
    uint64_t hp1 = hhi / page_size;
    if (hp1 > npages) hp1 = npages;
    uint64_t nchunks = (npages + TEX_POOL_CHUNK_PAGES - 1u) >> TEX_POOL_CHUNK_SHIFT;
    for (uint64_t hp = hp0; hp < hp1;) {
        if (chunk_gen) {
            uint64_t chunk_end = (hp & ~(TEX_POOL_CHUNK_PAGES - 1u)) + TEX_POOL_CHUNK_PAGES;
            if (chunk_end > hp1) chunk_end = hp1;
            uint64_t c = hp >> TEX_POOL_CHUNK_SHIFT;
            if (c < nchunks) {
                uint32_t cval = atomic_load_explicit(&chunk_gen[c], memory_order_relaxed);
                if (!tex_pool_seq_is_newer(cval, since)) {
                    hp = chunk_end;
                    continue;
                }
                for (; hp < chunk_end; hp++) {
                    uint32_t val = atomic_load_explicit(&page_gen[hp], memory_order_relaxed);
                    if (tex_pool_seq_is_newer(val, since))
                        return true;
                }
                continue;
            }
        }
        uint32_t val = atomic_load_explicit(&page_gen[hp++], memory_order_relaxed);
        if (tex_pool_seq_is_newer(val, since))
            return true;
    }
    return false;
}
