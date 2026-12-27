// Co-op for Tears of the Kingdom 1.4.3 (in progress). The plan is docs/ESTUDO-COOP-TOTK-2026-12-12.md; it follows
// BOTWRecompAndroid's co-op (its runtime/coop.c, a port of SavageWind-Coop's game side: github.com/Jaumjvrs/
// SavageWind-Coop, MIT, Copyright (c) 2026 Revivedx and the Savage Wind Recomp contributors). The decisions are BOTW's:
// up to 4 phones, all in sync; the world is the host's (Genshin-style); no split screen; LAN / hotspot first, the
// internet through invite codes with no server of ours.
//
// Unlike BOTW, TOTK has no co-op mod to port: every game address here is our own finding (no decompilation, no RTTI
// for the game's classes in main: only strings). Until a phase's addresses are found the phase does nothing.
//
// rt_coop_frame runs once per game frame on the game's main thread (native.c: the frame controller's step-ratio fix,
// 0x70002daa54), because guest functions must run on a guest thread.
//
// P0 (done 14/12): the per-frame hook; the network (runtime/coop_net.c, BOTW's main, with TOTK's own magics, invite
//     prefix "TOTK-" and ports 47100 / 47101); the player actor, teleport, creating and removing actors, the current map.
// P1 (now, players_step): our position, facing and map go to the others; each of them is shown by a puppet (a second
//     "Player" actor) moved to where they are, on the same map.
//   TOTK_COOP_PORT=<port> hosts, TOTK_COOP_PEER=<ip>[:<port>] joins (TOTK_COOP_CODE, TOTK_COOP_NAME: coop_net.c);
//   LARECOMP_COOP_PROBE=1 logs the hook's rate and thread, the players heard of and the puppets, once a second;
//   LARECOMP_COOP_GHOST=<frames> (one phone) a pretend player replays our own state late, 2 m to the right.
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#if defined(__linux__) || defined(__ANDROID__)
#include <sys/syscall.h>
#endif

#include "coop_net.h"
#include "cpu.h"
#include "platform.h"
#include "rt.h"

static int env_on(const char *name) {
    const char *v = getenv(name);
    return v && *v && strcmp(v, "0") != 0;
}

// Co-op asked for by the environment in this run (latched at the first call: then the network starts at the first frame).
// Without it the co-op runs while the menu's room is up (coop_net_on).
bool rt_coop_wanted(void) {
    static int wanted = -1;
    if (wanted < 0) wanted = getenv("TOTK_COOP_PORT") || getenv("TOTK_COOP_PEER") || env_on("LARECOMP_COOP");
    return wanted;
}

static long thread_id(void) {
#if defined(__linux__) || defined(__ANDROID__)
    return (long)syscall(SYS_gettid);
#else
    return 0;
#endif
}

// The network, once: from the environment (else the Multiplayer menu starts it).
static void net_start_once(void) {
    static bool tried;
    if (tried || !rt_coop_wanted()) return;
    tried = true;
    CoopNetConfig cfg;
    if (!coop_net_env_config(&cfg)) {
        LOG("[coop] no TOTK_COOP_PORT / TOTK_COOP_PEER: the network stays off\n");
        return;
    }
    if (coop_net_start(&cfg))
        LOG("[coop] network on: %s, port %d\n", cfg.mode == COOP_MODE_HOST ? "host" : "join", cfg.port);
    else
        LOG("[coop] network not started: %s\n", coop_net_error());
}

// ---- P0 search (dev only): where the game keeps Link's position.
// LARECOMP_COOP_SCAN=<x>,<y>,<z>[,<tolerance>] (the save's PlayerStatus.SavePos: Link stands there after a load):
// every 10 s from frame 600 the guest's writable memory is searched for that point, as three floats in a row (a
// vector) and as a matrix's translation column (floats 16 bytes apart: sead::Matrix34f, translation at +0x0c/+0x1c/
// +0x2c). The first search with more than LARECOMP_COOP_SCAN_MIN hits (default 50: the world, not the title's save
// data) keeps them as candidates; every later one rereads the candidates and logs those that moved (Link walked), with
// their region and the 8-byte words around them (a vtable at an object's start shows as main+offset). On the game
// thread, so no region goes away under the search.
typedef struct { uint64_t a; float v[3]; uint8_t kind, told; } ScanCand;
static void scan_read(const ScanCand *k, float out[3]) {
    const float *f = (const float *)(uintptr_t)k->a;
    out[0] = f[0], out[1] = k->kind == 1 ? f[1] : f[4], out[2] = k->kind == 1 ? f[2] : f[8];
}
static void scan_words(uint64_t a, uint64_t lo, uint64_t hi) {
    uint64_t from = (a & ~7ull) >= lo + 0x80 ? (a & ~7ull) - 0x80 : lo;
    char line[900];
    int n = 0;
    for (uint64_t p = from; p < (a & ~7ull) + 0x10 && p + 8 <= hi && n < (int)sizeof line - 40; p += 8) {
        uint64_t w = *(const uint64_t *)(uintptr_t)p;
        if (w >= MAIN_BASE && w < MAIN_BASE + 0x4000000ull)
            n += snprintf(line + n, sizeof line - n, " [%+d]main+%llx", (int)(p - a), (unsigned long long)(w - MAIN_BASE));
        else if (w)
            n += snprintf(line + n, sizeof line - n, " [%+d]%llx", (int)(p - a), (unsigned long long)w);
    }
    LOG("[coop-scan]   words:%s\n", line);
}
// The pointer chains from main's static data (data + bss, 1.4.3: main+0x3569000 .. main+0x3adf000) to the moved points:
// main+S -> object (the point at +off, off < 0x1000), or main+S -> Q, [Q + k] -> object (k < 0x400). Q must be inside a
// writable region (regions sorted by address).
static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}
static int region_of(const uint64_t *ra, const uint64_t *rs, int nr, uint64_t a) {
    int lo = 0, hi = nr - 1;
    while (lo <= hi) {
        int m = (lo + hi) / 2;
        if (a < ra[m]) hi = m - 1;
        else if (a >= ra[m] + rs[m]) lo = m + 1;
        else return m;
    }
    return -1;
}
// the first point at or after v (sorted pts): v points into its object when that point is less than 0x1000 after v
static int64_t point_after(const uint64_t *pts, int np, uint64_t v) {
    int lo = 0, hi = np;
    while (lo < hi) {
        int m = (lo + hi) / 2;
        if (pts[m] < v) lo = m + 1;
        else hi = m;
    }
    return lo < np && pts[lo] - v < 0x1000 ? (int64_t)(pts[lo] - v) : -1;
}
static void scan_chains(uint64_t *pts, int np, const uint64_t *ra, const uint64_t *rs, int nr) {
    qsort(pts, np, sizeof *pts, cmp_u64);
    uint64_t lo = MAIN_BASE + 0x3569000ull, hi = MAIN_BASE + 0x3adf000ull, t0 = plat_now_ns();
    int n1 = 0, n2 = 0;
    for (uint64_t s = lo; s < hi; s += 8) {
        uint64_t q = *(const uint64_t *)(uintptr_t)s;
        if (q < GUEST_LO || q >= GUEST_HI) continue;
        int64_t off = point_after(pts, np, q);
        if (off >= 0 && n1 < 200) {
            n1++;
            LOG("[coop-chain] main+%llx -> %llx, point at +%llx\n", (unsigned long long)(s - MAIN_BASE), (unsigned long long)q,
                (unsigned long long)off);
        }
        int r = region_of(ra, rs, nr, q);
        if (r < 0) continue;
        uint64_t end = ra[r] + rs[r];
        for (uint64_t k = 0; k < 0x400 && q + k + 8 <= end; k += 8) {
            uint64_t v = *(const uint64_t *)(uintptr_t)(q + k);
            if (v < GUEST_LO || v >= GUEST_HI) continue;
            int64_t o2 = point_after(pts, np, v);
            if (o2 >= 0 && n2 < 300) {
                n2++;
                LOG("[coop-chain] main+%llx -> %llx [+%llx] -> %llx, point at +%llx\n", (unsigned long long)(s - MAIN_BASE),
                    (unsigned long long)q, (unsigned long long)k, (unsigned long long)v, (unsigned long long)o2);
            }
        }
    }
    LOG("[coop-chain] %d one-step and %d two-step chains to %d points, %.0f ms\n", n1, n2, np, (plat_now_ns() - t0) / 1e6);
}
static ScanCand cand[8192];
static int ncand = -1;
static uint64_t ra[16384], rs[16384];
static int nr;
static void scan_point(uint64_t frame) {
    static int on = -1, scans, min_hits = 50;
    static float want[3], tol = 0.5f, up;
    if (on < 0) {
        const char *v = getenv("LARECOMP_COOP_SCAN");
        on = v && sscanf(v, "%f,%f,%f,%f", &want[0], &want[1], &want[2], &tol) >= 3;
        if (getenv("LARECOMP_COOP_SCAN_MIN")) min_hits = atoi(getenv("LARECOMP_COOP_SCAN_MIN"));
        // LARECOMP_COOP_SCAN_UP=<m>: y only from tolerance to <m> above the point (a body's centre of mass, not its feet)
        if (getenv("LARECOMP_COOP_SCAN_UP")) up = strtof(getenv("LARECOMP_COOP_SCAN_UP"), NULL);
    }
    if (!on || frame < 600 || frame % 300 || scans >= 60) return;
    scans++;
    uint64_t t0 = plat_now_ns();
    if (ncand < 0) {
        extern int kernel_data_regions(uint64_t *addr, uint64_t *size, int max);
        nr = kernel_data_regions(ra, rs, 16384);
        int hits = 0;
        for (int r = 0; r < nr; r++) {
            const uint8_t *lo = (const uint8_t *)(uintptr_t)ra[r];
            for (uint64_t o = 0; o + 48 <= rs[r]; o += 4) {
                const float *f = (const float *)(lo + o);
                if (!(fabsf(f[0] - want[0]) < tol)) continue;
                int kind = 0;
                float y1 = f[1] - want[1], y4 = f[4] - want[1];
                bool ok1 = up > 0 ? y1 >= tol && y1 <= up : fabsf(y1) < tol, ok4 = up > 0 ? y4 >= tol && y4 <= up : fabsf(y4) < tol;
                if (ok1 && fabsf(f[2] - want[2]) < tol) kind = 1;
                else if (ok4 && fabsf(f[8] - want[2]) < tol) kind = 2;
                if (!kind) continue;
                if (hits < 8192) {
                    ScanCand *k = &cand[hits];
                    k->a = ra[r] + o, k->kind = (uint8_t)kind, k->told = 0;
                    scan_read(k, k->v);
                }
                hits++;
            }
        }
        LOG("[coop-scan] #%d: %d hits for %.2f %.2f %.2f +-%.2f, %.0f ms%s\n", scans, hits, want[0], want[1], want[2], tol,
            (plat_now_ns() - t0) / 1e6, hits > min_hits ? ": kept as candidates" : "");
        if (hits > min_hits) ncand = hits < 8192 ? hits : 8192;
        return;
    }
    int moved = 0, logged = 0;
    for (int i = 0; i < ncand; i++) {
        ScanCand *k = &cand[i];
        int r = 0;
        while (r < nr && !(k->a >= ra[r] && k->a < ra[r] + rs[r])) r++;
        if (r == nr) continue;
        float v[3];
        scan_read(k, v);
        float dx = v[0] - k->v[0], dy = v[1] - k->v[1], dz = v[2] - k->v[2], d = sqrtf(dx * dx + dy * dy + dz * dz);
        if (!(d > 0.3f && d < 200.0f)) continue;
        moved++;
        if (logged >= 48) continue;
        logged++;
        LOG("[coop-scan] #%d moved %s %llx (region %llx +%llx): %.3f %.3f %.3f (%.2f m)\n", scans, k->kind == 1 ? "vec" : "mtx",
            (unsigned long long)k->a, (unsigned long long)ra[r], (unsigned long long)rs[r], v[0], v[1], v[2], d);
        if (!k->told) k->told = 1, scan_words(k->a, ra[r], ra[r] + rs[r]);
    }
    LOG("[coop-scan] #%d: %d of %d candidates moved, %.0f ms\n", scans, moved, ncand, (plat_now_ns() - t0) / 1e6);
    static bool chained;
    if (!chained && moved >= 20) {
        chained = true;
        static uint64_t pts[8192];
        int np = 0;
        for (int i = 0; i < ncand; i++) {
            float v[3];
            scan_read(&cand[i], v);
            float dx = v[0] - cand[i].v[0], dz = v[2] - cand[i].v[2];
            if (dx * dx + dz * dz > 0.09f) pts[np++] = cand[i].a;
        }
        scan_chains(pts, np, ra, rs, nr);
    }
}


