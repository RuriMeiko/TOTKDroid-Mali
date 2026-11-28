// Thread-safe active NVN memory pool address-range table shared with Vulkan exec.c and host unit tests.
#pragma once
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

#define NVN_POOL_FLAG_CPU_NO_ACCESS 0x001u
#define NVN_POOL_FLAG_CPU_UNCACHED  0x002u
#define NVN_POOL_FLAG_CPU_CACHED    0x004u
#define NVN_POOL_FLAG_CPU_MASK      0x007u
#define NVN_POOL_FLAG_PHYSICAL      0x100u
#define NVN_POOL_FLAG_VIRTUAL       0x200u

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
} NvnPoolTable;

#define NVN_POOL_TABLE_INIT { PTHREAD_RWLOCK_INITIALIZER, NULL, 0, 0, 0 }

static inline void nvn_pool_table_upsert(NvnPoolTable *t, const void *pool, uint64_t storage, uint64_t size,
                                         uint32_t flags) {
    if (!t || !pool) return;
    bool valid = storage != 0 && size != 0 && storage <= UINT64_MAX - size;
    pthread_rwlock_wrlock(&t->lock);
    for (size_t i = 0; i < t->count; i++) {
        if (t->entries[i].pool != pool) continue;
        if (!valid) {
            t->entries[i] = t->entries[--t->count];
        } else {
            t->entries[i].start = storage;
            t->entries[i].end = storage + size;
            t->entries[i].flags = flags;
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
        NvnPoolRangeEntry *ne = (NvnPoolRangeEntry *)realloc(t->entries, ncap * sizeof *ne);
        if (!ne) {
            pthread_rwlock_unlock(&t->lock);
            return;
        }
        t->entries = ne;
        t->cap = ncap;
    }
    t->entries[t->count++] = (NvnPoolRangeEntry){pool, storage, storage + size, flags};
    atomic_fetch_add_explicit(&t->gen, 1, memory_order_release);
    pthread_rwlock_unlock(&t->lock);
}

static inline void nvn_pool_table_remove(NvnPoolTable *t, const void *pool) {
    if (!t || !pool) return;
    pthread_rwlock_wrlock(&t->lock);
    for (size_t i = 0; i < t->count; i++) {
        if (t->entries[i].pool == pool) {
            t->entries[i] = t->entries[--t->count];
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
    t->entries = NULL;
    t->count = 0;
    t->cap = 0;
    atomic_fetch_add_explicit(&t->gen, 1, memory_order_release);
    pthread_rwlock_unlock(&t->lock);
}

static inline uint32_t nvn_pool_table_flags_at(NvnPoolTable *t, uint64_t addr, uint64_t size, uint32_t *gen_out) {
    if (!t || !addr || !size || addr > UINT64_MAX - size) {
        if (gen_out) *gen_out = t ? atomic_load_explicit(&t->gen, memory_order_acquire) : 0;
        return 0;
    }
    uint64_t qend = addr + size;
    pthread_rwlock_rdlock(&t->lock);
    if (gen_out) *gen_out = atomic_load_explicit(&t->gen, memory_order_relaxed);
    bool any_nonphys_overlap = false, found_nonphys = false, conflict_nonphys = false;
    uint32_t nonphys_flags = 0;
    bool any_phys_overlap = false, found_phys = false, conflict_phys = false;
    uint32_t phys_flags = 0;
    for (size_t i = 0; i < t->count; i++) {
        const NvnPoolRangeEntry *e = &t->entries[i];
        if (e->end <= addr || e->start >= qend) continue;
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
            } else if (e->flags != phys_flags) {
                conflict_phys = true;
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
            } else if (e->flags != nonphys_flags) {
                conflict_nonphys = true;
            }
        }
    }
    pthread_rwlock_unlock(&t->lock);
    // Mapped virtual / standard pools override their backing PHYSICAL pool; conflicting overlaps return 0.
    if (any_nonphys_overlap) return (found_nonphys && !conflict_nonphys) ? nonphys_flags : 0;
    if (any_phys_overlap) return (found_phys && !conflict_phys) ? phys_flags : 0;
    return 0;
}
