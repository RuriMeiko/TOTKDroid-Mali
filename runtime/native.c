// Running the game's own ARM64 code on the phone's CPU (LARECOMP_NATIVE=1, a prototype: docs/EXECUCAO-NATIVA.md).
//
// The modules are loaded and relocated at their guest addresses as always (loader.c); guest addresses are host
// addresses, so the game's code can run there as it is. Only what can't run outside the Switch is rewritten, in place:
//   svc #n              -> a stub (in a patch area after the module) that calls native_svc_gate: the registers go into
//                          the thread's Cpu, rt_svc runs on the host stack, the registers come back
//   mrs/msr tpidr_el0   -> the guest's TPIDR_EL0 in its Cpu (bionic's TLS stays in the real register)
//   mrs tpidrro_el0     -> the guest's TPIDRRO_EL0 (its ThreadLocalRegion) from its Cpu
//   mrs cntpct_el0      -> mrs cntvct_el0 (the virtual counter: readable by apps; 19.2 MHz on Snapdragon, as the Switch)
// x18 is left alone: the game uses it as an ordinary register (~38,000 places), and Linux keeps it across context
// switches; the gates give the host its own x18 back while C runs (bionic's shadow call stack lives there).
// Host functions (HLE: NVN, rtld's callbacks, imports) keep their fake addresses at HLE_BASE, now real code: each
// 16-byte slot jumps to native_hle_gate with its index. A stub finds the thread's Cpu from TPIDR_EL0 through
// g_native_tab (native_gate.S). Everything the runtime does with a Cpu (kernel.c, services, NVN) is unchanged.
#if defined(__aarch64__) && defined(__ANDROID__)
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <pthread.h>

#include "hle.h"
#include "hle/cam_direct.h"
#include "kernel.h"
#include "nvn/vulkan/fg_camera.h"
#include "rt.h"
#include "settings.h"

typedef struct { uint64_t tp; Cpu *cpu; } NativeTabEnt;
// Open addressing from the hashed slot (native_gate.S: the same hash; up to 64 probes, past the end: no wrap). tp 0:
// never used, 1: a thread that ended (probing goes on past it). One slot per thread collided within a minute.
#define TAB_N 4096
#define TAB_PROBES 64
__attribute__((visibility("hidden"), aligned(64))) NativeTabEnt g_native_tab[TAB_N + TAB_PROBES];
// Direct Bionic TLS offsets discovered once via pipe EFAULT-safe probe (LARECOMP_FAST_TLS=0 disables).
// {off1, off2}: -1 unused; 1-level = *(tp + off1), 2-level = *(*(tp + off1) + off2).
__attribute__((visibility("hidden"), aligned(8))) int32_t g_native_tls_offs[2] = {-1, -1};
static pthread_key_t g_native_tls_key;
static int g_fast_tls = -1;  // (-1: unprobed, 0: table fallback, 1: direct TLS)
static pthread_mutex_t tab_lock = PTHREAD_MUTEX_INITIALIZER;

void native_enter(Cpu *c, uint64_t addr);  // native_gate.S
extern char native_svc_gate[], native_hle_gate[], native_hle_gate_fast[];

// Chosen per boot (main.c boot). Android: always native since 2026-10-30 - the recompiled game swung its frame time
// (a walk in the prologue cave: 27.7 fps, sd 7.4 ms, against 30.0 fps, sd 0.6 ms natively) and needed hours of build;
// the app no longer ships the game code's builder. LARECOMP_NATIVE=0 (development: a totkgame.so pushed by
// android/push_game.sh) runs it recompiled. Elsewhere the setting (Native game code), LARECOMP_NATIVE=0/1 over it.
static bool g_on;
bool native_wanted(void) {
    const char *e = getenv("LARECOMP_NATIVE");
#ifdef __ANDROID__
    return e ? atoi(e) != 0 : true;
#else
    return e ? atoi(e) != 0 : g_settings.native_code;
#endif
}
void native_begin_boot(void) { g_on = native_wanted(); }
bool native_on(void) { return g_on; }

static uint64_t tp_now(void) { uint64_t v; __asm__ volatile("mrs %0, tpidr_el0" : "=r"(v)); return v; }
static unsigned tab_idx(uint64_t tp) { return (unsigned)(((tp ^ (tp >> 12)) >> 12) & 4095); }

// The calling host thread runs guest code with this Cpu (its slot: the thread's TPIDR_EL0)
static NativeTabEnt *tab_find(uint64_t tp) {
    NativeTabEnt *e = &g_native_tab[tab_idx(tp)];
    for (int k = 0; k < TAB_PROBES && e[k].tp; k++)
        if (e[k].tp == tp) return &e[k];
    return NULL;
}
static bool safe_read_u64(uint64_t addr, uint64_t *out, const int pfd[2]) {
    if (!addr || (addr & 7) || addr < 0x10000) return false;
    const uint8_t *src = (const uint8_t *)(uintptr_t)addr;
    size_t sent = 0;
    while (sent < 8) {
        ssize_t r = write(pfd[1], src + sent, 8 - sent);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) {
            uint8_t sink[8];
            while (sent > 0) {
                ssize_t d = read(pfd[0], sink, sent);
                if (d < 0 && errno == EINTR) continue;
                if (d <= 0) break;
                sent -= (size_t)d;
            }
            return false;
        }
        sent += (size_t)r;
    }
    uint8_t *dst = (uint8_t *)out;
    size_t got = 0;
    while (got < 8) {
        ssize_t r = read(pfd[0], dst + got, 8 - got);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return false;
        got += (size_t)r;
    }
    return true;
}

static void tls_slot_probe(void) {
    const char *e = getenv("LARECOMP_FAST_TLS");
    if (e && !atoi(e)) {
        g_fast_tls = 0;
        g_native_tls_offs[0] = g_native_tls_offs[1] = -1;
        LOG("[native] fast TLS: disabled (LARECOMP_FAST_TLS=0)\n");
        return;
    }
    static bool key_created;
    static int32_t cached_off1 = -1, cached_off2 = -1;
    if (!key_created) {
        if (pthread_key_create(&g_native_tls_key, NULL) != 0) {
            g_fast_tls = 0;
            return;
        }
        key_created = true;
        int pfd[2];
        if (pipe(pfd) != 0) {
            g_fast_tls = 0;
            return;
        }
        fcntl(pfd[0], F_SETFD, FD_CLOEXEC);
        fcntl(pfd[1], F_SETFD, FD_CLOEXEC);
        static uint64_t s1 = 0x1122334455667788ull, s2 = 0x99AABBCCDDEEFF01ull;
        void *prev = pthread_getspecific(g_native_tls_key);
        pthread_setspecific(g_native_tls_key, &s1);
        uint64_t tp = tp_now();
        for (int o1 = 0; o1 < 512 && cached_off1 < 0; o1 += 8) {
            uint64_t v1 = 0;
            if (!safe_read_u64(tp + (uint64_t)o1, &v1, pfd)) continue;
            if (v1 == (uint64_t)(uintptr_t)&s1) {
                uint64_t chk = 0;
                pthread_setspecific(g_native_tls_key, &s2);
                if (safe_read_u64(tp + (uint64_t)o1, &chk, pfd) && chk == (uint64_t)(uintptr_t)&s2) {
                    cached_off1 = o1;
                    cached_off2 = -1;
                    break;
                }
                pthread_setspecific(g_native_tls_key, &s1);
                continue;
            }
            if (v1 == tp || v1 < 0x10000 || (v1 & 7)) continue;
            for (int o2 = 0; o2 < 16384; o2 += 8) {
                uint64_t v2 = 0;
                if (!safe_read_u64(v1 + (uint64_t)o2, &v2, pfd)) continue;
                if (v2 != (uint64_t)(uintptr_t)&s1) continue;
                uint64_t chk = 0;
                pthread_setspecific(g_native_tls_key, &s2);
                if (safe_read_u64(v1 + (uint64_t)o2, &chk, pfd) && chk == (uint64_t)(uintptr_t)&s2) {
                    cached_off1 = o1;
                    cached_off2 = o2;
                    break;
                }
                pthread_setspecific(g_native_tls_key, &s1);
            }
        }
        pthread_setspecific(g_native_tls_key, prev);
        close(pfd[0]);
        close(pfd[1]);
        if (cached_off1 >= 0)
            LOG("[native] fast TLS: tpidr+%d%s\n", cached_off1,
                cached_off2 >= 0 ? "" : " (1-level)");
        if (cached_off1 >= 0 && cached_off2 >= 0)
            LOG("[native] fast TLS 2-level: +[%d] -> +[%d]\n", cached_off1, cached_off2);
        else if (cached_off1 < 0)
            LOG("[native] fast TLS: probe did not match Bionic slot, using table fallback\n");
    }
    g_native_tls_offs[0] = cached_off1;
    g_native_tls_offs[1] = cached_off2;
    g_fast_tls = cached_off1 >= 0 ? 1 : 0;
}

static void native_bind(Cpu *c) {
    if (g_fast_tls > 0 && pthread_getspecific(g_native_tls_key) != c)
        pthread_setspecific(g_native_tls_key, c);
    uint64_t tp = tp_now();
    NativeTabEnt *e = tab_find(tp);
    if (e && e->cpu == c) return;
    pthread_mutex_lock(&tab_lock);
    if (!e) {
        NativeTabEnt *s = &g_native_tab[tab_idx(tp)];
        for (int k = 0; k < TAB_PROBES && !e; k++)
            if (s[k].tp <= 1) e = &s[k];  // (never used, or a thread that ended)
        if (!e) FATAL("[native] no free slot for a thread (%d probes)\n", TAB_PROBES);
    }
    e->cpu = c;
    __atomic_store_n(&e->tp, tp, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&tab_lock);
}
void native_thread_end(void) {
    if (!native_on()) return;
    if (g_fast_tls > 0) pthread_setspecific(g_native_tls_key, NULL);
    pthread_mutex_lock(&tab_lock);
    NativeTabEnt *e = tab_find(tp_now());
    if (e) __atomic_store_n(&e->tp, 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&tab_lock);
}

void native_call(Cpu *c, uint64_t addr) {
    native_bind(c);
    uint64_t lr = c->x[30];
    native_enter(c, addr);
    c->x[30] = lr;
}

// ---- the gates' C side (on the host stack; c holds the guest's registers)
void native_svc_c(Cpu *c, uint32_t imm) { rt_svc(c, imm, c->x[30]); }

HostFn hle_slot_fn(uint64_t pc);  // dispatch.c
void native_hle_c(Cpu *c, uint32_t i) {
    rt_unwind_point();
    HostFn f = hle_slot_fn(HLE_BASE + 16ull * i);
    f(c);
}

// ---- the rewriter
static uint32_t enc_b(uint64_t from, uint64_t to) {
    int64_t d = (int64_t)(to - from);
    if (d & 3 || d < -(1ll << 27) || d >= (1ll << 27)) FATAL("[native] branch %llx -> %llx out of range\n", from, to);
    return 0x14000000u | ((uint32_t)(d >> 2) & 0x3FFFFFFu);
}
static uint32_t enc_ldr_lit(int rt, uint64_t from, uint64_t to) { return 0x58000000u | (((uint32_t)((to - from) >> 2) & 0x7FFFF) << 5) | rt; }
static uint32_t enc_stp_pre(int t1, int t2, int n, int off) { return 0xA9800000u | (((uint32_t)(off / 8) & 0x7F) << 15) | (t2 << 10) | (n << 5) | t1; }
static uint32_t enc_ldp_post(int t1, int t2, int n, int off) { return 0xA8C00000u | (((uint32_t)(off / 8) & 0x7F) << 15) | (t2 << 10) | (n << 5) | t1; }
static uint32_t enc_stp(int t1, int t2, int n, int off) { return 0xA9000000u | (((uint32_t)(off / 8) & 0x7F) << 15) | (t2 << 10) | (n << 5) | t1; }
static uint32_t enc_ldp(int t1, int t2, int n, int off) { return 0xA9400000u | (((uint32_t)(off / 8) & 0x7F) << 15) | (t2 << 10) | (n << 5) | t1; }
static uint32_t enc_str(int t, int n, int off) { return 0xF9000000u | ((uint32_t)(off / 8) << 10) | (n << 5) | t; }
static uint32_t enc_ldr(int t, int n, int off) { return 0xF9400000u | ((uint32_t)(off / 8) << 10) | (n << 5) | t; }
#define SP 31
#define MRS_TPIDR 0xD53BD040u
#define MRS_TPIDRRO 0xD53BD060u
#define MSR_TPIDR 0xD51BD040u
#define MRS_CNTPCT 0xD53BE020u
#define MRS_CNTVCT 0xD53BE040u