// ---- P0 nudge (dev only): LARECOMP_COOP_NUDGE=1, after the search kept its candidates and with Link standing still:
// one candidate at a time, x += 2 m once, then 6 frames later Link's position is read through the chemistry system's
// copy ([main+0x3a4e6e0] + 0x50). A copy the game derives from Link is rewritten and changes nothing; the copy the game
// takes Link's position from moves him 2 m. Every candidate that moved Link more than 0.3 m is logged with its words.
static bool link_pos(float out[3]) {
    uint64_t o = *(const uint64_t *)(uintptr_t)(MAIN_BASE + 0x3a4e6e0ull);
    if (o < GUEST_LO || o >= GUEST_HI || region_of(ra, rs, nr, o) < 0) return false;
    memcpy(out, (const void *)(uintptr_t)(o + 0x50), 12);
    return true;
}
// ---- P0 watch (dev only), with LARECOMP_WATCH_READ_DELAY=1: the runtime's range watch (dispatch.c) logs every function
// that reads or writes the bytes once, with main+offset and its registers, until the game's first write
// (rt_range_watch_once). LARECOMP_COOP_WATCH=1: from frame 2400, Link's position in the chemistry system ([main+0x3a4e6e0]
// + 0x50). LARECOMP_COOP_WATCH=2: the player actor's position (+0x2b4), once actor_step found the actor.
extern void rt_range_watch_once(uint64_t lo, uint64_t hi);
static int watch_mode(void) {
    static int on = -1;
    if (on < 0) on = getenv("LARECOMP_COOP_WATCH") ? atoi(getenv("LARECOMP_COOP_WATCH")) : 0;
    return on;
}
static void watch_step(uint64_t frame) {
    static bool done;
    if (done || watch_mode() != 1 || frame < 2400) return;
    uint64_t o = *(const uint64_t *)(uintptr_t)(MAIN_BASE + 0x3a4e6e0ull);
    if (o < GUEST_LO || o >= GUEST_HI) return;
    LOG("[coop-watch] watching %llx (Link's position in the chemistry system)\n", (unsigned long long)(o + 0x50));
    rt_range_watch_once(o + 0x50, o + 0x5c);
    done = true;
}

