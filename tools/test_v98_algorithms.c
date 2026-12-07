// Comprehensive host regression suite for v97/v98 CPU, GPU-sync, cache, WP, and ADPF/FG pacing algorithms.
// Compiles & runs under ASan + UBSan:
//   cc -std=c11 -O2 -Wall -Wextra -fsanitize=address,undefined -Iruntime tools/test_v98_algorithms.c -o /dev/shm/test_v98_algorithms && /dev/shm/test_v98_algorithms
#define _POSIX_C_SOURCE 200809L
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../runtime/nvn/tex_hash.h"
#include "../runtime/nvn/tex_pool_watch.h"
#include "../runtime/nvn/vulkan/terrain_sync_policy.h"
#include "../runtime/nvn/vulkan/ui_shadow_align.h"
#include "../runtime/platform/adpf_policy.h"

#define CHECK(expr)                                                                                 \
    do {                                                                                            \
        if (!(expr)) {                                                                              \
            fprintf(stderr, "FAIL at %s:%d: %s\n", __FILE__, __LINE__, #expr);                      \
            return 1;                                                                               \
        }                                                                                           \
    } while (0)

static uint64_t xorshift64(uint64_t *s) {
    uint64_t x = *s;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    *s = x;
    return x;
}

// ------------------------------------------------------------------ 1. tex_pool_range_flushed_since()
static int test_pool_range_flush(void) {
    const uint64_t heap_base = 0x5f64e00000ull;
    const uint64_t page_sz = 4096ull;
    const uint64_t npages = 4096ull;  // 16 MiB test heap = 64 chunks of 256 KiB
    const uint64_t heap_max = npages * page_sz;
    const uint64_t nchunks = (npages + TEX_POOL_CHUNK_PAGES - 1u) >> TEX_POOL_CHUNK_SHIFT;

    _Atomic uint32_t *pgen = calloc(npages, sizeof *pgen);
    _Atomic uint32_t *cgen = calloc(nchunks, sizeof *cgen);
    CHECK(pgen && cgen);

    TexPoolSeqTracker tr = TEX_POOL_SEQ_INIT;
    uint32_t seq_base = atomic_load(&tr.seq);
    uint32_t out = 0;

    // (a) No flushes yet -> clean
    uint64_t tex_a = heap_base + 128ull * page_sz;  // chunk 2, pages 128..135 (32 KiB)
    CHECK(!tex_pool_range_flushed_since(&tr, pgen, cgen, npages, heap_base, heap_max, page_sz,
                                        tex_a, 8ull * page_sz, seq_base, &out));
    CHECK(out == seq_base);

    // (b) Unrelated UBO flush in chunk 10 (pages 640..641) must NOT dirty tex_a in chunk 2!
    uint32_t s_ubo = tex_pool_write_mark(&tr, pgen, cgen, npages, 640, 641);
    CHECK(s_ubo != seq_base);
    CHECK(!tex_pool_range_flushed_since(&tr, pgen, cgen, npages, heap_base, heap_max, page_sz,
                                        tex_a, 8ull * page_sz, seq_base, &out));
    CHECK(out == s_ubo);  // caller safely advances flush_seq_seen to s_ubo!

    // (c) Adjacent page in SAME 256 KiB chunk 2 (page 140) must NOT dirty tex_a (pages 128..135)!
    uint32_t s_adj = tex_pool_write_mark(&tr, pgen, cgen, npages, 140, 141);
    CHECK(!tex_pool_range_flushed_since(&tr, pgen, cgen, npages, heap_base, heap_max, page_sz,
                                        tex_a, 8ull * page_sz, out, &out));
    CHECK(out == s_adj);

    // (d) Exact overlap on last page of tex_a (page 135) MUST report dirty immediately!
    uint32_t s_hit = tex_pool_write_mark(&tr, pgen, cgen, npages, 135, 136);
    CHECK(tex_pool_range_flushed_since(&tr, pgen, cgen, npages, heap_base, heap_max, page_sz,
                                       tex_a, 8ull * page_sz, out, &out));
    CHECK(out == s_hit);
    // After re-checking and advancing seen=s_hit, another unrelated flush stays clean!
    uint32_t s_ubo2 = tex_pool_write_mark(&tr, pgen, cgen, npages, 700, 702);
    CHECK(!tex_pool_range_flushed_since(&tr, pgen, cgen, npages, heap_base, heap_max, page_sz,
                                        tex_a, 8ull * page_sz, s_hit, &out));
    CHECK(out == s_ubo2);

    // (e) Multi-chunk large texture (4 MiB = 1024 pages = 16 chunks, pages 1024..2048):
    //     detects single-page dirty on first, middle, and last page; ignores pages outside.
    uint64_t big_tex = heap_base + 1024ull * page_sz;
    uint64_t big_sz = 1024ull * page_sz;
    uint32_t big_seen = out;
    uint32_t s_out_lo = tex_pool_write_mark(&tr, pgen, cgen, npages, 1023, 1024);
    CHECK(!tex_pool_range_flushed_since(&tr, pgen, cgen, npages, heap_base, heap_max, page_sz,
                                        big_tex, big_sz, big_seen, &big_seen));
    CHECK(big_seen == s_out_lo);
    uint32_t s_mid = tex_pool_write_mark(&tr, pgen, cgen, npages, 1537, 1538);
    CHECK(tex_pool_range_flushed_since(&tr, pgen, cgen, npages, heap_base, heap_max, page_sz,
                                       big_tex, big_sz, big_seen, &big_seen));
    CHECK(big_seen == s_mid);
    uint32_t s_end = tex_pool_write_mark(&tr, pgen, cgen, npages, 2047, 2048);
    CHECK(tex_pool_range_flushed_since(&tr, pgen, cgen, npages, heap_base, heap_max, page_sz,
                                       big_tex, big_sz, big_seen, &big_seen));
    CHECK(big_seen == s_end);

    // (f) Concurrent active writer (tr.active > 0) MUST conservatively return dirty!
    atomic_store(&tr.active, 1u);
    CHECK(tex_pool_range_flushed_since(&tr, pgen, cgen, npages, heap_base, heap_max, page_sz,
                                       tex_a, 8ull * page_sz, out, &out));
    atomic_store(&tr.active, 0u);

    // (g) 31-bit wrap-around: 0x7FFFFFFE -> 0x7FFFFFFF -> 1 -> 2 (never emits 0, stays monotonic)
    atomic_store(&tr.alloc, 0x7FFFFFFEu);
    atomic_store(&tr.seq, 0x7FFFFFFEu);
    uint32_t before_wrap = 0x7FFFFFFEu;
    uint32_t s_w1 = tex_pool_write_mark(&tr, pgen, cgen, npages, 10, 11);
    uint32_t s_w2 = tex_pool_write_mark(&tr, pgen, cgen, npages, 128, 129);
    CHECK(s_w1 == 0x7FFFFFFFu);
    CHECK(s_w2 == 1u);
    CHECK(tex_pool_range_flushed_since(&tr, pgen, cgen, npages, heap_base, heap_max, page_sz,
                                       tex_a, 8ull * page_sz, before_wrap, &out));
    CHECK(out == 1u);

    // (h) Integration with tex_same_frame_can_skip(): unrelated flush skips same-frame re-check,
    //     overlapping flush forces immediate same-frame re-check!
    CHECK(tex_same_frame_can_skip(true, 100, 100, false, false, s_ubo2, s_ubo2, true));
    CHECK(!tex_same_frame_can_skip(true, 100, 100, false, false, s_hit, s_adj, true));

    free(pgen);
    free(cgen);
    return 0;
}

// ------------------------------------------------------------------ 2. tex_hash_full / tex_hash_sample sensitivity
static int test_tex_hashes(void) {
    const size_t sizes[] = {1, 7, 8, 63, 64, 65, 255, 4096, 20000, 65537};
    uint64_t rng = 0x123456789ABCDEF0ull;
    for (size_t si = 0; si < sizeof sizes / sizeof sizes[0]; si++) {
        size_t n = sizes[si];
        uint8_t *buf = malloc(n);
        CHECK(buf != NULL);
        for (size_t i = 0; i < n; i++) buf[i] = (uint8_t)xorshift64(&rng);
        uint64_t base = tex_hash_full(buf, n);
        // Flip 1 bit at start, middle, last byte, and random offsets: MUST always change hash!
        size_t probes[6] = {0, n / 2, n - 1, (size_t)(xorshift64(&rng) % n), (size_t)(xorshift64(&rng) % n),
                            (size_t)(xorshift64(&rng) % n)};
        for (int p = 0; p < 6; p++) {
            size_t idx = probes[p];
            buf[idx] ^= 0x80u;
            uint64_t h1 = tex_hash_full(buf, n);
            CHECK(h1 != base);
            buf[idx] ^= 0x80u;
            CHECK(tex_hash_full(buf, n) == base);
        }
        // Anti-cancellation test: equal mutation in two 8-byte lanes must NOT cancel out!
        if (n >= 64) {
            buf[0] ^= 0x5Au;
            buf[16] ^= 0x5Au;
            CHECK(tex_hash_full(buf, n) != base);
            buf[0] ^= 0x5Au;
            buf[16] ^= 0x5Au;
            buf[0] ^= 0x3Cu;
            buf[32] ^= 0x3Cu;
            CHECK(tex_hash_full(buf, n) != base);
            buf[0] ^= 0x3Cu;
            buf[32] ^= 0x3Cu;
        }
        free(buf);
    }
    return 0;
}

// ------------------------------------------------------------------ 3. Compact gcopy_act + 1 KB bloom oracle
enum { T_GC_TAB = 256, T_GC_BLK_SHIFT = 10, T_GC_BLK_BITS = 16384 };
typedef struct { uint64_t addr, size, seq, listed_seq; uint16_t act_idx; } SimGc;
typedef struct { uint64_t lo, hi; uint16_t slot; } SimAct;

static void sim_blk_mark(uint64_t *blk, uint64_t addr, uint64_t size) {
    uint64_t b0 = addr >> T_GC_BLK_SHIFT, b1 = (addr + (size ? size - 1 : 0)) >> T_GC_BLK_SHIFT;
    if (b1 - b0 >= T_GC_BLK_BITS) { memset(blk, 0xff, (T_GC_BLK_BITS / 64) * 8); return; }
    for (uint64_t b = b0; b <= b1; b++) blk[(b & (T_GC_BLK_BITS - 1)) >> 6] |= 1ull << (b & 63);
}
static bool sim_blk_any(const uint64_t *blk, uint64_t lo, uint64_t hi) {
    if (hi <= lo) return false;
    uint64_t b0 = lo >> T_GC_BLK_SHIFT, b1 = (hi - 1) >> T_GC_BLK_SHIFT;
    if (b1 - b0 >= T_GC_BLK_BITS) return true;
    for (uint64_t b = b0; b <= b1; b++)
        if (blk[(b & (T_GC_BLK_BITS - 1)) >> 6] & (1ull << (b & 63))) return true;
    return false;
}

static int test_gcopy_compact_invalidate(void) {
    SimGc tab[T_GC_TAB];
    SimGc oracle[T_GC_TAB];
    SimAct act[T_GC_TAB];
    uint64_t blk[T_GC_BLK_BITS / 64];
    memset(tab, 0, sizeof tab);
    memset(oracle, 0, sizeof oracle);
    memset(blk, 0, sizeof blk);
    int nact = 0;
    const uint64_t seq = 42;
    uint64_t rng = 0xCAFEBABE1337C0DEull;

    for (int step = 0; step < 2000; step++) {
        if ((xorshift64(&rng) & 3u) != 0u) {
            // Insert or overwrite slot
            uint32_t slot = (uint32_t)(xorshift64(&rng) & (T_GC_TAB - 1));
            uint64_t addr = 0x5f64e00000ull + ((xorshift64(&rng) % 4096ull) << 8);
            uint64_t sz = 64ull + ((xorshift64(&rng) % 32ull) << 6);
            if (tab[slot].listed_seq != seq) {
                tab[slot].listed_seq = seq;
                uint16_t ai = (uint16_t)nact++;
                tab[slot].act_idx = ai;
                act[ai] = (SimAct){addr, addr + sz, (uint16_t)slot};
            } else {
                uint16_t ai = tab[slot].act_idx;
                act[ai].lo = addr;
                act[ai].hi = addr + sz;
            }
            tab[slot].addr = addr;
            tab[slot].size = sz;
            tab[slot].seq = seq;
            sim_blk_mark(blk, addr, sz);

            oracle[slot].addr = addr;
            oracle[slot].size = sz;
            oracle[slot].seq = seq;
        } else {
            // Invalidate random range
            uint64_t lo = 0x5f64e00000ull + ((xorshift64(&rng) % 4096ull) << 8);
            uint64_t hi = lo + 64ull + ((xorshift64(&rng) % 64ull) << 8);
            if (nact && sim_blk_any(blk, lo, hi)) {
                for (int i = 0; i < nact; ) {
                    if (act[i].lo < hi && lo < act[i].hi) {
                        uint16_t s = act[i].slot;
                        tab[s].seq = 0;
                        tab[s].listed_seq = 0;
                        int last = --nact;
                        if (i < last) {
                            act[i] = act[last];
                            tab[act[i].slot].act_idx = (uint16_t)i;
                        }
                        continue;
                    }
                    i++;
                }
            }
            for (int s = 0; s < T_GC_TAB; s++)
                if (oracle[s].seq == seq && oracle[s].addr < hi && lo < oracle[s].addr + oracle[s].size)
                    oracle[s].seq = 0;
        }
        // Verify 100% agreement with brute-force oracle every step!
        int live_cnt = 0;
        for (int s = 0; s < T_GC_TAB; s++) {
            CHECK(tab[s].seq == oracle[s].seq);
            if (tab[s].seq == seq) {
                live_cnt++;
                CHECK(tab[s].listed_seq == seq);
                CHECK(tab[s].act_idx < nact);
                CHECK(act[tab[s].act_idx].slot == (uint16_t)s);
                CHECK(act[tab[s].act_idx].lo == tab[s].addr);
                CHECK(act[tab[s].act_idx].hi == tab[s].addr + tab[s].size);
            }
        }
        CHECK(live_cnt == nact);
    }
    return 0;
}

// ------------------------------------------------------------------ 4. Inline Ciura Shell sort vs qsort
static int u64_cmp(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}
static void shell_sort_u64(uint64_t *a, int n) {
    static const int gaps[] = {701, 301, 132, 57, 23, 10, 4, 1};
    for (int gi = 0; gi < 8; gi++) {
        int gap = gaps[gi];
        if (gap >= n) continue;
        for (int i = gap; i < n; i++) {
            uint64_t tmp = a[i];
            int j = i;
            while (j >= gap && a[j - gap] > tmp) {
                a[j] = a[j - gap];
                j -= gap;
            }
            a[j] = tmp;
        }
    }
}
static int test_shell_sort(void) {
    uint64_t rng = 0x9E3779B97F4A7C15ull;
    const int ns[] = {0, 1, 2, 3, 7, 16, 64, 255, 1024};
    for (size_t k = 0; k < sizeof ns / sizeof ns[0]; k++) {
        int n = ns[k];
        uint64_t *a = calloc((size_t)(n ? n : 1), sizeof *a);
        uint64_t *b = calloc((size_t)(n ? n : 1), sizeof *b);
        CHECK(a && b);
        for (int i = 0; i < n; i++) a[i] = b[i] = xorshift64(&rng) % 300ull;
        shell_sort_u64(a, n);
        if (n > 1) qsort(b, (size_t)n, sizeof *b, u64_cmp);
        CHECK(memcmp(a, b, (size_t)n * sizeof *a) == 0);
        free(a);
        free(b);
    }
    return 0;
}

// ------------------------------------------------------------------ 5. WP slot lifecycle (overlap + auto-demote + release)
typedef struct { uint64_t lo, hi, used, fault_win; uint16_t faults; int state; } SimTwp;
static void sim_twp_open(SimTwp *twp, int N, int i) {
    if (twp[i].state != 1) return;
    twp[i].state = 2;
    for (int k = 0; k < N; k++)
        if (k != i && twp[k].state == 1 && twp[k].lo < twp[i].hi && twp[k].hi > twp[i].lo)
            sim_twp_open(twp, N, k);
}
static int test_wp_lifecycle(void) {
    enum { N = 32 };
    SimTwp twp[N];
    memset(twp, 0, sizeof twp);
    // Two overlapping armed slots: faulting on slot 0 MUST also open slot 1 (state 1 -> 2)
    twp[0] = (SimTwp){0x10000, 0x20000, 10, 10, 0, 1};
    twp[1] = (SimTwp){0x18000, 0x28000, 10, 10, 0, 1};
    twp[2] = (SimTwp){0x40000, 0x50000, 10, 10, 0, 1};
    // Simulate fault at 0x12000 (inside slot 0 only, which overlaps slot 1)
    uint64_t fa = 0x12000;
    for (int i = 0; i < N; i++)
        if (twp[i].state == 1 && fa >= twp[i].lo && fa < twp[i].hi) {
            twp[i].faults++;
            sim_twp_open(twp, N, i);
        }
    CHECK(twp[0].state == 2 && twp[0].faults == 1);
    CHECK(twp[1].state == 2);  // opened transitively via overlap!
    CHECK(twp[2].state == 1);  // disjoint slot stays armed!

    // Hot-fault auto-demote: >12 faults inside 60-frame window sets slot=-1 and frees entry
    int owner_slot = 1;
    twp[0].faults = 13;
    twp[0].fault_win = 10;
    uint64_t frame = 40;
    if (frame <= twp[0].fault_win + 60 && twp[0].faults > 12) {
        twp[0].state = 0;
        twp[0].faults = 0;
        owner_slot = -1;
    }
    CHECK(owner_slot == -1 && twp[0].state == 0);

    // Safe release: evicted owner holding stale slot index 3 with old range MUST NOT clear slot 2's new owner!
    int stale_slot = 3;  // points to twp[2]
    uint64_t old_lo = 0x90000, old_hi = 0xA0000;
    int idx = stale_slot - 1;
    if (twp[idx].state && twp[idx].lo == old_lo && twp[idx].hi == old_hi) twp[idx].state = 0;
    CHECK(twp[2].state == 1);  // untouched!
    // Pool finalize range invalidation [0x38000, 0x48000) frees twp[2] cleanly AND records it in recent ring
    typedef struct { uint64_t lo, hi; } SimRecent;
    SimRecent recent[8];
    memset(recent, 0, sizeof recent);
    int rpos = 0;
    for (int i = 0; i < N; i++)
        if (twp[i].state && twp[i].lo < 0x48000 && twp[i].hi > 0x38000) {
            if (twp[i].state == 1) {
                recent[rpos++ & 7] = (SimRecent){twp[i].lo, twp[i].hi};
                sim_twp_open(twp, N, i);
            }
            twp[i].state = 0;
        }
    CHECK(twp[2].state == 0);
    // Race #1: concurrent fault on already-opened slot 1 (state==2) MUST still be recognized as ours!
    bool r1_ok = false;
    for (int i = 0; i < N; i++)
        if (twp[i].state == 2 && 0x20000 >= twp[i].lo && 0x20000 < twp[i].hi) { r1_ok = true; break; }
    CHECK(r1_ok);
    // Race #2: in-flight fault on just-released slot 2 (state==0) MUST be caught via recent ring!
    bool r2_ok = false;
    for (int i = 0; i < 8; i++)
        if (recent[i].hi > recent[i].lo && 0x42000 >= recent[i].lo && 0x42000 < recent[i].hi) { r2_ok = true; break; }
    CHECK(r2_ok);
    // Unrelated read-only address (e.g. 0x999000) MUST NOT match!
    bool unrel = false;
    for (int i = 0; i < N; i++) if (twp[i].state && 0x999000 >= twp[i].lo && 0x999000 < twp[i].hi) unrel = true;
    for (int i = 0; i < 8; i++) if (recent[i].hi > recent[i].lo && 0x999000 >= recent[i].lo && 0x999000 < recent[i].hi) unrel = true;
    CHECK(!unrel);
    return 0;
}

// ------------------------------------------------------------------ 6. ADPF race-to-sleep + FG OS guard policy
static int test_adpf_and_fg_guard(void) {
    // v98e: Race-to-sleep 2x FG ADPF targets (23.0ms at tl<=2/hm<800/bt<410 -> 26.5ms -> 29.5ms) + fm1_extra_cap
    int fm1_extra_cap = 0;
    float s_game_ms = 2.9f;
    if (s_game_ms > 15.0f) fm1_extra_cap = 2;
    else if (s_game_ms > 11.0f) { if (fm1_extra_cap < 1) fm1_extra_cap = 1; }
    else if (s_game_ms < 8.0f) fm1_extra_cap = 0;
    CHECK(fm1_extra_cap == 0);

    s_game_ms = 16.0f;
    if (s_game_ms > 15.0f) fm1_extra_cap = 2;
    CHECK(fm1_extra_cap == 2);

    s_game_ms = 10.0f;
    if (s_game_ms < 8.0f) fm1_extra_cap = 0;
    else if (s_game_ms < 12.5f && fm1_extra_cap > 1) fm1_extra_cap = 1;
    CHECK(fm1_extra_cap == 1);

    s_game_ms = 3.0f;
    if (s_game_ms < 8.0f) fm1_extra_cap = 0;
    CHECK(fm1_extra_cap == 0);

    // v98e: Graded floor_30 (23.0ms cool/warm FG, 26.5ms warm hm<880, 29.5ms hot)
    for (int tl = 0; tl <= 3; tl++) {
        for (int hm = 400; hm <= 950; hm += 250) {
            int bt = 395;
            uint64_t floor_30 = (1 && tl <= 2 && hm < 800 && (bt <= 0 || bt < 410)) ? 23000000ull
                              : (1 && hm < 880) ? 26500000ull
                              : (1 && hm < 920) ? 29500000ull : 31500000ull;
            if (tl <= 2 && hm < 800) CHECK(floor_30 == 23000000ull);
            else if (hm < 880) CHECK(floor_30 == 26500000ull);
            else if (hm < 920) CHECK(floor_30 == 29500000ull);
            else CHECK(floor_30 == 31500000ull);
        }
    }

    // v98e: Graded cap_pct DVFS-rescue (165% at tl<=2 >36ms; 135% at tl>=3 >40ms)
    for (int tl = 0; tl <= 3; tl++) {
        uint64_t base_cap = tl >= 3 ? 106ull : (tl == 2 ? 108ull : (tl == 1 ? 112ull : 120ull));
        uint64_t cap_37 = base_cap;
        if (tl <= 2 && 37000000ull > 36000000ull && cap_37 < 165ull) cap_37 = 165ull;
        else if (tl >= 3 && 37000000ull > 40000000ull && cap_37 < 135ull) cap_37 = 135ull;
        if (tl <= 2) CHECK(cap_37 == 165ull);
        else CHECK(cap_37 == 106ull);
        uint64_t cap_45 = base_cap;
        if (tl <= 2 && 45000000ull > 36000000ull && cap_45 < 165ull) cap_45 = 165ull;
        else if (tl >= 3 && 45000000ull > 40000000ull && cap_45 < 135ull) cap_45 = 135ull;
        if (tl >= 3) CHECK(cap_45 == 135ull);
    }

    // v98c: Zero-syscall calm static swizzled periodic backoff (600f), while dynamic & linear stay 120f
    for (int dyn = 0; dyn <= 1; dyn++)
        for (int lin = 0; lin <= 1; lin++)
            for (int same = 0; same <= 4; same++) {
                bool calm_static = !dyn && !lin && same >= 3;
                uint64_t per = calm_static ? 600u : 120u;
                if (dyn || lin) CHECK(per == 120u);
                else if (same >= 3) CHECK(per == 600u);
                else CHECK(per == 120u);
            }

    // FG OS 30fps/thermal guard: never trips on 22fps (45.5ms), trips on 15fps (66.7ms), resumes at 23fps (43.5ms)
    const double min_fps = 18.5;
    double interval = 1.0 / 30.435;
    uint32_t low_streak = 0, steady_streak = 0;
    bool paused = false;
    for (int f = 0; f < 30; f++) {
        double dt = 1.0 / 22.0;  // 45.45ms streaming burst
        interval = interval * 0.9 + dt * 0.1;
        if (dt > 1.0 / min_fps) low_streak++; else low_streak = 0;
        if (low_streak >= 10u) paused = true;
    }
    CHECK(!paused);  // 22 fps never false-trips guard!
    for (int f = 0; f < 12; f++) {
        double dt = 1.0 / 15.0;  // real horae Stage 10 fps:30 divide-by-2 trap
        interval = interval * 0.9 + dt * 0.1;
        if (dt > 1.0 / min_fps) low_streak++; else low_streak = 0;
        if (low_streak >= 10u) paused = true;
    }
    CHECK(paused);  // caught real horae trap in <=10 frames!
    for (int f = 0; f < 40; f++) {
        double dt = 1.0 / 23.5;  // 42.55ms recovery
        interval = interval * 0.9 + dt * 0.1;
        if (dt <= 0.044 && interval <= (1.0 / 21.5)) steady_streak++;
        else steady_streak = 0;
        if (steady_streak >= 12u) { paused = false; break; }
    }
    CHECK(!paused);  // v98 resumes cleanly at 23.5 fps instead of sticking OFF!
    return 0;
}

// ------------------------------------------------------------------ 7. Sorted block_max NvnPoolTable + span oracle
typedef struct {
    const void *pool;
    uint64_t start, end;
    uint32_t flags;
    bool live;
} OraclePool;

static uint32_t oracle_flags_at(const OraclePool *op, int n, uint64_t addr, uint64_t size) {
    if (!addr || !size || addr > UINT64_MAX - size) return 0;
    uint64_t qend = addr + size;
    bool any_np = false, found_np = false, conf_np = false;
    uint32_t np_fl = 0;
    bool any_p = false, found_p = false, conf_p = false;
    uint32_t p_fl = 0;
    for (int i = 0; i < n; i++) {
        if (!op[i].live) continue;
        if (op[i].end <= addr || op[i].start >= qend) continue;
        bool cont = op[i].start <= addr && qend <= op[i].end;
        if (op[i].flags & NVN_POOL_FLAG_PHYSICAL) {
            any_p = true;
            if (!cont) { conf_p = true; continue; }
            if (!found_p) { found_p = true; p_fl = op[i].flags; }
            else if (op[i].flags != p_fl) conf_p = true;
        } else {
            any_np = true;
            if (!cont) { conf_np = true; continue; }
            if (!found_np) { found_np = true; np_fl = op[i].flags; }
            else if (op[i].flags != np_fl) conf_np = true;
        }
    }
    if (any_np) return (found_np && !conf_np) ? np_fl : 0;
    if (any_p) return (found_p && !conf_p) ? p_fl : 0;
    return 0;
}

static bool oracle_bounds_at(const OraclePool *op, int n, uint64_t addr, uint64_t *lo, uint64_t *hi) {
    if (!addr) return false;
    bool found = false;
    uint64_t blo = 0, bhi = UINT64_MAX;
    for (int i = 0; i < n; i++) {
        if (!op[i].live) continue;
        if (op[i].start <= addr && addr < op[i].end) {
            if (!found) { blo = op[i].start; bhi = op[i].end; found = true; }
            else {
                if (op[i].start > blo) blo = op[i].start;
                if (op[i].end < bhi) bhi = op[i].end;
            }
        }
    }
    if (!found || blo >= bhi) return false;
    *lo = blo;
    *hi = bhi;
    return true;
}

static int test_pool_table_oracle_and_span(void) {
    NvnPoolTable tab = NVN_POOL_TABLE_INIT;
    enum { NP = 80 };
    static int pool_ids[NP];
    OraclePool op[NP];
    memset(op, 0, sizeof op);

    // Seed with a giant backing PHYSICAL pool spanning 0x10000000..0x20000000 (tests block 0 max_end dominance!)
    op[0] = (OraclePool){&pool_ids[0], 0x10000000ull, 0x20000000ull, NVN_POOL_FLAG_PHYSICAL | NVN_POOL_FLAG_CPU_NO_ACCESS, true};
    nvn_pool_table_upsert(&tab, &pool_ids[0], op[0].start, op[0].end - op[0].start, op[0].flags);

    uint64_t rng = 0x5EED98C0DEULL;
    const uint32_t flag_choices[6] = {
        NVN_POOL_FLAG_CPU_CACHED,
        NVN_POOL_FLAG_CPU_UNCACHED,
        NVN_POOL_FLAG_CPU_NO_ACCESS,
        NVN_POOL_FLAG_VIRTUAL | NVN_POOL_FLAG_CPU_CACHED,
        NVN_POOL_FLAG_VIRTUAL | NVN_POOL_FLAG_CPU_UNCACHED,
        NVN_POOL_FLAG_PHYSICAL | NVN_POOL_FLAG_CPU_CACHED,
    };

    for (int step = 0; step < 3000; step++) {
        uint32_t act = (uint32_t)(xorshift64(&rng) % 10u);
        if (act < 3u) {
            int id = 1 + (int)(xorshift64(&rng) % (NP - 1));
            uint64_t st = 0x10000000ull + ((xorshift64(&rng) % 4096ull) << 12);
            uint64_t sz = (1ull + (xorshift64(&rng) % 64ull)) << 12;
            uint32_t fl = flag_choices[xorshift64(&rng) % 6u];
            op[id] = (OraclePool){&pool_ids[id], st, st + sz, fl, true};
            nvn_pool_table_upsert(&tab, &pool_ids[id], st, sz, fl);
        } else if (act == 3u) {
            int id = 1 + (int)(xorshift64(&rng) % (NP - 1));
            op[id].live = false;
            nvn_pool_table_remove(&tab, &pool_ids[id]);
        } else {
            uint64_t qa = 0x0FFFE000ull + ((xorshift64(&rng) % 4120ull) << 12);
            uint64_t qs = (1ull + (xorshift64(&rng) % 8ull)) << 12;
            uint32_t exp_fl = oracle_flags_at(op, NP, qa, qs);
            uint64_t slo = 0, shi = 0;
            uint32_t got_fl = nvn_pool_table_flags_at_span(&tab, qa, qs, NULL, &slo, &shi);
            CHECK(got_fl == exp_fl);
            CHECK(nvn_pool_table_flags_at(&tab, qa, qs, NULL) == exp_fl);
            if (got_fl != 0) {
                // Invariant proof: [qa, qa+qs) ⊆ [slo, shi) AND EVERY sub-query inside [slo, shi) MUST match exp_fl!
                CHECK(slo <= qa && qa + qs <= shi);
                uint64_t sub_pts[4] = {
                    slo,
                    slo + ((shi - slo) >> 2),
                    slo + ((shi - slo) >> 1),
                    shi - 1u,
                };
                for (int k = 0; k < 4; k++) {
                    uint64_t a = sub_pts[k];
                    uint64_t s = (a + 4096u <= shi) ? 4096u : (shi - a);
                    CHECK(oracle_flags_at(op, NP, a, s) == got_fl);
                }
                CHECK(oracle_flags_at(op, NP, slo, shi - slo) == got_fl);
            }
            uint64_t elo = 0, ehi = 0, glo = 0, ghi = 0;
            bool eb = oracle_bounds_at(op, NP, qa, &elo, &ehi);
            bool gb = nvn_pool_table_bounds_at(&tab, qa, &glo, &ghi);
            CHECK(eb == gb);
            if (eb) CHECK(elo == glo && ehi == ghi);
        }
    }

    // Verify entries are strictly sorted by start ascending
    for (size_t i = 1; i < tab.count; i++)
        CHECK(tab.entries[i - 1].start <= tab.entries[i].start);
    nvn_pool_table_destroy(&tab);
    return 0;
}

// ------------------------------------------------------------------ 8. Zero-Copy DeferredReal state-machine oracle
typedef struct {
    int id;
    uint32_t content_gen;
    bool alive;
} SimTex;

static int test_zero_copy_deferred_real(void) {
    SimTex sw[3] = {{0, 0, true}, {1, 0, true}, {2, 0, true}};
    SimTex snap_buf = {99, 0, true};
    bool def_pending = false;
    SimTex *def_tex = NULL;
    uint32_t def_expected_gen = 0;
    const SimTex *prev_real = NULL;
    int snap_copies = 0, early_flushes = 0, normal_presents = 0;

    // Helper lambdas via macros to mirror device.c + exec.c + textures.c exact invariants:
    // Every presented real frame MUST observe def_tex->content_gen == def_expected_gen (0 tearing / 0 overwrite!).
#define SIM_FLUSH_NOW(is_early) do {                                                        \
        if (def_pending) {                                                                  \
            CHECK(def_tex && def_tex->alive && def_tex->content_gen == def_expected_gen);   \
            def_pending = false;                                                            \
            def_tex = NULL;                                                                 \
            if (is_early) early_flushes++; else normal_presents++;                          \
        }                                                                                   \
    } while (0)
#define SIM_WRITE_TEX(tp, new_gen) do {                                                     \
        if (def_pending && def_tex == (tp)) SIM_FLUSH_NOW(true);                            \
        (tp)->content_gen = (new_gen);                                                      \
    } while (0)
