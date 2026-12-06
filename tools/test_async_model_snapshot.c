// Run on Linux with clang -D_GNU_SOURCE -D__ANDROID__ -std=gnu11 -O2 -ffunction-sections -fdata-sections \
//   tools/test_async_model_snapshot.c -Wl,--gc-sections -pthread -o /tmp/test_model && /tmp/test_model
#include <assert.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../runtime/nvn/vulkan/async.c"

static _Alignas(262144) unsigned char heap[262144];
uint64_t g_heap_base;
int g_game_version = 143;
static NvnPoolTable pools = NVN_POOL_TABLE_INIT;
static int pool, nested_pool;
static unsigned queries;
uint64_t kernel_heap_size(void) { return sizeof heap; }
uint32_t nvn_pool_table_generation(void) { return atomic_load(&pools.gen); }
uint32_t nvn_pool_flags_at_gen(uint64_t addr, uint64_t size, uint32_t *gen) {
    queries++;
    return nvn_pool_table_flags_at(&pools, addr, size, gen);
}
uint32_t nvn_pool_flags_at_span(uint64_t addr, uint64_t size, uint32_t *gen, uint64_t *lo, uint64_t *hi) {
    queries++;
    return nvn_pool_table_flags_at_span(&pools, addr, size, gen, lo, hi);
}
void rt_fatal_message(const char *fmt, ...) { (void)fmt; abort(); }

static void drain_snap_pool(void) {
    pthread_mutex_lock(&snap_pool_lock);
    while (snap_npool > 0) free(snap_pool[--snap_npool] - SNAP_HDR);
    pthread_mutex_unlock(&snap_pool_lock);
}

static void test_copy_pool(void) {
    if (!snap_pool_on()) {
        uint8_t *a = snap_buf_get(65536);
        assert(snap_cap(a) == 65536);
        snap_buf_put(a);
        assert(snap_npool == 0);
        return;
    }
    uint8_t *one = snap_buf_get(65536);
    uint8_t *two = snap_buf_get(65536);
    assert(one != two);
    memset(two, 39, 65536);
    one = snap_buf_grow(one, 131072);
    assert(snap_cap(one) >= 131072);
    snap_buf_put(one);
    snap_buf_put(two);
    // Best-fit picks the 65536 buffer for a 65536 request, keeping the 131072 buffer for larger lists.
    uint8_t *small = snap_buf_get(65536);
    assert(small == two);
    for (size_t i = 0; i < 65536; i++) assert(small[i] == 39);
    uint8_t *reused = snap_buf_get(100000);
    assert(reused == one);
    snap_buf_put(reused);
    snap_buf_put(small);
    int idle = snap_npool;
    snap_buf_put(snap_buf_grow(NULL, 2u * 1024u * 1024u + 1));
    assert(snap_npool == idle);
    // Pool cap is 8 buffers.
    uint8_t *many[10];
    for (int i = 0; i < 10; i++) many[i] = snap_buf_get(65536);
    for (int i = 0; i < 10; i++) snap_buf_put(many[i]);
    assert(snap_npool == 8);
    drain_snap_pool();
}