// One stub per site, 80 bytes (16-aligned: the literal at +40 / +72). The svc's frame: [sp] x16, x17, [sp + 16] x30,
// [sp + 24] the svc number, [sp + 32] a third register for native_svc_gate.
static uint64_t stub_svc(uint32_t *s, uint64_t at, uint64_t site, uint32_t imm) {
    s[0] = 0xD100C3FFu;                    // sub sp, sp, #48
    s[1] = enc_stp(16, 17, SP, 0);         // stp x16, x17, [sp]
    s[2] = enc_str(30, SP, 16);            // str x30, [sp, #16]
    s[3] = 0xD2800011u | (imm << 5);       // movz x17, #imm
    s[4] = enc_ldr_lit(16, at + 16, at + 40);
    s[5] = 0xD63F0200u;                    // blr x16
    s[6] = enc_ldp(16, 17, SP, 0);         // ldp x16, x17, [sp]
    s[7] = enc_ldr(30, SP, 16);            // ldr x30, [sp, #16]
    s[8] = 0x9100C3FFu;                    // add sp, sp, #48
    s[9] = enc_b(at + 36, site + 4);
    memcpy(&s[10], &(uint64_t){(uint64_t)(uintptr_t)native_svc_gate}, 8);
    return 80;
}
// mrs xN, tpidr_el0 / tpidrro_el0 (load) or msr tpidr_el0, xN (store): xN <-> [Cpu + off]
static uint64_t stub_tls(uint32_t *s, uint64_t at, uint64_t site, int n, int off, bool store) {
    int off1 = g_native_tls_offs[0], off2 = g_native_tls_offs[1];
    if (g_fast_tls > 0 && off1 >= 0 && off1 < 32768 && (off1 & 7) == 0 &&
        (off2 < 0 || (off2 < 32768 && (off2 & 7) == 0))) {
        if (!store && n != 31) {
            int k = 0;
            s[k++] = MRS_TPIDR | n;                          // mrs xN, tpidr_el0
            s[k++] = enc_ldr(n, n, off1);                    // ldr xN, [xN, #off1]
            if (off2 >= 0) s[k++] = enc_ldr(n, n, off2);     // ldr xN, [xN, #off2]
            s[k++] = enc_ldr(n, n, off);                     // ldr xN, [xN, #off]
            s[k] = enc_b(at + 4ull * k, site + 4);
            k++;
            while (k & 3) s[k++] = 0xD503201Fu;              // nop (16-aligned stubs)
            return (uint64_t)k * 4ull;
        }
        int a = (n == 16) ? 17 : 16;
        int b = (n == 15) ? 14 : 15;
        int k = 0;
        s[k++] = enc_stp_pre(a, b, SP, -16);
        s[k++] = MRS_TPIDR | a;
        s[k++] = enc_ldr(a, a, off1);
        if (off2 >= 0) s[k++] = enc_ldr(a, a, off2);
        s[k++] = store ? enc_str(n, a, off) : enc_ldr(n, a, off);
        s[k++] = enc_ldp_post(a, b, SP, 16);
        s[k] = enc_b(at + 4ull * k, site + 4);
        k++;
        while (k & 3) s[k++] = 0xD503201Fu;
        return (uint64_t)k * 4ull;
    }
    int t[3], k = 0;  // (three temporaries, none of them xN)
    for (int r = 14; r <= 17 && k < 3; r++)
        if (r != n) t[k++] = r;
    int a = t[0], b = t[1], c = t[2];
    s[0] = enc_stp_pre(a, b, SP, -32);
    s[1] = enc_str(c, SP, 16);
    s[2] = MRS_TPIDR | a;                                        // mrs xa, tpidr_el0 (the host's: the key)
    s[3] = 0xCA400000u | (a << 16) | (12 << 10) | (a << 5) | b;  // eor xb, xa, xa, lsr #12
    s[4] = 0xD3400000u | (12 << 16) | (23 << 10) | (b << 5) | b;  // ubfx xb, xb, #12, #12
    s[5] = enc_ldr_lit(c, at + 20, at + 72);                    // ldr xc, =g_native_tab
    s[6] = 0x8B000000u | (b << 16) | (4 << 10) | (c << 5) | b;   // add xb, xc, xb, lsl #4
    s[7] = enc_ldr(c, b, 0);                                    // 1: ldr xc, [xb] (the slot's thread)
    s[8] = 0xCA000000u | (a << 16) | (c << 5) | c;              // eor xc, xc, xa
    s[9] = 0xB4000000u | (3 << 5) | c;                          // cbz xc, 2f (+12)
    s[10] = 0x91004000u | (b << 5) | b;                         // add xb, xb, #16
    s[11] = 0x17FFFFFCu;                                        // b 1b (-16)
    s[12] = enc_ldr(a, b, 8);                                   // 2: ldr xa, [xb, #8] (the Cpu)
    s[13] = store ? enc_str(n, a, off) : enc_ldr(n, a, off);
    s[14] = enc_ldr(c, SP, 16);
    s[15] = enc_ldp_post(a, b, SP, 32);
    s[16] = enc_b(at + 64, site + 4);
    s[17] = 0xD503201Fu;                                        // nop (the literal 8-aligned)
    memcpy(&s[18], &(uint64_t){(uint64_t)(uintptr_t)g_native_tab}, 8);
    return 80;
}

// ---- the Switch's tick rate. The game counts the system counter at 19.2 MHz (the sdk reads it inline, svc
// GetSystemTick answers it: rt_ticks). Snapdragon's counter runs at that rate, MediaTek's at 13 MHz (POCO X8 Pro Max's
// Dimensity, 2026-11-13 log): read as they are, every span the game measured came out 0.68 of its length. Where the
// counter's rate differs, each read is scaled to 19.2 MHz (counter x g_tick_mul >> 32) and cntfrq_el0 answers 19.2 MHz,
// as MKWDroid's guest_ticks does on its own clock. LARECOMP_TICK_HZ=<Hz> (a test): take the counter for that rate and
// scale with it, 19200000 included (the scaling path, with no change of rate).
#define SWITCH_HZ 19200000ull
#define MRS_CNTFRQ 0xD53BE000u
static uint64_t g_tick_mul;  // (0: read as they are)
static void tick_init(void) {
    uint64_t f;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
    const char *e = getenv("LARECOMP_TICK_HZ");
    bool forced = e && strtoull(e, NULL, 0) > 0;
    if (forced) f = strtoull(e, NULL, 0);
    g_tick_mul = forced || (f && f != SWITCH_HZ) ? (uint64_t)(((__uint128_t)SWITCH_HZ << 32) / (f ? f : SWITCH_HZ)) : 0;
    LOG("[native] the game's code runs on the CPU (counter %llu Hz%s%s)\n", (unsigned long long)f,
        f == SWITCH_HZ ? ", as the Switch's" : ": not the Switch's 19.2 MHz - its reads are scaled to it",
        forced ? ", LARECOMP_TICK_HZ" : "");
}
// mrs xN, cntpct_el0 / cntvct_el0 -> the counter scaled: xN = (cntvct x mul) >> 32 (three temporaries, none of them xN)
static uint64_t stub_cnt(uint32_t *s, uint64_t at, uint64_t site, int n) {
    int t[3], k = 0;
    for (int r = 14; r <= 17 && k < 3; r++)
        if (r != n) t[k++] = r;
    int a = t[0], b = t[1], c = t[2];
    s[0] = enc_stp_pre(a, b, SP, -32);
    s[1] = enc_str(c, SP, 16);
    s[2] = MRS_CNTVCT | a;                                       // mrs xa, cntvct_el0
    s[3] = enc_ldr_lit(b, at + 12, at + 40);                     // ldr xb, =mul
    s[4] = 0x9BC07C00u | (b << 16) | (a << 5) | c;               // umulh xc, xa, xb
    s[5] = 0x9B007C00u | (b << 16) | (a << 5) | a;               // mul xa, xa, xb
    s[6] = 0x93C00000u | (a << 16) | (32 << 10) | (c << 5) | n;  // extr xN, xc, xa, #32
    s[7] = enc_ldr(c, SP, 16);
    s[8] = enc_ldp_post(a, b, SP, 32);
    s[9] = enc_b(at + 36, site + 4);
    memcpy(&s[10], &g_tick_mul, 8);
    return 48;
}
// mrs xN, cntfrq_el0 -> xN = 19200000 (the rate the scaled reads count at)
static uint64_t stub_frq(uint32_t *s, uint64_t at, uint64_t site, int n) {
    s[0] = 0xD2800000u | ((uint32_t)(SWITCH_HZ & 0xFFFF) << 5) | n;          // movz xN, #0xf800
    s[1] = 0xF2A00000u | ((uint32_t)(SWITCH_HZ >> 16) << 5) | n;             // movk xN, #0x124, lsl #16
    s[2] = enc_b(at + 8, site + 4);
    s[3] = 0xD503201Fu;
    return 16;
}