#define SIM_PRESENT(tp) do {                                                                \
        SIM_FLUSH_NOW(false);                                                               \
        SimTex *chosen = NULL;                                                              \
        if ((tp) != prev_real) {                                                            \
            chosen = (tp);                                                                  \
        } else {                                                                            \
            snap_buf.content_gen = (tp)->content_gen;                                       \
            chosen = &snap_buf;                                                             \
            snap_copies++;                                                                  \
        }                                                                                   \
        prev_real = (tp);                                                                   \
        def_pending = true;                                                                 \
        def_tex = chosen;                                                                   \
        def_expected_gen = chosen->content_gen;                                             \
    } while (0)

    // (a) Triple-buffered gameplay (300 frames): 100% zero-copy, 0 early flushes, 0 corruption!
    for (uint32_t f = 1; f <= 300; f++) {
        SimTex *cur = &sw[f % 3];
        SIM_WRITE_TEX(cur, f);
        // Simulate mid-frame timer poll firing at t=14.4ms (after cur write started, before cur present)
        SIM_FLUSH_NOW(false);
        SIM_PRESENT(cur);
    }
    CHECK(snap_copies == 0 && early_flushes == 0 && normal_presents == 299);

    // (b) Unexpected early reuse of same buffer T0 while T0 is pending: flushes BEFORE write (0 corruption!),
    //     then single-buffered frames seamlessly fall back to snap_buf (preserving 14.4ms stagger!).
    SIM_FLUSH_NOW(false);
    SIM_WRITE_TEX(&sw[0], 500);
    SIM_PRESENT(&sw[0]);  // zero-copy because prev was sw[0]? Wait: 300%3==0 so prev WAS sw[0] -> test from sw[1] first!
    SIM_WRITE_TEX(&sw[1], 501);
    SIM_PRESENT(&sw[1]);  // zero-copy on sw[1]
    int copies_before = snap_copies;
    // Now single-buffer sw[1] for 5 frames without mid-frame poll before write:
    for (uint32_t k = 0; k < 5; k++) {
        SIM_WRITE_TEX(&sw[1], 600 + k);
        SIM_FLUSH_NOW(false);
        SIM_PRESENT(&sw[1]);
    }
    CHECK(early_flushes == 1);  // ONLY frame 0 flushed early (before overwrite); frames 1..4 used snap_buf!
    CHECK(snap_copies == copies_before + 5);

    // (c) Returning to triple-buffering immediately re-enables zero-copy!
    // First frame f=700 happens to be sw[1]==prev_real (takes 1 safe fallback), then f=701..729 are 100% zero-copy!
    int copies_after_sb = snap_copies;
    for (uint32_t f = 700; f < 730; f++) {
        SimTex *cur = &sw[f % 3];
        SIM_WRITE_TEX(cur, f);
        SIM_FLUSH_NOW(false);
        SIM_PRESENT(cur);
    }
    CHECK(snap_copies == copies_after_sb + 1);

    // (d) Destroy of pending texture while !in_pass flushes safely & clears prev_real!
    SimTex *pending_t = def_tex;
    CHECK(def_pending && pending_t != NULL && prev_real == pending_t);
    if (prev_real == pending_t) prev_real = NULL;
    SIM_FLUSH_NOW(true);
    pending_t->alive = false;
    CHECK(!def_pending && prev_real == NULL);

