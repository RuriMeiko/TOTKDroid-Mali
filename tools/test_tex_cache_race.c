// Host ASan/UBSan test for texture cache CPU-write race detection (upstream 6ac18c2 port).
// Verifies pre-hash gen0 vs post-hash gen1:
//   - gen1 != gen0 bypasses cache lookup, tex_live_clone, and prehash, falling back to normal upload.
//   - gen1 == gen0 allows cache/clone/upload_ex and records wgen = gen0 (not a later gen).
//   - gen_ok == false (no tracking) still allows cache/clone/upload_ex without setting wgen.
// Compile & run:
//   cc -std=c11 -O1 -g -fsanitize=address,undefined -Iruntime/nvn tools/test_tex_cache_race.c -o /tmp/test_tex_race && /tmp/test_tex_race
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "tex_pool_watch.h"

#define PAGE_SIZE 4096ull
#define NPAGES 64

static TexPoolSeqTracker g_seq = TEX_POOL_SEQ_INIT;
static _Atomic uint32_t g_page_gen[NPAGES];
static _Atomic uint32_t g_chunk_gen[1];
static uint8_t g_heap[NPAGES * PAGE_SIZE];
static NvnPoolTable g_pools = NVN_POOL_TABLE_INIT;

static bool g_tracking_enabled = true;
static bool g_mutate_during_hash = false;

static int sim_pages_changed_cached(uint64_t addr, uint64_t size, uint32_t since, uint32_t *now,
                                    uint32_t *cgen, uint32_t *cflags, bool *cvalid, bool allow_cached) {
    if (!g_tracking_enabled) {
        if (now) *now = 0;
        return -1;
    }
    uint32_t cur_gen = atomic_load(&g_pools.gen);
    if (cvalid && cgen && cflags) {
        if (!*cvalid || *cgen != cur_gen) {
            uint32_t snap = 0;
            *cflags = nvn_pool_table_flags_at(&g_pools, addr, size, &snap);
            *cgen = snap;
            *cvalid = true;
        }
    }
    uint32_t pflags = cflags ? *cflags : nvn_pool_table_flags_at(&g_pools, addr, size, NULL);
    return tex_pool_pages_changed(&g_seq, g_page_gen, g_chunk_gen, NPAGES, NULL, 0, 0,
                                  (uint64_t)(uintptr_t)g_heap, sizeof g_heap, PAGE_SIZE,
                                  addr, size, since, now, pflags, true, allow_cached, NULL);
}

static uint64_t sim_hash(const uint8_t *mem, uint64_t size) {
    if (g_mutate_during_hash) {
        // Simulate a concurrent CPU thread writing texels and flushing its pool range mid-hash.
        uint8_t *mut = (uint8_t *)(uintptr_t)mem;
        mut[0] ^= 0x5Au;
        uint64_t off = (uint64_t)(mem - g_heap);
        tex_pool_write_mark(&g_seq, g_page_gen, g_chunk_gen, NPAGES,
                            off / PAGE_SIZE, (off + size + PAGE_SIZE - 1) / PAGE_SIZE);
    }
    uint64_t h = 14695981039346656037ull;
    for (uint64_t i = 0; i < size; i++) h = (h ^ mem[i]) * 1099511628211ull;
    return h;
}

typedef struct {
    uint32_t wgen, pool_gen, pool_flags;
    bool pool_valid, uploaded, used_prehash, from_cache, from_clone, bypassed;
    uint64_t data_hash;
} SimTexBackend;

static uint64_t g_tex_race_cnt;
static bool g_cache_should_hit;
static bool g_clone_should_hit;