// ---- the game's fixes (tools/patches.py, the same ones at the same addresses: there they are C in place of one
// instruction of the generated code). Here a stub calls native_patch_gate with the fix's number; its handler works on
// the Cpu and says how to go on: 0 run the original instruction (from the stub) and go on after it, 1 the fix's
// other address, 2 return from the function (ret), 3 go on after the instruction without running it.
extern char native_patch_gate[];
// TOTK 1.4.3's fixes (tools/patches.py, there each the C in place of the instruction; the comments there say why)
uint32_t rt_dynres_scale(uint32_t game);    // nvn/objects.c
uint32_t rt_dynres_tier(uint64_t ctl, uint32_t cur, uint32_t want);
float rt_frame_ratio30(float nominal);
float rt_frame_interval60(float nominal);
float rt_cloth_step(float nominal_s);
float rt_cloth_ratio(void);
float rt_render_size(int axis, int32_t game, int32_t output_w);
static float vget(const Cpu *c, int r) { float f; memcpy(&f, &c->v[r], 4); return f; }
static void vset(Cpu *c, int r, float f) { c->v[r] = 0; memcpy(&c->v[r], &f, 4); }
static int fix_dynres_scale(Cpu *c) { c->x[9] = rt_dynres_scale((uint32_t)c->x[23]); return 3; }  // mov w9, w23
static int dynres_tier(Cpu *c, int reg) {  // str w<reg>, [x19, #0x134]
    uint32_t *p = (uint32_t *)(uintptr_t)(c->x[19] + 0x134);
    *p = rt_dynres_tier(c->x[19], *p, (uint32_t)c->x[reg]);
    return 3;
}
static int fix_dynres_tier24(Cpu *c) { return dynres_tier(c, 24); }
static int fix_dynres_tier0(Cpu *c) { return dynres_tier(c, 0); }
static int fix_step_ratio(Cpu *c) {  // ldr s0, [x19, #0x250] -> the step ratio itself
    int32_t fps = *(const int32_t *)(uintptr_t)(c->x[19] + 0x250);
    vset(c, 0, rt_frame_ratio30(30.0f / (float)fps));
    return 3;
}
static int fix_drop(Cpu *c) { (void)c; return 3; }  // (the ratio is already in s0)
static int fix_step_interval(Cpu *c) {  // fmul s8, s0, s1 (s0: 60 / fps)
    float s0 = rt_frame_interval60(vget(c, 0));
    vset(c, 8, s0 * vget(c, 1));
    vset(c, 0, s0);
    return 3;
}
static int cloth_inline(Cpu *c, uint32_t ratio_off, int factor, int nominal, int dest) {
    float fac = vget(c, factor), step = rt_cloth_step(vget(c, nominal)), ratio = step * 30.0f * fac;
    memcpy((void *)(uintptr_t)(c->sp + ratio_off), &ratio, 4);
    vset(c, dest, step * fac);
    return 3;
}
static int fix_cloth_246eac(Cpu *c) { return cloth_inline(c, 0x364, 10, 0, 0); }  // fmul s0, s10, s0
static int fix_cloth_345904(Cpu *c) { return cloth_inline(c, 0x114, 0, 1, 1); }   // fmul s1, s0, s1
static int cloth_call_args(Cpu *c, int src) {  // mov w6, w<src>, and the clock in s2 / s3 for the bl 0x2a0e40 next
    c->x[6] = (uint32_t)c->x[src];
    float r = rt_cloth_ratio();
    vset(c, 2, vget(c, 2) * r);
    vset(c, 3, vget(c, 3) * r);
    return 3;
}
static int fix_cloth_249448(Cpu *c) { return cloth_call_args(c, 20); }
static int fix_cloth_28bc94(Cpu *c) { return cloth_call_args(c, 26); }
static int fix_render_w(Cpu *c) { vset(c, 0, rt_render_size(0, (int32_t)c->x[11], (int32_t)c->x[9])); return 3; }  // scvtf s0, w11
static int fix_render_h(Cpu *c) { vset(c, 0, rt_render_size(1, (int32_t)c->x[10], (int32_t)c->x[9])); return 3; }  // scvtf s0, w10
// 60 fps: the frame controller's lowest present interval 1 instead of [x20] (patches.py's seven sites). Here w8 = 1
// before its first cmp does what their cmp / csel with #1 do (w8 stays the lowest until 0x2db238's mov or 0x2db340's
// reload), so four of them are enough: no flags to compute.
bool rt_fps60(void);  // nvn/objects.c
static int fix_fps60_cmp(Cpu *c) { if (rt_fps60()) c->x[8] = 1; return 0; }                // cmp w10, w8
static int fix_fps60_skip(Cpu *c) { return rt_fps60() ? 3 : 0; }                          // ldr w10, [x20, #0x44]
static int fix_fps60_lowest(Cpu *c) { if (!rt_fps60()) return 0; c->x[8] = 1; return 3; }  // ldr w8, [x20]
static int fix_fps60_pick(Cpu *c) {  // mov w21, w10 (after cmp w10, w8 / b.gt: the interval, at least 1)
    if (!rt_fps60()) return 0;
    c->x[21] = (int32_t)c->x[10] >= 1 ? (uint32_t)c->x[10] : 1;
    return 3;
}
static int fade_step(Cpu *c, int rd) {  // fcvtzs w<rd>, s0: a fade's step, at least 1 when positive
    float s0 = vget(c, 0);
    int32_t r = s0 != s0 ? 0 : s0 >= 2147483648.0f ? 0x7fffffff : s0 <= -2147483648.0f ? (int32_t)0x80000000u : (int32_t)s0;
    if (r == 0 && s0 > 0) r = 1;
    c->x[rd] = (uint32_t)r;
    return 3;
}
void rt_cutscene_tick(int which);  // nvn/objects.c: a cutscene function's entry (patches.py's four)
static int fix_cutscene0(Cpu *c) { (void)c; rt_cutscene_tick(0); return 0; }
static int fix_cutscene1(Cpu *c) { (void)c; rt_cutscene_tick(1); return 0; }
static int fix_cutscene2(Cpu *c) { (void)c; rt_cutscene_tick(2); return 0; }
// Mark 3 is the update of the scripted camera animation action (ExecuteCameraMoveCameraAnimationInstructions, x0):
// it counts only while the action has instructions ([x0 + 0x20]) and isn't done yet ([x0 + 0x18] bit 31), and the
// store that marks it done (main+0xa5a670, str w10, [x19, #0x18]) ends the 30 fps hold right away instead of 200 ms
// later - totk-android's admission and completion rule (MacNativeGames' FPS60 hardening, MIT).
// LARECOMP_CUTSCENE_EXIT=0: every mark 3 call counts, and the hold ends 200 ms after the last, as before.
void rt_cutscene_done(void);  // nvn/objects.c
static int cutscene_exit_on(void) {
    static int on = -1;
    if (on < 0) on = !getenv("LARECOMP_CUTSCENE_EXIT") || atoi(getenv("LARECOMP_CUTSCENE_EXIT"));
    return on;
}
static int fix_cutscene3(Cpu *c) {  // ldr x8, [x0, #0x20]
    if (cutscene_exit_on()) {
        uint64_t a = c->x[0], instr;
        uint32_t flags;
        memcpy(&instr, (const void *)(uintptr_t)(a + 0x20), 8);
        memcpy(&flags, (const void *)(uintptr_t)(a + 0x18), 4);
        if (!instr || (flags & 0x80000000u)) return 0;
    }
    rt_cutscene_tick(3);
    return 0;
}
static int fix_camera_done(Cpu *c) {  // str w10, [x19, #0x18] (bit 31 set: the action is over)
    if (cutscene_exit_on() && ((uint32_t)c->x[10] & 0x80000000u)) rt_cutscene_done();
    return 0;
}
uint32_t rt_interval_pick(uint32_t game);
static int fix_interval_pick(Cpu *c) { c->x[21] = rt_interval_pick((uint32_t)c->x[21]); return 0; }  // mov w8, #0x3c
// Free aspect: the four places 1.4.3 hands an aspect ratio to a camera's perspective projection (sead's +0xb0), the
// sites MacNativeGames found for its own wide screens: the camera's update and setup copying it, and two viewport
// width / height divisions. Each runs here and gives a ratio near 16:9 the window's shape (hle/widescreen.c).
float rt_widen_aspect(float a);
static int fix_aspect_load(Cpu *c, int rn, uint32_t off) {  // ldr s0, [x<rn>, #off]
    float a;
    memcpy(&a, (const void *)(uintptr_t)(c->x[rn] + off), 4);
    vset(c, 0, rt_widen_aspect(a));
    return 3;
}
static int fix_aspect_cam(Cpu *c) { return fix_aspect_load(c, 19, 0x140); }
static int fix_aspect_setup(Cpu *c) { return fix_aspect_load(c, 22, 0x68); }
static int fix_aspect_view(Cpu *c) { vset(c, 0, rt_widen_aspect(vget(c, 0) / vget(c, 1))); return 3; }  // fdiv s0, s0, s1
// Equipment-switch cooldown: the threshold the player update steps its countdown down to, FLT_EPSILON in the game, 0 on
// real time - a measured step's remainder in (0, FLT_EPSILON] kept weapon, shield and bow changes locked until a load.
bool rt_realtime(void);  // nvn/objects.c
static int fix_cooldown(Cpu *c) { if (!rt_realtime()) return 0; c->v[1] = 0; return 3; }  // movi v1.2s, #0x34, lsl #24
// Optional rendering reductions, after totk-android's "opt-in game rendering reductions" (games/totk/runtime/
// game_patches_v143.c, MIT, Copyright (c) 2026 MacNativeGames contributors; NOTICE.md) - the same sites, as hooks here:
//  - the shadow map's size: main+0x6835a4 (fcvtzs w11, s18: the size from the distance) takes a fixed one, and its width
//    modulation (+0x6835a8 ..) is skipped to +0x683604, where the original rounding and packing go on;
//  - the game's own FXAA: its effective flag's store (main+0x586944, strb w9, [x0, #0x18c]) stores 0;
//  - the render camera's far plane: main+0x628c30 (ldr s0, [x19, #0x138]) loads min(far, cap) and keeps it there.
// rt_render_opts (nvn/objects.c: the settings, LARECOMP_SHADOW_RES / LARECOMP_GAME_FXAA / LARECOMP_FAR_CLAMP) says which.
// Stable, crisp native shadow cascades (TOTK 1.4.3):
//  - main+0x6835a4: bypasses dynamic camera-height shadow map shrink and enforces a crisp resolution floor
//    (LARECOMP_SHADOW_QUALITY, default 896; 0 restores TOTK dynamic 842..down; clamped to [512..1536] unless
//    LARECOMP_SHADOW_QUALITY_UNCLAMPED=1). Explicit low-res LARECOMP_SHADOW_RES=288/256 takes precedence.
//  - main+0x6836a8 / main+0x683724: TOTK natively uses Ortho (mode 1) for c0 and LiSPSM (mode 0) for c1..c3.
//    Forcing c1..c3 to Ortho makes c1 uniform at 49.8m (0.056m/texel vs c0 0.008m/texel = 7x cliff!), creating a
//    moving sharp/blurry line sweeping with Link. Keeping c1..c3 native LiSPSM preserves high near-edge resolution
//    so c0->c1 blends seamlessly (opt-in LARECOMP_SHADOW_FORCE_ORTHO=1 to force c1..c3 Ortho).
//  - main+0x0c40f0 (DepthShadow::calcCascade): stabilizes c0's world-space ortho square width D with 8%
//    hysteresis and snaps ortho bounds to integer world-space shadow texels (D / W), stopping edge shimmer.
// Switches: LARECOMP_SHADOW_STABLE=0 (1: on, opt-in since v81), LARECOMP_SHADOW_FORCE_ORTHO=0, LARECOMP_SHADOW_QUALITY=896.
void rt_render_opts(int *shadow, int *fxaa, float *far_cap);
static int shadow_stable_on(void) {
    static int on = -1;
    if (on < 0) on = getenv("LARECOMP_SHADOW_STABLE") && atoi(getenv("LARECOMP_SHADOW_STABLE")) != 0;  // (opt-in since v81: its locked c0 box dropped near shadows - the pillar's on the steps - and left acne)
    return on;
}
static int shadow_force_ortho_on(void) {
    static int on = -1;
    if (on < 0) on = getenv("LARECOMP_SHADOW_FORCE_ORTHO") && atoi(getenv("LARECOMP_SHADOW_FORCE_ORTHO")) != 0;
    return on;
}
static int shadow_quality_target(void) {
    static int q = -1;
    if (q < 0) {
        const char *e = getenv("LARECOMP_SHADOW_QUALITY");
        int v = e && *e ? atoi(e) : 896;
        if (v <= 0) {
            q = 0;
        } else {
            int unclamped = getenv("LARECOMP_SHADOW_QUALITY_UNCLAMPED") && atoi(getenv("LARECOMP_SHADOW_QUALITY_UNCLAMPED")) != 0;
            if (v < 512) v = 512;
            if (!unclamped && v > 1536) v = 1536;
            q = (v + 7) & ~7;
        }
    }
    return q;
}
extern bool rt_in_cutscene(void);
// PSSM cascade split rebalancing (main+0x683458: stp s17, s22, [x29, #-0x40]).
// Disabled by default (opt-in via LARECOMP_SHADOW_C0_FAR=<m>, e.g. 16.5): expanding c0's far split from ~6.8m
// to 16.5m on 20:9 ultrawide inflates the ortho world-space box D to ~35-42m (~4cm/texel, 4-5x coarser than
// native ~0.8cm), causing severe diagonal Shadow Acne striping across floors, walls, and trees because TOTK's
// depth bias is calibrated for ~0.8cm texels. Cutscenes also keep native splits.
static int fix_shadow_splits(Cpu *c) {
    static float target = -1.0f;
    if (target < 0.0f) {
        const char *e = getenv("LARECOMP_SHADOW_C0_FAR");
        target = e && *e ? (float)atof(e) : 0.0f;
        if (target < 0.0f) target = 0.0f;
    }
    if (target <= 0.0f || (uint32_t)c->x[15] != 4u || rt_in_cutscene()) return 0;
    float c0_far = vget(c, 22);
    float c2_cand = vget(c, 16);
    if (!isfinite(c0_far) || !isfinite(c2_cand) || c0_far <= 1.0f || c0_far >= target || c2_cand <= target * 2.5f)
        return 0;
    float next = fminf(target, fminf(c0_far * 2.6f, c2_cand * 0.35f));
    if (next > c0_far + 0.25f) {
        vset(c, 22, next);
        static int nlog;
        if (nlog < 4) {
            nlog++;
            LOG("[totk] shadow PSSM c0 split %.1f -> %.1f m (c2_cand %.0f m)\n", c0_far, next, c2_cand);
        }
    }
    return 0;
}
static int fix_shadow_size(Cpu *c) {  // fcvtzs w11, s18
    int shadow, fxaa;
    float far_cap;
    rt_render_opts(&shadow, &fxaa, &far_cap);
    if (shadow) {
        static int n;
        if (n < 4) n++, LOG("[totk] shadow map %d instead of the game's %d\n", shadow, (int)vget(c, 18));
        c->x[11] = (uint32_t)shadow;
        return 1;  // (on at +0x683604)
    }
    int target = shadow_quality_target();
    if (target > 0) {
        static int n;
        if (n < 4) n++, LOG("[totk] shadow map %d (crisp fixed, game wanted %d)\n", target, (int)vget(c, 18));
        c->x[11] = (uint32_t)target;
        return 1;  // (on at +0x683604)
    }
    return 0;
}
static int fix_shadow_mode_c0(Cpu *c) {  // str w17, [x18, #0x68]
    if (!shadow_stable_on()) return 0;
    static int logged;
    if (!logged) {
        logged = 1;
        LOG("[totk] shadow cascade 0 mode %u -> 1 (uniform Ortho)\n", (uint32_t)c->x[17]);
    }
    c->x[17] = 1;
    return 0;
}
static int fix_shadow_mode_cn(Cpu *c) {  // str w24, [x7, #0x68]
    if (!shadow_force_ortho_on()) return 0;
    static int logged;
    if (!logged) {
        logged = 1;
        LOG("[totk] shadow cascades 1..3 mode %u -> 1 (forced uniform Ortho)\n", (uint32_t)c->x[24]);
    }
    c->x[24] = 1;
    return 0;
}
static int fix_shadow_snap(Cpu *c) {  // cmp w25, #2 (main+0x0c40f0)
    if (!shadow_stable_on() || (uint32_t)c->x[25] != 1u) return 0;
    float min_x = vget(c, 6), max_x = vget(c, 5), min_y = vget(c, 4), max_y = vget(c, 2);
    uint32_t W = (uint32_t)c->x[21];
    float w = max_x - min_x, h = max_y - min_y;
    if (!(w > 0.01f && h > 0.01f && w < 100000.0f && h < 100000.0f &&
          isfinite(w) && isfinite(h) && isfinite(min_x) && isfinite(min_y) &&
          W >= 64u && W <= 4096u))
        return 0;

    typedef struct { uint64_t ptr; float locked_d; int shrink_cnt; } SnapSlot;
    static SnapSlot slots[16];
    static int next_evict, nlog;
    static pthread_mutex_t snap_lock = PTHREAD_MUTEX_INITIALIZER;

    uint64_t ptr = c->x[19];
    float need = fmaxf(w, h);
    float D = 0.0f;

    pthread_mutex_lock(&snap_lock);
    SnapSlot *s = NULL;
    for (int i = 0; i < 16; i++) {
        if (slots[i].ptr == ptr) { s = &slots[i]; break; }
        if (!slots[i].ptr && !s) s = &slots[i];
    }
    if (!s) {
        s = &slots[next_evict];
        next_evict = (next_evict + 1) & 15;
        s->locked_d = 0.0f;
        s->shrink_cnt = 0;
    }
    s->ptr = ptr;
    if (s->locked_d <= 0.0f || need > s->locked_d) {
        s->locked_d = need * 1.04f;
        s->shrink_cnt = 0;
    } else if (need < s->locked_d * 0.72f) {
        if (++s->shrink_cnt >= 45) {
            s->locked_d = need * 1.04f;
            s->shrink_cnt = 0;
        }
    } else {
        s->shrink_cnt = 0;
    }
    D = s->locked_d;
    bool should_log = (nlog < 6);
    if (should_log) nlog++;
    pthread_mutex_unlock(&snap_lock);

    float texel = D / (float)W;
    float cx = floorf((0.5f * (min_x + max_x)) / texel + 0.5f) * texel;
    float cy = floorf((0.5f * (min_y + max_y)) / texel + 0.5f) * texel;
    float half_d = 0.5f * D;
    vset(c, 6, cx - half_d);
    vset(c, 5, cx + half_d);
    vset(c, 4, cy - half_d);
    vset(c, 2, cy + half_d);
    vset(c, 17, D);
    vset(c, 16, D);

    if (should_log) {
        LOG("[totk] shadow snap: cascade %llx W=%u raw=%.1fx%.1f -> D=%.1f m (texel=%.3f m)\n",
            (unsigned long long)ptr, W, w, h, D, texel);
    }
    return 0;
}
static int fix_game_fxaa(Cpu *c) {  // strb w9, [x0, #0x18c]
    int shadow, fxaa;
    float far_cap;
    rt_render_opts(&shadow, &fxaa, &far_cap);
    if (fxaa) return 0;
    *(uint8_t *)(uintptr_t)(c->x[0] + 0x18c) = 0;
    return 3;
}
// Distance-aware near plane: keep Switch 0.10 m when the camera is close to Link or pushed against a wall
// (cam_dist <= dist_lo) so close geometry never clips; on 20:9 (aspect ~2.20, fovy 50 deg) the frustum corner
// sits at ~1.51x near from cam_pos, so keep default 3rd-person near_far=0.22 m (corner 0.33 m < TOTK ~0.35 m
// camera collision sphere), near_zoom=0.40 m for narrow-FOV aim, and raise to near_scope=1.20 m in 1st-person
// Purah Pad Scope (telephoto corner ~1.09x near, Link hidden) for 12x D32_SFLOAT depth precision.
// Switches: LARECOMP_NEAR_MIN=<m> (0: off, default 0.22), LARECOMP_NEAR_ZOOM=<m> (default 0.40),
//           LARECOMP_NEAR_SCOPE=<m> (default 1.20), LARECOMP_NEAR_SKY=<m> (default 0.90),
//           LARECOMP_NEAR_DIST_LO=<m> (default 2.40), LARECOMP_NEAR_DIST_HI=<m> (default 3.80),
//           LARECOMP_NEAR_SKY_LO=<m> (default 5.00), LARECOMP_NEAR_SKY_HI=<m> (default 7.50),
//           LARECOMP_NEAR_CUT_LO=<m> (default 5.50), LARECOMP_NEAR_CUT_HI=<m> (default 8.50): the cam_dist ramp
//           inside cutscenes (the Room of Awakening sky dive counts as one, camera only 4-5 m from Link).
// Falling (v82): the sky dive's camera sits only 4-5 m from Link, below both ramps above, and drew the islands far
// below with a 0.10 m near plane - their depth fought (2026-12-02: near 1.5 m there, "almost no flicker"). A camera
// dropping faster than LARECOMP_NEAR_DIVE_VY m/s (default 8; released once it slows under 3 m/s for 0.5 s) gets
// LARECOMP_NEAR_DIVE=<m> (default 1.50) over cam_dist LARECOMP_NEAR_DIVE_LO..HI (3.5..4.0 m), in cutscenes and in
// play; a fall that runs into a cutscene keeps it until that cutscene ends. Its height alone can't tell: the Room of
// Awakening and the Great Sky Island's ground sit at y 1650-2400.
bool rt_in_cutscene(void);   // nvn/objects.c
bool widescreen_talk(void);  // hle/widescreen.c
bool widescreen_in_scope(void);
// (per camera: its height a call before, for the falling speed)
static struct { uint64_t cam; float y, vy; uint64_t t_ns, slow_since; bool falling; } dive_cam[4];
static bool near_camera_falling(uint64_t cam, float y, float vy_on) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t now = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
    int k = -1, oldest = 0;
    for (int i = 0; i < 4; i++) {
        if (dive_cam[i].cam == cam) { k = i; break; }
        if (dive_cam[i].t_ns < dive_cam[oldest].t_ns) oldest = i;
    }
    if (k < 0) {
        k = oldest;
        dive_cam[k].cam = cam, dive_cam[k].y = y, dive_cam[k].vy = 0, dive_cam[k].t_ns = now;
        dive_cam[k].slow_since = 0, dive_cam[k].falling = false;
        return false;
    }
    double dt = (double)(now - dive_cam[k].t_ns) * 1e-9;
    if (dt >= 0.010) {  // (several calls a frame: the speed over at least 10 ms)
        float v = (float)((y - dive_cam[k].y) / dt);
        if (dt > 0.5 || !isfinite(v) || fabsf(v) > 500.0f) v = 0.0f;  // (a pause, a teleport, a load)
        dive_cam[k].vy = dive_cam[k].vy * 0.6f + v * 0.4f;
        dive_cam[k].y = y, dive_cam[k].t_ns = now;
        float vy = dive_cam[k].vy;
        if (vy < -vy_on) dive_cam[k].falling = true, dive_cam[k].slow_since = 0;
        else if (dive_cam[k].falling && vy > -3.0f) {
            if (!dive_cam[k].slow_since) dive_cam[k].slow_since = now;
            else if (now - dive_cam[k].slow_since > 500000000ull) dive_cam[k].falling = false;
        } else dive_cam[k].slow_since = 0;
    }
    return dive_cam[k].falling;
}
static bool totk_revz_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("LARECOMP_REVZ");
        on = e ? atoi(e) != 0 : 1;
    }
    return on != 0;
}
static int fix_near_plane_impl(Cpu *c) {
    if (totk_revz_on()) {
        static int keep = -1;
        if (keep < 0) {
            const char *e = getenv("LARECOMP_REVZ_KEEP_NEAR");
            keep = e && atoi(e) != 0;
        }
        if (!keep) return 0;
    }
    static float near_far = -1.0f, near_zoom = -1.0f, near_scope = -1.0f, near_sky = -1.0f;
    static float dist_lo = -1.0f, dist_hi = -1.0f, sky_lo = -1.0f, sky_hi = -1.0f, cut_lo = -1.0f, cut_hi = -1.0f;
    static float near_dive = -1.0f, dive_lo, dive_hi, dive_vy;
    if (near_far < 0.0f) {
        const char *e = getenv("LARECOMP_NEAR_MIN");
        near_far = e ? (float)atof(e) : 0.22f;
        const char *ez = getenv("LARECOMP_NEAR_ZOOM");
        near_zoom = ez ? (float)atof(ez) : 0.40f;
        if (near_zoom < near_far) near_zoom = near_far;
        const char *es = getenv("LARECOMP_NEAR_SCOPE");
        near_scope = es ? (float)atof(es) : 1.20f;
        if (near_scope < near_far) near_scope = near_far;
        const char *ek = getenv("LARECOMP_NEAR_SKY");
        near_sky = ek ? (float)atof(ek) : 0.90f;
        if (near_sky < near_far) near_sky = near_far;
        const char *elo = getenv("LARECOMP_NEAR_DIST_LO");
        dist_lo = elo ? (float)atof(elo) : 2.40f;
        const char *ehi = getenv("LARECOMP_NEAR_DIST_HI");
        dist_hi = ehi ? (float)atof(ehi) : 3.80f;
        if (dist_hi < dist_lo) dist_hi = dist_lo;
        const char *klo = getenv("LARECOMP_NEAR_SKY_LO");
        sky_lo = klo ? (float)atof(klo) : 5.00f;
        const char *khi = getenv("LARECOMP_NEAR_SKY_HI");
        sky_hi = khi ? (float)atof(khi) : 7.50f;
        if (sky_hi < sky_lo) sky_hi = sky_lo;
        const char *clo = getenv("LARECOMP_NEAR_CUT_LO");
        cut_lo = clo ? (float)atof(clo) : 5.50f;
        const char *chi = getenv("LARECOMP_NEAR_CUT_HI");
        cut_hi = chi ? (float)atof(chi) : 8.50f;
        if (cut_hi <= cut_lo) cut_hi = cut_lo + 0.01f;
        const char *ed = getenv("LARECOMP_NEAR_DIVE");
        near_dive = ed ? (float)atof(ed) : 1.50f;
        const char *edl = getenv("LARECOMP_NEAR_DIVE_LO");
        dive_lo = edl ? (float)atof(edl) : 3.50f;
        const char *edh = getenv("LARECOMP_NEAR_DIVE_HI");
        dive_hi = edh ? (float)atof(edh) : 4.00f;
        if (dive_hi <= dive_lo) dive_hi = dive_lo + 0.01f;
        const char *edv = getenv("LARECOMP_NEAR_DIVE_VY");
        dive_vy = edv ? (float)atof(edv) : 8.0f;
    }
    if (near_far <= 0.0f) return 0;
    float near_v, far_v, fovy;
    memcpy(&near_v, (const void *)(uintptr_t)(c->x[19] + 0x134), 4);
    memcpy(&far_v, (const void *)(uintptr_t)(c->x[19] + 0x138), 4);
    memcpy(&fovy, (const void *)(uintptr_t)(c->x[19] + 0x13c), 4);
    float near_cap = fmaxf(fmaxf(fmaxf(near_scope, near_zoom), near_sky), near_dive);
    // Guard: only touch 3D world cameras (far >= 1000 m, standard near ~0.1 m, valid perspective fovy)
    if (!(far_v >= 1000.0f && near_v >= 0.04f && near_v < near_cap && fovy > 0.05f && fovy < 2.5f)) return 0;
    if (widescreen_talk()) return 0;  // keep Switch 0.10 m near plane in dialogue
    bool in_cut = rt_in_cutscene();
    bool in_scope = widescreen_in_scope();
    float target = 0.0f;
    float cam_dist = 0.0f;
    if (in_scope) {
        if (in_cut) return 0;
        target = near_scope;
    } else {
        if (fovy < 0.42f) return 0;
        uint64_t wrap = 0, cam = 0;
        if (!rt_in_guest(c->x[19] + 0x18, 8)) return 0;
        memcpy(&wrap, (const void *)(uintptr_t)(c->x[19] + 0x18), 8);
        if (!wrap || !rt_in_guest(wrap + 8, 8)) return 0;
        memcpy(&cam, (const void *)(uintptr_t)(wrap + 8), 8);
        if (!cam || !rt_in_guest(cam + 0x38, 24)) return 0;
        float pos[3], at[3];
        memcpy(pos, (const void *)(uintptr_t)(cam + 0x38), 12);
        memcpy(at,  (const void *)(uintptr_t)(cam + 0x44), 12);
        float dx = pos[0] - at[0], dy = pos[1] - at[1], dz = pos[2] - at[2];
        cam_dist = sqrtf(dx * dx + dy * dy + dz * dz);
        if (!isfinite(cam_dist) || cam_dist <= 0.05f || cam_dist > 500.0f) return 0;
        // Falling: one ramp for cutscenes and play alike
        // (the Room of Awakening dive goes on as a cutscene whose camera stops dropping - y stays ~1965 for 30 s while
        // the islands rush up: a fall that ran into a cutscene keeps it for as long as that cutscene lasts)
        static bool dive_latch;
        bool falling = far_v >= 10000.0f && near_camera_falling(cam, pos[1], dive_vy);
        if (falling) dive_latch = true;
        else if (!in_cut) dive_latch = false;
        float dive_t = -1.0f;
        if (near_dive > 0.0f && (falling || (in_cut && dive_latch)) && cam_dist > dive_lo) {
            float td = (cam_dist >= dive_hi) ? 1.0f : (cam_dist - dive_lo) / (dive_hi - dive_lo);
            td = td * td * (3.0f - 2.0f * td);
            dive_t = near_v + (near_dive - near_v) * td;
        }
        if (in_cut && dive_t > 0.0f) {
            target = dive_t;
        } else if (in_cut) {
            // Wide aerial/dive cutscenes (e.g. Opening Sky Dive): suppress distant island Z-fighting safely
            if (cam_dist < cut_lo || far_v < 10000.0f || near_sky <= near_far) return 0;
            float tk = (cam_dist >= cut_hi) ? 1.0f : (cam_dist - cut_lo) / (cut_hi - cut_lo);
            tk = tk * tk * (3.0f - 2.0f * tk);
            target = near_v + (near_sky - near_v) * tk;
        } else {
            if (cam_dist <= dist_lo) return 0;
            float td = (cam_dist >= dist_hi || dist_hi <= dist_lo) ? 1.0f : (cam_dist - dist_lo) / (dist_hi - dist_lo);
            td = td * td * (3.0f - 2.0f * td);
            target = near_v + (near_far - near_v) * td;
            if (fovy < 0.55f && near_zoom > near_far && cam_dist >= 3.50f) {
                float tz = (0.55f - fovy) / 0.13f;
                if (tz > 1.0f) tz = 1.0f;
                tz = tz * tz * (3.0f - 2.0f * tz);
                float ztarget = near_far + (near_zoom - near_far) * tz;
                target = near_v + (ztarget - near_v) * td;
            }
            if (cam_dist > sky_lo && near_sky > target) {
                float ts = (cam_dist >= sky_hi || sky_hi <= sky_lo) ? 1.0f : (cam_dist - sky_lo) / (sky_hi - sky_lo);
                ts = ts * ts * (3.0f - 2.0f * ts);
                float starget = target + (near_sky - target) * ts;
                if (starget > target) target = starget;
            }
            if (dive_t > target) target = dive_t;
        }
    }
    if (near_v >= target - 0.005f) return 0;
    static int nlog;
    static float last_logged = -1.0f;
    if (nlog < 20 && (last_logged < 0.0f || target - last_logged > 0.15f || last_logged - target > 0.15f)) {
        nlog++;
        last_logged = target;
        LOG("[totk] near plane %.2f -> %.2f m (%s%.2f m, far %.0f m, fovy %.1f deg)\n",
            near_v, target, in_scope ? "scope, dist " : (in_cut ? "cut_sky, dist " : "cam_dist "), cam_dist, far_v, fovy * 57.29578f);
    }
    vset(c, 0, target);
    return 3;
}
// LARECOMP_NEAR_LOG=1: one [near] line whenever the near plane given out or the camera's distance changes (every
// call that passes the world-camera guard), to tie clipping against the video
static int fix_near_plane(Cpu *c) {  // ldr s0, [x19, #0x134]
    int r = fix_near_plane_impl(c);
    static int on = -1;
    if (on < 0) { const char *e = getenv("LARECOMP_NEAR_LOG"); on = e && atoi(e) != 0; }
    static int guide = -1;
    if (guide < 0) {
        const char *e = getenv("LARECOMP_INPUT_GUIDE");
        const char *rec = getenv("LARECOMP_INPUT_RECORD");
        guide = (e && atoi(e) != 0) || (rec && *rec);
    }
    if (!on && !guide) return r;
    float near_v, far_v, fovy, out, cam_dist = -1.0f;
    memcpy(&near_v, (const void *)(uintptr_t)(c->x[19] + 0x134), 4);
    memcpy(&far_v, (const void *)(uintptr_t)(c->x[19] + 0x138), 4);
    memcpy(&fovy, (const void *)(uintptr_t)(c->x[19] + 0x13c), 4);
    if (!(far_v >= 1000.0f)) return r;
    memcpy(&out, &c->v[0], 4);
    if (!r) out = near_v;
    uint64_t wrap = 0, cam = 0;
    float pos[3] = {0}, at[3] = {0};
    if (rt_in_guest(c->x[19] + 0x18, 8)) {
        memcpy(&wrap, (const void *)(uintptr_t)(c->x[19] + 0x18), 8);
        if (wrap && rt_in_guest(wrap + 8, 8)) {
            memcpy(&cam, (const void *)(uintptr_t)(wrap + 8), 8);
            if (cam && rt_in_guest(cam + 0x38, 24)) {
                memcpy(pos, (const void *)(uintptr_t)(cam + 0x38), 12);
                memcpy(at, (const void *)(uintptr_t)(cam + 0x44), 12);
                float dx = pos[0] - at[0], dy = pos[1] - at[1], dz = pos[2] - at[2];
                cam_dist = sqrtf(dx * dx + dy * dy + dz * dz);
            }
        }
    }
    if (guide) {
        extern void input_guide_camera(const float *, const float *);
        extern void input_guide_camera_clear(void);
        if (rt_in_cutscene() || widescreen_talk()) {
            input_guide_camera_clear();
        } else if (cam_dist > 0.1f && !(pos[0] == 0.0f && pos[1] == 0.0f && pos[2] == 10.0f)) {
            input_guide_camera(pos, at);
        }
    }
    if (!on) return r;
    static float lo = -9.0f, ld = -9.0f;
    static uint64_t lcam;
    if (fabsf(out - lo) > 0.01f || fabsf(cam_dist - ld) > 0.10f || cam != lcam) {
        lo = out, ld = cam_dist, lcam = cam;
        float vy = 0.0f;
        int fall = 0;
        for (int i = 0; i < 4; i++) if (dive_cam[i].cam == cam) vy = dive_cam[i].vy, fall = dive_cam[i].falling;
        LOG("[near] %.2f -> %.2f cam %llx dist %.2f pos %.1f %.1f %.1f at %.1f %.1f %.1f fovy %.1f cut %d scope %d talk %d vy %.1f fall %d\n",
            near_v, out, (unsigned long long)cam, cam_dist, pos[0], pos[1], pos[2], at[0], at[1], at[2],
            fovy * 57.29578f, rt_in_cutscene(), widescreen_in_scope(), widescreen_talk(), vy, fall);
    }
    return r;
}
static int fix_far_clamp(Cpu *c) {  // ldr s0, [x19, #0x138]
    int shadow, fxaa;
    float far_cap, far;
    rt_render_opts(&shadow, &fxaa, &far_cap);
    if (far_cap <= 0) return 0;
    memcpy(&far, (const void *)(uintptr_t)(c->x[19] + 0x138), 4);
    if (far > far_cap) {
        static int n;
        if (n < 4) n++, LOG("[totk] far plane %.0f m capped at %.0f\n", far, far_cap);
        far = far_cap, memcpy((void *)(uintptr_t)(c->x[19] + 0x138), &far, 4);
    }
    vset(c, 0, far);
    return 3;
}
// Frame controller hysteresis (totk-android's patch_fps60_hysteresis, MIT, MacNativeGames' controller analysis; its
// TOTK_FPS60_HYSTERESIS): the game's frame-interval controller (main+0x2db174) counts the over-budget frames in a row in
// [x20 + 0x48] and raises the interval (60 -> 30) once the count reaches its limit [x20 + 0x10] (2 in the game: the third
// late frame in a row); then a cooldown [x20 + 0x14] (6) must pass before it tries to lower it again. Three loads of
// those words become constants: the limit 6 (the interval goes up on the seventh late frame in a row) at +0x2db2b8, and the
// cooldown 2 at +0x2db354 / +0x2db3f0. None of these sites is one of the 60 fps fixes' (+0x2db204 / 22c / 238 / 340 / 34c): the
// lowest interval (w8 = 1) and the pick are theirs and aren't read here, so both go together. Where the game's pick matters:
// whenever the 60 fps fixes are on (rt_fps60: Frame rate Auto, 60, 40 / 45). Video > "Hold 60 fps through short dips", off
// by default (LARECOMP_FPS60_HYSTERESIS=0 / 1 overrides it): totk-android found it neutral to better on an 8 Elite but
// worse on another chip (p95 +4-5 ms).
static int hysteresis_on(void) {
    static int env = -2;
    if (env == -2) {
        const char *e = getenv("LARECOMP_FPS60_HYSTERESIS");
        env = e && *e ? atoi(e) != 0 : -1;
        if (env >= 0) LOG("[totk] LARECOMP_FPS60_HYSTERESIS=%d\n", env);
    }
    return (env >= 0 ? env > 0 : g_settings.fps60_hysteresis) && rt_fps60();  // (read each time: the menu's switch applies at once)
}
static int fix_hyst_limit(Cpu *c) {  // ldr w12, [x20, #0x10]
    if (!hysteresis_on()) return 0;
    c->x[12] = 6;
    return 3;
}
static int fix_hyst_cooldown12(Cpu *c) {  // ldr w12, [x20, #0x14]
    if (!hysteresis_on()) return 0;
    c->x[12] = 2;
    return 3;
}
static int fix_hyst_cooldown9(Cpu *c) {  // ldr w9, [x20, #0x14]
    if (!hysteresis_on()) return 0;
    c->x[9] = 2;
    return 3;
}
// Shadow caps, opt-in (totk-android's patch_shadow_cascades / patch_point_shadows, MIT, MacNativeGames; its
// TOTK_SHADOW_CASCADES / TOTK_POINT_SHADOWS): each directional cascade and each shadowed point light is a set of caster
// passes the drawing thread records, so fewer take CPU off it, at a cost in shadow coverage / pop.
//  - cascades: the game's shadow update has the configured count in w15 and the active one in w16 when every path has
//    joined at main+0x6834fc; main+0x683500 (mov w6, #0xbb0, run after the hook) is where both go down to N (1..3), before they
//    are published (+0x683504 .., the descriptor count at +0x68362c, the split loop). w16 is the stub's (x16 / x17 come back
//    from its frame, [guest sp - 48]), so its new value goes there as well. Read every time (applies at once);
//    LARECOMP_SHADOW_CASCADES=<0..3> over the Video tab's choice.
//  - point shadows: the light system sizes its pool of point shadows with the setting's budget (main+0xb866b4, ldr w1, [x0]:
//    the accessor's result, the game's own count): min(budget, N) there, never more than the game's. Read when the pool is made
//    (the game's lights set up): a change comes with the next one. LARECOMP_POINT_SHADOWS=<0..64>: N (0: the game's).
static int shadow_cap_env(const char *name, int *cache) {
    if (*cache == -2) {
        const char *e = getenv(name);
        *cache = e && *e ? atoi(e) : -1;
    }
    return *cache;
}
static int fix_shadow_cascades(Cpu *c) {  // mov w6, #0xbb0
    static int env = -2;
    int e = shadow_cap_env("LARECOMP_SHADOW_CASCADES", &env);
    int n = e >= 0 ? e : g_settings.shadow_cascades;
    if (n < 1 || n > 3) return 0;
    int32_t w15 = (int32_t)c->x[15], w16 = (int32_t)c->x[16];
    if (w15 <= n && w16 <= n) return 0;
    static int logged;
    if (logged < 4) logged++, LOG("[totk] shadow cascades %d / %d capped at %d\n", (int)w15, (int)w16, n);
    if (w15 > n) c->x[15] = (uint32_t)n;
    if (w16 > n) {
        uint64_t v = (uint32_t)n;
        c->x[16] = v;
        memcpy((void *)(uintptr_t)(c->sp - 48), &v, 8);  // (the stub gives x16 back from its frame)
    }
    return 0;
}
static int fix_point_shadows(Cpu *c) {  // ldr w1, [x0]
    static int env = -2;
    int e = shadow_cap_env("LARECOMP_POINT_SHADOWS", &env);
    int n = e >= 0 ? e : g_settings.point_shadows;
    if (n < 1 || n > 64) return 0;
    int32_t budget;
    memcpy(&budget, (const void *)(uintptr_t)c->x[0], 4);
    if (budget <= n) return 0;
    static int logged;
    if (logged < 4) logged++, LOG("[totk] point light shadows %d capped at %d\n", (int)budget, n);
    c->x[1] = (uint32_t)n;
    return 3;
}
extern uint64_t renderer_present_count(void);
extern bool rt_in_cutscene(void);
// Native dynamic shadow cascade c2/c3 temporal stagger (c0/c1 stay every frame, full shadows preserved).
// Keeps matrix update (main+0xb3794), CPU cull/prep (main+0xc6608), and GPU slice clear+draw (main+0xf5bb8)
// synchronized per DepthShadow object so stale slices keep exact world-locked shadow projections without flicker.
static struct {
    int inited, on, div_c2, div_c3;
    uint64_t last_pf, warmup_left;
    struct { uint64_t obj; uint32_t frame; uint8_t mask; } slots[8];
} g_shadow_stagger;
static void shadow_stagger_init(void) {
    if (g_shadow_stagger.inited) return;
    g_shadow_stagger.inited = 1;
    const char *e = getenv("LARECOMP_SHADOW_STAGGER");
    g_shadow_stagger.on = (e && *e) ? (atoi(e) != 0) : 0;  // opt-in only: causes 1-frame shadow flashes on stagger frames
    const char *e2 = getenv("LARECOMP_SHADOW_STAGGER_C2");
    const char *e3 = getenv("LARECOMP_SHADOW_STAGGER_C3");
    int d2 = (e2 && *e2) ? atoi(e2) : 2;
    int d3 = (e3 && *e3) ? atoi(e3) : 4;
    if (d2 < 1) d2 = 1; else if (d2 > 8) d2 = 8;
    if (d3 < 1) d3 = 1; else if (d3 > 8) d3 = 8;
    g_shadow_stagger.div_c2 = d2;
    g_shadow_stagger.div_c3 = d3;
    g_shadow_stagger.warmup_left = 120;
}
static int shadow_stagger_slot(uint64_t obj, bool create) {
    if (!obj) return -1;
    int empty = -1;
    for (int i = 0; i < 8; i++) {
        uint64_t cur = __atomic_load_n(&g_shadow_stagger.slots[i].obj, __ATOMIC_RELAXED);
        if (cur == obj) return i;
        if (!cur && empty < 0) empty = i;
    }
    if (!create) return -1;
    int idx = empty >= 0 ? empty : 0;
    __atomic_store_n(&g_shadow_stagger.slots[idx].mask, 0x0Fu, __ATOMIC_RELEASE);
    g_shadow_stagger.slots[idx].frame = 0;
    __atomic_store_n(&g_shadow_stagger.slots[idx].obj, obj, __ATOMIC_RELEASE);
    return idx;
}
static int fix_shadow_stagger_calc(Cpu *c) {  // main+0xb3794: ldr s0, [x19, #0x2c8] (loop x22 = 1..x20-1)
    shadow_stagger_init();
    if (!g_shadow_stagger.on || c->x[20] != 4) return 0;
    // Check saved LR in frame (add x29, sp, #8 -> saved LR at x29+8) since 0xb3780 bl #0xc31a0 clobbered x30.
    if (!c->x[29] || !rt_in_guest(c->x[29] + 8, 8)) return 0;
    uint64_t caller_lr = 0;
    memcpy(&caller_lr, (const void *)(uintptr_t)(c->x[29] + 8), 8);
    if (caller_lr != MAIN_BASE + 0x0b3028ull) return 0;  // dynamic sun cascade pass only
    uint64_t ci = c->x[22];
    if (ci < 1 || ci > 3) return 0;
    int idx = shadow_stagger_slot(c->x[19], ci == 1);
    if (idx < 0) return 0;
    if (ci == 1) {
        uint64_t pf = renderer_present_count();
        if (g_shadow_stagger.last_pf && pf > g_shadow_stagger.last_pf + 10)
            g_shadow_stagger.warmup_left = 24;
        g_shadow_stagger.last_pf = pf;
        uint8_t mask = 0x0Fu;
        if (rt_in_cutscene()) {
            g_shadow_stagger.warmup_left = 12;
        } else if (g_shadow_stagger.warmup_left > 0) {
            g_shadow_stagger.warmup_left--;
        } else {
            uint32_t f = ++g_shadow_stagger.slots[idx].frame;
            mask = 0x03u;
            if ((f % (uint32_t)g_shadow_stagger.div_c2) == 0u) mask |= 0x04u;
            if (((f + 1u) % (uint32_t)g_shadow_stagger.div_c3) == 0u) mask |= 0x08u;
        }
        __atomic_store_n(&g_shadow_stagger.slots[idx].mask, mask, __ATOMIC_RELEASE);
        return 0;
    }
    uint8_t mask = __atomic_load_n(&g_shadow_stagger.slots[idx].mask, __ATOMIC_ACQUIRE);
    if (mask & (1u << ci)) return 0;
    static bool logged;
    if (!logged) {
        logged = true;
        LOG("[totk] shadow cascade stagger active (c0/c1=1/1, c2=1/%d, c3=1/%d; full shadows preserved)\n",
            g_shadow_stagger.div_c2, g_shadow_stagger.div_c3);
    }
    return 1;  // jump to main+0xb37d0 (skip 0xc31a0 matrix calc, freeze cascade VP)
}
static int fix_shadow_stagger_cull(Cpu *c) {  // main+0xc6608: mov x0, x20 (loop x21 = 1..4)
    if (!g_shadow_stagger.on) return 0;
    uint64_t pass_idx = c->x[21];
    if (pass_idx != 3 && pass_idx != 4) return 0;
    uint64_t obj = c->x[23];
    if (!obj || !rt_in_guest(obj + 0x228, 4)) return 0;
    int32_t nc = 0;
    memcpy(&nc, (const void *)(uintptr_t)(obj + 0x228), 4);
    if (nc != 4) return 0;
    int idx = shadow_stagger_slot(obj, false);
    if (idx < 0) return 0;
    uint64_t ci = pass_idx - 1;
    uint8_t mask = __atomic_load_n(&g_shadow_stagger.slots[idx].mask, __ATOMIC_ACQUIRE);
    return (mask & (1u << ci)) ? 0 : 1;  // skip bl #0xc6cb0 -> main+0xc6618
}
static int fix_shadow_stagger_draw(Cpu *c) {  // main+0xf5bb8: ldr w8, [x20, #0x360] (loop x21 = 0..3)
    if (!g_shadow_stagger.on || c->x[26] != 4) return 0;
    uint64_t ci = c->x[21];
    if (ci != 2 && ci != 3) return 0;
    int idx = shadow_stagger_slot(c->x[20], false);
    if (idx < 0) return 0;
    uint8_t mask = __atomic_load_n(&g_shadow_stagger.slots[idx].mask, __ATOMIC_ACQUIRE);
    return (mask & (1u << ci)) ? 0 : 1;  // skip clear+draw -> main+0xf5cd4
}
// Far-cascade shadow caster culling (opt-in via LARECOMP_SHADOW_CULL_SCALE=<f>, default 0 = off).
// [x8+0xd50+ci*4] is a normalized cascade cull ratio (0.0100 originally), so pushing it to 0.35..4.00
// culls medium/distant tree shadows in cascades 1..3 and leaves a visible shadow bubble around Link.
static int fix_shadow_cull_far(Cpu *c) {
    static float scale = -1.0f, floor_c[3];
    if (scale < 0.0f) {
        const char *e = getenv("LARECOMP_SHADOW_CULL_SCALE");
        scale = e && *e ? (float)atof(e) : 0.0f;
        const char *e1 = getenv("LARECOMP_SHADOW_CULL_C1");
        const char *e2 = getenv("LARECOMP_SHADOW_CULL_C2");
        const char *e3 = getenv("LARECOMP_SHADOW_CULL_C3");
        floor_c[0] = (e1 && *e1) ? (float)atof(e1) : 0.35f;
        floor_c[1] = (e2 && *e2) ? (float)atof(e2) : 1.40f;
        floor_c[2] = (e3 && *e3) ? (float)atof(e3) : 4.00f;
    }
    if (scale <= 0.0f) return 0;
    uint64_t ci = c->x[7];  // 0 -> cascade 1, 1 -> cascade 2, 2 -> cascade 3
    float orig = vget(c, 7);
    if (!(orig > 0.0f) || ci > 2) return 0;
    float target = floor_c[ci] * scale;
    float scaled = orig > target ? orig : target;
    memcpy((void *)(uintptr_t)(c->x[6] + ci * 4), &scaled, 4);
    static uint32_t logged_mask;
    if (!(logged_mask & (1u << ci))) {
        logged_mask |= (1u << ci);
        LOG("[totk] shadow cull c%llu: %.4f -> %.4f\n", (unsigned long long)(ci + 1), orig, scaled);
    }
    return 3;  // skip original str s7 (do not mutate s7 across loop iterations)
}
// Cubemap/LightProbe scheduler throttle (main+0x0bf360: ldrb w8, [x8, #0x530] before CubeMapMgr::calc).
// Keeps full rate on boot/scene transitions, then steps every N frames (LARECOMP_CUBEMAP_DIV, default 1 = off since v81) and clears CubeMapMgr
// active bit 2 so both 64x64 face draws and the 145-pass filter mip chain skip together without backlog.
static int fix_cubemap_throttle(Cpu *c) {
    static int div = -1;
    if (div < 0) {
        const char *e = getenv("LARECOMP_CUBEMAP_DIV");
        div = e && *e ? atoi(e) : 1;  // (off by default since v81: the IBL lagged seconds after a load / cave entry - dark, teal)
        if (div > 24) div = 24;
    }
    if (div <= 1) return 0;
    uint8_t en = *(const uint8_t *)(uintptr_t)(c->x[8] + 0x530);
    if (!en) return 0;
    static uint64_t last_mgr, last_pf, calls, warmup_left = 180;
    uint64_t pf = renderer_present_count();
    if (c->x[0] != last_mgr || (last_pf && pf > last_pf + 10)) warmup_left = 48;
    last_mgr = c->x[0];
    last_pf = pf;
    if (warmup_left > 0) {
        warmup_left--;
        return 0;
    }
    calls++;
    if ((calls % (uint64_t)div) == 0) return 0;
    uint16_t flags;
    memcpy(&flags, (const void *)(uintptr_t)(c->x[0] + 8), 2);
    flags &= (uint16_t)~4u;
    memcpy((void *)(uintptr_t)(c->x[0] + 8), &flags, 2);
    c->x[8] = 0;
    static bool logged;
    if (!logged) {
        logged = true;
        LOG("[totk] cubemap/IBL scheduler throttled 1/%d (steady-state; boot warmup 180, gap warmup 48)\n", div);
    }
    return 3;
}
// Atmosphere scattering / Sky LUT scheduler throttle (main+0x760cc0: ldr w8, [x0, #0xa90] before
// 0x760ec4 Bruneton precompute + 0x766090 sky/aerial LUT update). Both targets are persistent VRAM LUTs
// already skipped by the game whenever dirty bits are clear; throttling steady-state ticks to 1/6
// (~5-7 Hz, <0.04 deg sun movement per step) cuts Atmosphere LUT passes without quality loss.
// Keeps 1/1 on boot (180f), load/scene gap (48f), cutscenes, and forced-rebuild bit 18 (0x40000).
// Switch: LARECOMP_ATMO_DIV=<N> (default 1 = off since v81; was 6).
static int fix_atmo_throttle(Cpu *c) {
    static int div = -1;
    if (div < 0) {
        const char *e = getenv("LARECOMP_ATMO_DIV");
        div = e && *e ? atoi(e) : 1;  // (off by default since v81, with the cubemap one)
        if (div > 24) div = 24;
    }
    if (div <= 1 || !c->x[0] || (uint32_t)c->x[25] != 0) return 0;
    uint32_t flags = *(const uint32_t *)(uintptr_t)(c->x[0] + 0xa90);
    if (!(flags & 4u) || (flags & 0x40000u)) return 0;
    static uint64_t last_mgr, last_pf, calls, warmup_left = 180;
    uint64_t pf = renderer_present_count();
    if (c->x[0] != last_mgr || (last_pf && pf > last_pf + 10)) warmup_left = 48;
    last_mgr = c->x[0];
    last_pf = pf;
    if (warmup_left > 0) {
        warmup_left--;
        return 0;
    }
    if (rt_in_cutscene()) return 0;
    calls++;
    if ((calls % (uint64_t)div) == 0) return 0;
    c->x[8] = 0;  // register-only: ccmp/b.eq at 0x760cc8/0x760ccc skips 0x760ec4 & 0x766090 cleanly
    static bool logged;
    if (!logged) {
        logged = true;
        LOG("[totk] atmosphere/sky LUT throttled 1/%d (steady-state; boot warmup 180, gap warmup 48)\n", div);
    }
    return 3;
}
// Native FrameBufferMultiFilter CapturePane 20:9 UV fix (main+0x028fbc04: fdiv s0, s0, s9).
// Partial CapturePanes (e.g., Quick Weapon Switch 72x200 fade masks at x=+-816) are drawn inside the
// centered 16:9 UI box (scaled by 1/g), while the source framebuffer is 20:9. Scaling layout width s9
// by g (only when pane_w < layout_w - 0.5) aligns UV center (0x028fbc04), UV scale (0x028fbc28), and
// filter tap step (0x028fbc38) simultaneously with the 20:9 framebuffer pixels directly behind the pane.
// Fullscreen CapturePanes (pane_w >= layout_w) are stretched to 20:9 by full_width handling and stay untouched.
static int fix_capture_pane_wide(Cpu *c) {
    extern bool widescreen_allowed(void);
    extern float widescreen_factor(void);
    static int off = -1;
    if (off < 0) off = getenv("LARECOMP_NO_NATIVE_CAPTURE_WIDE") != NULL;
    if (off || !widescreen_allowed()) return 0;
    float g = widescreen_factor();
    if (!(g > 1.001f)) return 0;
    uint64_t p_addr = c->x[28] + 0x28;
    if (!c->x[28] || !rt_in_guest(p_addr, 4)) return 0;
    float pane_w = 0.0f;
    memcpy(&pane_w, (const void *)(uintptr_t)p_addr, 4);
    float layout_w = vget(c, 9);
    if (layout_w > 100.0f && pane_w > 0.0f && pane_w < layout_w - 0.5f) {
        vset(c, 9, layout_w * g);
        static bool logged;
        if (!logged) {
            logged = true;
            LOG("[totk] native CapturePane 20:9 UV fix active (layout_w %.0f -> %.1f for pane_w %.0f, g=%.4f)\n",
                layout_w, layout_w * g, pane_w, g);
        }
    }
    return 0;  // execute original fdiv s0, s0, s9 with updated s9
}
// Native nn::ui2d::CapturePane 20:9 UV fix (main+0x001c030c: fdiv s6, s10, s6).
// s10 = pane_w (e.g. 72.0 for Quick Weapon Switch edge fade masks), s6 = layout_w (1920.0).
// Capture shader evaluates u = 0.5 + (v_pos_x * pane_w + pane_center_x) / layout_w via
// uv_scale_x = pane_w / layout_w (0x001c030c) and uv_offset_x = pane_center_x / pane_w (0x001c0328).
// Scaling layout_w s6 by g for partial CapturePanes (pane_w < layout_w - 0.5) aligns sampled 20:9
// framebuffer UVs 1:1 with where the 1/g-narrowed pane draws on screen. Fullscreen panes stay untouched.
static int fix_capture_pane_uv_wide(Cpu *c) {
    extern bool widescreen_allowed(void);
    extern float widescreen_factor(void);
    static int off = -1;
    if (off < 0) off = getenv("LARECOMP_NO_NATIVE_CAPTURE_WIDE") != NULL;
    if (off || !widescreen_allowed()) return 0;
    float g = widescreen_factor();
    if (!(g > 1.001f)) return 0;
    float pane_w = vget(c, 10);
    float layout_w = vget(c, 6);
    if (layout_w > 100.0f && pane_w > 0.0f && pane_w < layout_w - 0.5f) {
        vset(c, 6, layout_w * g);
        static bool logged;
        if (!logged) {
            logged = true;
            LOG("[totk] native CapturePane UV 20:9 fix active (layout_w %.0f -> %.1f for pane_w %.0f, g=%.4f)\n",
                layout_w, layout_w * g, pane_w, g);
        }
    }
    return 0;  // execute original fdiv s6, s10, s6 with scaled s6
}
// Zero-copy range check for agl::utl::DynamicUniformBlockAllocator (*0x3accff8, 4 MiB linear bump ring).
// Safe under sync_lag=1 whenever 3 frames stay inside the ring and live head distance < half ring size.
static uintptr_t g_dyn_ubo_cached_ptr;
static uint64_t g_dyn_ubo_cached_base, g_dyn_ubo_cached_size;
RT_ON_RESET(totk_dyn_ubo_ring_reset) {
    g_dyn_ubo_cached_ptr = 0;
    g_dyn_ubo_cached_base = g_dyn_ubo_cached_size = 0;
}
bool rt_totk_dyn_ubo_ring_safe(uint64_t addr, uint64_t size) {
    if (!native_on() || g_game_version != 143 || !addr || !size) return false;
    uintptr_t ptr = *(const volatile uintptr_t *)(uintptr_t)(MAIN_BASE + 0x3accff8ull);
    if (!ptr) return false;
    if (ptr == g_dyn_ubo_cached_ptr && g_dyn_ubo_cached_size) {
        if (addr < g_dyn_ubo_cached_base || size > g_dyn_ubo_cached_size ||
            addr - g_dyn_ubo_cached_base > g_dyn_ubo_cached_size - size)
            return false;
    } else {
        if (!rt_in_guest(ptr, 0xa8)) return false;
        uint64_t pool_base = 0, pool_size = 0;
        memcpy(&pool_base, (const void *)(ptr + 0x10), 8);
        memcpy(&pool_size, (const void *)(ptr + 0x38), 8);
        if (!pool_base || pool_size < (4u << 20) || pool_size > (64u << 20)) return false;
        g_dyn_ubo_cached_base = pool_base;
        g_dyn_ubo_cached_size = pool_size;
        g_dyn_ubo_cached_ptr = ptr;
        if (addr < pool_base || size > pool_size || addr - pool_base > pool_size - size) return false;
    }
    uint64_t pool_base = g_dyn_ubo_cached_base, pool_size = g_dyn_ubo_cached_size;
    uint32_t cur_bytes = __atomic_load_n((const uint32_t *)(ptr + 0x74), __ATOMIC_RELAXED);
    uint32_t max_bytes = __atomic_load_n((const uint32_t *)(ptr + 0x7c), __ATOMIC_RELAXED);
    if ((uint64_t)max_bytes * 3u >= pool_size || (uint64_t)cur_bytes * 3u >= pool_size) return false;
    uint32_t head = __atomic_load_n((const uint32_t *)(ptr + 0x6c), __ATOMIC_RELAXED);
    if ((uint64_t)head >= pool_size) return false;
    uint64_t off = addr - pool_base;
    uint64_t dist = ((uint64_t)head >= off) ? ((uint64_t)head - off) : (pool_size - off + (uint64_t)head);
    if (dist >= pool_size / 2u) return false;
    static bool logged;
    if (!logged) {
        logged = true;
        LOG("[totk] dynamic UBO ring zero-copy active: pool %llx+%llx (maxFrame %u KB, cur %u KB)\n",
            (unsigned long long)pool_base, (unsigned long long)pool_size, max_bytes >> 10, cur_bytes >> 10);
    }
    return true;
}