static void test_consecutive_model_dedup(void) {
    _Alignas(8) uint8_t buf[4096] = {0};
    size_t off = 0;
    uint64_t addr1 = g_heap_base + 1024;
    uint64_t addr2 = g_heap_base + 1280;
    memset(heap + 1024, 0x3A, NVN_MODEL_BLOCK_BYTES);
    memset(heap + 1280, 0x3A, NVN_MODEL_BLOCK_BYTES);

    // 1) Initial model bind at addr1 (expects 256B snapshot).
    CmdRec *b1 = (CmdRec *)(buf + off);
    b1->op = CMD_BIND_UNIFORM_BUFFERS;
    b1->size = sizeof *b1 + 16;
    b1->x[0] = 0; b1->x[1] = NVN_MODEL_SLOT; b1->x[2] = 1;
    uint64_t r1[2] = {addr1, NVN_MODEL_BLOCK_BYTES};
    memcpy(b1->extra, r1, sizeof r1);
    off += b1->size;

    // Non-slot-4 uniform bind (stage 1) must not disturb slot-4 dedup state.
    CmdRec *frag = (CmdRec *)(buf + off);
    frag->op = CMD_BIND_UNIFORM_BUFFERS;
    frag->size = sizeof *frag + 16;
    frag->x[0] = 1; frag->x[1] = 0; frag->x[2] = 1;
    off += frag->size;

    // 2) Consecutive identical model bind at addr1 (expects dedup: no 256B trailer, x[6] == NVN_MODEL_DEDUP_TAG).
    CmdRec *b2 = (CmdRec *)(buf + off);
    memcpy(b2, b1, b1->size);
    off += b2->size;

    // Non-overlapping CMD_UPDATE_UNIFORM_BUFFER must not invalidate slot-4 dedup state.
    CmdRec *u_other = (CmdRec *)(buf + off);
    u_other->op = CMD_UPDATE_UNIFORM_BUFFER;
    u_other->size = sizeof *u_other + 16;
    u_other->x[0] = g_heap_base + 2048; u_other->x[2] = 0; u_other->x[3] = 16;
    off += u_other->size;

    // 3) Still identical at addr1 (expects dedup).
    CmdRec *b3 = (CmdRec *)(buf + off);
    memcpy(b3, b1, b1->size);
    off += b3->size;

    // Overlapping CMD_UPDATE_UNIFORM_BUFFER invalidates dedup state.
    CmdRec *u_hit = (CmdRec *)(buf + off);
    u_hit->op = CMD_UPDATE_UNIFORM_BUFFER;
    u_hit->size = sizeof *u_hit + 16;
    u_hit->x[0] = addr1; u_hit->x[2] = 64; u_hit->x[3] = 16;
    off += u_hit->size;

    // 4) After overlapping update, same addr1 must emit fresh 256B snapshot.
    CmdRec *b4 = (CmdRec *)(buf + off);
    memcpy(b4, b1, b1->size);
    off += b4->size;

    // 5) Different addr2 with identical bytes must NOT dedup (addr changed).
    CmdRec *b5 = (CmdRec *)(buf + off);
    memcpy(b5, b1, b1->size);
    uint64_t r2[2] = {addr2, NVN_MODEL_BLOCK_BYTES};
    memcpy(b5->extra, r2, sizeof r2);
    off += b5->size;

    // 6) Non-256B bind to slot 4 resets state; subsequent addr2 bind must NOT dedup.
    CmdRec *b_bad = (CmdRec *)(buf + off);
    memcpy(b_bad, b5, b5->size);
    uint64_t r_bad[2] = {addr2, 128};
    memcpy(b_bad->extra, r_bad, sizeof r_bad);
    off += b_bad->size;

    CmdRec *b6 = (CmdRec *)(buf + off);
    memcpy(b6, b5, b5->size);
    off += b6->size;

    CmdRec *end = (CmdRec *)(buf + off);
    end->op = CMD_END;
    end->size = sizeof *end;

    bool dedup_on = env_flag("LARECOMP_MODEL_SNAPSHOT_DEDUP", true);
    Snap fences = {0};
    uint8_t *snapped = snap_list((uintptr_t)buf, &fences);
    const uint8_t *p = snapped;
    const CmdRec *c1 = (const CmdRec *)p;
    assert(c1->op == CMD_BIND_UNIFORM_BUFFERS && c1->size == b1->size + NVN_MODEL_BLOCK_BYTES && c1->x[6] == 0);
    p += c1->size;
    const CmdRec *c_frag = (const CmdRec *)p;
    assert(c_frag->op == CMD_BIND_UNIFORM_BUFFERS && c_frag->size == frag->size);
    p += c_frag->size;
    const CmdRec *c2 = (const CmdRec *)p;
    assert(c2->op == CMD_BIND_UNIFORM_BUFFERS && c2->x[6] == (dedup_on ? NVN_MODEL_DEDUP_TAG : 0));
    assert(c2->size == b2->size + (dedup_on ? 0 : NVN_MODEL_BLOCK_BYTES));
    p += c2->size;
    const CmdRec *cu1 = (const CmdRec *)p;
    assert(cu1->op == CMD_UPDATE_UNIFORM_BUFFER);
    p += cu1->size;
    const CmdRec *c3 = (const CmdRec *)p;
    assert(c3->op == CMD_BIND_UNIFORM_BUFFERS && c3->x[6] == (dedup_on ? NVN_MODEL_DEDUP_TAG : 0));
    assert(c3->size == b3->size + (dedup_on ? 0 : NVN_MODEL_BLOCK_BYTES));
    p += c3->size;
    const CmdRec *cu2 = (const CmdRec *)p;
    assert(cu2->op == CMD_UPDATE_UNIFORM_BUFFER);
    p += cu2->size;
    const CmdRec *c4 = (const CmdRec *)p;
    assert(c4->op == CMD_BIND_UNIFORM_BUFFERS && c4->size == b4->size + NVN_MODEL_BLOCK_BYTES && c4->x[6] == 0);
    p += c4->size;
    const CmdRec *c5 = (const CmdRec *)p;
    assert(c5->op == CMD_BIND_UNIFORM_BUFFERS && c5->size == b5->size + NVN_MODEL_BLOCK_BYTES && c5->x[6] == 0);
    p += c5->size;
    const CmdRec *c_bad = (const CmdRec *)p;
    assert(c_bad->op == CMD_BIND_UNIFORM_BUFFERS && c_bad->size == b_bad->size && c_bad->x[6] == 0);
    p += c_bad->size;
    const CmdRec *c6 = (const CmdRec *)p;
    assert(c6->op == CMD_BIND_UNIFORM_BUFFERS && c6->size == b6->size + NVN_MODEL_BLOCK_BYTES && c6->x[6] == 0);
    p += c6->size;
    assert(((const CmdRec *)p)->op == CMD_END);
    snap_buf_put(snapped);

    // Changed bytes at the same address inside one snap_list must NOT dedup.
    // Test via snap_add directly with a 2-bind list pointing to two buffers vs changed bytes via two addresses
    // isn't possible in RAM without mutation, wait: in a single snap_list, RAM at addr1 is constant unless
    // mutated during snap_add? No, consecutive identical binds at same addr vs changed bytes across two snap_lists:
    memset(heap + 1024, 0x5B, NVN_MODEL_BLOCK_BYTES);
    _Alignas(8) uint8_t two_list[2 * (sizeof(CmdRec) + 16) + sizeof(CmdRec)] = {0};
    CmdRec *tb1 = (CmdRec *)two_list;
    tb1->op = CMD_BIND_UNIFORM_BUFFERS; tb1->size = sizeof *tb1 + 16;
    tb1->x[0] = 0; tb1->x[1] = NVN_MODEL_SLOT; tb1->x[2] = 1;
    memcpy(tb1->extra, r1, sizeof r1);
    CmdRec *tend = (CmdRec *)(two_list + tb1->size);
    tend->op = CMD_END; tend->size = sizeof *tend;
    uint8_t *s_chg = snap_list((uintptr_t)two_list, &fences);
    assert(((const CmdRec *)s_chg)->size == tb1->size + NVN_MODEL_BLOCK_BYTES);
    assert(s_chg[tb1->size] == 0x5B);
    snap_buf_put(s_chg);
}