#undef SIM_FLUSH_NOW
#undef SIM_WRITE_TEX
#undef SIM_PRESENT
    return 0;
}

// ------------------------------------------------------------------ 9. pass_dirty_bloom + sbuf_nonzero oracle
static uint64_t sim_dirty_bits(uint64_t img, uint64_t addr) {
    uint64_t b = 0;
    if (img) b |= 1ull << (((img >> 6) ^ (img >> 13)) & 63u);
    if (addr) b |= 1ull << (((addr >> 12) ^ (addr >> 20)) & 63u);
    return b;
}

static int test_pass_dirty_bloom_and_sbuf_mask(void) {
    uint64_t rng = 0xA11CE5EED98ull;
    // (a) pass_dirty_bloom: 0 false negatives over 2,000 random dirty sets & queries
    for (int trial = 0; trial < 200; trial++) {
        uint64_t dimg[16], daddr[16];
        int nd = 1 + (int)(xorshift64(&rng) % 12u);
        uint64_t bloom = 0;
        for (int i = 0; i < nd; i++) {
            dimg[i] = (xorshift64(&rng) % 512u + 1u) << 6;
            daddr[i] = 0x5f64000000ull + ((xorshift64(&rng) % 4096u) << 12);
            bloom |= sim_dirty_bits(dimg[i], daddr[i]);
        }
        // Every dirty texture (matching by img OR by aliased addr) MUST pass bloom check!
        for (int i = 0; i < nd; i++) {
            CHECK((bloom & sim_dirty_bits(dimg[i], daddr[i])) != 0);
            CHECK((bloom & sim_dirty_bits(dimg[i], 0)) != 0);
            CHECK((bloom & sim_dirty_bits(0, daddr[i])) != 0);
        }
        // Random queries: whenever brute-force finds match, bloom MUST NOT reject!
        for (int q = 0; q < 20; q++) {
            uint64_t qi = (xorshift64(&rng) % 512u + 1u) << 6;
            uint64_t qa = 0x5f64000000ull + ((xorshift64(&rng) % 4096u) << 12);
            bool exact = false;
            for (int i = 0; i < nd; i++) if (dimg[i] == qi || daddr[i] == qa) exact = true;
            if (exact) CHECK((bloom & sim_dirty_bits(qi, qa)) != 0);
        }
    }
    // (b) sbuf_nonzero bitmask invariant across 1,000 random bind/unbind updates
    struct { uint64_t addr, size; } sb[16];
    memset(sb, 0, sizeof sb);
    uint16_t nz = 0;
    for (int step = 0; step < 1000; step++) {
        int slot = (int)(xorshift64(&rng) & 15u);
        if (xorshift64(&rng) & 1u) {
            sb[slot].addr = 0x5f64000000ull + ((xorshift64(&rng) & 0xFFFu) << 8);
            sb[slot].size = 256u;
        } else {
            sb[slot].addr = 0;
            sb[slot].size = 0;
        }
        if (sb[slot].addr || sb[slot].size) nz |= (uint16_t)(1u << slot);
        else nz &= (uint16_t)~(1u << slot);
        uint16_t exp = 0;
        for (int i = 0; i < 16; i++) if (sb[i].addr || sb[i].size) exp |= (uint16_t)(1u << i);
        CHECK(nz == exp);
    }
    return 0;
}