// ---- P0 player actor (dev only): LARECOMP_COOP_ACTOR=1. Found 13/12 in main+0x7216f0, the function that hands Link's
// position to the chemistry system and others (main+0x7224b8 writes the chemistry copy): its object (vtable
// main+0x36d8228) -> [+0x10] a list of systems (count at +0x50, array at +0x58) -> entry 13 (+0x68), the camera system
// (vtable main+0x36d8598, "PlayerCamera"), cast through its virtual 0 -> an array of 0x70-byte entries ([+0x28], count
// [+0x20]); the last one holds an actor link: [+8] the actor's slot, [+0x10] its id. main+0x2804d0 resolves it: the
// slot's id ([+0x48]) must match, the actor is [slot+0x40], its state [actor+0x24] 2..6 (7..11: going away). The
// position the camera follows is the actor's +0x2b4 (x, y, z). The cast's virtual is not called here (no guest calls
// from this hook yet): the entry is taken as the cast's result, and the chain is checked at each step.
// From frame 1800, every 5 s until found: the object is searched for by its vtable, the chain followed and logged, the
// actor's first 0x340 bytes dumped, and the chains from main's static data to the actor and its slot searched.
static bool can_read(uint64_t a, uint64_t n) {
    if (a >= MAIN_BASE && a + n <= MAIN_BASE + 0x3adf000ull) return true;
    if (a < GUEST_LO || a >= GUEST_HI) return false;
    int r = region_of(ra, rs, nr, a);
    return r >= 0 && a + n <= ra[r] + rs[r];
}
static uint64_t rd64(uint64_t a) { return can_read(a, 8) ? *(const uint64_t *)(uintptr_t)a : 0; }
static uint64_t find_by_vtable(uint64_t vt, int *count) {
    uint64_t first = 0;
    *count = 0;
    for (int r = 0; r < nr; r++)
        for (uint64_t o = 0; o + 8 <= rs[r]; o += 8)
            if (*(const uint64_t *)(uintptr_t)(ra[r] + o) == vt) {
                if (!first) first = ra[r] + o;
                ++*count;
            }
    return first;
}
static void peek_dump(uint64_t a, uint64_t len);
static uint64_t g_player;  // (the actor found, for the watch and later phases)
// LARECOMP_COOP_TELEPORT=1 (dev only): the Player actor's virtual 64 (main+0x6c9ad0, 13/12) builds a matrix from the
// actor's transform (rotation rows at +0x2c0, position at +0x2b4) and, with bit 0 of its second argument, hands it to
// the physics body (its virtual at +0xc0) - the way back of the per-frame copy that rewrites +0x2b4. Test: x += 3 m at
// +0x2b4, then that virtual (actor, 1), on this guest thread with its registers saved around the call.
static void teleport_test(Cpu *c) {
    uint64_t vt = rd64(g_player), fn = rd64(vt + 64 * 8);
    if (fn != MAIN_BASE + 0x6c9ad0ull) {
        LOG("[coop-tp] the actor's virtual 64 is %llx, not main+6c9ad0: no call\n", (unsigned long long)fn);
        return;
    }
    static Cpu saved;
    memcpy(&saved, c, sizeof saved);
    float *p = (float *)(uintptr_t)(g_player + 0x2b4);
    float before = p[0];
    p[0] += 3.0f;
    c->x[0] = g_player, c->x[1] = 1;
    extern void guest_call(Cpu *c, uint64_t addr);
    guest_call(c, fn);
    memcpy(c, &saved, 336);  // (x0-x30, sp, pc, flags, TLS, exclusive, FP control: not the gate's padding)
    memcpy(c->v, saved.v, sizeof c->v);
    LOG("[coop-tp] x %.3f -> %.3f, virtual 64 called (actor %llx)\n", before, p[0], (unsigned long long)g_player);
}
// LARECOMP_COOP_SPAWN=<actor name> (dev only): once, at frame 2800, the game's actor creation (main+0x599670, 108 callers,
// the AI action ExecuteGenericRequestCreateActor's way, 13/12) with that name, 2 m over Link's x. Its arguments, as that
// action passes them: x0 the actor manager [main+0x3ad7450], x1 -> {const char *name}, x2 -> the creation argument
// (+0 position, +0xc the 3x3 rotation, +0x30 scale, +0x40 a pointer the other caller fills with main+0x2d027d8, then
// zeros up to a byte 3 at +0x90), x3 -> the handle (8 bytes, kept), w4 1, x5-x7 0, and on the stack a byte and two
// words of 0. The structs go below the guest's stack pointer; the handle stays in coop's memory.
static uint64_t g_spawn_handle, g_spawned_actor;
// A game function called from the co-op hook, on the game's thread: up to 4 arguments, the guest's registers saved
// around the call; returns x0.
static uint64_t call_game(Cpu *c, uint64_t fn, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3) {
    static Cpu saved;
    memcpy(&saved, c, sizeof saved);
    c->sp = (c->sp - 0x100) & ~15ull;
    c->x[0] = a0, c->x[1] = a1, c->x[2] = a2, c->x[3] = a3;
    extern void guest_call(Cpu *c, uint64_t addr);
    guest_call(c, fn);
    uint64_t r = c->x[0];
    memcpy(c, &saved, 336);
    memcpy(c->v, saved.v, sizeof c->v);
    return r;
}
static void spawn_test(Cpu *c, const char *name) {
    uint64_t mgr = rd64(MAIN_BASE + 0x3ad7450ull);
    if (!mgr) { LOG("[coop-spawn] no actor manager\n"); return; }
    static Cpu saved;
    memcpy(&saved, c, sizeof saved);
    uint64_t sp = (c->sp - 0x400) & ~15ull;
    uint8_t *b = (uint8_t *)(uintptr_t)sp;
    memset(b, 0, 0x300);
    char *nm = (char *)(b + 0x200);
    snprintf(nm, 0x80, "%s", name);
    *(uint64_t *)(b + 0x20) = (uint64_t)(uintptr_t)nm;
    float *arg = (float *)(b + 0x28);
    const float *pos = (const float *)(uintptr_t)(g_player + 0x2b4);
    const float *rot = (const float *)(uintptr_t)(g_player + 0x2c0);  // (rows; the third column is Link's forward)
    arg[0] = pos[0] + 2.0f * rot[0], arg[1] = pos[1] + 1.5f, arg[2] = pos[2] + 2.0f * rot[8];  // (2 m to Link's side, 1.5 m up: it should fall)
    arg[3] = 1, arg[7] = 1, arg[11] = 1;  // (identity rotation)
    arg[12] = 1, arg[13] = 1, arg[14] = 1;  // (scale)
    *(uint64_t *)(b + 0x28 + 0x40) = MAIN_BASE + 0x2d027d8ull;
    b[0x28 + 0x90] = 3;
    c->sp = sp;  // (the stack arguments at sp+0, +8, +0x10: zero)
    c->x[0] = mgr, c->x[1] = sp + 0x20, c->x[2] = sp + 0x28, c->x[3] = (uint64_t)(uintptr_t)&g_spawn_handle;
    c->x[4] = 1, c->x[5] = 0, c->x[6] = 0, c->x[7] = 0;
    extern void guest_call(Cpu *c, uint64_t addr);
    LOG("[coop-spawn] creating \"%s\" at %.2f %.2f %.2f (manager %llx)\n", name, arg[0], arg[1], arg[2], (unsigned long long)mgr);
    guest_call(c, MAIN_BASE + 0x599670ull);
    uint64_t ret = c->x[0];
    memcpy(c, &saved, 336);
    memcpy(c->v, saved.v, sizeof c->v);
    LOG("[coop-spawn] returned %llx, handle %llx\n", (unsigned long long)ret, (unsigned long long)g_spawn_handle);
}
static void actor_step(uint64_t frame, Cpu *cpu) {
    static int on = -1, tries;
    static uint64_t obj;
    if (on < 0) on = env_on("LARECOMP_COOP_ACTOR");
    if (on && g_player && frame % 60 == 0) {  // (after: the actor's position next to the chemistry copy, 2 s apart)
        static int told;
        float p[3] = {0}, c[3] = {0};
        extern int kernel_data_regions(uint64_t *addr, uint64_t *size, int max);
        nr = kernel_data_regions(ra, rs, 16384);
        static uint64_t teleported;  // LARECOMP_COOP_TELEPORT=1: once at frame 2700, x += 3 m and the actor's virtual 64
        if (!teleported && frame >= 2700 && env_on("LARECOMP_COOP_TELEPORT") && can_read(g_player + 0x2b4, 12)) {
            teleported = frame;
            teleport_test(cpu);
        }
        static uint64_t spawned;
        const char *sp_name = getenv("LARECOMP_COOP_SPAWN");
        if (!spawned && frame >= 2800 && sp_name && *sp_name && can_read(g_player + 0x2b4, 12)) {
            spawned = frame;
            spawn_test(cpu, sp_name);
        }
        // The second step (the AI action's: main+0x1877160 -> 0x89fe48): once the handle's object is in state 3 (created),
        // main+0x89fe48(&handle, 1) takes the actor out of it - main+0x50d6bc(object, 1) calls main+0x9d5414(actor, 1, 0)
        // first - frees the handle and returns the actor. LARECOMP_COOP_SPAWN_PLACE=0 leaves it out (the 13/12 21:20 test).
        static int place = -1;
        if (place < 0) place = getenv("LARECOMP_COOP_SPAWN_PLACE") ? atoi(getenv("LARECOMP_COOP_SPAWN_PLACE")) : 1;
        if (place && spawned && !g_spawned_actor && g_spawn_handle && (rd64(g_spawn_handle) & 0xffff) == 3) {
            uint64_t want = rd64(g_spawn_handle + 8);
            g_spawned_actor = call_game(cpu, MAIN_BASE + 0x89fe48ull, (uint64_t)(uintptr_t)&g_spawn_handle, 1, 0, 0);
            LOG("[coop-spawn] frame %llu: placed: main+89fe48 returned %llx (handle's actor %llx), handle now %llx\n",
                (unsigned long long)frame, (unsigned long long)g_spawned_actor, (unsigned long long)want, (unsigned long long)g_spawn_handle);
        }
        // LARECOMP_COOP_DELETE=1: 300 frames after it entered the world, the actor's delete request, main+0x63baa8(actor, 0)
        // (what the AI action OneShotGenericDeleteThisActor reaches: main+0x2534c54 -> 0x63baa8 or 0x63b6b0, 13/12).
        static uint64_t placed_at, deleted_at;
        if (g_spawned_actor && !placed_at) placed_at = frame;
        if (g_spawned_actor && !deleted_at && frame >= placed_at + 300 && env_on("LARECOMP_COOP_DELETE")) {
            deleted_at = frame;
            uint32_t st = *(const uint32_t *)(uintptr_t)(g_spawned_actor + 0x24);
            LOG("[coop-spawn] frame %llu: deleting the apple %llx (state %u)\n", (unsigned long long)frame, (unsigned long long)g_spawned_actor, st);
            uint64_t r = call_game(cpu, MAIN_BASE + 0x63baa8ull, g_spawned_actor, 0, 0, 0);
            LOG("[coop-spawn] main+63baa8 returned %llx, state now %u\n", (unsigned long long)r, *(const uint32_t *)(uintptr_t)(g_spawned_actor + 0x24));
        }
        if (deleted_at && frame > deleted_at && frame - deleted_at <= 120 && (frame - deleted_at) % 10 == 0 && can_read(g_spawned_actor, 0x30)) {
            const char *nm = can_read(rd64(g_spawned_actor + 0x18), 16) ? (const char *)(uintptr_t)rd64(g_spawned_actor + 0x18) : "?";
            LOG("[coop-spawn] frame %llu: after delete: vtable %llx, name \"%.20s\", state %u\n", (unsigned long long)frame,
                (unsigned long long)rd64(g_spawned_actor), nm, *(const uint32_t *)(uintptr_t)(g_spawned_actor + 0x24));
        }
        if (g_spawned_actor && !deleted_at && (frame - spawned) % 30 == 0 && frame - spawned <= 900 && can_read(g_spawned_actor + 0x2b4, 12)) {
            const float *q = (const float *)(uintptr_t)(g_spawned_actor + 0x2b4);
            LOG("[coop-spawn] frame %llu: apple %.2f %.2f %.2f, state %u\n", (unsigned long long)frame, q[0], q[1], q[2],
                *(const uint32_t *)(uintptr_t)(g_spawned_actor + 0x24));
        }
        if (spawned && !g_spawned_actor && g_spawn_handle && (frame - spawned) % 60 == 0 && frame - spawned <= 600) {
            uint64_t o = rd64(g_spawn_handle + 8);
            LOG("[coop-spawn] frame %llu: handle %llx -> %llx %llx\n", (unsigned long long)frame, (unsigned long long)g_spawn_handle,
                (unsigned long long)rd64(g_spawn_handle), (unsigned long long)o);
            if (frame - spawned == 120 && o) peek_dump(o, 0x80);
            uint64_t a = o;  // (the handle's second word is the actor itself, 13/12)
            if (a && can_read(a + 0x2b4, 12)) {
                const float *q = (const float *)(uintptr_t)(a + 0x2b4);
                const char *nm = can_read(rd64(a + 0x18), 32) ? (const char *)(uintptr_t)rd64(a + 0x18) : "?";
                LOG("[coop-spawn]   actor %llx \"%.40s\" at %.2f %.2f %.2f\n", (unsigned long long)a, nm, q[0], q[1], q[2]);
            }
        }
        static uint64_t nudged;  // LARECOMP_COOP_ACTOR_NUDGE=1: once, 10 s after the actor is found, x += 2 m at +0x2b4
        if (!nudged && frame > 2400 && env_on("LARECOMP_COOP_ACTOR_NUDGE") && can_read(g_player + 0x2b4, 12)) {
            nudged = frame;
            *(float *)(uintptr_t)(g_player + 0x2b4) += 2.0f;
            LOG("[coop-actor] frame %llu: nudged the actor's x by +2 m\n", (unsigned long long)frame);
        }
        if (told++ < 60 && can_read(g_player + 0x2a0, 0x40)) {
            memcpy(p, (const void *)(uintptr_t)(g_player + 0x2b4), 12);
            link_pos(c);
            LOG("[coop-actor] frame %llu: actor +0x2b4 %.3f %.3f %.3f, chemistry %.3f %.3f %.3f, state %u\n",
                (unsigned long long)frame, p[0], p[1], p[2], c[0], c[1], c[2], (uint32_t)rd64(g_player + 0x24));
        }
    }
    if (!on || g_player || frame < 1800 || frame % 150 || tries >= 40) return;
    tries++;
    extern int kernel_data_regions(uint64_t *addr, uint64_t *size, int max);
    nr = kernel_data_regions(ra, rs, 16384);
    uint64_t t0 = plat_now_ns();
    const uint64_t vt_obj = MAIN_BASE + 0x36d8228ull, vt_cam = MAIN_BASE + 0x36d8598ull;
    if (!obj || rd64(obj) != vt_obj) {
        int n;
        obj = find_by_vtable(vt_obj, &n);
        LOG("[coop-actor] #%d: %d objects with vtable main+36d8228, first %llx (%.0f ms)\n", tries, n, (unsigned long long)obj,
            (plat_now_ns() - t0) / 1e6);
        if (!obj) return;
    }
    uint64_t list = rd64(obj + 0x10), n = rd64(list + 0x50) & 0xffffffffu, arr = rd64(list + 0x58);
    uint64_t cam = n >= 0xe ? rd64(arr + 0x68) : 0;
    uint64_t cvt = rd64(cam);
    LOG("[coop-actor] #%d: object %llx, systems %llx (%llu at %llx), camera system %llx (vtable %s%llx)\n", tries,
        (unsigned long long)obj, (unsigned long long)list, (unsigned long long)n, (unsigned long long)arr,
        (unsigned long long)cam, cvt >= MAIN_BASE ? "main+" : "", (unsigned long long)(cvt >= MAIN_BASE ? cvt - MAIN_BASE : cvt));
    if (!cam) return;
    if (cvt != vt_cam) LOG("[coop-actor]   (not the camera's vtable main+36d8598: the cast may return another object)\n");
    int64_t cnt = (int32_t)(rd64(cam + 0x20) & 0xffffffffu);
    uint64_t ents = rd64(cam + 0x28);
    if (cnt <= 0 || cnt > 64 || !ents) { LOG("[coop-actor]   camera entries: %lld at %llx - no\n", (long long)cnt, (unsigned long long)ents); return; }
    uint64_t e = ents + 0x70 * (uint64_t)(cnt - 1), slot = rd64(e + 8);
    uint32_t id = (uint32_t)rd64(e + 0x10), cur = (uint32_t)rd64(slot + 0x48);
    uint64_t actor = rd64(slot + 0x40);
    uint32_t state = (uint32_t)rd64(actor + 0x24);
    float p[3] = {0}, c[3] = {0};
    if (actor && can_read(actor + 0x2b4, 12)) memcpy(p, (const void *)(uintptr_t)(actor + 0x2b4), 12);
    bool chem = link_pos(c);
    uint64_t avt = rd64(actor);
    LOG("[coop-actor]   %lld camera entries at %llx: last %llx, slot %llx (id %x, slot's %x), actor %llx (vtable %s%llx, state %u)\n",
        (long long)cnt, (unsigned long long)ents, (unsigned long long)e, (unsigned long long)slot, id, cur, (unsigned long long)actor,
        avt >= MAIN_BASE ? "main+" : "", (unsigned long long)(avt >= MAIN_BASE ? avt - MAIN_BASE : avt), state);
    LOG("[coop-actor]   actor +0x2b4: %.3f %.3f %.3f; chemistry copy: %.3f %.3f %.3f%s\n", p[0], p[1], p[2], c[0], c[1], c[2],
        chem ? "" : " (not readable)");
    if (!actor || id != cur || state < 2 || state > 6) return;
    g_player = actor;
    LOG("[coop-actor] the player actor: %llx\n", (unsigned long long)actor);
    peek_dump(actor, 0x340);
    static uint64_t pts[2];
    pts[0] = actor, pts[1] = slot;
    scan_chains(pts, 2, ra, rs, nr);
    if (watch_mode() == 2) {
        LOG("[coop-watch] watching %llx (the player actor's position, +0x2b4, from +0x2a0: a 16-byte store reports its start)\n", (unsigned long long)(actor + 0x2a0));
        rt_range_watch_once(actor + 0x2a0, actor + 0x2c0);
    }
}
static void nudge_step(uint64_t frame) {
    static int on = -1, i, wait, hits;
    static uint64_t start;
    static float p0[3];
    if (on < 0) on = getenv("LARECOMP_COOP_NUDGE") != NULL;
    if (!on || ncand <= 0 || i >= ncand) return;
    if (!start) { start = frame + 450; LOG("[coop-nudge] %d candidates, starting at frame %llu\n", ncand, (unsigned long long)start); }
    if (frame < start) return;
    if (wait) {
        if (--wait) return;
        float p1[3];
        if (link_pos(p1)) {
            float dx = p1[0] - p0[0], dy = p1[1] - p0[1], dz = p1[2] - p0[2];
            if (fabsf(dx) > 0.3f || fabsf(dz) > 0.3f) {
                ScanCand *k = &cand[i];
                int r = region_of(ra, rs, nr, k->a);
                hits++;
                LOG("[coop-nudge] HIT #%d %s %llx (region %llx): Link moved %.2f %.2f %.2f\n", i, k->kind == 1 ? "vec" : "mtx",
                    (unsigned long long)k->a, r >= 0 ? (unsigned long long)ra[r] : 0ull, dx, dy, dz);
                if (r >= 0) scan_words(k->a, ra[r], ra[r] + rs[r]);
            }
        }
        if (++i == ncand) LOG("[coop-nudge] done: %d of %d candidates moved Link\n", hits, ncand);
        return;
    }
    // next candidate still near Link (both readable; the regions are read again, a candidate's region may be gone)
    extern int kernel_data_regions(uint64_t *addr, uint64_t *size, int max);
    nr = kernel_data_regions(ra, rs, 16384);
    for (; i < ncand; i++) {
        ScanCand *k = &cand[i];
        if (region_of(ra, rs, nr, k->a) < 0 || !link_pos(p0)) continue;
        uint64_t chem = *(const uint64_t *)(uintptr_t)(MAIN_BASE + 0x3a4e6e0ull) + 0x50;
        if (k->a == chem) continue;
        float v[3];
        scan_read(k, v);
        float dx = v[0] - p0[0], dy = v[1] - p0[1], dz = v[2] - p0[2];
        if (dx * dx + dy * dy + dz * dz > 9.0f) continue;
        *(float *)(uintptr_t)k->a += 2.0f;
        wait = 6;
        if (i % 50 == 0) LOG("[coop-nudge] at %d of %d\n", i, ncand);
        return;
    }
    LOG("[coop-nudge] done: %d of %d candidates moved Link\n", hits, ncand);
}
// ---- P0 inspector (dev only): LARECOMP_COOP_PEEK=<file> (the app's own files/, written with adb run-as): read about
// once a second; when it changes, each line runs and the file's commands are logged once:
//   d <addr> <len>        the 8-byte words there: hex, as two floats, main+offset for a pointer into main, the text a
//                         pointer leads to (4+ printable bytes)
//   p <addr> <off>...     follow pointers: [[addr]+off1]+off2..., then dump 0x100 bytes there
// <addr> is hex, or main+<hex>. Only readable memory (main's image or a writable region) is read.
static bool peek_readable(uint64_t a, uint64_t n) {
    static uint64_t ra[16384], rs[16384];
    extern int kernel_data_regions(uint64_t *addr, uint64_t *size, int max);
    if (a >= MAIN_BASE && a + n <= MAIN_BASE + 0x3adf000ull) return true;
    int nr = kernel_data_regions(ra, rs, 16384);
    int r = region_of(ra, rs, nr, a);
    return r >= 0 && a + n <= ra[r] + rs[r];
}
static uint64_t peek_addr(const char *t) {
    if (!strncmp(t, "main+", 5)) return MAIN_BASE + strtoull(t + 5, NULL, 16);
    return strtoull(t, NULL, 16);
}
static void peek_text(uint64_t v, char *out, size_t cap) {
    out[0] = 0;
    if (v < GUEST_LO || v >= GUEST_HI || !peek_readable(v, 48)) return;
    const char *c = (const char *)(uintptr_t)v;
    size_t n = 0;
    while (n < 40 && c[n] >= 0x20 && c[n] < 0x7f) n++;
    if (n >= 4) snprintf(out, cap, " \"%.*s\"", (int)n, c);
}
static void peek_dump(uint64_t a, uint64_t len) {
    if (len > 0x800) len = 0x800;
    if (!peek_readable(a, len)) { LOG("[coop-peek] %llx +%llx: not readable\n", (unsigned long long)a, (unsigned long long)len); return; }
    for (uint64_t o = 0; o < len; o += 8) {
        uint64_t w = *(const uint64_t *)(uintptr_t)(a + o);
        float f[2];
        memcpy(f, &w, 8);
        char extra[96] = "";
        if (w >= MAIN_BASE && w < MAIN_BASE + 0x3adf000ull) snprintf(extra, sizeof extra, " main+%llx", (unsigned long long)(w - MAIN_BASE));
        else peek_text(w, extra, sizeof extra);
        LOG("[coop-peek] %llx +%03llx: %016llx  %g %g%s\n", (unsigned long long)a, (unsigned long long)o, (unsigned long long)w,
            f[0], f[1], extra);
    }
}
static void peek_poll(uint64_t frame) {
    static const char *path;
    static int on = -1;
    static char last[4096];
    if (on < 0) on = (path = getenv("LARECOMP_COOP_PEEK")) != NULL;
    if (!on || frame % 30) return;
    FILE *f = fopen(path, "r");
    if (!f) return;
    char buf[4096];
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    if (!strcmp(buf, last)) return;
    memcpy(last, buf, n + 1);
    for (char *line = strtok(buf, "\n"); line; line = strtok(NULL, "\n")) {
        char *tok[16];
        int nt = 0;
        for (char *save = NULL, *t = strtok_r(line, " \t\r", &save); t && nt < 16; t = strtok_r(NULL, " \t\r", &save)) tok[nt++] = t;
        if (nt >= 3 && !strcmp(tok[0], "d")) {
            LOG("[coop-peek] > d %s %s\n", tok[1], tok[2]);
            peek_dump(peek_addr(tok[1]), strtoull(tok[2], NULL, 16));
        } else if (nt >= 2 && !strcmp(tok[0], "p")) {
            uint64_t a = peek_addr(tok[1]);
            bool ok = true;
            for (int i = 2; i <= nt && ok; i++) {
                if (!peek_readable(a, 8)) { ok = false; break; }
                a = *(const uint64_t *)(uintptr_t)a;
                if (i < nt) a += strtoull(tok[i], NULL, 16);
            }
            LOG("[coop-peek] > p %s ... -> %llx%s\n", tok[1], (unsigned long long)a, ok ? "" : " (stopped: not readable)");
            if (ok) peek_dump(a, 0x100);
        }
    }
}

