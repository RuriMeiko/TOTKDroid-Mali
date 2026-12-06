// Thread-safe active NVN memory pool address-range table shared with Vulkan exec.c and host unit tests.
// v98: Entries kept sorted by `start` ascending with 16-entry `block_max` end-bound index for O(log N + blocks)
// queries instead of O(N) full linear scans, plus exact maximal uniform-flags span queries.
#pragma once
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define NVN_POOL_FLAG_CPU_NO_ACCESS 0x001u
#define NVN_POOL_FLAG_CPU_UNCACHED  0x002u
#define NVN_POOL_FLAG_CPU_CACHED    0x004u
#define NVN_POOL_FLAG_CPU_MASK      0x007u
#define NVN_POOL_FLAG_PHYSICAL      0x100u
#define NVN_POOL_FLAG_VIRTUAL       0x200u

#define NVN_POOL_BLK_SHIFT 4u
#define NVN_POOL_BLK_SIZE  (1u << NVN_POOL_BLK_SHIFT)

typedef struct {
    const void *pool;
    uint64_t start;
    uint64_t end;
    uint32_t flags;
} NvnPoolRangeEntry;

typedef struct {
    pthread_rwlock_t lock;
    NvnPoolRangeEntry *entries;
    size_t count;
    size_t cap;
    _Atomic uint32_t gen;
    uint64_t *block_max;
    size_t block_cap;
} NvnPoolTable;

#define NVN_POOL_TABLE_INIT { PTHREAD_RWLOCK_INITIALIZER, NULL, 0, 0, 0, NULL, 0 }

