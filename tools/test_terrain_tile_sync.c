// Host unit test for Mali BDA terrain tile synchronous texture detection (textures.c / terrain_sync_policy.h)
// and Smart 60 LTPO anti-oscillation pacing (framepace.c / smart60_policy.h).
// Verifies:
//   1. LARECOMP_TERRAIN_TILE_SYNC env parsing (default true; disabled only if "0").
//   2. Narrowed terrain tile classification (260x260 vs single-mip uncompressed non-sRGB 96x96; static BC/ASTC/mip/sRGB 96x96 excluded).
//   3. Static 96x96 eligibility for retired TexContentCache (b->dynamic stays false until actual mutation).
//   4. Frame-0 synchronous change detection (0 frame lag, 0 async delay) including single-byte interior updates.
//   5. Same-frame post-sample CPU update + pool flush (P1-7): detects & uploads immediately within the SAME frame!
//   6. Smart 60 LTPO anti-oscillation (P1-8): cool CPU-bound 41fps / 24ms CPU / 10ms GPU NEVER oscillates 60 <-> 40.58.
// Compile & run:
//   cc -std=c11 -O2 -Wall -Wextra -fsanitize=address,undefined -Iruntime -Iruntime/nvn/vulkan tools/test_terrain_tile_sync.c -o /tmp/test_terrain_tile_sync && /tmp/test_terrain_tile_sync
#define _POSIX_C_SOURCE 200809L
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../runtime/hle/smart60_policy.h"
#include "../runtime/nvn/vulkan/terrain_sync_policy.h"