// Reversed-Z [1, 0] + Phase 1.5 probe on ViewInfo::set (main+0x64a498, AFTER invP at +0x188 is computed from [x20+0x0c]):
// v85/v87: the game's matrices are left alone (CPU and GPU see the standard GL projection). With LARECOMP_REVZ=1 the
// hook validates standard perspective P22/P23 (blocking oblique-near) and tracks active views (far >= 500 m, excluding
// 64x64 cubemap far=200) in an 8-slot frame-stamped table, expiring views unseen for >16 frames and exporting up to 4
// sorted by far DESCENDING (so main camera 0.1..25000 is always slot 0) with an atomic generation counter.
static uint64_t g_revz_probe_pairs[4];
static uint32_t g_revz_probe_next;
typedef struct { uint64_t bits; float near_v, far_v; uint64_t last_frame; } RevzNfEnt;
static pthread_mutex_t g_revz_nf_mu = PTHREAD_MUTEX_INITIALIZER;
static RevzNfEnt g_revz_nf_tab[8];
static uint64_t g_revz_nf_export[4];  // sorted far DESC: (near bits | far bits << 32)
static uint64_t g_revz_nf_prune_frame;
static uint32_t g_revz_nf_gen;
typedef struct { uint64_t frame; FgCameraMat cam; } FgCamSlot;
static pthread_mutex_t g_fg_cam_mu = PTHREAD_MUTEX_INITIALIZER;
static FgCamSlot g_fg_cam_tab[16];
RT_ON_RESET(totk_revz_probe_reset) {
    for (int i = 0; i < 4; i++)
        __atomic_store_n(&g_revz_probe_pairs[i], 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_revz_probe_next, 0, __ATOMIC_RELAXED);
    pthread_mutex_lock(&g_revz_nf_mu);
    memset(g_revz_nf_tab, 0, sizeof g_revz_nf_tab);
    memset(g_revz_nf_export, 0, sizeof g_revz_nf_export);
    g_revz_nf_prune_frame = 0;
    __atomic_fetch_add(&g_revz_nf_gen, 1u, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_revz_nf_mu);
    pthread_mutex_lock(&g_fg_cam_mu);
    memset(g_fg_cam_tab, 0, sizeof g_fg_cam_tab);
    for (int i = 0; i < 16; i++) g_fg_cam_tab[i].frame = UINT64_MAX;
    pthread_mutex_unlock(&g_fg_cam_mu);
}
bool rt_totk_fg_cam_get(uint64_t frame, FgCameraMat *out) {
    if (!out) return false;
    pthread_mutex_lock(&g_fg_cam_mu);
    const FgCamSlot *s = &g_fg_cam_tab[frame & 15u];
    bool ok = (s->frame == frame && s->cam.valid != 0u);
    if (ok) *out = s->cam;
    pthread_mutex_unlock(&g_fg_cam_mu);
    return ok;
}
uint32_t rt_totk_revz_nf_gen(void) {
    return __atomic_load_n(&g_revz_nf_gen, __ATOMIC_ACQUIRE);
}
int rt_totk_revz_active_nf(float *near_out, float *far_out, int max_n) {
    int n = 0;
    pthread_mutex_lock(&g_revz_nf_mu);
    for (int i = 0; i < 4 && n < max_n; i++) {
        uint64_t b = g_revz_nf_export[i];
        if (!b) continue;
        uint32_t nb = (uint32_t)b, fb = (uint32_t)(b >> 32);
        memcpy(&near_out[n], &nb, 4);
        memcpy(&far_out[n], &fb, 4);
        n++;
    }
    pthread_mutex_unlock(&g_revz_nf_mu);
    return n;
}
int rt_totk_revz_probe_marks(float *orig_out, float *marked_out, int max_n) {
    int n = 0;
    for (int i = 0; i < 4 && n < max_n; i++) {
        uint64_t p = __atomic_load_n(&g_revz_probe_pairs[i], __ATOMIC_ACQUIRE);
        if (!p) continue;
        uint32_t ob = (uint32_t)p, mb = (uint32_t)(p >> 32);
        memcpy(&orig_out[n], &ob, 4);
        memcpy(&marked_out[n], &mb, 4);
        n++;
    }
    return n;
}
static int fix_viewinfo_proj(Cpu *c) {
    static int probe_on = -1;
    static int cam_log = -1;
    extern bool vk_fg_wants_pre_hud(void);
    bool revz = totk_revz_on();
    bool want_cam = vk_fg_wants_pre_hud();
    if (!revz) {
        if (probe_on < 0) {
            const char *e = getenv("LARECOMP_REVZ_PROBE");
            probe_on = e && atoi(e) != 0;
        }
        if (!probe_on && !want_cam) return 0;
    }
    uint64_t view = c->x[19];
    if (!view || !rt_in_guest(view + 0x148, 0x90)) return 0;
    float p22 = 0.0f, p23 = 0.0f, p32 = 0.0f, p33 = 0.0f, near_v = 0.0f, far_v = 0.0f;
    memcpy(&p22, (const void *)(uintptr_t)(view + 0x170), 4);
    memcpy(&p23, (const void *)(uintptr_t)(view + 0x174), 4);
    memcpy(&p32, (const void *)(uintptr_t)(view + 0x180), 4);
    memcpy(&p33, (const void *)(uintptr_t)(view + 0x184), 4);
    memcpy(&near_v, (const void *)(uintptr_t)(view + 0x1c8), 4);
    memcpy(&far_v, (const void *)(uintptr_t)(view + 0x1cc), 4);
    if (!(fabsf(p32 + 1.0f) < 1e-4f && fabsf(p33) < 1e-4f)) return 0;
    // v101: Capture exact main-world 3D camera matrices (InvView +0xd8, View +0x108, Proj +0x148) for Engine-MV FG.
    if (want_cam && near_v > 0.001f && far_v >= 500.0f && far_v < 1e7f && far_v > near_v * 2.0f &&
        rt_in_guest(view + 0x0d8, 0x100)) {
        float exp_p22 = -(far_v + near_v) / (far_v - near_v);
        float exp_p23 = -2.0f * far_v * near_v / (far_v - near_v);
        if (fabsf(p22 - exp_p22) < 2e-3f && fabsf(p23 - exp_p23) < 2e-3f) {
            FgCameraMat cand;
            memset(&cand, 0, sizeof cand);
            memcpy(cand.inv_view, (const void *)(uintptr_t)(view + 0x0d8), sizeof cand.inv_view);
            memcpy(cand.view_col, (const void *)(uintptr_t)(view + 0x108), sizeof cand.view_col);
            memcpy(cand.proj,     (const void *)(uintptr_t)(view + 0x148), sizeof cand.proj);
            cand.near_v = near_v;
            cand.far_v = far_v;
            cand.valid = 1u;
            if (fg_cam_validate(&cand) && fg_cam_is_gameplay_aspect(&cand)) {
                extern uint64_t renderer_present_count(void);
                uint64_t cur = renderer_present_count();
                pthread_mutex_lock(&g_fg_cam_mu);
                FgCamSlot *slot = &g_fg_cam_tab[cur & 15u];
                if (slot->frame != cur || cand.far_v > slot->cam.far_v) {
                    slot->frame = cur;
                    slot->cam = cand;
                }
                pthread_mutex_unlock(&g_fg_cam_mu);
                if (cam_log < 0) {
                    const char *e = getenv("LARECOMP_FG_CAM_LOG");
                    cam_log = e && atoi(e) != 0;
                }
                if (cam_log) {
                    static uint64_t last_log_f = UINT64_MAX;
                    static int n_cam_log = 0;
                    if (cur != last_log_f && (n_cam_log < 16 || (cur % 120ull) == 0ull)) {
                        last_log_f = cur;
                        n_cam_log++;
                        LOG("[fg-cam] f=%llu n=%.3f far=%.1f pos=(%.2f,%.2f,%.2f) fwd=(%.3f,%.3f,%.3f) P=(%.3f,%.3f,%.4f,%.4f)\n",
                            (unsigned long long)cur, near_v, far_v,
                            cand.inv_view[3], cand.inv_view[7], cand.inv_view[11],
                            -cand.inv_view[2], -cand.inv_view[6], -cand.inv_view[10],
                            cand.proj[0], cand.proj[5], cand.proj[2], cand.proj[6]);
                    }
                }
            }
        }
    }
    if (!revz && !probe_on) return 0;
    if (revz) {
        bool accepted = false;
        if (near_v > 0.001f && far_v >= 500.0f && far_v < 1e7f && far_v > near_v * 2.0f) {
            float exp_p22 = -(far_v + near_v) / (far_v - near_v);
            float exp_p23 = -2.0f * far_v * near_v / (far_v - near_v);
            if (fabsf(p22 - exp_p22) < 1e-3f && fabsf(p23 - exp_p23) < 1e-3f) {
                accepted = true;
                extern uint64_t renderer_present_count(void);
                uint64_t cur = renderer_present_count();
                uint32_t nb, fb;
                memcpy(&nb, &near_v, 4);
                memcpy(&fb, &far_v, 4);
                uint64_t b = (uint64_t)nb | ((uint64_t)fb << 32);
                bool logged = false;
                pthread_mutex_lock(&g_revz_nf_mu);
                int found = -1, pick = -1;
                for (int i = 0; i < 8; i++) {
                    if (g_revz_nf_tab[i].bits == b) { found = i; break; }
                    if (!g_revz_nf_tab[i].bits && pick < 0) pick = i;
                }
                if (found >= 0) {
                    g_revz_nf_tab[found].last_frame = cur;
                } else {
                    if (pick < 0) {
                        pick = 0;
                        for (int i = 1; i < 8; i++)
                            if (g_revz_nf_tab[i].last_frame < g_revz_nf_tab[pick].last_frame) pick = i;
                    }
                    g_revz_nf_tab[pick] = (RevzNfEnt){b, near_v, far_v, cur};
                    static int nlog;
                    if (nlog < 16) { nlog++; logged = true; }
                }
                if (found < 0 || cur != g_revz_nf_prune_frame) {
                    g_revz_nf_prune_frame = cur;
                    RevzNfEnt live[8];
                    int nlive = 0;
                    for (int i = 0; i < 8; i++) {
                        if (!g_revz_nf_tab[i].bits) continue;
                        if (cur >= g_revz_nf_tab[i].last_frame && cur - g_revz_nf_tab[i].last_frame > 16ull) {
                            g_revz_nf_tab[i].bits = 0;
                            continue;
                        }
                        live[nlive++] = g_revz_nf_tab[i];
                    }
                    for (int i = 0; i < nlive; i++) {
                        for (int j = i + 1; j < nlive; j++) {
                            bool swap = live[j].far_v > live[i].far_v ||
                                        (live[j].far_v == live[i].far_v && live[j].near_v < live[i].near_v) ||
                                        (live[j].far_v == live[i].far_v && live[j].near_v == live[i].near_v &&
                                         live[j].last_frame > live[i].last_frame);
                            if (swap) { RevzNfEnt tmp = live[i]; live[i] = live[j]; live[j] = tmp; }
                        }
                    }
                    uint64_t next_exp[4] = {0};
                    for (int i = 0; i < nlive && i < 4; i++) next_exp[i] = live[i].bits;
                    if (memcmp(next_exp, g_revz_nf_export, sizeof next_exp) != 0) {
                        memcpy(g_revz_nf_export, next_exp, sizeof next_exp);
                        __atomic_fetch_add(&g_revz_nf_gen, 1u, __ATOMIC_RELEASE);
                    }
                }
                pthread_mutex_unlock(&g_revz_nf_mu);
                if (logged)
                    LOG("[revz] view near=%.4f far=%.1f (P22=%.7f P23=%.7f) active\n", near_v, far_v, p22, p23);
            }
        }
        if (!accepted) {
            static uint64_t skip_bits[8];
            static int nskip = 0;
            if (nskip < 8) {
                uint32_t nb = 0, fb = 0;
                memcpy(&nb, &near_v, 4);
                memcpy(&fb, &far_v, 4);
                uint64_t b = (uint64_t)nb | ((uint64_t)fb << 32);
                bool seen = false;
                for (int i = 0; i < nskip; i++)
                    if (skip_bits[i] == b) { seen = true; break; }
                if (!seen) {
                    skip_bits[nskip++] = b;
                    LOG("[revz] skip view near=%.4f far=%.1f (P22=%.7f P23=%.7f)\n", near_v, far_v, p22, p23);
                }
            }
        }
        return 0;
    }
    {
        static pthread_mutex_t log_mu = PTHREAD_MUTEX_INITIALIZER;
        static struct { uint64_t view; int near_mm, far_i; } seen[32];
        static int nseen;
        int n_mm = (int)(near_v * 1000.0f + 0.5f), f_i = (int)(far_v + 0.5f);
        if (nseen < 32) {
            pthread_mutex_lock(&log_mu);
            bool found = false;
            for (int i = 0; i < nseen; i++)
                if (seen[i].view == view && seen[i].near_mm == n_mm && seen[i].far_i == f_i) { found = true; break; }
            if (!found && nseen < 32) {
                seen[nseen].view = view; seen[nseen].near_mm = n_mm; seen[nseen].far_i = f_i; nseen++;
                LOG("[revz-probe] view=%llx near=%.4f far=%.1f P22=%.7f P23=%.7f\n",
                    (unsigned long long)view, near_v, far_v, p22, p23);
            }
            pthread_mutex_unlock(&log_mu);
        }
    }
    if (far_v >= 1000.0f && near_v > 0.005f && near_v < 20.0f && p23 < -0.001f) {
        float marked = p23 * 1.005f;
        memcpy((void *)(uintptr_t)(view + 0x174), &marked, 4);
        uint32_t ob = 0, mb = 0;
        memcpy(&ob, &p23, 4);
        memcpy(&mb, &marked, 4);
        uint64_t pair = ((uint64_t)mb << 32) | ob;
        bool present = false;
        for (int i = 0; i < 4; i++)
            if (__atomic_load_n(&g_revz_probe_pairs[i], __ATOMIC_RELAXED) == pair) { present = true; break; }
        if (!present) {
            uint32_t slot = __atomic_fetch_add(&g_revz_probe_next, 1u, __ATOMIC_RELAXED) & 3u;
            __atomic_store_n(&g_revz_probe_pairs[slot], pair, __ATOMIC_RELEASE);
        }
    }
    return 0;
}
static int fix_fade_w8(Cpu *c) { return fade_step(c, 8); }
static int fix_fade_w10(Cpu *c) { return fade_step(c, 10); }
typedef struct { int version; uint64_t addr, alt; uint32_t word; int (*fn)(Cpu *); const char *what; } Fix;
static const Fix fixes[] = {  // (canonical addresses, 0x7000000000 + the offset in main)
    {143, 0x70005848a8, 0, 0x2a1703e9, fix_dynres_scale, "dynamic resolution scale"},
    {143, 0x7000584a70, 0, 0xb9013678, fix_dynres_tier24, "dynamic resolution tier (up)"},
    {143, 0x7000584b70, 0, 0xb9013660, fix_dynres_tier0, "dynamic resolution tier (reset)"},
    {143, 0x7000584b94, 0, 0xb9013678, fix_dynres_tier24, "dynamic resolution tier (down)"},
    {143, 0x70002daa54, 0, 0xbd425260, fix_step_ratio, "world step ratio"},
    {143, 0x70002daa6c, 0, 0x5e21d800, fix_drop, "world step (scvtf)"},
    {143, 0x70002daa70, 0, 0x1e201820, fix_drop, "world step (fdiv)"},
    {143, 0x70002daa78, 0, 0x1e210800, fix_drop, "world step (fmul)"},
    {143, 0x70003e5658, 0, 0x1e210808, fix_step_interval, "world step interval"},
    {143, 0x7000246eac, 0, 0x1e200940, fix_cloth_246eac, "cloth clock (inline)"},
    {143, 0x7000345904, 0, 0x1e210801, fix_cloth_345904, "cloth clock (inline)"},
    {143, 0x7000249448, 0, 0x2a1403e6, fix_cloth_249448, "cloth clock (call)"},
    {143, 0x700028bc94, 0, 0x2a1a03e6, fix_cloth_28bc94, "cloth clock (call)"},
    {143, 0x7000585e48, 0, 0x1e220160, fix_render_w, "scene width"},
    {143, 0x7000585e54, 0, 0x1e220140, fix_render_h, "scene height"},
    {143, 0x70002db204, 0, 0x6b08015f, fix_fps60_cmp, "60 fps (the lowest interval)"},
    {143, 0x70002db22c, 0, 0xb940468a, fix_fps60_skip, "60 fps (the interval tried)"},
    {143, 0x70002db340, 0, 0xb9400288, fix_fps60_lowest, "60 fps (the lowest again)"},
    {143, 0x70002db34c, 0, 0x2a0a03f5, fix_fps60_pick, "60 fps (the interval picked)"},
    {143, 0x70000a7ac4, 0, 0x1e380008, fix_fade_w8, "fade step"},
    {143, 0x700095dd24, 0, 0x1e380008, fix_fade_w8, "fade step"},
    {143, 0x70006155e4, 0, 0x1e38000a, fix_fade_w10, "fade step"},
    {143, 0x7000615660, 0, 0x1e38000a, fix_fade_w10, "fade step"},
    {143, 0x700045c700, 0, 0xd10103ff, fix_cutscene0, "cutscene mark"},
    {143, 0x7002b23c7c, 0, 0xd100c3ff, fix_cutscene1, "cutscene mark"},
    {143, 0x700042c3bc, 0, 0xd10283ff, fix_cutscene2, "cutscene mark"},
    {143, 0x7000a5a188, 0, 0xf9401008, fix_cutscene3, "cutscene mark"},
    {143, 0x7000a5a670, 0, 0xb9001a6a, fix_camera_done, "camera animation done"},
    {143, 0x70002db238, 0, 0x52800788, fix_interval_pick, "the interval picked (2 in cutscenes)"},
    {143, 0x7000628c74, 0, 0xbd414260, fix_aspect_cam, "camera aspect (update)"},
    {143, 0x7000b43460, 0, 0xbd406ac0, fix_aspect_setup, "camera aspect (setup)"},
    {143, 0x7001ff04f4, 0, 0x1e211800, fix_aspect_view, "camera aspect (viewport)"},
    {143, 0x700253fbb0, 0, 0x1e211800, fix_aspect_view, "camera aspect (viewport)"},
    {143, 0x70002b036c, 0, 0x0f016681, fix_cooldown, "equipment-switch cooldown"},
    {143, 0x7000683458, 0, 0x2d385bb1, fix_shadow_splits, "shadow cascade PSSM c0 split"},
    {143, 0x70006835a4, 0x7000683604, 0x1e38024b, fix_shadow_size, "shadow map size"},
    {143, 0x70006836a8, 0, 0xb9006a51, fix_shadow_mode_c0, "shadow cascade 0 ortho mode"},
    {143, 0x7000683724, 0, 0xb90068f8, fix_shadow_mode_cn, "shadow cascade 1-3 ortho mode"},
    {143, 0x70000c40f0, 0, 0x71000b3f, fix_shadow_snap, "shadow cascade texel snap"},
    {143, 0x7000586944, 0, 0x39063009, fix_game_fxaa, "the game's FXAA"},
    {143, 0x7000628c20, 0, 0xbd413660, fix_near_plane, "render near plane"},
    {143, 0x7000628c30, 0, 0xbd413a60, fix_far_clamp, "render far plane"},
    {143, 0x70002db2b8, 0, 0xb940128c, fix_hyst_limit, "frame controller over-budget limit"},
    {143, 0x70002db354, 0, 0xb940168c, fix_hyst_cooldown12, "frame controller cooldown"},
    {143, 0x70002db3f0, 0, 0xb9401689, fix_hyst_cooldown9, "frame controller cooldown"},
    {143, 0x7000683500, 0, 0x52817606, fix_shadow_cascades, "shadow cascade count"},
    {143, 0x7000b866b4, 0, 0xb9400001, fix_point_shadows, "point light shadow budget"},
    {143, 0x7000683700, 0, 0xbc2778c7, fix_shadow_cull_far, "far-cascade shadow caster cull threshold"},
    {143, 0x70000bf360, 0, 0x3954c108, fix_cubemap_throttle, "cubemap/IBL scheduler throttle"},
    {143, 0x7000760cc0, 0, 0xb94a9008, fix_atmo_throttle, "atmosphere/sky LUT throttle"},
    {143, 0x70028fbc04, 0, 0x1e291800, fix_capture_pane_wide, "CapturePane 20:9 UV"},
    {143, 0x70001c030c, 0, 0x1e261946, fix_capture_pane_uv_wide, "CapturePane 20:9 UV (nn::ui2d)"},
    {143, 0x70000b3794, 0x70000b37d0, 0xbd42ca60, fix_shadow_stagger_calc, "shadow cascade stagger (calc)"},
    {143, 0x70000c6608, 0x70000c6618, 0xaa1403e0, fix_shadow_stagger_cull, "shadow cascade stagger (cull)"},
    {143, 0x70000f5bb8, 0x70000f5cd4, 0xb9436288, fix_shadow_stagger_draw, "shadow cascade stagger (draw)"},
    {143, 0x700064a498, 0, 0xbd400fe0, fix_viewinfo_proj, "ViewInfo projection (revz probe)"},
};
// The words around the shadow cap hooks, only checked (a different build stops the start, as a changed fix word does):
// the cascade update's loads and stores of w15 / w16, and the point shadow pool's call.
typedef struct { uint64_t addr; uint32_t word; } Guard;
static const Guard guards[] = {
    {0x7000683418, 0xb940fc0f}, {0x70006834f8, 0x2a0f03f0}, {0x70006834fc, 0xaa0903f1}, {0x7000683504, 0x3800ce30},
    {0x7000683518, 0x6b01009f}, {0x700068351c, 0x1a9f8024}, {0x700068362c, 0xb904da0f},
    {0x7000683694, 0x5280002e}, {0x7000683698, 0xbd0d5107}, {0x70006836cc, 0x91355106},
    {0x70006836fc, 0xbd000711}, {0x7000683704, 0xb9400219},
    {0x70003da70c, 0xd001ac68}, {0x70003da710, 0xf9474d08}, {0x70003da714, 0xf9400108},
    {0x7000b866b0, 0x940003a8}, {0x7000b866b8, 0xaa1703e0}, {0x7000b866bc, 0xaa1403e2}, {0x7000b866c0, 0xaa1303e3},
    {0x7000b866c4, 0x94000c6d}, {0x7000b87574, 0x91013260},
    {0x70000bf354, 0xf940f800}, {0x70000bf358, 0xb40003e0}, {0x70000bf35c, 0xf9400668},
    {0x70000bf364, 0x34000388}, {0x70000bf36c, 0x94000451},
    {0x70028fbc00, 0x1e214021}, {0x70028fbc08, 0x79409348}, {0x70028fbc0c, 0x2d450f82},
    {0x70028fbc28, 0x1e221922}, {0x70028fbc38, 0x1e201929},
    {0x70001c02ec, 0x2d454106}, {0x70001c0300, 0x1e2418c4}, {0x70001c0318, 0x1e301922},
    {0x70001c0324, 0x2d070be6}, {0x70001c0328, 0x1e2a1821},
    {0x70006287bc, 0x2d074a91}, {0x70006287c8, 0x2d084a91}, {0x70006287d4, 0x2d094a91},
    {0x7000628c14, 0xf9400e68}, {0x7000628c24, 0xf9400914}, {0x7000628ca4, 0xf9400e69}, {0x7000628ca8, 0xf9400529},
    {0x70000b378c, 0x52800036}, {0x70000b3798, 0xeb1602bf}, {0x70000b37cc, 0x94003e75}, {0x70000b37d0, 0x910006d6}, {0x70000b37d4, 0xeb16029f},
    {0x70000c65f4, 0xb9422ae8}, {0x70000c6604, 0x910006b5}, {0x70000c6614, 0x940001a7}, {0x70000c6618, 0xb9822ae8}, {0x70000c661c, 0xeb0802bf},
    {0x70000f5bcc, 0x2a1503e2}, {0x70000f5be8, 0x94000072}, {0x70000f5c78, 0x97ffee9e}, {0x70000f5cd4, 0x396c1a88}, {0x70000f5ce4, 0x910006b5},
    {0x70006836a0, 0xf941b492}, {0x70006836a4, 0x0a711dd1},
    {0x7000683714, 0x0a7819d8}, {0x7000683720, 0x9b1668e7},
    {0x70000c40e4, 0x1e2638b1}, {0x70000c40e8, 0x1e243850}, {0x70000c40fc, 0x7a400904}, {0x70000c417c, 0x36001bc8},
    {0x7000683448, 0x1f101656}, {0x7000683454, 0x1e3528d5}, {0x7000683478, 0x1e363a58}, {0x700068347c, 0x1f175b17}, {0x7000683480, 0x2d394bb7},
    {0x7000760cb8, 0xf9459680}, {0x7000760cbc, 0x7100033f}, {0x7000760cc4, 0x121e0108}, {0x7000760cc8, 0x7a400904}, {0x7000760ccc, 0x54000100},
    {0x700064a48c, 0xbd01ba62}, {0x700064a494, 0xbd01be62}, {0x700064a49c, 0x1e202008}, {0x700064a4a8, 0xbd01da60}, {0x700064a4ac, 0xbd41d260},
};
// After the fixes' numbers: the touch camera's sites (hle/cam_direct.c), in TOTK 1.4.3's main
#define NFIX (sizeof fixes / sizeof *fixes)
int native_patch_c(Cpu *c, uint32_t i) { return i < NFIX ? fixes[i].fn(c) : cam_direct_hook(c, i - (uint32_t)NFIX); }