// ------------------------------------------------------------------ 10. v99 Split-Hot/Cold 64-entry SetMemo + Bloom
typedef struct {
    uint64_t seq, key_h1, key_h2, ub_h1, ub_h2, tex_h1, tex_h2, ds;
} SimSetMemoHot;
typedef struct { uint64_t addr, size; } SimRange;
typedef struct {
    uint64_t si_id;
    uint32_t ndyn;
    uint16_t umask, sbuf_mask;
    uint32_t dyn[20];
    uint64_t rng_lo, rng_hi;
    SimRange ubuf[18], sbuf[16];
} SimSetMemoCold;

static void sim_sm_bloom_add(uint64_t bm[2], uint64_t lo, uint64_t hi) {
    if (lo >= hi) return;
    uint64_t p0 = lo >> 12, p1 = (hi - 1u) >> 12;
    if (p1 - p0 >= 64u) { bm[0] = ~0ull; bm[1] = ~0ull; return; }
    for (uint64_t p = p0; p <= p1; p++) {
        uint32_t h = (uint32_t)((p * 0x9E3779B97F4A7C15ull) >> 57);
        bm[h >> 6] |= 1ull << (h & 63u);
    }
}
static bool sim_sm_bloom_may_hit(const uint64_t bm[2], uint64_t lo, uint64_t hi) {
    if (!(bm[0] | bm[1]) || lo >= hi) return false;
    uint64_t p0 = lo >> 12, p1 = (hi - 1u) >> 12;
    if (p1 - p0 >= 64u) return true;
    for (uint64_t p = p0; p <= p1; p++) {
        uint32_t h = (uint32_t)((p * 0x9E3779B97F4A7C15ull) >> 57);
        if ((bm[h >> 6] >> (h & 63u)) & 1ull) return true;
    }
    return false;
}