static SimTexBackend sim_vk_tex(uint64_t addr, uint64_t total) {
    SimTexBackend b = {0};
    uint32_t gen0 = 0, gen1 = 0, pg = 0, pf = 0;
    bool pv = false;
    int r0 = sim_pages_changed_cached(addr, total, 0, &gen0, &pg, &pf, &pv, true);
    bool gen_ok = (r0 >= 0 || gen0 != 0) && gen0 != 0;
    uint64_t h = sim_hash((const uint8_t *)(uintptr_t)addr, total);
    if (!gen_ok || sim_pages_changed_cached(addr, total, gen0, &gen1, &pg, &pf, &pv, true) == 0) {
        if (g_cache_should_hit) {
            if (gen_ok) {
                b.wgen = gen0;
                b.pool_gen = pg;
                b.pool_flags = pf;
                b.pool_valid = pv;
            }
            b.from_cache = true;
            b.uploaded = true;
            b.data_hash = h;
            return b;
        }
        if (g_clone_should_hit) {
            if (gen_ok) {
                b.wgen = gen0;
                b.pool_gen = pg;
                b.pool_flags = pf;
                b.pool_valid = pv;
            }
            b.from_clone = true;
            b.uploaded = true;
            b.data_hash = h;
            return b;
        }
        // upload_texture_ex(..., has_prehash = true, pre_h = h)
        uint32_t later_now = 0;
        sim_pages_changed_cached(addr, total, 0, &later_now, &b.pool_gen, &b.pool_flags, &b.pool_valid, true);
        b.wgen = later_now;
        b.used_prehash = true;
        b.data_hash = h;
        b.uploaded = true;
        if (gen_ok) {
            b.wgen = gen0;  // keep pre-hash generation, not later_now
            b.pool_gen = pg;
            b.pool_flags = pf;
            b.pool_valid = pv;
        }
        return b;
    } else {
        g_tex_race_cnt++;
    }
    // Normal upload_texture fallback: re-hashes fresh memory without prehash/cache/clone.
    b.bypassed = true;
    b.data_hash = sim_hash((const uint8_t *)(uintptr_t)addr, total);
    uint32_t now = 0;
    sim_pages_changed_cached(addr, total, 0, &now, &b.pool_gen, &b.pool_flags, &b.pool_valid, true);
    b.wgen = now;
    b.uploaded = true;
    return b;
}

int main(void) {
    int pool_obj = 1;
    uint64_t addr = (uint64_t)(uintptr_t)(g_heap + 2 * PAGE_SIZE);
    uint64_t total = 2 * PAGE_SIZE;
    nvn_pool_table_upsert(&g_pools, &pool_obj, (uint64_t)(uintptr_t)g_heap, sizeof g_heap, NVN_POOL_FLAG_CPU_CACHED);
    memset(g_heap, 0x11, sizeof g_heap);

    // 1. Clean hash -> cache hit records pre-hash gen0.
    g_tracking_enabled = true;
    g_mutate_during_hash = false;
    g_cache_should_hit = true;
    g_clone_should_hit = false;
    SimTexBackend b1 = sim_vk_tex(addr, total);
    assert(b1.from_cache && !b1.bypassed && b1.wgen != 0 && b1.pool_valid);
    assert(g_tex_race_cnt == 0);

    // 2. Clean hash -> live clone hit records pre-hash gen0.
    g_cache_should_hit = false;
    g_clone_should_hit = true;
    SimTexBackend b2 = sim_vk_tex(addr, total);
    assert(b2.from_clone && !b2.bypassed && b2.wgen != 0 && b2.pool_valid);
    assert(g_tex_race_cnt == 0);

    // 3. Clean hash -> miss -> upload_texture_ex keeps gen0 even if a later flush advances seq before overwrite.
    g_clone_should_hit = false;
    SimTexBackend b3 = sim_vk_tex(addr, total);
    assert(b3.used_prehash && !b3.bypassed && b3.wgen != 0);
    // Simulate CPU writing after b3 was uploaded: check with since=b3.wgen must report DIRTY!
    tex_pool_write_mark(&g_seq, g_page_gen, g_chunk_gen, NPAGES, 2, 4);
    uint32_t next_gen = 0;
    assert(sim_pages_changed_cached(addr, total, b3.wgen, &next_gen, &b3.pool_gen, &b3.pool_flags, &b3.pool_valid, true) ==
           TEX_POOL_WATCH_DIRTY);

    // 4. Race during hash (gen1 != gen0): MUST bypass cache, clone, and prehash, and upload fresh data!
    g_cache_should_hit = true;
    g_clone_should_hit = true;
    g_mutate_during_hash = true;
    SimTexBackend b4 = sim_vk_tex(addr, total);
    assert(b4.bypassed && !b4.from_cache && !b4.from_clone && !b4.used_prehash);
    assert(g_tex_race_cnt == 1);
    // Note: in sim_hash, first call toggled byte 0 (0x11 -> 0x4B) and bumped page gen; second call toggled again (0x4B -> 0x11)
    // because g_mutate_during_hash stayed true in the mock, demonstrating normal upload re-hashed instead of trusting stale prehash.
    assert(b4.uploaded && b4.wgen != 0);

    // 5. No tracking (gen_ok == false): still allows cache/clone/upload_ex without setting wgen.
    g_tracking_enabled = false;
    g_mutate_during_hash = false;
    g_cache_should_hit = true;
    SimTexBackend b5 = sim_vk_tex(addr, total);
    assert(b5.from_cache && !b5.bypassed && b5.wgen == 0);
    assert(g_tex_race_cnt == 1);

    nvn_pool_table_destroy(&g_pools);
    printf("test_tex_cache_race: all passed\n");
    return 0;
}