// ---- P0 area (dev only): LARECOMP_COOP_AREA=1. Once at frame 1900 (in the world), the guest's writable memory is searched
// for the stage names of 1.4.3's maps (MainField, MainFieldSky, MinusField - the Depths -, SmallDungeon, LargeDungeon):
// each hit is logged with the text there, and the chains from main's static data to them. Run on saves in different
// places, the hit that follows the place is the current area.
static void area_step(uint64_t frame) {
    static int on = -1;
    if (on < 0) on = env_on("LARECOMP_COOP_AREA");
    if (!on || frame != 1900) return;
    extern int kernel_data_regions(uint64_t *addr, uint64_t *size, int max);
    nr = kernel_data_regions(ra, rs, 16384);
    static const char *names[] = {"MainField", "MinusField", "SmallDungeon", "LargeDungeon"};
    static uint64_t pts[512];
    int np = 0, hits = 0;
    uint64_t t0 = plat_now_ns();
    for (int r = 0; r < nr; r++) {
        const char *lo = (const char *)(uintptr_t)ra[r];
        for (uint64_t o = 0; o + 16 <= rs[r]; o++) {
            if (lo[o] != 'M' && lo[o] != 'S' && lo[o] != 'L') continue;
            if (o && lo[o - 1] >= 0x21 && lo[o - 1] < 0x7f) continue;  // (the start of a string, not inside a path)
            for (int k = 0; k < 4; k++) {
                size_t n = strlen(names[k]);
                if (o + n + 48 > rs[r] || memcmp(lo + o, names[k], n)) continue;
                char txt[49];
                size_t m = 0;
                while (m < 48 && lo[o + m] >= 0x20 && lo[o + m] < 0x7f) txt[m] = lo[o + m], m++;
                txt[m] = 0;
                hits++;
                if (np < 512) pts[np++] = ra[r] + o;
                if (hits <= 120) LOG("[coop-area] %llx (region %llx): \"%s\"\n", (unsigned long long)(ra[r] + o), (unsigned long long)ra[r], txt);
                break;
            }
        }
    }
    LOG("[coop-area] %d hits, %.0f ms\n", hits, (plat_now_ns() - t0) / 1e6);
    if (np) scan_chains(pts, np, ra, rs, nr);
}