static inline size_t nvn_pool_upper_bound(const NvnPoolRangeEntry *entries, size_t count, uint64_t val) {
    size_t lo = 0, hi = count;
    while (lo < hi) {
        size_t mid = lo + ((hi - lo) >> 1);
        if (entries[mid].start < val) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

static inline void nvn_pool_table_recompute_blocks(NvnPoolTable *t, size_t from_idx) {
    if (!t->block_max || !t->count) return;
    size_t nblk = (t->count + NVN_POOL_BLK_SIZE - 1u) >> NVN_POOL_BLK_SHIFT;
    size_t start_blk = from_idx >> NVN_POOL_BLK_SHIFT;
    if (start_blk > nblk) start_blk = nblk;
    for (size_t b = start_blk; b < nblk; b++) {
        size_t s = b << NVN_POOL_BLK_SHIFT;
        size_t e = s + NVN_POOL_BLK_SIZE;
        if (e > t->count) e = t->count;
        uint64_t mx = 0;
        for (size_t k = s; k < e; k++)
            if (t->entries[k].end > mx) mx = t->entries[k].end;
        t->block_max[b] = mx;
    }
}

static inline void nvn_pool_table_upsert(NvnPoolTable *t, const void *pool, uint64_t storage, uint64_t size,
                                         uint32_t flags) {
    if (!t || !pool) return;
    bool valid = storage != 0 && size != 0 && storage <= UINT64_MAX - size;
    pthread_rwlock_wrlock(&t->lock);
    for (size_t i = 0; i < t->count; i++) {
        if (t->entries[i].pool != pool) continue;
        if (!valid) {
            if (i + 1 < t->count)
                memmove(&t->entries[i], &t->entries[i + 1], (t->count - i - 1) * sizeof *t->entries);
            t->count--;
            nvn_pool_table_recompute_blocks(t, i);
        } else {
            uint64_t new_end = storage + size;
            if (t->entries[i].start == storage) {
                t->entries[i].end = new_end;
                t->entries[i].flags = flags;
                nvn_pool_table_recompute_blocks(t, i);
            } else {
                if (i + 1 < t->count)
                    memmove(&t->entries[i], &t->entries[i + 1], (t->count - i - 1) * sizeof *t->entries);
                size_t rem = t->count - 1;
                size_t pos = nvn_pool_upper_bound(t->entries, rem, storage);
                if (pos < rem)
                    memmove(&t->entries[pos + 1], &t->entries[pos], (rem - pos) * sizeof *t->entries);
                t->entries[pos] = (NvnPoolRangeEntry){pool, storage, new_end, flags};
                nvn_pool_table_recompute_blocks(t, pos < i ? pos : i);
            }
        }
        atomic_fetch_add_explicit(&t->gen, 1, memory_order_release);
        pthread_rwlock_unlock(&t->lock);
        return;
    }
    if (!valid) {
        pthread_rwlock_unlock(&t->lock);
        return;
    }
    if (t->count == t->cap) {
        size_t ncap = t->cap ? t->cap * 2 : 64;
        size_t nbcap = (ncap + NVN_POOL_BLK_SIZE - 1u) >> NVN_POOL_BLK_SHIFT;
        NvnPoolRangeEntry *ne = (NvnPoolRangeEntry *)realloc(t->entries, ncap * sizeof *ne);
        if (!ne) {
            pthread_rwlock_unlock(&t->lock);
            return;
        }
        t->entries = ne;
        t->cap = ncap;
        if (nbcap > t->block_cap) {
            uint64_t *nb = (uint64_t *)realloc(t->block_max, nbcap * sizeof *nb);
            if (!nb) {
                pthread_rwlock_unlock(&t->lock);
                return;
            }
            t->block_max = nb;
            t->block_cap = nbcap;
        }
    }
    size_t pos = nvn_pool_upper_bound(t->entries, t->count, storage);
    if (pos < t->count)
        memmove(&t->entries[pos + 1], &t->entries[pos], (t->count - pos) * sizeof *t->entries);
    t->entries[pos] = (NvnPoolRangeEntry){pool, storage, storage + size, flags};
    t->count++;
    nvn_pool_table_recompute_blocks(t, pos);
    atomic_fetch_add_explicit(&t->gen, 1, memory_order_release);
    pthread_rwlock_unlock(&t->lock);
}

static inline void nvn_pool_table_remove(NvnPoolTable *t, const void *pool) {
    if (!t || !pool) return;
    pthread_rwlock_wrlock(&t->lock);
    for (size_t i = 0; i < t->count; i++) {
        if (t->entries[i].pool == pool) {
            if (i + 1 < t->count)
                memmove(&t->entries[i], &t->entries[i + 1], (t->count - i - 1) * sizeof *t->entries);
            t->count--;
            nvn_pool_table_recompute_blocks(t, i);
            atomic_fetch_add_explicit(&t->gen, 1, memory_order_release);
            break;
        }
    }
    pthread_rwlock_unlock(&t->lock);
}

static inline void nvn_pool_table_clear(NvnPoolTable *t) {
    if (!t) return;
    pthread_rwlock_wrlock(&t->lock);
    t->count = 0;
    atomic_fetch_add_explicit(&t->gen, 1, memory_order_release);
    pthread_rwlock_unlock(&t->lock);
}

static inline void nvn_pool_table_destroy(NvnPoolTable *t) {
    if (!t) return;
    pthread_rwlock_wrlock(&t->lock);
    free(t->entries);
    free(t->block_max);
    t->entries = NULL;
    t->block_max = NULL;
    t->count = 0;
    t->cap = 0;
    t->block_cap = 0;
    atomic_fetch_add_explicit(&t->gen, 1, memory_order_release);
    pthread_rwlock_unlock(&t->lock);
}

static inline uint32_t nvn_pool_table_flags_at_span(NvnPoolTable *t, uint64_t addr, uint64_t size,
                                                    uint32_t *gen_out, uint64_t *span_lo_out,
                                                    uint64_t *span_hi_out) {
    if (span_lo_out) *span_lo_out = addr;
    if (span_hi_out) *span_hi_out = (size && addr <= UINT64_MAX - size) ? (addr + size) : addr;
    if (!t || !addr || !size || addr > UINT64_MAX - size) {
        if (gen_out) *gen_out = t ? atomic_load_explicit(&t->gen, memory_order_acquire) : 0;
        return 0;
    }
    uint64_t qend = addr + size;
    pthread_rwlock_rdlock(&t->lock);
    if (gen_out) *gen_out = atomic_load_explicit(&t->gen, memory_order_relaxed);
    bool any_nonphys_overlap = false, found_nonphys = false, conflict_nonphys = false;
    uint32_t nonphys_flags = 0;
    uint64_t nonphys_lo = 0, nonphys_hi = UINT64_MAX;
    bool any_phys_overlap = false, found_phys = false, conflict_phys = false;
    uint32_t phys_flags = 0;
    uint64_t phys_lo = 0, phys_hi = UINT64_MAX;

    size_t hi = nvn_pool_upper_bound(t->entries, t->count, qend);
    size_t nblk = (hi + NVN_POOL_BLK_SIZE - 1u) >> NVN_POOL_BLK_SHIFT;
    for (size_t b = 0; b < nblk; b++) {
        if (t->block_max && t->block_max[b] <= addr) continue;
        size_t s = b << NVN_POOL_BLK_SHIFT;
        size_t e_end = s + NVN_POOL_BLK_SIZE;
        if (e_end > hi) e_end = hi;
        for (size_t i = s; i < e_end; i++) {
            const NvnPoolRangeEntry *e = &t->entries[i];
            if (e->end <= addr) continue;
            bool contains = e->start <= addr && qend <= e->end;
            if (e->flags & NVN_POOL_FLAG_PHYSICAL) {
                any_phys_overlap = true;
                if (!contains) {
                    conflict_phys = true;
                    continue;
                }
                if (!found_phys) {
                    found_phys = true;
                    phys_flags = e->flags;
                    phys_lo = e->start;
                    phys_hi = e->end;
                } else if (e->flags != phys_flags) {
                    conflict_phys = true;
                } else {
                    if (e->start > phys_lo) phys_lo = e->start;
                    if (e->end < phys_hi) phys_hi = e->end;
                }
            } else {
                any_nonphys_overlap = true;
                if (!contains) {
                    conflict_nonphys = true;
                    continue;
                }
                if (!found_nonphys) {
                    found_nonphys = true;
                    nonphys_flags = e->flags;
                    nonphys_lo = e->start;
                    nonphys_hi = e->end;
                } else if (e->flags != nonphys_flags) {
                    conflict_nonphys = true;
                } else {
                    if (e->start > nonphys_lo) nonphys_lo = e->start;
                    if (e->end < nonphys_hi) nonphys_hi = e->end;
                }
            }
        }
    }

    // Mapped virtual / standard pools override their backing PHYSICAL pool; conflicting overlaps return 0.
    uint32_t res = 0;
    if (any_nonphys_overlap) res = (found_nonphys && !conflict_nonphys) ? nonphys_flags : 0;
    else if (any_phys_overlap) res = (found_phys && !conflict_phys) ? phys_flags : 0;

    if (res && span_lo_out && span_hi_out) {
        uint64_t clip_lo = any_nonphys_overlap ? nonphys_lo : phys_lo;
        uint64_t clip_hi = any_nonphys_overlap ? nonphys_hi : phys_hi;
        size_t hi2 = nvn_pool_upper_bound(t->entries, t->count, clip_hi);
        size_t nblk2 = (hi2 + NVN_POOL_BLK_SIZE - 1u) >> NVN_POOL_BLK_SHIFT;
        bool abort_clip = false;
        for (size_t b = 0; b < nblk2 && !abort_clip; b++) {
            if (t->block_max && t->block_max[b] <= clip_lo) continue;
            size_t s = b << NVN_POOL_BLK_SHIFT;
            size_t e_end = s + NVN_POOL_BLK_SIZE;
            if (e_end > hi2) e_end = hi2;
            for (size_t i = s; i < e_end; i++) {
                const NvnPoolRangeEntry *e = &t->entries[i];
                if (e->end <= clip_lo || e->start >= clip_hi) continue;
                if (any_nonphys_overlap && (e->flags & NVN_POOL_FLAG_PHYSICAL)) continue;
                if (e->flags == res && e->start <= clip_lo && clip_hi <= e->end) continue;
                if (e->end <= addr) {
                    if (e->end > clip_lo) clip_lo = e->end;
                } else if (e->start >= qend) {
                    if (e->start < clip_hi) clip_hi = e->start;
                } else {
                    clip_lo = addr;
                    clip_hi = qend;
                    abort_clip = true;
                    break;
                }
            }
        }
        *span_lo_out = clip_lo;
        *span_hi_out = clip_hi;
    }

    pthread_rwlock_unlock(&t->lock);
    return res;
}

static inline uint32_t nvn_pool_table_flags_at(NvnPoolTable *t, uint64_t addr, uint64_t size, uint32_t *gen_out) {
    return nvn_pool_table_flags_at_span(t, addr, size, gen_out, NULL, NULL);
}

// Returns true and the tightest live pool interval [lo_out, hi_out) containing `addr` (false if unmapped/finalized).
static inline bool nvn_pool_table_bounds_at(NvnPoolTable *t, uint64_t addr, uint64_t *lo_out, uint64_t *hi_out) {
    if (!t || !addr) return false;
    bool found = false;
    uint64_t best_lo = 0, best_hi = UINT64_MAX;
    pthread_rwlock_rdlock(&t->lock);
    size_t hi = (addr < UINT64_MAX) ? nvn_pool_upper_bound(t->entries, t->count, addr + 1u) : t->count;
    size_t nblk = (hi + NVN_POOL_BLK_SIZE - 1u) >> NVN_POOL_BLK_SHIFT;
    for (size_t b = 0; b < nblk; b++) {
        if (t->block_max && t->block_max[b] <= addr) continue;
        size_t s = b << NVN_POOL_BLK_SHIFT;
        size_t e_end = s + NVN_POOL_BLK_SIZE;
        if (e_end > hi) e_end = hi;
        for (size_t i = s; i < e_end; i++) {
            const NvnPoolRangeEntry *e = &t->entries[i];
            if (e->start <= addr && addr < e->end) {
                if (!found) {
                    best_lo = e->start;
                    best_hi = e->end;
                    found = true;
                } else {
                    if (e->start > best_lo) best_lo = e->start;
                    if (e->end < best_hi) best_hi = e->end;
                }
            }
        }
    }
    pthread_rwlock_unlock(&t->lock);
    if (!found || best_lo >= best_hi) return false;
    if (lo_out) *lo_out = best_lo;
    if (hi_out) *hi_out = best_hi;
    return true;
}