static uint64_t stub_fix(uint32_t *s, uint64_t at, uint64_t site, uint32_t id, uint32_t orig, uint64_t alt) {
    const uint32_t pop[3] = {enc_ldp(16, 17, SP, 0), enc_ldr(30, SP, 16), 0x9100C3FFu};  // (the frame back, add sp #48)
    s[0] = 0xD100C3FFu;                         // sub sp, sp, #48
    s[1] = enc_stp(16, 17, SP, 0);
    s[2] = enc_str(30, SP, 16);
    s[3] = 0xD2800011u | (id << 5);             // movz x17, #id
    s[4] = enc_ldr_lit(16, at + 16, at + 112);
    s[5] = 0xD63F0200u;                         // blr x16 (native_patch_gate: the way on at [sp + 24])
    s[6] = enc_ldr(16, SP, 24);
    s[7] = 0xB4000000u | (15 << 5) | 16;        // cbz x16, 22 (+60)
    s[8] = 0x37080000u | (5 << 5) | 16;         // tbnz w16, #1, 13 (+20)
    memcpy(&s[9], pop, 12);                     // 1: the fix's other address
    s[12] = alt ? enc_b(at + 48, alt) : 0xD4200000u;
    s[13] = 0x37000000u | (5 << 5) | 16;        // tbnz w16, #0, 18 (+20)
    memcpy(&s[14], pop, 12);                    // 2: return
    s[17] = 0xD65F03C0u;                        // ret
    memcpy(&s[18], pop, 12);                    // 3: on, without the instruction
    s[21] = enc_b(at + 84, site + 4);
    memcpy(&s[22], pop, 12);                    // 0: the instruction, then on
    s[25] = orig;
    s[26] = enc_b(at + 104, site + 4);
    s[27] = 0xD503201Fu;                        // nop (the literal 8-aligned)
    memcpy(&s[28], &(uint64_t){(uint64_t)(uintptr_t)native_patch_gate}, 8);
    return 128;
}

