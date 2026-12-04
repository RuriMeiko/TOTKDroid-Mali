// Host unit test for Mali BDA terrain tile synchronous texture detection (textures.c).
// Verifies:
//   1. LARECOMP_TERRAIN_TILE_SYNC env parsing (default true; disabled only if "0").
//   2. Terrain tile classification (260x260 & 96x96 2D single-layer vs arrays/other targets/other sizes).
//   3. check_mask selection (0u every frame for terrain tiles, 7u for static 2D on Mali BDA).
//   4. Frame-0 synchronous change detection (0 frame lag, 0 async tex_check_queue delay) on Mali BDA
//      for 260x260 and 96x96 tiles, including single-byte interior updates missed by coarse sampling.
// Compile & run:
//   cc -O2 -Wall -Wextra tools/test_terrain_tile_sync.c -o /tmp/test_terrain_tile_sync && /tmp/test_terrain_tile_sync
#define _POSIX_C_SOURCE 200809L
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr)                                                                                 \
    do {                                                                                            \
        if (!(expr)) {                                                                              \
            fprintf(stderr, "FAIL at %s:%d: %s\n", __FILE__, __LINE__, #expr);                      \
            return 1;                                                                               \
        }                                                                                           \
    } while (0)

// Exact policy logic from runtime/nvn/vulkan/textures.c (upload_texture_ex).
static bool terrain_tile_sync_enabled(const char *env_val) {
    return !(env_val && strcmp(env_val, "0") == 0);
}

static bool classify_terrain_tile(bool terrain_tile_sync, uint32_t target, uint32_t layers,
                                  uint32_t width, uint32_t height) {
    return terrain_tile_sync && target == 1 && layers <= 1 &&
           ((width == 260 && height == 260) || (width == 96 && height == 96));
}

static uint64_t compute_check_mask(bool is_array, bool is_terrain_tile, bool lin_every,
                                   uint32_t flags, bool uncached_pool) {
    return (is_array || is_terrain_tile || (lin_every && (flags & 0x50u))) ? 0u
                                                                            : (uncached_pool ? 1u : 7u);
}

// Simulated Mali BDA texture upload + snapshot path mirroring textures.c.
typedef struct {
    uint32_t target;
    uint32_t layers;
    uint32_t width;
    uint32_t height;
    uint32_t flags;
    uint8_t *mem;
    uint64_t total;
} SimTex;

typedef struct {
    bool uploaded;
    bool dynamic;
    bool pool_valid;
    uint32_t pool_flags;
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

static void snaps_reset(void) {
    for (int i = 0; i < 64; i++) {
        free(g_snaps[i].bytes);
        g_snaps[i] = (SimSnapshot){0};
    }
    g_async_queued = 0;
    g_snap_hits = 0;
}

static uint64_t fnv_full(const uint8_t *p, uint64_t n) {
    uint64_t h = 14695981039346656037ull;
    for (uint64_t i = 0; i < n; i++) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}

// Coarse strided sample (intentionally misses arbitrary interior single-byte edits).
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

// Mirrors textures.c upload_texture_ex() under Mali BDA (!pool_valid -> vk_pages_changed_cached == -1).
static void sim_upload_frame(const SimTex *t, SimBackend *b, uint64_t frame, bool terrain_tile_sync) {
    if (b->uploaded && b->checked_frame == frame) return;
    bool is_array = (t->target == 4 || t->layers > 1);
    bool is_terrain_tile = classify_terrain_tile(terrain_tile_sync, t->target, t->layers, t->width, t->height);
    bool uncached_pool = b->pool_valid && ((b->pool_flags & 0x3u) == 0x1u);
    uint64_t check_mask = compute_check_mask(is_array, is_terrain_tile, true, t->flags, uncached_pool);
    if (b->uploaded && !b->dynamic && ((frame + ((uintptr_t)b >> 6)) & check_mask) && !b->check_suspect)
        return;

    b->checked_frame = frame;
    bool suspect = b->check_suspect;
    b->check_suspect = false;
    if ((t->flags & 0x10u) || is_terrain_tile) b->dynamic = true;

    bool full = b->dynamic || !b->uploaded;
    if (b->uploaded && b->dynamic && t->total <= (1u << 20)) {
        if (sim_texture_unchanged(b, t->mem, t->total)) return;
    }
    if (!full) {
        if (!suspect && b->uploaded && !b->dynamic && !is_array && !is_terrain_tile) {
            // Simulates async tex_check_queue (+1 frame delay; only sets suspect for NEXT frame).
            g_async_queued++;
            if (coarse_sample(t->mem, t->total) != b->sample_hash) b->check_suspect = true;
            return;
        }
        if (coarse_sample(t->mem, t->total) == b->sample_hash) return;
    }

    uint64_t h = fnv_full(t->mem, t->total);
    if (!b->dynamic && !(b->uploaded && h != b->data_hash))
        b->sample_hash = coarse_sample(t->mem, t->total);
    if (b->uploaded && h == b->data_hash) return;

    memcpy(b->gpu_copy, t->mem, t->total);
    b->data_hash = h;
    b->uploaded = true;
    b->upload_count++;
    b->last_upload_frame = frame;
}

static int test_env_and_classification(void) {
    // 1. Env parsing (live getenv + explicit values)
    CHECK(unsetenv("LARECOMP_TERRAIN_TILE_SYNC") == 0);
    CHECK(terrain_tile_sync_enabled(getenv("LARECOMP_TERRAIN_TILE_SYNC")) == true);

    CHECK(setenv("LARECOMP_TERRAIN_TILE_SYNC", "1", 1) == 0);
    CHECK(terrain_tile_sync_enabled(getenv("LARECOMP_TERRAIN_TILE_SYNC")) == true);

    CHECK(setenv("LARECOMP_TERRAIN_TILE_SYNC", "", 1) == 0);
    CHECK(terrain_tile_sync_enabled(getenv("LARECOMP_TERRAIN_TILE_SYNC")) == true);

    CHECK(setenv("LARECOMP_TERRAIN_TILE_SYNC", "0", 1) == 0);
    CHECK(terrain_tile_sync_enabled(getenv("LARECOMP_TERRAIN_TILE_SYNC")) == false);

    CHECK(unsetenv("LARECOMP_TERRAIN_TILE_SYNC") == 0);

    // 2. Positive terrain tile cases (260x260 and 96x96 2D single-layer)
    CHECK(classify_terrain_tile(true, 1, 1, 260, 260) == true);
    CHECK(classify_terrain_tile(true, 1, 0, 260, 260) == true);
    CHECK(classify_terrain_tile(true, 1, 1, 96, 96) == true);
    CHECK(classify_terrain_tile(true, 1, 0, 96, 96) == true);

    // 3. Negative cases: env disabled, arrays, non-2D targets, other dimensions
    CHECK(classify_terrain_tile(false, 1, 1, 260, 260) == false);
    CHECK(classify_terrain_tile(false, 1, 1, 96, 96) == false);
    CHECK(classify_terrain_tile(true, 4, 4, 260, 260) == false);   // 2D array target
    CHECK(classify_terrain_tile(true, 1, 2, 260, 260) == false);   // multi-layer
    CHECK(classify_terrain_tile(true, 4, 2, 96, 96) == false);     // 2D array target
    CHECK(classify_terrain_tile(true, 1, 4, 96, 96) == false);     // multi-layer
    CHECK(classify_terrain_tile(true, 2, 1, 260, 260) == false);   // 3D target
    CHECK(classify_terrain_tile(true, 5, 1, 260, 260) == false);   // 2D MS target
    CHECK(classify_terrain_tile(true, 1, 1, 256, 256) == false);   // standard power-of-2
    CHECK(classify_terrain_tile(true, 1, 1, 512, 512) == false);
    CHECK(classify_terrain_tile(true, 1, 1, 260, 256) == false);   // non-square
    CHECK(classify_terrain_tile(true, 1, 1, 96, 128) == false);
    CHECK(classify_terrain_tile(true, 1, 1, 1024, 1024) == false);

    // 4. check_mask selection
    CHECK(compute_check_mask(false, true, true, 0, false) == 0u);   // terrain tile -> every frame
    CHECK(compute_check_mask(false, false, true, 0, false) == 7u);  // static 2D on Mali BDA -> 1 in 8
    CHECK(compute_check_mask(false, false, true, 0, true) == 1u);   // CPU_UNCACHED -> 1 in 2
    CHECK(compute_check_mask(true, false, true, 0, false) == 0u);   // array -> every frame
    CHECK(compute_check_mask(false, false, true, 0x10u, false) == 0u);  // linear -> every frame

    return 0;
}

static int test_sync_detection_tile(uint32_t w, uint32_t h, uint32_t bpp, uint64_t mutate_frame) {
    snaps_reset();
    uint64_t total = (uint64_t)w * (uint64_t)h * (uint64_t)bpp;
    uint8_t *cpu = calloc(1, total);
    uint8_t *gpu = calloc(1, total);
    CHECK(cpu && gpu);
    for (uint64_t i = 0; i < total; i++) cpu[i] = (uint8_t)((i * 31u + 7u) & 0xFFu);

    SimTex t = {.target = 1, .layers = 1, .width = w, .height = h, .flags = 0, .mem = cpu, .total = total};
    SimBackend b = {.pool_valid = false, .gpu_copy = gpu};

    // Frame 0: initial upload
    sim_upload_frame(&t, &b, 0, true);
    CHECK(b.uploaded == true);
    CHECK(b.dynamic == true);
    CHECK(b.upload_count == 1);
    CHECK(b.last_upload_frame == 0);
    CHECK(g_async_queued == 0);
    CHECK(memcmp(gpu, cpu, total) == 0);

    // Steady frames before mutation: snapshot cache hits, 0 extra uploads, 0 async queue entries
    for (uint64_t f = 1; f < mutate_frame; f++) {
        sim_upload_frame(&t, &b, f, true);
        CHECK(b.upload_count == 1);
        CHECK(g_async_queued == 0);
    }
    if (mutate_frame > 2) CHECK(g_snap_hits >= mutate_frame - 2);

    // Mutate a single interior byte at an unaligned offset that coarse_sample() does not touch.
    uint64_t step = total >= 64 ? total / 64 : 1;
    uint64_t edit_off = (total / 2) + (step > 3 ? 3 : 1);
    if (edit_off % step == 0 && edit_off + 1 < total) edit_off++;
    cpu[edit_off] ^= 0xA5u;

    // Frame mutate_frame: MUST detect and upload synchronously with 0 frame lag!
    sim_upload_frame(&t, &b, mutate_frame, true);
    CHECK(b.upload_count == 2);
    CHECK(b.last_upload_frame == mutate_frame);
    CHECK(g_async_queued == 0);
    CHECK(memcmp(gpu, cpu, total) == 0);

    // Consecutive frame mutation (mutate_frame + 1): also 0 frame lag!
    cpu[(edit_off + 17) % total] ^= 0x5Au;
    sim_upload_frame(&t, &b, mutate_frame + 1, true);
    CHECK(b.upload_count == 3);
    CHECK(b.last_upload_frame == mutate_frame + 1);
    CHECK(g_async_queued == 0);
    CHECK(memcmp(gpu, cpu, total) == 0);

    // Same frame re-check is a no-op
    sim_upload_frame(&t, &b, mutate_frame + 1, true);
    CHECK(b.upload_count == 3);
    CHECK(g_async_queued == 0);

    free(cpu);
    free(gpu);
    snaps_reset();
    return 0;
}

static int test_env_disable_and_static_unchanged(void) {
    snaps_reset();
    uint64_t total = 260ull * 260ull * 4ull;
    uint8_t *cpu = calloc(1, total);
    uint8_t *gpu = calloc(1, total);
    CHECK(cpu && gpu);
    memset(cpu, 0x33, total);

    // 1. With LARECOMP_TERRAIN_TILE_SYNC=0, 260x260 reverts to check_mask=7 + async queue.
    SimTex t260 = {.target = 1, .layers = 1, .width = 260, .height = 260, .flags = 0, .mem = cpu, .total = total};
    SimBackend b260 = {.pool_valid = false, .gpu_copy = gpu};
    sim_upload_frame(&t260, &b260, 0, false);
    CHECK(b260.uploaded == true);
    CHECK(b260.dynamic == false);
    CHECK(b260.upload_count == 1);

    // Mutate byte 0 (visible to coarse sample) on the next check frame -> queued async (+1 frame delay)
    uint64_t phase = ((uintptr_t)&b260 >> 6) & 7u;
    uint64_t next_check_frame = (8u - phase) & 7u;
    if (next_check_frame == 0) next_check_frame = 8;
    cpu[0] ^= 0xFFu;
    sim_upload_frame(&t260, &b260, next_check_frame, false);
    CHECK(g_async_queued == 1);
    CHECK(b260.upload_count == 1);  // Not uploaded on same frame (demonstrates the old +1 frame lag)
    CHECK(b260.check_suspect == true);

    // 2. Ordinary static 256x256 2D texture remains non-dynamic even when LARECOMP_TERRAIN_TILE_SYNC=1.
    uint64_t total256 = 256ull * 256ull * 4ull;
    SimTex t256 = {.target = 1, .layers = 1, .width = 256, .height = 256, .flags = 0, .mem = cpu, .total = total256};
    SimBackend b256 = {.pool_valid = false, .gpu_copy = gpu};
    sim_upload_frame(&t256, &b256, 0, true);
    CHECK(b256.uploaded == true);
    CHECK(b256.dynamic == false);
    CHECK(b256.upload_count == 1);

    free(cpu);
    free(gpu);
    snaps_reset();
    return 0;
}

int main(void) {
    if (test_env_and_classification() != 0) return 1;
    // 260x260 RGBA8 splat tile (f0x25, 270.4 KB), mutated on frame 6 (non-multiple of 8)
    if (test_sync_detection_tile(260, 260, 4, 6) != 0) return 1;
    // 260x260 R8 weight tile (f0x1, 67.6 KB), mutated on frame 5
    if (test_sync_detection_tile(260, 260, 1, 5) != 0) return 1;
    // 96x96 RGBA8 tile (36.8 KB), mutated on frame 3
    if (test_sync_detection_tile(96, 96, 4, 3) != 0) return 1;
    if (test_env_disable_and_static_unchanged() != 0) return 1;

    printf("PASS: test_terrain_tile_sync (classification, env override, 260x260/96x96 frame-0 sync)\n");
    return 0;
}