// ---- P0 area, second try (dev only): LARECOMP_COOP_GDSTR=1. The game keeps its string flags in the GameData manager
// ([[main+0x395dff0]]); main+0x5ff61c(mgr, &out, hash) reads one (14/12, from the caller at main+0x72ca94 that compares the
// result with "MainField"). Two tables, both {u32 hash, u32 index} open-addressed:
//   mgr+0x620 (size mgr+0x62c) -> entries mgr+0x618 (count mgr+0x610), 0x108 bytes each, the text at [entry+0x68];
//   mgr+0x680 (size mgr+0x68c) -> entries mgr+0x678 (count mgr+0x670), 0x90 bytes each, the text at [entry+0x78]+8.
// At frames 2000 and 2600 every non-empty text is logged with its hash: saves in different places tell which follows the area.
static void gdstr_dump(uint64_t frame) {
    uint64_t mgr = rd64(rd64(MAIN_BASE + 0x395dff0ull));
    if (!mgr || !can_read(mgr + 0x600, 0x90)) { LOG("[coop-gd] frame %llu: no GameData manager\n", (unsigned long long)frame); return; }
    static const struct { uint32_t ht, hs, ent, cnt, stride; int indirect; } tb[2] = {
        {0x620, 0x62c, 0x618, 0x610, 0x108, 0}, {0x680, 0x68c, 0x678, 0x670, 0x90, 1}};
    for (int t = 0; t < 2; t++) {
        uint64_t ht = rd64(mgr + tb[t].ht), ent = rd64(mgr + tb[t].ent);
        uint32_t hs = *(const uint32_t *)(uintptr_t)(mgr + tb[t].hs), cnt = *(const uint32_t *)(uintptr_t)(mgr + tb[t].cnt);
        int shown = 0;
        LOG("[coop-gd] frame %llu: table %d, %u slots, %u entries\n", (unsigned long long)frame, t, hs, cnt);
        if (!ht || !ent || hs > 1000000 || !can_read(ht, (uint64_t)hs * 8)) continue;
        for (uint32_t i = 0; i < hs && shown < 400; i++) {
            uint32_t h = *(const uint32_t *)(uintptr_t)(ht + i * 8ull), ix = *(const uint32_t *)(uintptr_t)(ht + i * 8ull + 4);
            if (!h || ix >= cnt) continue;
            uint64_t e = ent + (uint64_t)ix * tb[t].stride, s;
            s = tb[t].indirect ? rd64(e + 0x78) : rd64(e + 0x68);
            if (tb[t].indirect && s) s += 8;
            if (!s || !can_read(s, 64)) continue;
            const char *p = (const char *)(uintptr_t)s;
            if (!p[0]) continue;
            char txt[65];
            int m = 0;
            while (m < 64 && p[m] >= 0x20 && p[m] < 0x7f) txt[m] = p[m], m++;
            txt[m] = 0;
            if (!m) continue;
            LOG("[coop-gd] t%d %08x \"%s\"\n", t, h, txt);
            shown++;
        }
    }
}

