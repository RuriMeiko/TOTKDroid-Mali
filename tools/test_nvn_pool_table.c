// Host unit and stress tests for runtime/nvn/nvn_pool_table.h.
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>

#include "nvn/nvn_pool_table.h"

#define CHECK(expr)                                                                                 \
    do {                                                                                            \
        if (!(expr)) {                                                                              \
            fprintf(stderr, "FAIL at %s:%d: %s\n", __FILE__, __LINE__, #expr);                      \
            return 1;                                                                               \
        }                                                                                           \
    } while (0)

typedef struct {
    NvnPoolTable *tab;
    _Atomic int *stop;
    int tid;
} StressArg;

static void *stress_writer(void *arg) {
    StressArg *a = (StressArg *)arg;
    uint64_t base = 0x100000000ull + (uint64_t)a->tid * 0x10000000ull;
    void *pools[8];
    for (int i = 0; i < 8; i++) pools[i] = (void *)(uintptr_t)(0x1000u + a->tid * 16 + i);
    for (int iter = 0; iter < 5000; iter++) {
        int idx = iter & 7;
        uint64_t off = (uint64_t)idx * 0x100000ull;
        uint32_t fl = (iter & 1) ? (NVN_POOL_FLAG_CPU_NO_ACCESS | 0x20u) : (NVN_POOL_FLAG_CPU_CACHED | 0x20u);
        nvn_pool_table_upsert(a->tab, pools[idx], base + off, 0x80000ull, fl);
        if ((iter & 3) == 0) {
            // Virtual remap to a second offset on the same pool pointer.
            nvn_pool_table_upsert(a->tab, pools[idx], base + off + 0x80000ull, 0x40000ull, fl | NVN_POOL_FLAG_VIRTUAL);
        }
        if ((iter & 15) == 15) {
            nvn_pool_table_remove(a->tab, pools[idx]);
        }
    }
    for (int i = 0; i < 8; i++) nvn_pool_table_remove(a->tab, pools[i]);
    return NULL;
}

static void *stress_reader(void *arg) {
    StressArg *a = (StressArg *)arg;
    while (!atomic_load_explicit(a->stop, memory_order_acquire)) {
        for (int w = 0; w < 2; w++) {
            uint64_t base = 0x100000000ull + (uint64_t)w * 0x10000000ull;
            for (int idx = 0; idx < 8; idx++) {
                uint64_t addr = base + (uint64_t)idx * 0x100000ull + 0x1000ull;
                uint32_t g = 0;
                uint32_t fl = nvn_pool_table_flags_at(a->tab, addr, 0x4000ull, &g);
                if (fl != 0) {
                    uint32_t cpu = fl & NVN_POOL_FLAG_CPU_MASK;
                    assert(cpu == NVN_POOL_FLAG_CPU_NO_ACCESS || cpu == NVN_POOL_FLAG_CPU_CACHED);
                }
                // Spanning query across two non-adjacent slots must always return 0.
                uint32_t span_fl = nvn_pool_table_flags_at(a->tab, base + 0x7F000ull, 0x82000ull, NULL);
                assert(span_fl == 0);
            }
        }
    }
    return NULL;
}

int main(void) {
    NvnPoolTable tab = NVN_POOL_TABLE_INIT;
    int pA = 1, pB = 2, pPhys = 3, pVirt1 = 4, pVirt2 = 5, pOvl1 = 6, pOvl2 = 7;

    // 1. Guards: empty, addr==0, size==0, overflow
    CHECK(nvn_pool_table_flags_at(&tab, 0x1000, 0x100, NULL) == 0);
    CHECK(nvn_pool_table_flags_at(&tab, 0, 0x100, NULL) == 0);
    CHECK(nvn_pool_table_flags_at(&tab, 0x1000, 0, NULL) == 0);
    CHECK(nvn_pool_table_flags_at(&tab, UINT64_MAX - 10, 100, NULL) == 0);

    // 2. Insert & boundary queries
    nvn_pool_table_upsert(&tab, &pA, 0x10000, 0x10000, 0x21);
    nvn_pool_table_upsert(&tab, &pB, 0x20000, 0x10000, 0x24);
    CHECK(nvn_pool_table_flags_at(&tab, 0x10000, 0x10000, NULL) == 0x21);
    CHECK(nvn_pool_table_flags_at(&tab, 0x10000, 1, NULL) == 0x21);
    CHECK(nvn_pool_table_flags_at(&tab, 0x1FFFF, 1, NULL) == 0x21);
    CHECK(nvn_pool_table_flags_at(&tab, 0x20000, 0x10000, NULL) == 0x24);
    CHECK(nvn_pool_table_flags_at(&tab, 0xFFFF, 2, NULL) == 0);
    CHECK(nvn_pool_table_flags_at(&tab, 0x2FFFF, 2, NULL) == 0);

    // 3. Spanning multiple adjacent pools -> 0
    CHECK(nvn_pool_table_flags_at(&tab, 0x18000, 0x10000, NULL) == 0);
    CHECK(nvn_pool_table_flags_at(&tab, 0x1FFFF, 2, NULL) == 0);

    // 4. Virtual pool init (storage=0) + MapVirtual + Remap + split virtual views over PHYSICAL pool
    nvn_pool_table_upsert(&tab, &pVirt1, 0, 0x80000, 0x2a1);  // unmapped virtual pool
    nvn_pool_table_upsert(&tab, &pPhys, 0x300000000ull, 0x100000, 0x189);
    CHECK(nvn_pool_table_flags_at(&tab, 0x300010000ull, 0x1000, NULL) == 0x189);

    // MapVirt1 onto first half of pPhys
    nvn_pool_table_upsert(&tab, &pVirt1, 0x300000000ull, 0x80000, 0x2a1);
    CHECK(nvn_pool_table_flags_at(&tab, 0x300010000ull, 0x1000, NULL) == 0x2a1);
    // MapVirt2 onto second half of pPhys with CPU_CACHED
    nvn_pool_table_upsert(&tab, &pVirt2, 0x300080000ull, 0x80000, 0x224);
    CHECK(nvn_pool_table_flags_at(&tab, 0x300090000ull, 0x1000, NULL) == 0x224);
    // Query spanning pVirt1..pVirt2 must return 0 (NOT fall back to pPhys 0x189!)
    CHECK(nvn_pool_table_flags_at(&tab, 0x30007F000ull, 0x2000, NULL) == 0);

    // Remap pVirt1 to new address; old address reverts to pPhys (0x189), new address returns 0x2a1
    nvn_pool_table_upsert(&tab, &pVirt1, 0x400000000ull, 0x80000, 0x2a1);
    CHECK(nvn_pool_table_flags_at(&tab, 0x300010000ull, 0x1000, NULL) == 0x189);
    CHECK(nvn_pool_table_flags_at(&tab, 0x400010000ull, 0x1000, NULL) == 0x2a1);

    // 5. Overlapping non-physical pools with conflicting vs identical flags
    nvn_pool_table_upsert(&tab, &pOvl1, 0x500000, 0x20000, 0x21);
    nvn_pool_table_upsert(&tab, &pOvl2, 0x510000, 0x20000, 0x24);
    CHECK(nvn_pool_table_flags_at(&tab, 0x500000, 0x10000, NULL) == 0x21);
    CHECK(nvn_pool_table_flags_at(&tab, 0x520000, 0x10000, NULL) == 0x24);
    CHECK(nvn_pool_table_flags_at(&tab, 0x510000, 0x10000, NULL) == 0);  // conflicting overlap
    CHECK(nvn_pool_table_flags_at(&tab, 0x508000, 0x10000, NULL) == 0);  // partially overlaps pOvl2
    nvn_pool_table_upsert(&tab, &pOvl2, 0x500000, 0x20000, 0x21);       // identical range & flags
    CHECK(nvn_pool_table_flags_at(&tab, 0x500000, 0x20000, NULL) == 0x21);

    // 6. Finalize / Remove
    nvn_pool_table_remove(&tab, &pA);
    CHECK(nvn_pool_table_flags_at(&tab, 0x10000, 0x1000, NULL) == 0);
    nvn_pool_table_remove(&tab, &pOvl2);
    CHECK(nvn_pool_table_flags_at(&tab, 0x500000, 0x20000, NULL) == 0x21);

    nvn_pool_table_clear(&tab);
    CHECK(nvn_pool_table_flags_at(&tab, 0x20000, 0x1000, NULL) == 0);

    // 7. Multi-thread stress test
    _Atomic int stop = 0;
    pthread_t writers[2], readers[4];
    StressArg wargs[2] = {{&tab, &stop, 0}, {&tab, &stop, 1}};
    StressArg rargs[4] = {{&tab, &stop, 0}, {&tab, &stop, 1}, {&tab, &stop, 2}, {&tab, &stop, 3}};
    for (int i = 0; i < 4; i++) CHECK(pthread_create(&readers[i], NULL, stress_reader, &rargs[i]) == 0);
    for (int i = 0; i < 2; i++) CHECK(pthread_create(&writers[i], NULL, stress_writer, &wargs[i]) == 0);
    for (int i = 0; i < 2; i++) pthread_join(writers[i], NULL);
    atomic_store_explicit(&stop, 1, memory_order_release);
    for (int i = 0; i < 4; i++) pthread_join(readers[i], NULL);

    nvn_pool_table_destroy(&tab);
    printf("test_nvn_pool_table: PASS\n");
    return 0;
}