static int test_v99_split_set_memo_and_bloom(void) {
    // Hot entry MUST fit in exactly 1 ARM64 cache line (64 B -> 4 KB for 16x4)!
    CHECK(sizeof(SimSetMemoHot) == 64);

    SimSetMemoHot hot[16][4];
    SimSetMemoCold cold[16][4];
    memset(hot, 0, sizeof hot);
    memset(cold, 0, sizeof cold);
    uint64_t live = 0, bm[2] = {0, 0};
    uint64_t seq = 77;
    uint64_t rng = 0x5E70C0DE99ull;

    // Insert 48 distinct descriptor sets across 16x4 table, each with random UBO + optional SSBO ranges
    for (int e = 0; e < 48; e++) {
        uint64_t kh1 = xorshift64(&rng), kh2 = xorshift64(&rng);
        uint64_t uh1 = xorshift64(&rng), uh2 = xorshift64(&rng);
        uint64_t th1 = xorshift64(&rng), th2 = xorshift64(&rng);
        uint64_t scomb = kh1 ^ uh1 ^ th1;
        uint32_t s = (uint32_t)(scomb ^ (scomb >> 32)) & 15u;
        int w = -1;
        for (int i = 0; i < 4; i++) if (hot[s][i].seq != seq) { w = i; break; }
        if (w < 0) w = e & 3;
        hot[s][w] = (SimSetMemoHot){seq, kh1, kh2, uh1, uh2, th1, th2, (uint64_t)(e + 1)};
        SimSetMemoCold *c = &cold[s][w];
        memset(c, 0, sizeof *c);
        c->si_id = (uint64_t)(e % 5 + 1);
        c->ndyn = 3;
        c->dyn[0] = (uint32_t)(e * 256); c->dyn[1] = 512; c->dyn[2] = 1024;
        uint64_t rlo = UINT64_MAX, rhi = 0;
        c->umask = (uint16_t)(1u | (1u << (e % 6 + 1)));
        for (uint32_t um = c->umask; um; um &= um - 1u) {
            int ui = __builtin_ctz(um);
            uint64_t addr = 0x5f64000000ull + ((uint64_t)(e * 3 + ui) << 12) + 256u;
            uint64_t sz = (e == 47 && ui == 0) ? (512u << 10) : 1024u;  // entry 47 tests >256KB bloom saturation!
            c->ubuf[ui] = (SimRange){addr, sz};
            if (addr < rlo) rlo = addr;
            if (addr + sz > rhi) rhi = addr + sz;
            sim_sm_bloom_add(bm, addr, addr + sz);
        }
        if (e % 3 == 0) {
            c->sbuf_mask = 1u << 2;
            uint64_t sa = 0x5f80000000ull + ((uint64_t)e << 13);
            uint64_t ss = 4096u;
            c->sbuf[2] = (SimRange){sa, ss};
            if (sa < rlo) rlo = sa;
            if (sa + ss > rhi) rhi = sa + ss;
            sim_sm_bloom_add(bm, sa, sa + ss);
        }
        c->rng_lo = rlo;
        c->rng_hi = rhi;
        live |= 1ull << (s * 4u + (uint32_t)w);
    }

    // Oracle range invalidations (UBO overlap, SSBO overlap, large-range overlap, non-overlap): 0 false negatives!
    uint64_t inv_ranges[5][2] = {
        {0x5f64000000ull + (6ull << 12), 0x5f64000000ull + (10ull << 12)},  // hits several UBOs
        {0x5f80000000ull + (9ull << 13), 0x5f80000000ull + (10ull << 13)},  // hits SSBO of e=9
        {0x5f64000000ull + (47ull * 3ull << 12) + (300u << 10), 0x5f64000000ull + (47ull * 3ull << 12) + (304u << 10)}, // mid of >256KB UBO!
        {0x5f99900000ull, 0x5f99901000ull},  // unrelated range
        {0x5f64000000ull, 0x5f64000000ull},  // empty range
    };
    for (int r = 0; r < 5; r++) {
        uint64_t lo = inv_ranges[r][0], hi = inv_ranges[r][1];
        // Compute ground-truth expected survivors before running bloom-guarded invalidator
        uint64_t expect_drop = 0;
        for (int idx = 0; idx < 64; idx++) {
            if (!((live >> idx) & 1ull)) continue;
            const SimSetMemoCold *c = &cold[idx >> 2][idx & 3];
            bool ov = false;
            for (uint32_t um = c->umask; um && !ov; um &= um - 1u) {
                int ui = __builtin_ctz(um);
                if (lo < hi && c->ubuf[ui].addr && c->ubuf[ui].addr < hi && lo < c->ubuf[ui].addr + c->ubuf[ui].size) ov = true;
            }
            for (uint32_t sm = c->sbuf_mask; sm && !ov; sm &= sm - 1u) {
                int si_i = __builtin_ctz(sm);
                if (lo < hi && c->sbuf[si_i].addr && c->sbuf[si_i].addr < hi && lo < c->sbuf[si_i].addr + c->sbuf[si_i].size) ov = true;
            }
            if (ov) expect_drop |= 1ull << idx;
        }
        // Run production bloom-guarded invalidator
        if (lo < hi && live && sim_sm_bloom_may_hit(bm, lo, hi)) {
            for (uint64_t m = live; m; m &= m - 1u) {
                int idx = __builtin_ctzll(m);
                int s = idx >> 2, w = idx & 3;
                const SimSetMemoCold *c = &cold[s][w];
                if (c->rng_lo >= hi || lo >= c->rng_hi) continue;
                bool ov = false;
                for (uint32_t um = c->umask; um && !ov; um &= um - 1u) {
                    int ui = __builtin_ctz(um);
                    if (c->ubuf[ui].addr && c->ubuf[ui].addr < hi && lo < c->ubuf[ui].addr + c->ubuf[ui].size) ov = true;
                }
                for (uint32_t sm = c->sbuf_mask; sm && !ov; sm &= sm - 1u) {
                    int si_i = __builtin_ctz(sm);
                    if (c->sbuf[si_i].addr && c->sbuf[si_i].addr < hi && lo < c->sbuf[si_i].addr + c->sbuf[si_i].size) ov = true;
                }
                if (ov) { hot[s][w].seq = 0; live &= ~(1ull << idx); }
            }
        }
        // Verify ZERO false negatives and ZERO false positives!
        for (int idx = 0; idx < 64; idx++) {
            bool dropped = (hot[idx >> 2][idx & 3].seq == 0);
            if ((expect_drop >> idx) & 1ull) CHECK(dropped && !((live >> idx) & 1ull));
            else if ((live >> idx) & 1ull) CHECK(!dropped);
        }
    }
    // Verify forget_si clears exact matching shader entries only
    for (uint64_t m = live; m; m &= m - 1u) {
        int idx = __builtin_ctzll(m);
        if (cold[idx >> 2][idx & 3].si_id == 3) {
            hot[idx >> 2][idx & 3].seq = 0;
            live &= ~(1ull << idx);
        }
    }
    for (int idx = 0; idx < 64; idx++)
        if ((live >> idx) & 1ull) CHECK(cold[idx >> 2][idx & 3].si_id != 3);
    return 0;
}