static void prepare_module(Module *m) {
    uint32_t *text = (uint32_t *)(uintptr_t)(m->base + m->text_off);
    uint64_t nw = m->text_size / 4, nsites = 0;
    for (uint64_t i = 0; i < nw; i++) {
        uint32_t w = text[i];
        if ((w & 0xFFE0001Fu) == 0xD4000001u || (w & ~31u) == MRS_TPIDR || (w & ~31u) == MRS_TPIDRRO || (w & ~31u) == MSR_TPIDR)
            nsites++;
        else if (g_tick_mul && ((w & ~31u) == MRS_CNTPCT || (w & ~31u) == MRS_CNTVCT || (w & ~31u) == MRS_CNTFRQ))
            nsites++;
    }
    bool is_main = m->base == MAIN_BASE;
    uint32_t ncam = 0;
    const CamDirectSite *cam = cam_direct_sites(&ncam);
    if (!is_main || g_game_version != 143) ncam = 0;
    uint64_t nfix = NFIX;
    uint64_t area = (m->base + m->size + 0xFFFF) & ~0xFFFFull, asize = (nsites * 80 + (nfix + ncam) * 128 + 0x3FFF) & ~0x3FFFull;
    if (!asize) asize = 0x4000;
    plat_commit(area, asize);
    uint64_t at = area;
    unsigned nsvc = 0, ntls = 0, ncnt = 0, nfrq = 0;
    for (uint64_t i = 0; i < nw; i++) {
        uint32_t w = text[i];
        uint64_t site = (uint64_t)(uintptr_t)&text[i];
        uint64_t len = 0;
        if ((w & 0xFFE0001Fu) == 0xD4000001u) len = stub_svc((uint32_t *)(uintptr_t)at, at, site, (w >> 5) & 0xFFFF), nsvc++;
        else if ((w & ~31u) == MRS_TPIDRRO) len = stub_tls((uint32_t *)(uintptr_t)at, at, site, w & 31, 288, false), ntls++;
        else if ((w & ~31u) == MRS_TPIDR) len = stub_tls((uint32_t *)(uintptr_t)at, at, site, w & 31, 280, false), ntls++;
        else if ((w & ~31u) == MSR_TPIDR) len = stub_tls((uint32_t *)(uintptr_t)at, at, site, w & 31, 280, true), ntls++;
        else if (g_tick_mul && ((w & ~31u) == MRS_CNTPCT || (w & ~31u) == MRS_CNTVCT))
            len = stub_cnt((uint32_t *)(uintptr_t)at, at, site, w & 31), ncnt++;
        else if (g_tick_mul && (w & ~31u) == MRS_CNTFRQ) len = stub_frq((uint32_t *)(uintptr_t)at, at, site, w & 31), nfrq++;
        else if ((w & ~31u) == MRS_CNTPCT) { text[i] = MRS_CNTVCT | (w & 31); ncnt++; continue; }
        if (!len) continue;
        text[i] = enc_b(site, at);
        at += len;
    }
    unsigned nfixed = 0;
    for (uint32_t f = 0; is_main && g_game_version == 143 && f < sizeof guards / sizeof *guards; f++) {
        uint32_t gw = *(const uint32_t *)(uintptr_t)(MAIN_BASE + (guards[f].addr - 0x7000000000ull));
        if (gw != guards[f].word) FATAL("[native] main+%llx: %08x, not %08x\n",
                                        (unsigned long long)(guards[f].addr - 0x7000000000ull), gw, guards[f].word);
    }
    for (uint32_t f = 0; is_main && f < nfix; f++) {
        if (fixes[f].version != g_game_version) continue;
        uint64_t site = MAIN_BASE + (fixes[f].addr - 0x7000000000ull);
        uint64_t alt = fixes[f].alt ? MAIN_BASE + (fixes[f].alt - 0x7000000000ull) : 0;
        uint32_t *w = (uint32_t *)(uintptr_t)site;
        if (*w != fixes[f].word) FATAL("[native] fix '%s' at %llx: %08x, not %08x\n", fixes[f].what,
                                       (unsigned long long)fixes[f].addr, *w, fixes[f].word);
        at += stub_fix((uint32_t *)(uintptr_t)at, at, site, f, *w, alt);
        *w = enc_b(site, at - 128);
        nfixed++;
    }
    for (uint32_t f = 0; f < ncam; f++) {
        uint32_t *w = (uint32_t *)(uintptr_t)(MAIN_BASE + cam[f].offset);
        if (*w != cam[f].word) FATAL("[native] camera hook at main+%x: %08x, not %08x\n", cam[f].offset, *w, cam[f].word);
        uint64_t site = (uint64_t)(uintptr_t)w;
        at += stub_fix((uint32_t *)(uintptr_t)at, at, site, (uint32_t)nfix + f, *w, 0);
        *w = enc_b(site, at - 128);
    }
    uint64_t t0 = m->base + m->text_off, tsz = (m->text_size + 0xFFF) & ~0xFFFull;
    __builtin___clear_cache((char *)(uintptr_t)t0, (char *)(uintptr_t)(t0 + tsz));
    __builtin___clear_cache((char *)(uintptr_t)area, (char *)(uintptr_t)(area + asize));
    if (mprotect((void *)(uintptr_t)t0, tsz, PROT_READ | PROT_EXEC) || mprotect((void *)(uintptr_t)area, asize, PROT_READ | PROT_EXEC))
        FATAL("[native] %s: the code can't be made executable (errno %d)\n", m->name, errno);
    LOG("[native] %s: %u svc, %u TLS, %u counter reads rewritten%s, %u rate reads, %u fixes; stubs at %llx (%llu KB)\n", m->name,
        nsvc, ntls, ncnt, g_tick_mul ? " (scaled to 19.2 MHz)" : "", nfrq, nfixed, (unsigned long long)area,
        (unsigned long long)(asize >> 10));
}