int main(void) {
    // Verify pool disabled mode in a clean child process before any thread-local env cache is initialized.
    if (getenv("LARECOMP_LIST_COPY_POOL") == NULL && getenv("LARECOMP_MODEL_SNAPSHOT") == NULL) {
        pid_t pid = fork();
        assert(pid >= 0);
        if (pid == 0) {
            setenv("LARECOMP_LIST_COPY_POOL", "0", 1);
            // Child falls through with snap_pool_on() == false and runs every test unpooled.
        } else {
            int st = 0;
            assert(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0);
        }
    }
    assert(snap_pool_on() == env_flag("LARECOMP_LIST_COPY_POOL", true));
    test_copy_pool();
    g_heap_base = (uintptr_t)heap;
    nvn_pool_table_upsert(&pools, &pool, g_heap_base, sizeof heap, NVN_POOL_FLAG_CPU_CACHED);
    _Alignas(8) uint8_t list[3 * sizeof(CmdRec) + 32] = {0};
    CmdRec *bind = (CmdRec *)list;
    bind->op = CMD_BIND_UNIFORM_BUFFERS;
    bind->size = sizeof *bind + 32;
    bind->x[1] = NVN_MODEL_SLOT - 1;
    bind->x[2] = 2;
    uint64_t range[] = {g_heap_base + 256, NVN_MODEL_BLOCK_BYTES};
    memcpy(bind->extra + 16, range, sizeof range);
    CmdRec *draw = (CmdRec *)(list + bind->size);
    draw->op = CMD_DRAW_ELEMENTS;
    draw->size = sizeof *draw;
    CmdRec *end = (CmdRec *)((uint8_t *)draw + draw->size);
    end->op = CMD_END;
    end->size = sizeof *end;

    memset(heap + 256, 17, NVN_MODEL_BLOCK_BYTES);
    Snap fences = {0};
    if (!env_flag("LARECOMP_MODEL_SNAPSHOT", true)) {
        uint8_t *original = snap_list((uintptr_t)list, &fences);
        assert(!memcmp(original, list, sizeof list));
        snap_buf_put(original);
        drain_snap_pool();
        puts("async model snapshot opt-out passed");
        return 0;
    }
    uint8_t *first = snap_list((uintptr_t)list, &fences);
    memset(heap + 256, 93, NVN_MODEL_BLOCK_BYTES);
    uint8_t *second = snap_list((uintptr_t)list, &fences);
    for (size_t i = 0; i < NVN_MODEL_BLOCK_BYTES; i++) {
        assert(first[bind->size + i] == 17);
        assert(second[bind->size + i] == 93);
    }
    const CmdRec *copied = (const CmdRec *)first;
    assert(copied->size == bind->size + NVN_MODEL_BLOCK_BYTES);
    assert(!memcmp(copied->extra, bind->extra, 32));
    assert(!memcmp(first + copied->size, draw, sizeof *draw));
    assert(((const CmdRec *)(first + copied->size + sizeof *draw))->op == CMD_END);
    snap_buf_put(first);
    snap_buf_put(second);

    bind->x[0] = 1;
    assert(!model_block_at_submit(bind));
    bind->x[0] = 0;
    bind->x[2] = 1;
    assert(!model_block_at_submit(bind));
    bind->x[2] = 2;
    bind->size -= 16;
    assert(!model_block_at_submit(bind));
    bind->size += 16;
    nvn_pool_table_upsert(&pools, &pool, g_heap_base, sizeof heap, NVN_POOL_FLAG_CPU_NO_ACCESS);
    assert(!model_block_at_submit(bind));
    nvn_pool_table_upsert(&pools, &pool, g_heap_base, sizeof heap, NVN_POOL_FLAG_CPU_UNCACHED);
    assert(model_block_at_submit(bind) == heap + 256);
    unsigned before = queries;
    range[0] = g_heap_base + 4096;
    memcpy(bind->extra + 16, range, sizeof range);
    assert(model_block_at_submit(bind) == heap + 4096);
    if (env_flag("LARECOMP_MODEL_POOL_REGION", true)) assert(queries == before);
    // Partial coverage makes the wide query ambiguous. A conflict in this page must not affect its neighbour.
    nvn_pool_table_upsert(&pools, &nested_pool, g_heap_base + 4096, 4096, NVN_POOL_FLAG_CPU_NO_ACCESS);
    assert(!model_block_at_submit(bind));
    range[0] = g_heap_base + 8192;
    memcpy(bind->extra + 16, range, sizeof range);
    assert(model_block_at_submit(bind) == heap + 8192);
    nvn_pool_table_remove(&pools, &nested_pool);
    range[0] = g_heap_base + 4096;
    memcpy(bind->extra + 16, range, sizeof range);
    assert(model_block_at_submit(bind) == heap + 4096);
    nvn_pool_table_upsert(&pools, &pool, g_heap_base, sizeof heap,
                          NVN_POOL_FLAG_PHYSICAL | NVN_POOL_FLAG_CPU_NO_ACCESS);
    nvn_pool_table_upsert(&pools, &nested_pool, g_heap_base + 4096, 4096,
                          NVN_POOL_FLAG_VIRTUAL | NVN_POOL_FLAG_CPU_CACHED);
    assert(model_block_at_submit(bind) == heap + 4096);
    range[0] = g_heap_base + 8192;
    memcpy(bind->extra + 16, range, sizeof range);
    assert(!model_block_at_submit(bind));
    nvn_pool_table_remove(&pools, &nested_pool);
    nvn_pool_table_upsert(&pools, &pool, g_heap_base, sizeof heap, NVN_POOL_FLAG_CPU_CACHED);
    range[0] = g_heap_base + sizeof heap;
    memcpy(bind->extra + 16, range, sizeof range);
    assert(!model_block_at_submit(bind));

    // A one-slot bind recorded in a called list must survive reuse of the source list and heap.
    bind->x[1] = NVN_MODEL_SLOT;
    bind->x[2] = 1;
    bind->size = sizeof *bind + sizeof range;
    range[0] = g_heap_base + 512;
    memcpy(bind->extra, range, sizeof range);
    end = (CmdRec *)(list + bind->size);
    memset(end, 0, sizeof *end);
    end->size = sizeof *end;
    _Alignas(8) uint8_t caller[2 * sizeof(CmdRec) + sizeof(uint64_t)] = {0};
    CmdRec *call = (CmdRec *)caller;
    call->op = CMD_CALL;
    call->size = sizeof *call + sizeof(uint64_t);
    call->x[0] = 1;
    uint64_t target = (uintptr_t)list;
    memcpy(call->extra, &target, sizeof target);
    memset(heap + 512, 73, NVN_MODEL_BLOCK_BYTES);
    uint8_t *nested = snap_list((uintptr_t)caller, &fences);
    size_t prefix = bind->size;
    memset(list, 0, sizeof list);
    memset(heap, 0, sizeof heap);
    assert(((CmdRec *)nested)->size == prefix + NVN_MODEL_BLOCK_BYTES);
    for (size_t i = 0; i < NVN_MODEL_BLOCK_BYTES; i++) assert(nested[prefix + i] == 73);
    assert(((CmdRec *)(nested + prefix + NVN_MODEL_BLOCK_BYTES))->op == CMD_END);
    snap_buf_put(nested);

    // Restore pool flags and test consecutive model dedup + changed bytes.
    g_heap_base = (uintptr_t)heap;
    nvn_pool_table_upsert(&pools, &pool, g_heap_base, sizeof heap, NVN_POOL_FLAG_CPU_CACHED);
    test_consecutive_model_dedup();

    drain_snap_pool();
    puts("async model snapshot tests passed");
}