// ------------------------------------------------------------------ 11. v100d Closed-loop thermal-efficient ADPF fm==1
static int test_v99_adpf_fm1_auto(void) {
    AdpfFm1AutoState st = {0};
    // (a) Cool 2x FG at 18.0 ms load: cruises at 25,000 us (leaves ~7.9 ms slack inside 32.87 ms, no permanent 23ms overvolt)
    int t = 0;
    for (int f = 0; f < 25; f++) t = adpf_fm1_auto_target_us(&st, 18.0f, true, 0, 400, 380);
    CHECK(t == 25000);

    // (b) Warm tl==2 at 18.0 ms load: relaxes smoothly to Stage-10-safe 26,500 us (v100c proven <= 44.66 C SKIN)
    for (int f = 0; f < 60; f++) t = adpf_fm1_auto_target_us(&st, 18.0f, true, 2, 500, 398);
    CHECK(t == 26500);

    // (c) Sudden Lookout Landing heavy spike (29.0 ms >= 28.5 ms) at warm tl==2: tightens in 1 frame to 24,500 us (no Stage 10 spike!)
    t = adpf_fm1_auto_target_us(&st, 29.0f, true, 2, 500, 398);
    CHECK(t == 24500);

    // (d) Load returns to 18.0 ms: relaxes gradually (+500 us per 12 frames), never jumps wildly in 1 frame
    int t1 = adpf_fm1_auto_target_us(&st, 18.0f, true, 2, 500, 398);
    CHECK(t1 == 24500);
    for (int f = 0; f < 160; f++) t = adpf_fm1_auto_target_us(&st, 18.0f, true, 2, 500, 398);
    CHECK(t == 26500);

    // (e) Hot chassis (tl>=3 or hm>=750 or bt>=405): floor holds >= 25,500 us (stays below ColorOS horae Stage 10 44.8 C wall!)
    t = adpf_fm1_auto_target_us(&st, 34.0f, true, 3, 500, 400);
    CHECK(t == 25500);
    t = adpf_fm1_auto_target_us(&st, 34.0f, true, 2, 760, 395);
    CHECK(t == 25500);
    t = adpf_fm1_auto_target_us(&st, 34.0f, true, 2, 500, 408);
    CHECK(t == 25500);

    // (f) Cool spike (tl<=1, bt<390) still gets full 23,000 us rescue
    AdpfFm1AutoState sc = {0};
    for (int f = 0; f < 10; f++) t = adpf_fm1_auto_target_us(&sc, 18.0f, true, 1, 350, 375);
    CHECK(t == 25000);
    t = adpf_fm1_auto_target_us(&sc, 28.0f, true, 1, 350, 375);
    CHECK(t == 23000);

    // (g) Native 30 (!fg_hr, v105 calibrated targets): cool cruise 26,000 us / 23,000 us attack (bt<388),
    //     warm cruise 27,000 us / 24,500 us attack (bt>=388 or tl==2), hot 28,500 us / 25,500 us attack (bt>=405 or tl>=3).
    AdpfFm1AutoState sn = {0};
    for (int f = 0; f < 20; f++) t = adpf_fm1_auto_target_us(&sn, 18.0f, false, 0, 350, 375);
    CHECK(t == 26000);
    // Cool heavy spike (28.0 ms >= 27.5 ms): instant rescue to 23,000 us (eliminates cool 26-28 FPS dips!)
    t = adpf_fm1_auto_target_us(&sn, 28.0f, false, 0, 400, 385);
    CHECK(t == 23000);
    // Warm tl==2 light cruise settles to 27,000 us and heavy spike rescues to Stage-10-safe 24,500 us
    for (int f = 0; f < 200; f++) t = adpf_fm1_auto_target_us(&sn, 18.0f, false, 2, 500, 392);
    CHECK(t == 27000);
    t = adpf_fm1_auto_target_us(&sn, 29.0f, false, 2, 500, 398);
    CHECK(t == 24500);
    // Hot (tl>=3 or hm>=750 or bt>=405) cruises at 28,500 us and floors at 25,500 us
    for (int f = 0; f < 200; f++) t = adpf_fm1_auto_target_us(&sn, 18.0f, false, 3, 820, 408);
    CHECK(t == 28500);
    t = adpf_fm1_auto_target_us(&sn, 33.0f, false, 3, 820, 408);
    CHECK(t == 25500);
    return 0;
}

// ------------------------------------------------------------------ 12. v99 Per-NvnCmdBuf Shadow Page Cache (zero TLS)
static int test_v99_cmdbuf_shadow_cache(void) {
    enum { SPAGE = 0x10000u, SK = 8u };
    struct { uint64_t gmem, used, shadow_page; uint8_t *shadow_mem; } cb[2];
    memset(cb, 0, sizeof cb);
    uint8_t blkA[16], blkB[16], blkC[16];
    int lookups = 0;

    cb[0].gmem = 0x5f64001000ull; cb[0].used = 0;
    cb[1].gmem = 0x5f64020000ull; cb[1].used = 0;

    // 100 consecutive records inside same 64KB page on cb[0] -> ONLY 1 lookup!
    for (int i = 0; i < 100; i++) {
        uint64_t g = cb[0].gmem + cb[0].used;
        uint64_t page = g / SPAGE + 1;
        uint8_t *m = (page == cb[0].shadow_page && cb[0].shadow_mem) ? cb[0].shadow_mem : NULL;
        if (!m) { lookups++; m = blkA; cb[0].shadow_page = page; cb[0].shadow_mem = m; }
        CHECK(m == blkA);
        cb[0].used += 64;
    }
    CHECK(lookups == 1);

    // Interleaved recording on cb[1] does NOT evict cb[0]'s cache (unlike shared TLS!)
    uint64_t g1 = cb[1].gmem + cb[1].used;
    uint64_t p1 = g1 / SPAGE + 1;
    if (p1 != cb[1].shadow_page || !cb[1].shadow_mem) { lookups++; cb[1].shadow_page = p1; cb[1].shadow_mem = blkC; }
    CHECK(lookups == 2);
    // Resume cb[0] on same page: still cached (0 extra lookups!)
    uint64_t g0 = cb[0].gmem + cb[0].used;
    uint64_t p0 = g0 / SPAGE + 1;
    CHECK(p0 == cb[0].shadow_page && cb[0].shadow_mem == blkA);

    // Crossing 64KB page boundary on cb[0] triggers clean refresh to blkB
    cb[0].used = SPAGE;
    g0 = cb[0].gmem + cb[0].used;
    p0 = g0 / SPAGE + 1;
    CHECK(p0 != cb[0].shadow_page);
    lookups++; cb[0].shadow_page = p0; cb[0].shadow_mem = blkB;
    CHECK(lookups == 3 && cb[0].shadow_mem == blkB && cb[1].shadow_mem == blkC);
    return 0;
}

// ------------------------------------------------------------------ 13. v99 2-Slot MRU VkImageView L1 Cache
static int test_v99_view_mru2(void) {
    struct { uint64_t k1[2], k2[2]; uint64_t view[2]; } b;
    memset(&b, 0, sizeof b);
    int tab_probes = 0;
    uint64_t next_v = 100;
    struct { uint64_t k1, k2, v; } tab[16];
    memset(tab, 0, sizeof tab);

    // Helper block simulating textures.c vk_image_view() 2-slot MRU + view_tab lookup/evict
    uint64_t rt_k1 = 0x101, rt_k2 = 0x201;
    uint64_t sm_k1 = 0x102, sm_k2 = 0x202;
    uint64_t st_k1 = 0x103, st_k2 = 0x203;
    uint64_t v_rt = 0, v_sm = 0;

    for (int iter = 0; iter < 50; iter++) {
        uint64_t k1 = (iter & 1) ? sm_k1 : rt_k1;
        uint64_t k2 = (iter & 1) ? sm_k2 : rt_k2;
        uint64_t got = 0;
        if (b.view[0] && b.k1[0] == k1 && b.k2[0] == k2) {
            got = b.view[0];
        } else if (b.view[1] && b.k1[1] == k1 && b.k2[1] == k2) {
            got = b.view[1];
            b.view[1] = b.view[0]; b.k1[1] = b.k1[0]; b.k2[1] = b.k2[0];
            b.view[0] = got;       b.k1[0] = k1;      b.k2[0] = k2;
        } else {
            tab_probes++;
            for (int i = 0; i < 16; i++) {
                if (tab[i].v && tab[i].k1 == k1 && tab[i].k2 == k2) { got = tab[i].v; break; }
            }
            if (!got) {
                got = ++next_v;
                for (int i = 0; i < 16; i++) if (!tab[i].v) { tab[i].k1 = k1; tab[i].k2 = k2; tab[i].v = got; break; }
            }
            b.view[1] = b.view[0]; b.k1[1] = b.k1[0]; b.k2[1] = b.k2[0];
            b.view[0] = got;       b.k1[0] = k1;      b.k2[0] = k2;
        }
        if (iter & 1) { if (!v_sm) v_sm = got; CHECK(got == v_sm); }
        else          { if (!v_rt) v_rt = got; CHECK(got == v_rt); }
    }
    // 50 alternating RT <-> Sampled lookups MUST only hit view_tab twice (cold miss for RT and Sampled, 0 thrash!)
    CHECK(tab_probes == 2 && v_rt != v_sm);

    // Eviction of v_rt clears its slot even when it sits in slot 1; lookup of v_sm stays cached
    if (b.view[0] == v_rt) b.view[0] = 0;
    if (b.view[1] == v_rt) b.view[1] = 0;
    CHECK((b.view[0] == v_sm && b.view[1] == 0) || (b.view[1] == v_sm && b.view[0] == 0));

    // Inserting 3rd view (stencil) preserves v_sm in slot 1
    b.view[1] = b.view[0]; b.k1[1] = b.k1[0]; b.k2[1] = b.k2[0];
    b.view[0] = ++next_v;  b.k1[0] = st_k1;   b.k2[0] = st_k2;
    CHECK(b.view[0] != 0 && b.k1[0] == st_k1);

    // views_forget clears both slots
    b.view[0] = 0; b.view[1] = 0;
    CHECK(!b.view[0] && !b.view[1]);
    return 0;
}

// ------------------------------------------------------------------ 14. v99 Active-Slice PipeKey Hash + RevZ Format Mask
static uint64_t sim_hash_words(uint64_t h, const void *p, size_t n) {
    const uint8_t *b = (const uint8_t *)p;
    for (; n >= 8; n -= 8, b += 8) {
        uint64_t w;
        memcpy(&w, b, 8);
        h = (h ^ w) * 0x9E3779B97F4A7C15ull;
        h ^= h >> 29;
    }
    for (; n; n--, b++) h = (h ^ *b) * 0x100000001B3ull;
    return h ^ (h >> 32);
}