// The HLE slots as code: slot i = movz x17, #i; b trampoline (-> native_hle_gate)
static void prepare_hle(void) {
    uint64_t n = 4096, tramp = HLE_BASE + 16 * n, size = 16 * n + 0x4000;
    plat_commit(HLE_BASE, size);
    for (uint64_t i = 0; i < n; i++) {
        uint32_t *s = (uint32_t *)(uintptr_t)(HLE_BASE + 16 * i);
        s[0] = 0xD2800011u | ((uint32_t)i << 5);
        s[1] = enc_b(HLE_BASE + 16 * i + 4, tramp);
        s[2] = s[3] = 0xD4200000u;  // brk #0
    }
    uint32_t *t = (uint32_t *)(uintptr_t)tramp;
    t[0] = enc_ldr_lit(16, tramp, tramp + 8);
    t[1] = 0xD61F0200u;  // br x16
    const char *ge = getenv("LARECOMP_FAST_GATE");
    bool fast_gate = !ge || atoi(ge) != 0;
    void *gate = fast_gate ? (void *)native_hle_gate_fast : (void *)native_hle_gate;
    memcpy(&t[2], &(uint64_t){(uint64_t)(uintptr_t)gate}, 8);
    __builtin___clear_cache((char *)(uintptr_t)HLE_BASE, (char *)(uintptr_t)(HLE_BASE + size));
    if (mprotect((void *)(uintptr_t)HLE_BASE, size, PROT_READ | PROT_EXEC))
        FATAL("[native] the HLE slots can't be made executable (errno %d)\n", errno);
    LOG("[native] HLE gate: %s\n", fast_gate ? "fast" : "full");
}