// ---- P1: our state for the others, and a puppet for each of them.
// Our Link: the actor "Player" (vtable main+0x3633078), found through main's static data: [[main+0x3ad7528] + 0x330]
// (the same in every run since 13/12, on the POCO and the Note 12; [[main+0x3ada570] + 0xa0] and [[main+0x3adb2b0] +
// 0x288] are checked if it fails). Position at +0x2b4, rotation rows at +0x2c0 / +0x2cc / +0x2d8 (the forward is the
// third column: yaw = atan2(R02, R22)); state u32 at +0x24 (2..6 alive; 7..11 going away); name at [+0x18].
// The map: the GameData string of hash 0x1d6189da ("MainField", "OpeningField"...); its crc32 is CoopState.area, so a
// puppet shows only for a player on the same map. Sky, surface and Depths are all "MainField": the same coordinates.
// The title screen is "TitleScene", with a "Player" of its own (Note 12, 14/12): not the world, so no state and no puppet.
// A puppet is a second "Player" actor (P0, 14/12): main+0x599670 asks for it, main+0x89fe48(&handle, 1) puts it in the
// world once the handle's object is in state 3, the virtual 64 (main+0x6c9ad0) hands it a transform every frame, and
// main+0x63baa8(actor, 0) removes it (its memory is reused at once: the pointer is dropped on the spot).
#define VT_ACTOR (MAIN_BASE + 0x3633078ull)
#define FN_CREATE (MAIN_BASE + 0x599670ull)
#define FN_PLACE (MAIN_BASE + 0x89fe48ull)
#define FN_SET_TRANSFORM (MAIN_BASE + 0x6c9ad0ull)
#define FN_DELETE (MAIN_BASE + 0x63baa8ull)
#define PUPPET_NEAR 250.0f  // a puppet is made only for a player this close (metres); beyond PUPPET_FAR it goes
#define PUPPET_FAR 320.0f

static uint32_t crc32_text(const char *s) {
    uint32_t c = 0xffffffffu;
    for (; *s; s++) {
        c ^= (uint8_t)*s;
        for (int k = 0; k < 8; k++) c = c & 1 ? (c >> 1) ^ 0xedb88320u : c >> 1;
    }
    return ~c;
}

static bool actor_named(uint64_t a, const char *name) {
    if (!can_read(a, 0x2f0) || rd64(a) != VT_ACTOR) return false;
    uint32_t st = *(const uint32_t *)(uintptr_t)(a + 0x24);
    if (st < 2 || st > 6) return false;
    uint64_t s = rd64(a + 0x18);
    size_t n = strlen(name);
    return s && can_read(s, n + 1) && !memcmp((const void *)(uintptr_t)s, name, n + 1);
}

typedef struct {
    uint64_t actor;      // in the world (0: none)
    uint64_t *handle;    // the creation's handle while it is pending (a slot of handles[], never reused unresolved)
    uint64_t asked_at;   // frame of the request
    uint64_t retry_at;   // no new request before this frame
    float shown[3], shown_yaw;  // what the puppet shows (eased toward the player's state)
    bool removing;       // placed after it was no longer wanted: removed at once
} Puppet;
static Puppet puppets[COOP_MAX_PLAYERS];
static uint64_t handles[64];  // the creation handles (the game writes them from its loading thread: they live here)
static uint8_t handle_busy[64];

static bool is_puppet(uint64_t a) {
    for (int i = 0; i < COOP_MAX_PLAYERS; i++)
        if (puppets[i].actor == a) return true;
    return false;
}

static uint64_t own_player(void) {
    static const uint32_t chain[][2] = {{0x3ad7528, 0x330}, {0x3ada570, 0xa0}, {0x3adb2b0, 0x288}};
    for (int i = 0; i < 3; i++) {
        uint64_t a = rd64(rd64(MAIN_BASE + chain[i][0]) + chain[i][1]);
        if (a && actor_named(a, "Player") && !is_puppet(a)) return a;
    }
    return 0;
}

// The current map's text, read straight from the GameData table (no guest call): "" when there is none.
static void map_name(char *out, size_t cap) {
    out[0] = 0;
    uint64_t mgr = rd64(rd64(MAIN_BASE + 0x395dff0ull));
    if (!mgr || !can_read(mgr + 0x600, 0x90)) return;
    uint64_t ht = rd64(mgr + 0x620), ent = rd64(mgr + 0x618);
    uint32_t hs = *(const uint32_t *)(uintptr_t)(mgr + 0x62c), cnt = *(const uint32_t *)(uintptr_t)(mgr + 0x610);
    if (!ht || !ent || hs > 100000 || !can_read(ht, (uint64_t)hs * 8)) return;
    for (uint32_t i = 0; i < hs; i++) {
        const uint32_t *slot = (const uint32_t *)(uintptr_t)(ht + i * 8ull);
        if (slot[0] != 0x1d6189dau || slot[1] >= cnt) continue;
        uint64_t s = rd64(ent + (uint64_t)slot[1] * 0x108 + 0x68);
        if (!s || !can_read(s, 64)) return;
        const char *p = (const char *)(uintptr_t)s;
        size_t m = 0;
        while (m + 1 < cap && m < 63 && p[m] >= 0x21 && p[m] < 0x7f) out[m] = p[m], m++;
        out[m] = 0;
        return;
    }
}