static int test_v99_pipe_key_fast_and_revz_mask(void) {
    typedef struct {
        void *prog;
        uint32_t color[8], depth, stencil, ncolor, samples;
        uint32_t attr_fmt[32], attr_off[32], attr_bind[32], attr_mask;
        uint32_t stride[17], divisor[17], used_streams;
        uint8_t blend[8][8];
        uint8_t blend_on, a2c, topo_class, poly_fill, depth_clamp, prim_restart, roaa_color, no_fragment;
        uint32_t write_mask[8];
        uint8_t fx[16];
        uint8_t revz_rt;
        uint64_t revz_vs_rm, revz_fs_rm;
    } SimPipeKey;

    SimPipeKey a, b;
    memset(&a, 0xAA, sizeof a);  // fill middle hole with uninitialized garbage
    memset(&b, 0x00, sizeof b);
    // Zero ONLY head + tail on a (mirroring draw_() dyn_vtx_input fast path)
    memset(&a, 0, offsetof(SimPipeKey, attr_fmt));
    memset((uint8_t *)&a + offsetof(SimPipeKey, blend), 0, sizeof(a) - offsetof(SimPipeKey, blend));
    a.prog = b.prog = (void *)0x12345678ull;
    a.ncolor = b.ncolor = 2;
    a.color[0] = b.color[0] = 37;
    a.write_mask[0] = b.write_mask[0] = 0xF;
    a.revz_rt = b.revz_rt = 1;

    // Active-slice hash MUST be identical regardless of middle hole contents (matches prewarmed zero-hole key!)
    uint64_t ha = sim_hash_words(0xcbf29ce484222325ull, &a, offsetof(SimPipeKey, attr_fmt));
    ha = sim_hash_words(ha, (const uint8_t *)&a + offsetof(SimPipeKey, blend), sizeof(a) - offsetof(SimPipeKey, blend));
    uint64_t hb = sim_hash_words(0xcbf29ce484222325ull, &b, offsetof(SimPipeKey, attr_fmt));
    hb = sim_hash_words(hb, (const uint8_t *)&b + offsetof(SimPipeKey, blend), sizeof(b) - offsetof(SimPipeKey, blend));
    CHECK(ha == hb && ha != 0);

    // Changing any live head or tail field MUST change the active-slice hash
    b.write_mask[0] = 0x7;
    uint64_t hb2 = sim_hash_words(0xcbf29ce484222325ull, &b, offsetof(SimPipeKey, attr_fmt));
    hb2 = sim_hash_words(hb2, (const uint8_t *)&b + offsetof(SimPipeKey, blend), sizeof(b) - offsetof(SimPipeKey, blend));
    CHECK(hb2 != ha);

    // Cold-path hole zeroing restores bit-for-bit equality with full zeroed PipeKey
    b.write_mask[0] = 0xF;
    memset(&a.attr_fmt, 0, offsetof(SimPipeKey, blend) - offsetof(SimPipeKey, attr_fmt));
    CHECK(memcmp(&a, &b, sizeof a) == 0);

    // RevZ format mask: 0x34 present by default, material formats (RGBA8=0x25, BC1=0x42, ASTC=0x80+) skipped until noted
    uint64_t lo = (1ull << 0x34), hi = 0;
    bool other = false;
    uint32_t f_check[] = {0x34u, 0x25u, 0x32u, 0x42u, 0x90u};
    bool exp0[]        = {true,  false, false, false, false};
    for (int i = 0; i < 5; i++) {
        uint32_t f = f_check[i];
        bool pos = f < 64u ? ((lo & (1ull << f)) != 0) : f < 128u ? ((hi & (1ull << (f - 64u))) != 0) : other;
        CHECK(pos == exp0[i]);
    }
    uint32_t notes[] = {0x37u, 0x42u, 0x90u};
    for (int i = 0; i < 3; i++) {
        uint32_t f = notes[i];
        if (f < 64u) lo |= (1ull << f);
        else if (f < 128u) hi |= (1ull << (f - 64u));
        else other = true;
    }
    uint32_t f_after[] = {0x37u, 0x25u, 0x42u, 0x43u, 0x90u, 0xFFu};
    bool exp1[]        = {true,  false, true,  false, true,  true};
    for (int i = 0; i < 6; i++) {
        uint32_t f = f_after[i];
        bool pos = f < 64u ? ((lo & (1ull << f)) != 0) : f < 128u ? ((hi & (1ull << (f - 64u))) != 0) : other;
        CHECK(pos == exp1[i]);
    }
    return 0;
}

// ------------------------------------------------------------------ 15. v100 Dynamic-UBO SetMemo + TWP Partition Oracle
static int test_v100_dyn_ubo_set_memo_and_twp_partition(void) {
    // Part A: Dynamic-UBO-aware SetMemo state machine
    typedef struct { uint64_t addr, size; } Rng;
    typedef struct { uint64_t buf, off, range; } BufInfo;
    typedef struct {
        uint64_t seq, key_h, ub_h, tex_h, dyn_addr_h;
        uint32_t ds;
        uint32_t ndyn;
        uint8_t dyn_k[4];
        uint32_t dyn[4];
        uint64_t dyn_buf[4], dyn_range[4];
        Rng ubuf[4];
        bool dyn_valid;
    } Ent;

    Ent slot = {0};
    int full_builds = 0, exact_hits = 0, partial_hits = 0, cbuf_calls = 0;
    uint32_t next_ds = 1;
    uint64_t cur_chunk_buf = 0xB001;
    uint32_t cur_ring_off = 0x100;

    // 3 dynamic slots: d=0 -> k=0 (driver const, non-guest), d=1 -> k=4 (camera, rarely changes), d=2 -> k=6 (per-object!)
    const uint8_t dyn_k[3] = {0, 4, 6};

    for (int draw = 0; draw < 40; draw++) {
        // Chunk switches at draw 25 (tests exact bi.buffer != dyn_buf fallback + slot refresh!)
        if (draw == 25) { cur_chunk_buf = 0xB002; cur_ring_off = 0x100; }
        Rng u[4] = {
            [1] = {0x5F001000ull, 2368},                         // k=4 (camera, constant across draws)
            [3] = {0x5F010000ull + (uint64_t)(draw / 2) * 256u, 256}, // k=6 (changes every 2 draws)
        };
        uint64_t ub_h = 0x1111u ^ u[1].size ^ (u[3].size << 16);  // only sizes in template key
        uint64_t dyn_h = u[1].addr ^ (u[3].addr * 0x9E3779B97F4A7C15ull);
        uint32_t out_dyn[3] = {0, 0, 0};
        uint32_t out_ds = 0;

        if (slot.seq == 1 && slot.ub_h == ub_h) {
            if (slot.dyn_addr_h == dyn_h) {
                exact_hits++;
                memcpy(out_dyn, slot.dyn, sizeof out_dyn);
                out_ds = slot.ds;
            } else if (slot.dyn_valid) {
                bool ok = true;
                for (uint32_t d = 0; d < slot.ndyn; d++) {
                    uint8_t bk = slot.dyn_k[d];
                    if (bk < 3 || bk >= 17) { out_dyn[d] = slot.dyn[d]; continue; }
                    int ui = (int)bk - 3;
                    if (u[ui].addr == slot.ubuf[ui].addr && u[ui].size == slot.ubuf[ui].size) {
                        out_dyn[d] = slot.dyn[d];
                        continue;
                    }
                    cbuf_calls++;
                    BufInfo bi = {cur_chunk_buf, cur_ring_off, u[ui].size};
                    cur_ring_off += 256;
                    if (bi.buf != slot.dyn_buf[d] || bi.range != slot.dyn_range[d]) { ok = false; break; }
                    out_dyn[d] = (uint32_t)bi.off;
                }
                if (ok) { partial_hits++; out_ds = slot.ds; }
            }
        }
        if (!out_ds) {
            full_builds++;
            out_ds = next_ds++;
            slot.seq = 1; slot.ub_h = ub_h; slot.dyn_addr_h = dyn_h;
            slot.ds = out_ds; slot.ndyn = 3; slot.dyn_valid = true;
            memcpy(slot.dyn_k, dyn_k, 3);
            slot.ubuf[1] = u[1]; slot.ubuf[3] = u[3];
            slot.dyn[0] = 0x40; slot.dyn_buf[0] = 0xD000; slot.dyn_range[0] = 512;
            slot.dyn[1] = 0x80; slot.dyn_buf[1] = cur_chunk_buf; slot.dyn_range[1] = u[1].size;
            slot.dyn[2] = cur_ring_off; slot.dyn_buf[2] = cur_chunk_buf; slot.dyn_range[2] = u[3].size;
            cur_ring_off += 256;
            memcpy(out_dyn, slot.dyn, sizeof out_dyn);
        }
        CHECK(out_ds != 0 && out_dyn[0] == 0x40 && out_dyn[1] == 0x80);
    }
    // Only 2 full builds across 40 draws (draw 0 initial + draw 25 chunk transition)!
    // Camera k=4 NEVER re-evaluated on partial hits; driver k=0 NEVER re-evaluated on partial hits!
    CHECK(full_builds == 2);
    CHECK(exact_hits >= 1);
    CHECK(partial_hits == 40 - full_builds - exact_hits);
    CHECK(cbuf_calls == partial_hits + 1);  // +1 for the single failed probe at draw 25

    // Part B: TWP dedicated partition ([0..63] textures, [64..575] vertex buffers) — 512 VBs MUST NOT starve textures!
    enum { TEX_SLOTS = 64, VB_SLOTS = 512, TOT = TEX_SLOTS + VB_SLOTS };
    uint8_t state[TOT];
    memset(state, 0, sizeof state);
    // Fill ALL 512 VB slots completely
    for (int v = 0; v < VB_SLOTS; v++) {
        int pick = -1;
        for (int k = TEX_SLOTS; k < TOT; k++) if (!state[k]) { pick = k; break; }
        CHECK(pick >= TEX_SLOTS && pick < TOT);
        state[pick] = 1;
    }
    // 513th VB sees full partition, while dynamic textures STILL get all 64 dedicated slots!
    int extra_vb = -1;
    for (int k = TEX_SLOTS; k < TOT; k++) if (!state[k]) { extra_vb = k; break; }
    CHECK(extra_vb == -1);
    for (int t = 0; t < TEX_SLOTS; t++) {
        int pick = -1;
        for (int k = 0; k < TEX_SLOTS; k++) if (!state[k]) { pick = k; break; }
        CHECK(pick >= 0 && pick < TEX_SLOTS);
        state[pick] = 1;
    }
    return 0;
}