#define CHECK(expr)                                                                                 \
    do {                                                                                            \
        if (!(expr)) {                                                                              \
            fprintf(stderr, "FAIL at %s:%d: %s\n", __FILE__, __LINE__, #expr);                      \
            return 1;                                                                               \
        }                                                                                           \
    } while (0)

static bool terrain_tile_sync_enabled(const char *env_val) {
    return !(env_val && strcmp(env_val, "0") == 0);
}

static uint64_t compute_check_mask(bool is_array, bool is_terrain_tile, bool lin_every,
                                   uint32_t flags, bool uncached_pool) {
    return (is_array || is_terrain_tile || (lin_every && (flags & 0x50u))) ? 0u
                                                                            : (uncached_pool ? 1u : 7u);
}

typedef struct {
    uint32_t target;
    uint32_t layers;
    uint32_t levels;
    uint32_t width;
    uint32_t height;
    uint32_t bw;
    uint32_t bh;
    bool is_srgb;
    uint32_t flags;
    uint8_t *mem;
    uint64_t total;
} SimTex;

typedef struct {
    bool uploaded;
    bool dynamic;
    bool pool_valid;
    uint32_t pool_flags;
    uint32_t wgen;
    uint32_t flush_seq_seen;
    uint64_t checked_frame;
    uint64_t data_hash;
    uint64_t sample_hash;
    bool check_suspect;
    uint64_t upload_count;
    uint64_t last_upload_frame;
    uint8_t *gpu_copy;
} SimBackend;

typedef struct {
    SimBackend *owner;
    uint64_t hash;
    uint64_t size;
    uint8_t *bytes;
} SimSnapshot;

static SimSnapshot g_snaps[64];
static uint64_t g_async_queued;
static uint64_t g_snap_hits;
static uint32_t g_pool_flush_seq;

static void snaps_reset(void) {
    for (int i = 0; i < 64; i++) {
        free(g_snaps[i].bytes);
        g_snaps[i] = (SimSnapshot){0};
    }
    g_async_queued = 0;
    g_snap_hits = 0;
    g_pool_flush_seq = 1;
}

static uint64_t fnv_full(const uint8_t *p, uint64_t n) {
    uint64_t h = 14695981039346656037ull;
    for (uint64_t i = 0; i < n; i++) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}

static uint64_t coarse_sample(const uint8_t *p, uint64_t n) {
    uint64_t h = 14695981039346656037ull;
    uint64_t step = n >= 64 ? n / 64 : 1;
    for (uint64_t i = 0; i < n; i += step) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}

static bool sim_texture_unchanged(SimBackend *b, const uint8_t *mem, uint64_t size) {
    if (!size || size > (1u << 20)) return false;
    SimSnapshot *e = &g_snaps[((uintptr_t)b >> 6) & 63];
    if (e->owner == b && e->hash == b->data_hash && e->size == size && !memcmp(e->bytes, mem, size)) {
        g_snap_hits++;
        return true;
    }
    if (e->size != size) {
        uint8_t *next = realloc(e->bytes, size ? size : 1);
        if (!next) return false;
        e->bytes = next;
    }
    memcpy(e->bytes, mem, size);
    e->owner = b;
    e->hash = b->data_hash;
    e->size = size;
    return false;
}

// Mirrors textures.c upload_texture_ex() using the exact production terrain_sync_policy.h predicates.
static void sim_upload_frame(const SimTex *t, SimBackend *b, uint64_t frame, bool terrain_tile_sync) {
    uint32_t cur_flush_seq = g_pool_flush_seq;
    bool pool_maybe_dirty = b->wgen && b->pool_valid && ((b->pool_flags & 0x3u) == 0x2u) &&
                            !(t->flags & 0x10u) && cur_flush_seq != b->wgen;
    bool is_array = (t->target == 4 || t->layers > 1);
    bool is_terrain_tile = terrain_tile_is_260(terrain_tile_sync, t->target, t->layers, t->width, t->height);
    bool cpu_watched = true;

    if (tex_same_frame_can_skip(b->uploaded, b->checked_frame, frame, b->check_suspect, pool_maybe_dirty,
                                cur_flush_seq, b->flush_seq_seen, cpu_watched))
        return;

    bool uncached_pool = b->pool_valid && ((b->pool_flags & 0x3u) == 0x1u);
    uint64_t check_mask = compute_check_mask(is_array, is_terrain_tile, true, t->flags, uncached_pool);
    if (b->uploaded && !b->dynamic && !pool_maybe_dirty &&
        ((frame + ((uintptr_t)b >> 6)) & check_mask) && !b->check_suspect &&
        !(cpu_watched && cur_flush_seq != b->flush_seq_seen))
        return;

    b->checked_frame = frame;
    b->flush_seq_seen = cur_flush_seq;
    if (b->pool_valid && ((b->pool_flags & 0x3u) == 0x2u)) b->wgen = cur_flush_seq;
    bool suspect = b->check_suspect;
    b->check_suspect = false;
    if (terrain_tile_mark_dynamic_eager(t->flags, is_terrain_tile)) b->dynamic = true;

    bool full = b->dynamic || !b->uploaded;
    if (b->uploaded && b->dynamic && t->total <= (1u << 20)) {
        if (sim_texture_unchanged(b, t->mem, t->total)) return;
    }
    if (!full) {
        if (!suspect && b->uploaded && !b->dynamic && !is_array && !is_terrain_tile && !pool_maybe_dirty &&
            !(cpu_watched && cur_flush_seq != b->flush_seq_seen)) {
            g_async_queued++;
            if (coarse_sample(t->mem, t->total) != b->sample_hash) b->check_suspect = true;
            return;
        }
        if (!pool_maybe_dirty && !(cpu_watched && cur_flush_seq != b->flush_seq_seen) &&
            coarse_sample(t->mem, t->total) == b->sample_hash)
            return;
    }

    uint64_t h = fnv_full(t->mem, t->total);
    if (!b->dynamic && !(b->uploaded && h != b->data_hash))
        b->sample_hash = coarse_sample(t->mem, t->total);
    if (b->uploaded && h == b->data_hash) return;
    if (b->uploaded && h != b->data_hash) b->dynamic = true;

    memcpy(b->gpu_copy, t->mem, t->total);
    b->data_hash = h;
    b->uploaded = true;
    b->upload_count++;
    b->last_upload_frame = frame;
}

static int test_env_and_narrowed_classification(void) {
    CHECK(unsetenv("LARECOMP_TERRAIN_TILE_SYNC") == 0);
    CHECK(terrain_tile_sync_enabled(getenv("LARECOMP_TERRAIN_TILE_SYNC")) == true);
    CHECK(setenv("LARECOMP_TERRAIN_TILE_SYNC", "1", 1) == 0);
    CHECK(terrain_tile_sync_enabled(getenv("LARECOMP_TERRAIN_TILE_SYNC")) == true);
    CHECK(setenv("LARECOMP_TERRAIN_TILE_SYNC", "0", 1) == 0);
    CHECK(terrain_tile_sync_enabled(getenv("LARECOMP_TERRAIN_TILE_SYNC")) == false);
    CHECK(unsetenv("LARECOMP_TERRAIN_TILE_SYNC") == 0);

    // 260x260 positive & negative (96x96 unverified heuristic removed; covered by universal same-frame flush!)
    CHECK(terrain_tile_is_260(true, 1, 1, 260, 260) == true);
    CHECK(terrain_tile_is_260(true, 1, 0, 260, 260) == true);
    CHECK(terrain_tile_is_260(false, 1, 1, 260, 260) == false);
    CHECK(terrain_tile_is_260(true, 4, 4, 260, 260) == false);
    CHECK(terrain_tile_is_260(true, 1, 2, 260, 260) == false);
    CHECK(terrain_tile_is_260(true, 1, 1, 256, 256) == false);
    CHECK(terrain_tile_is_260(true, 1, 1, 96, 96) == false);

    // Universal same-frame flush invariant: ANY CPU-watched texture MUST NOT skip when flush_seq advanced!
    CHECK(tex_same_frame_can_skip(true, 5, 5, false, false, 2, 1, true) == false);
    CHECK(tex_same_frame_can_skip(true, 5, 5, false, false, 2, 2, true) == true);
    CHECK(tex_same_frame_can_skip(true, 5, 5, true, false, 2, 2, true) == false);   // check_suspect wakes immediately!
    CHECK(tex_same_frame_can_skip(true, 5, 5, false, true, 2, 2, true) == false);   // pool_maybe_dirty wakes!

    // Eager dynamic marking: ONLY linear (0x10) or 260x260; non-260 textures stay non-dynamic until mutated!
    CHECK(terrain_tile_mark_dynamic_eager(0, true) == true);
    CHECK(terrain_tile_mark_dynamic_eager(0x10u, false) == true);
    CHECK(terrain_tile_mark_dynamic_eager(0, false) == false);
    return 0;
}

static int test_sync_detection_and_same_frame_flush(uint32_t w, uint32_t h, uint32_t bpp, uint64_t mutate_frame, bool expect_eager_dyn) {
    snaps_reset();
    uint64_t total = (uint64_t)w * (uint64_t)h * (uint64_t)bpp;
    uint8_t *cpu = calloc(1, total);
    uint8_t *gpu = calloc(1, total);
    CHECK(cpu && gpu);
    for (uint64_t i = 0; i < total; i++) cpu[i] = (uint8_t)((i * 31u + 7u) & 0xFFu);

    SimTex t = {.target = 1, .layers = 1, .levels = 1, .width = w, .height = h,
                .bw = 1, .bh = 1, .is_srgb = false, .flags = 0, .mem = cpu, .total = total};
    SimBackend b = {.pool_valid = false, .gpu_copy = gpu};

    // Frame 0: initial upload
    sim_upload_frame(&t, &b, 0, true);
    CHECK(b.uploaded == true);
    CHECK(b.dynamic == expect_eager_dyn);  // 260x260 eager dynamic; unchanged 96x96 stays cache-eligible!
    CHECK(b.upload_count == 1);
    CHECK(b.last_upload_frame == 0);
    CHECK(g_async_queued == 0);
    CHECK(memcmp(gpu, cpu, total) == 0);

    // Steady frames before mutation: snapshot cache hits, 0 extra uploads, 0 async queue entries
    for (uint64_t f = 1; f < mutate_frame; f++) {
        sim_upload_frame(&t, &b, f, true);
        CHECK(b.upload_count == 1);
        CHECK(g_async_queued == 0);
        CHECK(b.dynamic == expect_eager_dyn);
    }

    // Mutate an interior byte missed by coarse_sample() BEFORE frame mutate_frame's first sample:
    uint64_t step = total >= 64 ? total / 64 : 1;
    uint64_t edit_off = (total / 2) + (step > 3 ? 3 : 1);
    if (edit_off % step == 0 && edit_off + 1 < total) edit_off++;
    cpu[edit_off] ^= 0xA5u;

    sim_upload_frame(&t, &b, mutate_frame, true);
    CHECK(b.upload_count == 2);
    CHECK(b.last_upload_frame == mutate_frame);
    CHECK(b.dynamic == true);  // now mutated -> marked dynamic
    CHECK(g_async_queued == 0);
    CHECK(memcmp(gpu, cpu, total) == 0);

    // P1-7 CRITICAL REGRESSION: Same-frame mutation + pool flush AFTER first sample on frame mutate_frame!
    // Must NOT return early on checked_frame == frame; must upload immediately within the SAME frame!
    cpu[(edit_off + 19) % total] ^= 0x5Au;
    g_pool_flush_seq++;  // simulates nvnMemoryPoolFlushMappedRange() mid-frame
    sim_upload_frame(&t, &b, mutate_frame, true);
    CHECK(b.upload_count == 3);
    CHECK(b.last_upload_frame == mutate_frame);
    CHECK(g_async_queued == 0);
    CHECK(memcmp(gpu, cpu, total) == 0);

    // Second check on the SAME frame with NO further flush: skips cleanly!
    sim_upload_frame(&t, &b, mutate_frame, true);
    CHECK(b.upload_count == 3);

    free(cpu);
    free(gpu);
    snaps_reset();
    return 0;
}

static int test_static_96_stays_cache_eligible(void) {
    snaps_reset();
    uint64_t total = 96ull * 96ull * 4ull;
    uint8_t *cpu = calloc(1, total);
    uint8_t *gpu = calloc(1, total);
    CHECK(cpu && gpu);
    memset(cpu, 0x42, total);

    // Static sRGB 96x96 UI icon -> NOT classified as terrain tile, dynamic stays false (TexContentCache eligible!)
    SimTex icon = {.target = 1, .layers = 1, .levels = 1, .width = 96, .height = 96,
                   .bw = 1, .bh = 1, .is_srgb = true, .flags = 0, .mem = cpu, .total = total};
    SimBackend b_icon = {.pool_valid = false, .gpu_copy = gpu};
    for (uint64_t f = 0; f < 10; f++) sim_upload_frame(&icon, &b_icon, f, true);
    CHECK(b_icon.uploaded == true && b_icon.dynamic == false);

    // Unchanged single-mip linear 96x96 texture -> also stays dynamic==false (TexContentCache eligible!)
    SimTex lin96 = {.target = 1, .layers = 1, .levels = 1, .width = 96, .height = 96,
                    .bw = 1, .bh = 1, .is_srgb = false, .flags = 0, .mem = cpu, .total = total};
    SimBackend b_lin = {.pool_valid = false, .gpu_copy = gpu};
    for (uint64_t f = 0; f < 10; f++) sim_upload_frame(&lin96, &b_lin, f, true);
    CHECK(b_lin.uploaded == true && b_lin.dynamic == false);

    free(cpu);
    free(gpu);
    snaps_reset();
    return 0;
}

static int test_smart60_no_cpu_bound_oscillation(void) {
    Smart60State st;
    memset(&st, 0, sizeof st);
    int fm = 2;  // 60 FPS mode
    bool smart_40_load = false;

    // Gate 1 P1-8 exact scenario: cool (lvl=0, cool_batt=true) CPU-bound workload at 41 FPS, 10 ms GPU, 24.4 ms CPU!
    // 1. At 60 mode: 3 windows -> cleanly downshifts to 40.58 FPS (fm=4, smart_40_load=true)
    CHECK(smart60_step(&st, fm, 0, smart_40_load, true, 10.0, 24.4, 41.0) == SMART60_ACTION_NONE);
    CHECK(smart60_step(&st, fm, 0, smart_40_load, true, 10.0, 24.4, 41.0) == SMART60_ACTION_NONE);
    CHECK(smart60_step(&st, fm, 0, smart_40_load, true, 10.0, 24.4, 41.0) == SMART60_ACTION_DOWNSHIFT_40);
    fm = 4;
    smart_40_load = true;

    // 2. At 40.58 FPS cap with SAME CPU-bound workload (40.58 FPS, 10 ms GPU, 24.4 ms CPU):
    //    MUST NOT oscillate back up to 60 FPS across 20 consecutive windows!
    for (int w = 0; w < 20; w++) {
        CHECK(smart60_step(&st, fm, 0, smart_40_load, true, 10.0, 24.4, 40.58) == SMART60_ACTION_NONE);
    }

    // 3. Even if cpu_ms were unavailable (0.0), down_was_cpu_bound prevents blind GPU-only oscillation!
    for (int w = 0; w < 10; w++) {
        CHECK(smart60_step(&st, fm, 0, smart_40_load, true, 10.0, 0.0, 40.58) == SMART60_ACTION_NONE);
    }

    // 4. Transition to a genuinely light scene (gpu=9.5ms < 12.8, cpu=12.0ms < 16.5, fps=40.58):
    //    Since we waited > 15 windows in step 2+3, hold_windows has already expired -> cleanly upshifts after 2 windows!
    CHECK(smart60_step(&st, fm, 0, smart_40_load, true, 9.5, 12.0, 40.58) == SMART60_ACTION_NONE);
    CHECK(smart60_step(&st, fm, 0, smart_40_load, true, 9.5, 12.0, 40.58) == SMART60_ACTION_UPSHIFT_60);
    fm = 2;
    smart_40_load = false;

    // 5. Gate 1b EXACT COUNTEREXAMPLE: Hidden-bottleneck workload (GPU=10ms, CPU=11ms, FPS=41 in 60 mode,
    //    40.58 in 40 mode) over 100 consecutive 2s windows MUST have <= 3 mode changes (was 23 in v90d)!
    Smart60State st2;
    memset(&st2, 0, sizeof st2);
    int fm2 = 2;
    bool load2 = false;
    int mode_changes = 0;
    for (int w = 0; w < 100; w++) {
        double fps = (fm2 == 2) ? 41.0 : 40.58;
        Smart60Action act = smart60_step(&st2, fm2, 0, load2, true, 10.0, 11.0, fps);
        if (act == SMART60_ACTION_DOWNSHIFT_40) {
            fm2 = 4;
            load2 = true;
            mode_changes++;
        } else if (act == SMART60_ACTION_UPSHIFT_60) {
            fm2 = 2;
            load2 = false;
            mode_changes++;
        }
    }
    CHECK(mode_changes >= 1 && mode_changes <= 3);
    CHECK(fm2 == 4);

    // 6. Gate 1c Codex 1,000-window recovery counterexample:
    //    After the bounce at GPU=10ms, CPU=11ms, reduce ONLY CPU 11 -> 6ms while keeping GPU=10ms CONSTANT!
    //    Smart 60 MUST cleanly recover to 60 FPS (mode 2) and stay there without getting permanently stuck!
    bool recovered = false;
    for (int w = 0; w < 900; w++) {
        double fps = (fm2 == 2) ? 60.0 : 40.58;
        Smart60Action act = smart60_step(&st2, fm2, 0, load2, true, 10.0, 6.0, fps);
        if (act == SMART60_ACTION_UPSHIFT_60) {
            fm2 = 2;
            load2 = false;
            recovered = true;
        } else if (act == SMART60_ACTION_DOWNSHIFT_40) {
            fm2 = 4;
            load2 = true;
        }
    }
    CHECK(recovered == true);
    CHECK(fm2 == 2);
    CHECK(st2.up_backoff_level == 0);

    // 7. Gate 1d Codex P1-11 counterexample 1: GPU=12.0ms (constant!), CPU 11 -> 6ms after backoff!
    //    Old v90f shrunk gpu_thr to 11.4ms at backoff>=1 and locked out GPU=12.0ms forever!
    //    Fixed policy keeps gpu_thr=12.8ms constant so it MUST recover cleanly to mode 2 and clear backoff.
    Smart60State st3;
    memset(&st3, 0, sizeof st3);
    int fm3 = 2;
    bool load3 = false;
    for (int w = 0; w < 100; w++) {
        double fps = (fm3 == 2) ? 41.0 : 40.58;
        Smart60Action act = smart60_step(&st3, fm3, 0, load3, true, 12.0, 11.0, fps);
        if (act == SMART60_ACTION_DOWNSHIFT_40) { fm3 = 4; load3 = true; }
        else if (act == SMART60_ACTION_UPSHIFT_60) { fm3 = 2; load3 = false; }
    }
    CHECK(fm3 == 4 && st3.up_backoff_level >= 1);
    bool rec3 = false;
    for (int w = 0; w < 1000; w++) {
        double fps = (fm3 == 2) ? 60.0 : 40.58;
        Smart60Action act = smart60_step(&st3, fm3, 0, load3, true, 12.0, 6.0, fps);
        if (act == SMART60_ACTION_UPSHIFT_60) { fm3 = 2; load3 = false; rec3 = true; }
        else if (act == SMART60_ACTION_DOWNSHIFT_40) { fm3 = 4; load3 = true; }
    }
    CHECK(rec3 == true);
    CHECK(fm3 == 2);
    CHECK(st3.up_backoff_level == 0);

    // 8. Gate 1d Codex P1-11 counterexample 2: 8w@46fps + 3w@41fps bursty oscillation over 1,000 windows!
    //    Old v90f expired recent_up_windows=8 during the 8w@46fps burst and switched 71 times!
    //    Fixed policy (recent_up_windows=30, k_holds={15,180,800,800}, fps>=54 for 20w) MUST have <= 5 switches!
    Smart60State st4;
    memset(&st4, 0, sizeof st4);
    int fm4 = 2;
    bool load4 = false;
    int sw4 = 0, phase60 = 0;
    for (int w = 0; w < 1000; w++) {
        double fps;
        if (fm4 == 2) {
            fps = (phase60 < 8) ? 46.0 : 41.0;
            phase60 = (phase60 + 1) % 11;
        } else {
            fps = 40.58;
            phase60 = 0;
        }
        Smart60Action act = smart60_step(&st4, fm4, 0, load4, true, 11.0, 11.0, fps);
        if (act == SMART60_ACTION_DOWNSHIFT_40) { fm4 = 4; load4 = true; sw4++; }
        else if (act == SMART60_ACTION_UPSHIFT_60) { fm4 = 2; load4 = false; sw4++; }
    }
    CHECK(sw4 >= 1 && sw4 <= 5);
    CHECK(fm4 == 4);

    // 9. Gate 1e Codex P1-11 counterexample: 30w@46fps + 3w@41fps over 1,000 windows!
    //    Old v90g expired recent_up_windows=30 during the 30w@46fps burst and switched 40 times!
    //    Sticky recent_up_windows (cleared ONLY by 20 consecutive >=54 FPS windows) escalates hold to 800 -> <= 5 switches!
    Smart60State st5;
    memset(&st5, 0, sizeof st5);
    int fm5 = 2;
    bool load5 = false;
    int sw5 = 0, phase5 = 0;
    for (int w = 0; w < 1000; w++) {
        double fps;
        if (fm5 == 2) {
            fps = (phase5 < 30) ? 46.0 : 41.0;
            phase5 = (phase5 + 1) % 33;
        } else {
            fps = 40.58;
            phase5 = 0;
        }
        Smart60Action act = smart60_step(&st5, fm5, 0, load5, true, 11.0, 11.0, fps);
        if (act == SMART60_ACTION_DOWNSHIFT_40) { fm5 = 4; load5 = true; sw5++; }
        else if (act == SMART60_ACTION_UPSHIFT_60) { fm5 = 2; load5 = false; sw5++; }
    }
    CHECK(sw5 >= 1 && sw5 <= 5);
    CHECK(fm5 == 4);

    // 10. v90l fast recovery after max backoff (hold_windows==800 -> ~26m52s): when a genuinely
    //     light scene arrives (gpu=9.0ms < 10.5, cpu=6.0ms < 11.5, >=2ms drop vs downshift),
    //     hold_windows clamps to 4 so Smart 60 recovers to 60 FPS in <=12 windows (~24s), not 800!
    Smart60State st6;
    memset(&st6, 0, sizeof st6);
    st6.up_backoff_level = 2;
    st6.hold_windows = 800;
    st6.down_was_cpu_bound = true;
    st6.down_gpu_ms = 11.0;
    st6.down_cpu_ms = 11.0;
    int fm6 = 4;
    bool load6 = true;
    int rec_w = -1;
    for (int w = 0; w < 20; w++) {
        double fps = (fm6 == 2) ? 60.0 : 40.58;
        Smart60Action act = smart60_step(&st6, fm6, 0, load6, true, 9.0, 6.0, fps);
        if (act == SMART60_ACTION_UPSHIFT_60) {
            fm6 = 2;
            load6 = false;
            rec_w = w;
            break;
        }
    }
    CHECK(rec_w >= 0 && rec_w <= 12);
    CHECK(fm6 == 2);
    return 0;
}

int main(void) {
    if (test_env_and_narrowed_classification()) return 1;
    if (test_sync_detection_and_same_frame_flush(260, 260, 4, 5, true)) return 1;
    if (test_sync_detection_and_same_frame_flush(260, 260, 2, 11, true)) return 1;
    if (test_static_96_stays_cache_eligible()) return 1;
    if (test_smart60_no_cpu_bound_oscillation()) return 1;
    printf("test_terrain_tile_sync: PASS (all checks)\n");
    return 0;
}
