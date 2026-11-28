// Host unit and stress tests for runtime/nvn/tex_pool_watch.h.
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nvn/tex_pool_watch.h"

#define CHECK(expr)                                                                                 \
    do {                                                                                            \
        if (!(expr)) {                                                                              \
            fprintf(stderr, "FAIL at %s:%d: %s\n", __FILE__, __LINE__, #expr);                      \
            return 1;                                                                               \
        }                                                                                           \
    } while (0)

enum {
    TEST_NPAGES = 256,
    TEST_NCHUNKS = (TEST_NPAGES + TEX_POOL_CHUNK_PAGES - 1u) >> TEX_POOL_CHUNK_SHIFT,
    TEST_PAGE_SZ = 4096,
    TEST_GPU_BASE = 16,
    TEST_GPU_TOTAL = TEST_GPU_BASE + TEST_NPAGES,
};
static const uint64_t TEST_HEAP_BASE = 0x100000000ull;
static const uint64_t TEST_HEAP_MAX = (uint64_t)TEST_NPAGES * TEST_PAGE_SZ;

typedef struct {
    TexPoolSeqTracker *tr;
    _Atomic uint32_t *page_gen;
    _Atomic uint32_t *chunk_gen;
    _Atomic int *stop;
    uint64_t page;
} StressWriterArg;

static void *stress_writer(void *arg) {
    StressWriterArg *a = (StressWriterArg *)arg;
    for (int i = 0; i < 20000 && !atomic_load_explicit(a->stop, memory_order_acquire); i++) {
        tex_pool_write_mark(a->tr, a->page_gen, a->chunk_gen, TEST_NPAGES, a->page, a->page + 1);
    }
    return NULL;
}

int main(void) {
    TexPoolSeqTracker tr = TEX_POOL_SEQ_INIT;
    _Atomic uint32_t page_gen[TEST_NPAGES];
    _Atomic uint32_t chunk_gen[TEST_NCHUNKS];
    uint8_t page_gpu[TEST_GPU_TOTAL];
    memset((void *)page_gen, 0, sizeof page_gen);
    memset((void *)chunk_gen, 0, sizeof chunk_gen);
    memset(page_gpu, 0, sizeof page_gpu);

    const uint64_t tex_addr = TEST_HEAP_BASE + 10u * TEST_PAGE_SZ;
    const uint64_t tex_size = 4u * TEST_PAGE_SZ;  // heap pages [10, 14)
    uint32_t now = 0;
    bool noaccess = false;

    // 1. since == 0 -> returns -1 (baseline forced) and sets *now to current seq (1)
    int r = tex_pool_pages_changed(&tr, page_gen, chunk_gen, TEST_NPAGES, page_gpu, TEST_GPU_BASE, TEST_GPU_TOTAL,
                                   TEST_HEAP_BASE, TEST_HEAP_MAX, TEST_PAGE_SZ,
                                   tex_addr, tex_size, 0u, &now,
                                   NVN_POOL_FLAG_CPU_NO_ACCESS, false, true, &noaccess);
    CHECK(r == TEX_POOL_WATCH_UNKNOWN);
    CHECK(now == 1u);
    CHECK(noaccess == true);

    // 2. seq == since -> returns 0 in O(1)
    uint32_t since = now;
    now = 0;
    r = tex_pool_pages_changed(&tr, page_gen, chunk_gen, TEST_NPAGES, page_gpu, TEST_GPU_BASE, TEST_GPU_TOTAL,
                               TEST_HEAP_BASE, TEST_HEAP_MAX, TEST_PAGE_SZ,
                               tex_addr, tex_size, since, &now,
                               NVN_POOL_FLAG_CPU_NO_ACCESS, false, true, &noaccess);
    CHECK(r == TEX_POOL_WATCH_CLEAN);
    CHECK(now == since);
    CHECK(noaccess == true);

    // 3. Adjacent non-overlapping dirty pages (pages 9 and 14) -> must return 0!
    uint32_t s_adj1 = tex_pool_write_mark(&tr, page_gen, chunk_gen, TEST_NPAGES, 9u, 10u);
    uint32_t s_adj2 = tex_pool_write_mark(&tr, page_gen, chunk_gen, TEST_NPAGES, 14u, 15u);
    CHECK(s_adj1 == 2u && s_adj2 == 3u);
    r = tex_pool_pages_changed(&tr, page_gen, chunk_gen, TEST_NPAGES, page_gpu, TEST_GPU_BASE, TEST_GPU_TOTAL,
                               TEST_HEAP_BASE, TEST_HEAP_MAX, TEST_PAGE_SZ,
                               tex_addr, tex_size, since, &now,
                               NVN_POOL_FLAG_CPU_NO_ACCESS, false, true, &noaccess);
    CHECK(r == TEX_POOL_WATCH_CLEAN);
    CHECK(now == s_adj2);
    since = now;

    // 4. Page dirty hit (page 12 inside [10, 14)) -> must return 1, then 0 once since catches up
    uint32_t s_hit = tex_pool_write_mark(&tr, page_gen, chunk_gen, TEST_NPAGES, 12u, 13u);
    CHECK(s_hit == 4u);
    r = tex_pool_pages_changed(&tr, page_gen, chunk_gen, TEST_NPAGES, page_gpu, TEST_GPU_BASE, TEST_GPU_TOTAL,
                               TEST_HEAP_BASE, TEST_HEAP_MAX, TEST_PAGE_SZ,
                               tex_addr, tex_size, since, &now,
                               NVN_POOL_FLAG_CPU_NO_ACCESS, false, true, &noaccess);
    CHECK(r == TEX_POOL_WATCH_DIRTY);
    CHECK(now == s_hit);
    since = now;
    r = tex_pool_pages_changed(&tr, page_gen, chunk_gen, TEST_NPAGES, page_gpu, TEST_GPU_BASE, TEST_GPU_TOTAL,
                               TEST_HEAP_BASE, TEST_HEAP_MAX, TEST_PAGE_SZ,
                               tex_addr, tex_size, since, &now,
                               NVN_POOL_FLAG_CPU_NO_ACCESS, false, true, NULL);
    CHECK(r == TEX_POOL_WATCH_CLEAN);
    CHECK(now == since);

    // 5. CPU_UNCACHED and unknown (0) pool flags -> must return -1
    r = tex_pool_pages_changed(&tr, page_gen, chunk_gen, TEST_NPAGES, page_gpu, TEST_GPU_BASE, TEST_GPU_TOTAL,
                               TEST_HEAP_BASE, TEST_HEAP_MAX, TEST_PAGE_SZ,
                               tex_addr, tex_size, since, &now,
                               NVN_POOL_FLAG_CPU_UNCACHED, true, true, &noaccess);
    CHECK(r == TEX_POOL_WATCH_UNKNOWN);
    CHECK(now == 0u);
    r = tex_pool_pages_changed(&tr, page_gen, chunk_gen, TEST_NPAGES, page_gpu, TEST_GPU_BASE, TEST_GPU_TOTAL,
                               TEST_HEAP_BASE, TEST_HEAP_MAX, TEST_PAGE_SZ,
                               tex_addr, tex_size, since, &now,
                               0u, true, true, &noaccess);
    CHECK(r == TEX_POOL_WATCH_UNKNOWN);
    CHECK(now == 0u);

    // 6. CPU_CACHED:
    //    - without observed flushes -> -1
    //    - linear 0x10 font safety fallback (allow_cached=false) -> -1 even when flushes observed
    //    - non-linear with flushes -> clean / dirty tracking works
    r = tex_pool_pages_changed(&tr, page_gen, chunk_gen, TEST_NPAGES, page_gpu, TEST_GPU_BASE, TEST_GPU_TOTAL,
                               TEST_HEAP_BASE, TEST_HEAP_MAX, TEST_PAGE_SZ,
                               tex_addr, tex_size, since, &now,
                               NVN_POOL_FLAG_CPU_CACHED, false, true, &noaccess);
    CHECK(r == TEX_POOL_WATCH_UNKNOWN);
    CHECK(now == 0u);

    r = tex_pool_pages_changed(&tr, page_gen, chunk_gen, TEST_NPAGES, page_gpu, TEST_GPU_BASE, TEST_GPU_TOTAL,
                               TEST_HEAP_BASE, TEST_HEAP_MAX, TEST_PAGE_SZ,
                               tex_addr, tex_size, since, &now,
                               NVN_POOL_FLAG_CPU_CACHED, true, false, &noaccess);
    CHECK(r == TEX_POOL_WATCH_UNKNOWN);
    CHECK(now == 0u);

    r = tex_pool_pages_changed(&tr, page_gen, chunk_gen, TEST_NPAGES, page_gpu, TEST_GPU_BASE, TEST_GPU_TOTAL,
                               TEST_HEAP_BASE, TEST_HEAP_MAX, TEST_PAGE_SZ,
                               tex_addr, tex_size, since, &now,
                               NVN_POOL_FLAG_CPU_CACHED, true, true, &noaccess);
    CHECK(r == TEX_POOL_WATCH_CLEAN);
    CHECK(noaccess == false);
    CHECK(now == since);

    uint32_t s_cached = tex_pool_write_mark(&tr, page_gen, chunk_gen, TEST_NPAGES, 10u, 11u);
    r = tex_pool_pages_changed(&tr, page_gen, chunk_gen, TEST_NPAGES, page_gpu, TEST_GPU_BASE, TEST_GPU_TOTAL,
                               TEST_HEAP_BASE, TEST_HEAP_MAX, TEST_PAGE_SZ,
                               tex_addr, tex_size, since, &now,
                               NVN_POOL_FLAG_CPU_CACHED, true, true, &noaccess);
    CHECK(r == TEX_POOL_WATCH_DIRTY);
    CHECK(noaccess == false);
    CHECK(now == s_cached);
    since = now;

    // 7. GPU-written page inside texture range -> must return -1 even on CPU_NO_ACCESS
    page_gpu[TEST_GPU_BASE + 11u] = 1u;
    r = tex_pool_pages_changed(&tr, page_gen, chunk_gen, TEST_NPAGES, page_gpu, TEST_GPU_BASE, TEST_GPU_TOTAL,
                               TEST_HEAP_BASE, TEST_HEAP_MAX, TEST_PAGE_SZ,
                               tex_addr, tex_size, since, &now,
                               NVN_POOL_FLAG_CPU_NO_ACCESS, true, true, NULL);
    CHECK(r == TEX_POOL_WATCH_UNKNOWN);
    CHECK(now == 0u);
    page_gpu[TEST_GPU_BASE + 11u] = 0u;

    // 8. 31-bit wrap-around: 0x7FFFFFFE -> 0x7FFFFFFF -> 1 (never 0!)
    atomic_store_explicit(&tr.alloc, 0x7FFFFFFEu, memory_order_relaxed);
    atomic_store_explicit(&tr.seq, 0x7FFFFFFEu, memory_order_relaxed);
    for (int i = 0; i < TEST_NPAGES; i++) atomic_store_explicit(&page_gen[i], 0u, memory_order_relaxed);
    for (int i = 0; i < TEST_NCHUNKS; i++) atomic_store_explicit(&chunk_gen[i], 0u, memory_order_relaxed);
    since = 0x7FFFFFFEu;

    uint32_t s_max = tex_pool_write_mark(&tr, page_gen, chunk_gen, TEST_NPAGES, 20u, 21u);
    CHECK(s_max == 0x7FFFFFFFu);
    uint32_t s_wrap = tex_pool_write_mark(&tr, page_gen, chunk_gen, TEST_NPAGES, 13u, 14u);
    CHECK(s_wrap == 1u);
    CHECK(tex_pool_seq_is_newer(1u, 0x7FFFFFFEu) == true);
    CHECK(tex_pool_seq_is_newer(1u, 0x7FFFFFFFu) == true);
    CHECK(tex_pool_seq_is_newer(0x7FFFFFFFu, 1u) == false);
    CHECK(tex_pool_seq_is_newer(0x7FFFFFFEu, 0x7FFFFFFEu) == false);

    r = tex_pool_pages_changed(&tr, page_gen, chunk_gen, TEST_NPAGES, page_gpu, TEST_GPU_BASE, TEST_GPU_TOTAL,
                               TEST_HEAP_BASE, TEST_HEAP_MAX, TEST_PAGE_SZ,
                               tex_addr, tex_size, since, &now,
                               NVN_POOL_FLAG_CPU_NO_ACCESS, true, true, NULL);
    CHECK(r == TEX_POOL_WATCH_DIRTY);
    CHECK(now == 1u);
    since = now;

    // Also ensure page 20 (stamped at 0x7FFFFFFF before wrap) is NOT falsely newer than since=1
    r = tex_pool_pages_changed(&tr, page_gen, chunk_gen, TEST_NPAGES, page_gpu, TEST_GPU_BASE, TEST_GPU_TOTAL,
                               TEST_HEAP_BASE, TEST_HEAP_MAX, TEST_PAGE_SZ,
                               TEST_HEAP_BASE + 20u * TEST_PAGE_SZ, TEST_PAGE_SZ, since, &now,
                               NVN_POOL_FLAG_CPU_NO_ACCESS, true, true, NULL);
    CHECK(r == TEX_POOL_WATCH_CLEAN);
    CHECK(now == 1u);

    // 9. Multi-chunk 256 KB coarse summary test: span [60..196), dirty page 200 in chunk 3 (outside [60..196)),
    //    then dirty page 140 in chunk 2 (inside [60..196)).
    const uint64_t big_addr = TEST_HEAP_BASE + 60u * TEST_PAGE_SZ;
    const uint64_t big_size = 136u * TEST_PAGE_SZ;
    uint32_t s_c3 = tex_pool_write_mark(&tr, page_gen, chunk_gen, TEST_NPAGES, 200u, 201u);
    r = tex_pool_pages_changed(&tr, page_gen, chunk_gen, TEST_NPAGES, page_gpu, TEST_GPU_BASE, TEST_GPU_TOTAL,
                               TEST_HEAP_BASE, TEST_HEAP_MAX, TEST_PAGE_SZ,
                               big_addr, big_size, since, &now,
                               NVN_POOL_FLAG_CPU_NO_ACCESS, true, true, NULL);
    CHECK(r == TEX_POOL_WATCH_CLEAN);
    CHECK(now == s_c3);
    since = now;
    uint32_t s_c2 = tex_pool_write_mark(&tr, page_gen, chunk_gen, TEST_NPAGES, 140u, 141u);
    r = tex_pool_pages_changed(&tr, page_gen, chunk_gen, TEST_NPAGES, page_gpu, TEST_GPU_BASE, TEST_GPU_TOTAL,
                               TEST_HEAP_BASE, TEST_HEAP_MAX, TEST_PAGE_SZ,
                               big_addr, big_size, since, &now,
                               NVN_POOL_FLAG_CPU_NO_ACCESS, true, true, NULL);
    CHECK(r == TEX_POOL_WATCH_DIRTY);
    CHECK(now == s_c2);
    since = now;

    // 10. Out-of-bounds / overflow guards
    CHECK(tex_pool_pages_changed(&tr, page_gen, chunk_gen, TEST_NPAGES, page_gpu, TEST_GPU_BASE, TEST_GPU_TOTAL,
                                 TEST_HEAP_BASE, TEST_HEAP_MAX, TEST_PAGE_SZ,
                                 TEST_HEAP_BASE - TEST_PAGE_SZ, TEST_PAGE_SZ, since, &now,
                                 NVN_POOL_FLAG_CPU_NO_ACCESS, true, true, NULL) == TEX_POOL_WATCH_UNKNOWN);
    CHECK(tex_pool_pages_changed(&tr, page_gen, chunk_gen, TEST_NPAGES, page_gpu, TEST_GPU_BASE, TEST_GPU_TOTAL,
                                 TEST_HEAP_BASE, TEST_HEAP_MAX, TEST_PAGE_SZ,
                                 TEST_HEAP_BASE + TEST_HEAP_MAX - TEST_PAGE_SZ, TEST_PAGE_SZ * 2u, since, &now,
                                 NVN_POOL_FLAG_CPU_NO_ACCESS, true, true, NULL) == TEX_POOL_WATCH_UNKNOWN);

    // 11. Concurrent writer/reader stress test across wrap boundary
    atomic_store_explicit(&tr.alloc, 0x7FFFE000u, memory_order_relaxed);
    atomic_store_explicit(&tr.seq, 0x7FFFE000u, memory_order_relaxed);
    for (int i = 0; i < TEST_NPAGES; i++) atomic_store_explicit(&page_gen[i], 0u, memory_order_relaxed);
    for (int i = 0; i < TEST_NCHUNKS; i++) atomic_store_explicit(&chunk_gen[i], 0u, memory_order_relaxed);
    _Atomic int stop = 0;
    pthread_t w0, w1;
    StressWriterArg a0 = {&tr, page_gen, chunk_gen, &stop, 10u};
    StressWriterArg a1 = {&tr, page_gen, chunk_gen, &stop, 30u};
    CHECK(pthread_create(&w0, NULL, stress_writer, &a0) == 0);
    CHECK(pthread_create(&w1, NULL, stress_writer, &a1) == 0);
    since = 0x7FFFE000u;
    for (int iter = 0; iter < 5000; iter++) {
        uint32_t n = 0;
        int cr = tex_pool_pages_changed(&tr, page_gen, chunk_gen, TEST_NPAGES, page_gpu, TEST_GPU_BASE, TEST_GPU_TOTAL,
                                        TEST_HEAP_BASE, TEST_HEAP_MAX, TEST_PAGE_SZ,
                                        tex_addr, tex_size, since, &n,
                                        NVN_POOL_FLAG_CPU_NO_ACCESS, true, true, NULL);
        CHECK(cr == TEX_POOL_WATCH_CLEAN || cr == TEX_POOL_WATCH_DIRTY);
        if (n != 0u) since = n;
    }
    atomic_store_explicit(&stop, 1, memory_order_release);
    pthread_join(w0, NULL);
    pthread_join(w1, NULL);

    printf("test_tex_pool_watch: PASS\n");
    return 0;
}