static float yaw_of(uint64_t actor) {
    const float *r = (const float *)(uintptr_t)(actor + 0x2c0);
    return atan2f(r[2], r[8]) * (180.0f / 3.14159265f);
}

// The actor's transform: position and a rotation about the vertical by yaw degrees; then the virtual 64 hands it to the
// physics body (as the P0 teleport).
static void set_transform(Cpu *c, uint64_t actor, const float pos[3], float yaw) {
    if (rd64(rd64(actor) + 64 * 8) != FN_SET_TRANSFORM) return;
    float s = sinf(yaw * (3.14159265f / 180.0f)), co = cosf(yaw * (3.14159265f / 180.0f));
    float *t = (float *)(uintptr_t)(actor + 0x2b4);
    t[0] = pos[0], t[1] = pos[1], t[2] = pos[2];
    t[3] = co, t[4] = 0, t[5] = s;
    t[6] = 0, t[7] = 1, t[8] = 0;
    t[9] = -s, t[10] = 0, t[11] = co;
    call_game(c, FN_SET_TRANSFORM, actor, 1, 0, 0);
}

// The game's actor creation (P0's spawn_test): name at pos, turned by yaw; the handle is the game's to fill. True if asked.
static bool create_actor(Cpu *c, const char *name, const float pos[3], float yaw, uint64_t *handle) {
    uint64_t mgr = rd64(MAIN_BASE + 0x3ad7450ull);
    if (!mgr) return false;
    static Cpu saved;
    memcpy(&saved, c, sizeof saved);
    uint64_t sp = (c->sp - 0x400) & ~15ull;
    uint8_t *b = (uint8_t *)(uintptr_t)sp;
    memset(b, 0, 0x300);
    char *nm = (char *)(b + 0x200);
    snprintf(nm, 0x80, "%s", name);
    *(uint64_t *)(b + 0x20) = (uint64_t)(uintptr_t)nm;
    float *arg = (float *)(b + 0x28), s = sinf(yaw * (3.14159265f / 180.0f)), co = cosf(yaw * (3.14159265f / 180.0f));
    arg[0] = pos[0], arg[1] = pos[1], arg[2] = pos[2];
    arg[3] = co, arg[5] = s, arg[7] = 1, arg[9] = -s, arg[11] = co;
    arg[12] = 1, arg[13] = 1, arg[14] = 1;
    *(uint64_t *)(b + 0x28 + 0x40) = MAIN_BASE + 0x2d027d8ull;
    b[0x28 + 0x90] = 3;
    *handle = 0;
    c->sp = sp;
    c->x[0] = mgr, c->x[1] = sp + 0x20, c->x[2] = sp + 0x28, c->x[3] = (uint64_t)(uintptr_t)handle;
    c->x[4] = 1, c->x[5] = 0, c->x[6] = 0, c->x[7] = 0;
    extern void guest_call(Cpu *c, uint64_t addr);
    guest_call(c, FN_CREATE);
    uint64_t ret = c->x[0];
    memcpy(c, &saved, 336);
    memcpy(c->v, saved.v, sizeof c->v);
    return (ret & 0xff) != 0;
}

static uint64_t *handle_take(void) {
    for (int i = 0; i < 64; i++)
        if (!handle_busy[i]) { handle_busy[i] = 1; handles[i] = 0; return &handles[i]; }
    return NULL;
}
static void handle_free(uint64_t *h) { handle_busy[h - handles] = 0; }

static float dist2_xz_y(const float a[3], const float b[3]) {
    float x = a[0] - b[0], y = a[1] - b[1], z = a[2] - b[2];
    return x * x + y * y + z * z;
}

static void puppet_remove(Cpu *c, int pid, uint64_t me, const char *why) {
    Puppet *p = &puppets[pid];
    if (!p->actor) return;
    uint64_t a = p->actor;
    p->actor = 0;  // (dropped before the call: the memory is reused at once)
    if (a != me && actor_named(a, "Player")) {
        uint64_t r = call_game(c, FN_DELETE, a, 0, 0, 0);
        LOG("[coop-p1] player %d's puppet %llx removed (%s): %llu\n", pid, (unsigned long long)a, why, (unsigned long long)r);
    } else
        LOG("[coop-p1] player %d's puppet %llx already gone (%s)\n", pid, (unsigned long long)a, why);
}

static const char *puppet_actor_name(void) {
    const char *v = getenv("LARECOMP_COOP_PUPPET");
    return v && *v ? v : "Player";
}

// One player's puppet, once a frame. want: the state to show (NULL: none).
static void puppet_step(Cpu *c, int pid, const CoopState *want, uint64_t me, const float my_pos[3], uint64_t frame) {
    Puppet *p = &puppets[pid];
    const char *name = puppet_actor_name();
    // a pending creation: put it in the world when the handle is ready (state 3), give up on 4 or after 20 s
    if (p->handle) {
        uint64_t obj = *p->handle;
        uint32_t st = obj && can_read(obj, 16) ? (uint32_t)(rd64(obj) & 0xffff) : 0;
        if (st == 3) {
            uint64_t a = call_game(c, FN_PLACE, (uint64_t)(uintptr_t)p->handle, 1, 0, 0);
            LOG("[coop-p1] player %d's puppet placed: %llx (frame %llu, %llu frames after the request)\n", pid,
                (unsigned long long)a, (unsigned long long)frame, (unsigned long long)(frame - p->asked_at));
            handle_free(p->handle);
            p->handle = NULL;
            p->actor = a;
            if (a && !want) puppet_remove(c, pid, me, "no longer wanted when it arrived");
        } else if (st == 4 || frame - p->asked_at > 600) {
            LOG("[coop-p1] player %d's puppet not created (handle state %u after %llu frames)\n", pid, st,
                (unsigned long long)(frame - p->asked_at));
            if (st == 4) handle_free(p->handle);  // (a handle still loading stays busy: the game may write it later)
            p->handle = NULL;
            p->retry_at = frame + 300;
        }
        return;
    }
    if (p->actor && !actor_named(p->actor, name)) {
        LOG("[coop-p1] player %d's puppet %llx is gone (the game removed it)\n", pid, (unsigned long long)p->actor);
        p->actor = 0;
        p->retry_at = frame + 30;
    }
    if (!want) {
        puppet_remove(c, pid, me, "player left");
        return;
    }
    float d2 = dist2_xz_y(want->pos, my_pos);
    if (p->actor && d2 > PUPPET_FAR * PUPPET_FAR) {
        puppet_remove(c, pid, me, "too far");
        p->retry_at = frame + 60;
        return;
    }
    if (!p->actor) {
        if (frame < p->retry_at || d2 > PUPPET_NEAR * PUPPET_NEAR) return;
        uint64_t *h = handle_take();
        if (!h) return;
        if (!create_actor(c, name, want->pos, want->yaw, h)) {
            LOG("[coop-p1] player %d's puppet: the creation refused \"%s\"\n", pid, name);
            handle_free(h);
            p->retry_at = frame + 300;
            return;
        }
        p->handle = h, p->asked_at = frame;
        memcpy(p->shown, want->pos, sizeof p->shown), p->shown_yaw = want->yaw;
        LOG("[coop-p1] player %d's puppet asked for (\"%s\" at %.1f %.1f %.1f, frame %llu)\n", pid, name, want->pos[0],
            want->pos[1], want->pos[2], (unsigned long long)frame);
        return;
    }
    // ease toward the player's state (it comes 20 times a second; the game draws 30); jump when far
    if (dist2_xz_y(p->shown, want->pos) > 8.0f * 8.0f) memcpy(p->shown, want->pos, sizeof p->shown), p->shown_yaw = want->yaw;
    for (int i = 0; i < 3; i++) p->shown[i] += (want->pos[i] - p->shown[i]) * 0.5f;
    float dy = fmodf(want->yaw - p->shown_yaw + 540.0f, 360.0f) - 180.0f;
    p->shown_yaw = fmodf(p->shown_yaw + dy * 0.5f + 540.0f, 360.0f) - 180.0f;
    set_transform(c, p->actor, p->shown, p->shown_yaw);
}