void native_prepare(void) {
    if (!native_on()) return;
    tick_init();
    tls_slot_probe();
    memset(g_native_tab, 0, sizeof g_native_tab);
    for (int i = 0; i < g_nmodules; i++) prepare_module(&g_modules[i]);
    prepare_hle();
}

// The Switch's tick: the counter the rewritten reads see (rt_ticks, kernel.c)
uint64_t native_ticks(void) {
    uint64_t v;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(v));
    return g_tick_mul ? (uint64_t)(((__uint128_t)v * g_tick_mul) >> 32) : v;
}
#else
#include "rt.h"
bool native_wanted(void) { return false; }
void native_begin_boot(void) {}
bool native_on(void) { return false; }
void native_prepare(void) {}
void native_call(Cpu *c, uint64_t addr) { (void)c; (void)addr; }
void native_thread_end(void) {}
uint64_t native_ticks(void) { return 0; }
bool rt_totk_dyn_ubo_ring_safe(uint64_t addr, uint64_t size) { (void)addr; (void)size; return false; }
uint32_t rt_totk_revz_nf_gen(void) { return 0; }
int rt_totk_revz_active_nf(float *a, float *b, int n) { (void)a; (void)b; (void)n; return 0; }
int rt_totk_revz_probe_marks(float *o, float *m, int n) { (void)o; (void)m; (void)n; return 0; }
#include "nvn/vulkan/fg_camera.h"
bool rt_totk_fg_cam_get(uint64_t frame, FgCameraMat *out) { (void)frame; (void)out; return false; }
#endif