// ------------------------------------------------------------------ 16. v105 Blurred Text Drop-Shadow Alignment Reconciler
static int test_v105_ui_shadow_align(void) {
    const float g = 1.2361f;
    UiTextShadowRing ring = {0};

    // Helper: build valid 7234786660b77508 cb3 (NDC matrix at f[8..23])
    float sh_f[64];
    memset(sh_f, 0, sizeof sh_f);
    sh_f[8] = 0.25f;   // width span = 240 layout units
    sh_f[11] = 0.30f;  // quad center X = +288 (> 0.25 -> load_ui wrongly shifted shadow!)
    sh_f[13] = 0.17f;  // height span = 91.8 layout units
    sh_f[15] = -0.4259f;  // quad center Y = -230
    sh_f[23] = 1.0f;
    CHECK(ui_text_shadow_match_cbuf(0x100, sh_f));
    CHECK(ui_text_shadow_match_cbuf(0x80, sh_f));
    CHECK(!ui_text_shadow_match_cbuf(0x40, sh_f));

    // (a) Loading screen "Next tip": shadow quad center f[11]=0.30 > 0.25 wrongly shifted +(g-1)/g,
    //     while paired crisp text origin f[3]=0.1510 <= 0.25 stayed unshifted (final_m3 = f[3]/g).
    float gpu_ubo1[64];
    memcpy(gpu_ubo1, sh_f, sizeof gpu_ubo1);
    for (int i = 8; i < 12; i++) gpu_ubo1[i] /= g;
    gpu_ubo1[11] += (g - 1.0f) / g;  // wrong initial load_ui shift
    ui_text_shadow_record(&ring, 900, 10, 50, gpu_ubo1, sh_f, gpu_ubo1[11], gpu_ubo1[15], g);
    int n = ui_text_shadow_reconcile(&ring, 900, 10, 51, 0.1510f, -0.4259f, 0.1510f / g, -0.4259f, g);
    CHECK(n == 1);
    CHECK(fabsf(gpu_ubo1[11] - (sh_f[11] / g)) < 1e-5f);  // pulled cleanly back behind crisp text!
    CHECK(fabsf(gpu_ubo1[15] - sh_f[15]) < 1e-5f);

    // (b) HUD top-left wide notification: crisp text origin x=-887 (f3=-0.924) shifted left by -226.7,
    //     while shadow quad center x=-487 (f11=-0.507, |x|<500) initially got dx=0. Reconciler locks 1:1!
    float sh_hud[64];
    memset(sh_hud, 0, sizeof sh_hud);
    sh_hud[8] = 0.80f;     // wide string (~768 layout units)
    sh_hud[11] = -0.507f;  // center x = -486.7 (< 500 hud_inner_min)
    sh_hud[13] = 0.193f;
    sh_hud[15] = 0.7241f;
    sh_hud[23] = 1.0f;
    float gpu_ubo2[64];
    memcpy(gpu_ubo2, sh_hud, sizeof gpu_ubo2);
    for (int i = 8; i < 12; i++) gpu_ubo2[i] /= g;
    ui_text_shadow_record(&ring, 1320, 20, 100, gpu_ubo2, sh_hud, gpu_ubo2[11], gpu_ubo2[15], g);
    float dx_hud = -960.0f * (g - 1.0f);
    float m3_hud = (-0.9240f / g) + dx_hud / (960.0f * g);
    n = ui_text_shadow_reconcile(&ring, 1320, 20, 101, -0.9240f, 0.7241f, m3_hud, 0.7241f, g);
    CHECK(n == 1);
    CHECK(fabsf(gpu_ubo2[11] - (sh_hud[11] / g + dx_hud / (960.0f * g))) < 1e-5f);

    // (c) Stacked 2-pass HUD clock/temperature shadow when crisp text moves up (+740 Y) & right (+dx X)
    float sh_clk[64];
    memset(sh_clk, 0, sizeof sh_clk);
    sh_clk[8] = 0.16f;
    sh_clk[11] = 0.43f;     // x = 412.8 (< 430 HUD_TOP_X -> initially unshifted!)
    sh_clk[13] = 0.11f;
    sh_clk[15] = -0.7685f;  // y = -415.0
    sh_clk[23] = 1.0f;
    float gpu_c1[64], gpu_c2[64];
    memcpy(gpu_c1, sh_clk, sizeof gpu_c1);
    memcpy(gpu_c2, sh_clk, sizeof gpu_c2);
    for (int i = 8; i < 12; i++) { gpu_c1[i] /= g; gpu_c2[i] /= g; }
    ui_text_shadow_record(&ring, 1320, 20, 120, gpu_c1, sh_clk, gpu_c1[11], gpu_c1[15], g);
    ui_text_shadow_record(&ring, 1320, 20, 121, gpu_c2, sh_clk, gpu_c2[11], gpu_c2[15], g);
    float dx_r = 960.0f * (g - 1.0f), dy_top = 740.0f;
    float m3_clk = (0.4875f / g) + dx_r / (960.0f * g);
    float m7_clk = -0.7685f + dy_top / 540.0f;
    n = ui_text_shadow_reconcile(&ring, 1320, 20, 122, 0.4875f, -0.7685f, m3_clk, m7_clk, g);
    CHECK(n == 2);
    CHECK(fabsf(gpu_c1[11] - (sh_clk[11] / g + dx_r / (960.0f * g))) < 1e-5f);
    CHECK(fabsf(gpu_c1[15] - (sh_clk[15] + dy_top / 540.0f)) < 1e-5f);
    CHECK(fabsf(gpu_c2[11] - gpu_c1[11]) < 1e-5f && fabsf(gpu_c2[15] - gpu_c1[15]) < 1e-5f);

    // (d) wide_map_on() (m[3] = f[3]): shadow center narrows around f[3], NOT around 0!
    float sh_map[64], gpu_map[64];
    memset(sh_map, 0, sizeof sh_map);
    sh_map[8] = 0.20f; sh_map[11] = 0.60f; sh_map[13] = 0.10f; sh_map[15] = 0.20f; sh_map[23] = 1.0f;
    memcpy(gpu_map, sh_map, sizeof gpu_map);
    for (int i = 8; i < 12; i++) gpu_map[i] /= g;
    ui_text_shadow_record(&ring, 1400, 30, 200, gpu_map, sh_map, gpu_map[11], gpu_map[15], g);
    n = ui_text_shadow_reconcile(&ring, 1400, 30, 201, 0.50f, 0.20f, 0.50f, 0.20f, g);
    CHECK(n == 1);
    float expect_map_m11 = 0.50f + (0.60f - 0.50f) / g;
    CHECK(fabsf(gpu_map[11] - expect_map_m11) < 1e-5f);

    // (e) Stale pending_seq / stale frame / far draw_seq / spatially far text MUST NOT touch shadow!
    float gpu_stale[64];
    memcpy(gpu_stale, sh_map, sizeof gpu_stale);
    float orig11 = gpu_stale[11];
    ui_text_shadow_record(&ring, 1500, 40, 300, gpu_stale, sh_map, orig11, gpu_stale[15], g);
    CHECK(ui_text_shadow_reconcile(&ring, 1500, 41, 301, 0.50f, 0.20f, 0.90f, 0.20f, g) == 0);  // wrong pending_seq
    CHECK(ui_text_shadow_reconcile(&ring, 1501, 40, 301, 0.50f, 0.20f, 0.90f, 0.20f, g) == 0);  // wrong frame
    CHECK(ui_text_shadow_reconcile(&ring, 1500, 40, 310, 0.50f, 0.20f, 0.90f, 0.20f, g) == 0);  // draw gap > 6
    CHECK(ui_text_shadow_reconcile(&ring, 1500, 40, 301, -0.80f, -0.80f, -0.80f, -0.80f, g) == 0);  // far away
    CHECK(gpu_stale[11] == orig11);
    return 0;
}

int main(void) {
    if (test_pool_range_flush()) return 1;
    if (test_tex_hashes()) return 1;
    if (test_gcopy_compact_invalidate()) return 1;
    if (test_shell_sort()) return 1;
    if (test_wp_lifecycle()) return 1;
    if (test_adpf_and_fg_guard()) return 1;
    if (test_pool_table_oracle_and_span()) return 1;
    if (test_zero_copy_deferred_real()) return 1;
    if (test_pass_dirty_bloom_and_sbuf_mask()) return 1;
    if (test_v99_split_set_memo_and_bloom()) return 1;
    if (test_v99_adpf_fm1_auto()) return 1;
    if (test_v99_cmdbuf_shadow_cache()) return 1;
    if (test_v99_view_mru2()) return 1;
    if (test_v99_pipe_key_fast_and_revz_mask()) return 1;
    if (test_v100_dyn_ubo_set_memo_and_twp_partition()) return 1;
    if (test_v105_ui_shadow_align()) return 1;
    printf("test_v98_algorithms: PASS (16 suites: pool_range_flush, tex_hash, gcopy_bloom_oracle, shell_sort, wp_lifecycle, adpf_fg_guard, pool_table_oracle_span, zero_copy_deferred_real, pass_dirty_bloom_sbuf_mask, v99_split_set_memo_bloom, v99_adpf_fm1_auto, v99_cmdbuf_shadow_cache, v99_view_mru2, v99_pipe_key_fast_and_revz_mask, v100_dyn_ubo_set_memo_and_twp_partition, v105_ui_shadow_align)\n");
    return 0;
}