// LARECOMP_COOP_GHOST=<frames> (dev, one phone): a pretend player (the last id) replays our own state that many frames
// late (default 45: 1.5 s), 2 m to our Link's right - a puppet that follows our Link, without a network.
#define GHOST_PID (COOP_MAX_PLAYERS - 1)
static int ghost_delay(void) {
    static int d = -1;
    if (d < 0) d = getenv("LARECOMP_COOP_GHOST") ? atoi(getenv("LARECOMP_COOP_GHOST")) : 0;
    if (d > 255) d = 255;
    return d;
}

static void players_step(Cpu *c, uint64_t frame, bool probe_now) {
    extern int kernel_data_regions(uint64_t *addr, uint64_t *size, int max);
    nr = kernel_data_regions(ra, rs, 16384);
    static uint64_t me_was;
    static char map[64];
    static uint32_t area;
    static float last_pos[3], speed;
    uint64_t me = own_player();
    if (me != me_was) {
        LOG("[coop-p1] frame %llu: our Link %llx%s\n", (unsigned long long)frame, (unsigned long long)me, me ? "" : " (none: not in the world)");
        if (!me)  // (a load: the game drops its actors, the puppets with them)
            for (int i = 0; i < COOP_MAX_PLAYERS; i++) puppets[i].actor = 0;
        me_was = me;
    }
    if (me && (frame % 15 == 0 || !area)) {
        char now[64];
        map_name(now, sizeof now);
        if (strcmp(now, map)) {
            LOG("[coop-p1] frame %llu: map \"%s\"\n", (unsigned long long)frame, now);
            memcpy(map, now, sizeof map);
            area = map[0] && strcmp(map, "TitleScene") ? crc32_text(map) : 0;  // (the title has a Link of its own: not the world)
        }
    }
    CoopState st;
    memset(&st, 0, sizeof st);
    float my_pos[3] = {0};
    if (me && area) {
        memcpy(my_pos, (const void *)(uintptr_t)(me + 0x2b4), 12);
        // (right after a load the actor stands at the origin for a few seconds before the save's place: not yet)
        if (isfinite(my_pos[0]) && isfinite(my_pos[1]) && isfinite(my_pos[2]) && (fabsf(my_pos[0]) > 0.5f || fabsf(my_pos[2]) > 0.5f)) {
            float dx = my_pos[0] - last_pos[0], dz = my_pos[2] - last_pos[2], v = sqrtf(dx * dx + dz * dz) * 30.0f;
            speed = v < 1000 ? speed * 0.7f + v * 0.3f : 0;
            memcpy(last_pos, my_pos, sizeof last_pos);
            memcpy(st.pos, my_pos, sizeof st.pos);
            st.yaw = yaw_of(me);
            if (!isfinite(st.yaw)) st.yaw = 0;
            st.speed = speed;
            st.area = area;
            st.flags = COOP_FLAG_IN_WORLD;
        }
    }
    coop_net_set_local(&st);

    // the others: each one heard of within 3 s, in the world, on our map
    uint32_t heard = coop_net_players(3.0);
    int my_id = coop_net_my_id();
    static CoopState ghost_ring[256];
    int gd = ghost_delay();
    if (gd) ghost_ring[frame & 255] = st;
    for (int pid = 0; pid < COOP_MAX_PLAYERS; pid++) {
        if (pid == my_id) continue;
        CoopState r, *want = NULL;
        double age = 0;
        if (gd && pid == GHOST_PID) {
            if (frame > (uint64_t)gd) {
                r = ghost_ring[(frame - gd) & 255];
                float s = sinf(r.yaw * (3.14159265f / 180.0f)), co = cosf(r.yaw * (3.14159265f / 180.0f));
                r.pos[0] += 2.0f * co, r.pos[2] -= 2.0f * s;  // (the rotation's first column: the right side)
                want = &r;
            }
        } else if (heard & (1u << pid)) {
            coop_net_view(pid);
            if (coop_net_get_remote(&r, &age)) want = &r;
            coop_net_view(-1);
        }
        if (want && (!me || !area || !(want->flags & COOP_FLAG_IN_WORLD) || want->area != area)) want = NULL;
        if (!me) {  // not in the world: nothing to show, and the actors are the game's to drop
            if (puppets[pid].handle) puppet_step(c, pid, NULL, 0, my_pos, frame);
            continue;
        }
        puppet_step(c, pid, want, me, my_pos, frame);
        if (probe_now && (want || puppets[pid].actor)) {
            float at[3] = {0, 0, 0};  // where the puppet really stands (the game's copy, after its physics)
            uint64_t pa = puppets[pid].actor;
            if (pa && can_read(pa + 0x2b4, 12)) memcpy(at, (const void *)(uintptr_t)(pa + 0x2b4), 12);
            LOG("[coop-p1]   player %d: %s at %.1f %.1f %.1f yaw %.0f (%.2f s old); puppet %llx%s at %.1f %.1f %.1f\n", pid,
                want ? "on our map" : "away", want ? want->pos[0] : 0, want ? want->pos[1] : 0, want ? want->pos[2] : 0,
                want ? want->yaw : 0, age, (unsigned long long)pa, puppets[pid].handle ? " (asked)" : "", at[0], at[1], at[2]);
        }
    }
    if (probe_now)
        LOG("[coop-p1] me %llx at %.1f %.1f %.1f yaw %.0f speed %.1f, map \"%s\" (%08x)\n", (unsigned long long)me, st.pos[0],
            st.pos[1], st.pos[2], st.yaw, st.speed, map, area);
}

// The network stopped (the menu's Leave room): every puppet goes, and pending creations are left to finish into nothing.
static void puppets_off(Cpu *c, uint64_t frame) {
    bool any = false;
    for (int i = 0; i < COOP_MAX_PLAYERS; i++) any |= puppets[i].actor || puppets[i].handle;
    if (!any) return;
    extern int kernel_data_regions(uint64_t *addr, uint64_t *size, int max);
    nr = kernel_data_regions(ra, rs, 16384);
    uint64_t me = own_player();
    float none[3] = {0};
    for (int i = 0; i < COOP_MAX_PLAYERS; i++) puppet_step(c, i, NULL, me, none, frame);
}

// Once per game frame, on the game's main thread (native.c).
void rt_coop_frame(Cpu *c) {
    if (g_game_version != GAME_V_143) return;
    static uint64_t game_frames;  // (every frame, co-op on or off: the puppets' timers)
    game_frames++;
    if (!rt_coop_wanted() && !coop_net_on()) {  // (the environment, or a room from the menu: ui/coop_menu.mm)
        puppets_off(c, game_frames);
        return;
    }
    static int probe = -1;
    if (probe < 0) probe = env_on("LARECOMP_COOP_PROBE");
    static uint64_t frames, window_start, window_frames;
    uint64_t now = plat_now_ns();
    frames++;
    if (frames == 1) LOG("[coop] first game frame on thread %ld (TOTK 1.4.3, P1)\n", thread_id());
    net_start_once();
    scan_point(frames);
    peek_poll(frames);
    nudge_step(frames);
    watch_step(frames);
    actor_step(frames, c);
    area_step(frames);
    static int gd = -1;
    if (gd < 0) gd = env_on("LARECOMP_COOP_GDSTR");
    if (gd && (frames == 2000 || frames == 2600)) gdstr_dump(frames);

    if (!window_start) window_start = now;
    window_frames++;
    bool probe_now = probe && now - window_start >= 1000000000ull;

    // Our state (sent 20 times a second by the network thread) and the others' puppets (P1)
    players_step(c, game_frames, probe_now);

    if (probe_now) {
        double s = (double)(now - window_start) / 1e9;
        uint32_t players = coop_net_players(3.0);
        uint32_t sent = 0, received = 0;
        bool peer = false;
        coop_net_stats(&sent, &received, &peer);
        LOG("[coop] probe: %.1f frames/s on thread %ld, frame %llu; me %d, players heard 0x%x, sent %u received %u\n",
            window_frames / s, thread_id(), (unsigned long long)frames, coop_net_my_id(), players, sent, received);
        window_start = now, window_frames = 0;
    }
}
