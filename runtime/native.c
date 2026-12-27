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
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include <pthread.h>

#include "hle.h"
#include "hle/cam_direct.h"
#include "kernel.h"
#include "rt.h"
#include "settings.h"

typedef struct { uint64_t tp; Cpu *cpu; } NativeTabEnt;
// Open addressing from the hashed slot (native_gate.S: the same hash; up to 64 probes, past the end: no wrap). tp 0:
// never used, 1: a thread that ended (probing goes on past it). One slot per thread collided within a minute.
#define TAB_N 4096
#define TAB_PROBES 64
__attribute__((visibility("hidden"), aligned(64))) NativeTabEnt g_native_tab[TAB_N + TAB_PROBES];
static pthread_mutex_t tab_lock = PTHREAD_MUTEX_INITIALIZER;

void native_enter(Cpu *c, uint64_t addr);  // native_gate.S
extern char native_svc_gate[], native_hle_gate[];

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
static void native_bind(Cpu *c) {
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

// (hidden: called for every call into the runtime, and a call through the PLT costs ~1% of the game's threads;
// the unwind flag is checked in place, rt_unwind_point's own test only matters while a reboot stops the threads)
__attribute__((visibility("hidden"))) HostFn hle_slot_fn(uint64_t pc);  // dispatch.c
void native_hle_c(Cpu *c, uint32_t i) {
    if (__builtin_expect(g_rt_unwind, 0)) rt_unwind_point();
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
// mrs xN, tpidr_el0 / tpidrro_el0 (load) or msr tpidr_el0, xN (store): xN <-> [Cpu + off], the Cpu from g_native_tab
static uint64_t stub_tls(uint32_t *s, uint64_t at, uint64_t site, int n, int off, bool store) {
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
void rt_coop_frame(Cpu *c);  // (runtime/coop.c: co-op's game frame, on the game's main thread)
static int fix_step_ratio(Cpu *c) {  // ldr s0, [x19, #0x250] -> the step ratio itself
    rt_coop_frame(c);  // (once per game frame: the frame controller's step, before the world's update)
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
void rt_cutscene_tick(int which);  // nvn/objects.c: a cutscene function's entry (patches.py's three)
static int fix_cutscene0(Cpu *c) { (void)c; rt_cutscene_tick(0); return 0; }
static int fix_cutscene1(Cpu *c) { (void)c; rt_cutscene_tick(1); return 0; }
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
// width / height divisions. Each runs here and gives a ratio near 16:9 the window's shape (hle/widescreen.c). On a
// screen taller than 16:9 the projection's vertical field of view opens too (rt_widen_fov, Vert+): at the first two
// the game has just copied the camera's near, far and fovy into it (+0x98..+0xac: fovy, then the sine, cosine and
// tangent of its half), the projection in x20 / x23; at the viewport ones it is x8 (the stores right after).
float rt_widen_aspect(float a);
void rt_widen_fov(uint64_t proj, float game_aspect);
static int fix_aspect_load(Cpu *c, int rn, uint32_t off, int rp) {  // ldr s0, [x<rn>, #off]
    float a;
    memcpy(&a, (const void *)(uintptr_t)(c->x[rn] + off), 4);
    vset(c, 0, rt_widen_aspect(a));
    rt_widen_fov(c->x[rp], a);
    return 3;
}
static int fix_aspect_cam(Cpu *c) { return fix_aspect_load(c, 19, 0x140, 20); }
static int fix_aspect_setup(Cpu *c) { return fix_aspect_load(c, 22, 0x68, 23); }
static int fix_aspect_view(Cpu *c) {  // fdiv s0, s0, s1
    float a = vget(c, 0) / vget(c, 1);
    vset(c, 0, rt_widen_aspect(a));
    rt_widen_fov(c->x[8], a);
    return 3;
}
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
// Opt-in native shadow cascade stabilization & quality floor (TOTK 1.4.3):
//  - main+0x6835a4: bypasses dynamic camera-height shadow map shrink and enforces LARECOMP_SHADOW_QUALITY
//    (default 0 = off; e.g. 896 clamps to [512..1536] unless LARECOMP_SHADOW_QUALITY_UNCLAMPED=1). Explicit low-res
//    LARECOMP_SHADOW_RES=288/256 takes precedence.
//  - main+0x6836a8 / main+0x683724 / main+0x0c40f0: opt-in uniform Ortho mode & texel-snapped c0 bounds
//    (LARECOMP_SHADOW_STABLE=1, default 0; LARECOMP_SHADOW_FORCE_ORTHO=1, default 0).
void rt_render_opts(int *shadow, int *fxaa, float *far_cap);
static int shadow_stable_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("LARECOMP_SHADOW_STABLE");
        on = e && atoi(e) != 0;
    }
    return on;
}
static int shadow_force_ortho_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("LARECOMP_SHADOW_FORCE_ORTHO");
        on = e && atoi(e) != 0;
    }
    return on;
}
static int shadow_quality_target(void) {
    static int q = -1;
    if (q < 0) {
        const char *e = getenv("LARECOMP_SHADOW_QUALITY");
        int v = e && *e ? atoi(e) : 0;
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
static inline bool native_in_guest(uint64_t addr, uint64_t size) {
    return addr >= GUEST_LO && addr <= GUEST_HI && size <= GUEST_HI - addr;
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
        if (n < 4) n++, LOG("[totk] shadow map %d (fixed, game wanted %d)\n", target, (int)vget(c, 18));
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
    uint64_t v = 1;
    c->x[17] = v;
    memcpy((void *)(uintptr_t)(c->sp - 40), &v, 8);  // (the stub gives x17 back from its frame, after x16)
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
// Opt-in distance-aware near plane (LARECOMP_NEAR_MIN=<m>, default 0 = off): pushes 3D world near plane
// on distant third-person / telephoto / sky views for higher D32_SFLOAT depth precision while keeping 0.10 m close up
// and in dialogue. Opt-in switches: LARECOMP_NEAR_MIN (default 0.0, e.g. 0.22), LARECOMP_NEAR_ZOOM (0.40),
// LARECOMP_NEAR_SKY (0.90), LARECOMP_NEAR_DIST_LO (2.40), LARECOMP_NEAR_DIST_HI (3.80), LARECOMP_NEAR_SKY_LO (5.00),
// LARECOMP_NEAR_SKY_HI (7.50).
bool widescreen_talk(void);  // hle/widescreen.c
static int fix_near_plane(Cpu *c) {  // ldr s0, [x19, #0x134]
    static float near_far = -1.0f, near_zoom = -1.0f, near_sky = -1.0f;
    static float dist_lo = -1.0f, dist_hi = -1.0f, sky_lo = -1.0f, sky_hi = -1.0f;
    if (near_far < 0.0f) {
        const char *e = getenv("LARECOMP_NEAR_MIN");
        near_far = e ? (float)atof(e) : 0.0f;
        const char *ez = getenv("LARECOMP_NEAR_ZOOM");
        near_zoom = ez ? (float)atof(ez) : near_far;  // (unless given: no further than LARECOMP_NEAR_MIN)
        if (near_zoom < near_far) near_zoom = near_far;
        const char *ek = getenv("LARECOMP_NEAR_SKY");
        near_sky = ek ? (float)atof(ek) : near_far;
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
    }
    if (near_far <= 0.0f) return 0;
    float near_v, far_v, fovy;
    memcpy(&near_v, (const void *)(uintptr_t)(c->x[19] + 0x134), 4);
    memcpy(&far_v, (const void *)(uintptr_t)(c->x[19] + 0x138), 4);
    memcpy(&fovy, (const void *)(uintptr_t)(c->x[19] + 0x13c), 4);
    float near_cap = fmaxf(near_zoom, near_sky);
    if (!(far_v >= 1000.0f && near_v >= 0.04f && near_v < near_cap && fovy > 0.05f && fovy < 2.5f)) return 0;
    if (widescreen_talk() || fovy < 0.42f) return 0;
    uint64_t wrap = 0, cam = 0;
    if (!native_in_guest(c->x[19] + 0x18, 8)) return 0;
    memcpy(&wrap, (const void *)(uintptr_t)(c->x[19] + 0x18), 8);
    if (!wrap || !native_in_guest(wrap + 8, 8)) return 0;
    memcpy(&cam, (const void *)(uintptr_t)(wrap + 8), 8);
    if (!cam || !native_in_guest(cam + 0x38, 24)) return 0;
    float pos[3], at[3];
    memcpy(pos, (const void *)(uintptr_t)(cam + 0x38), 12);
    memcpy(at,  (const void *)(uintptr_t)(cam + 0x44), 12);
    float dx = pos[0] - at[0], dy = pos[1] - at[1], dz = pos[2] - at[2];
    float cam_dist = sqrtf(dx * dx + dy * dy + dz * dz);
    if (!isfinite(cam_dist) || cam_dist <= dist_lo || cam_dist > 500.0f) return 0;
    float td = (cam_dist >= dist_hi || dist_hi <= dist_lo) ? 1.0f : (cam_dist - dist_lo) / (dist_hi - dist_lo);
    td = td * td * (3.0f - 2.0f * td);
    float target = near_v + (near_far - near_v) * td;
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
    if (near_v >= target - 0.005f) return 0;
    static int nlog;
    static float last_logged = -1.0f;
    if (nlog < 20 && (last_logged < 0.0f || target - last_logged > 0.15f || last_logged - target > 0.15f)) {
        nlog++;
        last_logged = target;
        LOG("[totk] near plane %.2f -> %.2f m (cam_dist %.2f m, far %.0f m, fovy %.1f deg)\n",
            near_v, target, cam_dist, far_v, fovy * 57.29578f);
    }
    vset(c, 0, target);
    return 3;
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
// Far-cascade shadow caster culling (opt-in via LARECOMP_SHADOW_CULL_SCALE=<f>, default 0 = off).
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
// Opt-in Cubemap/LightProbe scheduler throttle (LARECOMP_CUBEMAP_DIV=<N>, default 0 = off).
static int fix_cubemap_throttle(Cpu *c) {
    static int div = -1;
    if (div < 0) {
        const char *e = getenv("LARECOMP_CUBEMAP_DIV");
        div = e && *e ? atoi(e) : 0;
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
// Opt-in Atmosphere scattering / Sky LUT scheduler throttle (LARECOMP_ATMO_DIV=<N>, default 0 = off).
static int fix_atmo_throttle(Cpu *c) {
    static int div = -1;
    if (div < 0) {
        const char *e = getenv("LARECOMP_ATMO_DIV");
        div = e && *e ? atoi(e) : 0;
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
    calls++;
    if ((calls % (uint64_t)div) == 0) return 0;
    c->x[8] = 0;
    static bool logged;
    if (!logged) {
        logged = true;
        LOG("[totk] atmosphere/sky LUT throttled 1/%d (steady-state; boot warmup 180, gap warmup 48)\n", div);
    }
    return 3;
}
// nn::ui2d::CapturePane 20:9 UV fix (opt-in: LARECOMP_CAPTURE_PANE_WIDE=1, installed only then - fn_wanted)
static int fix_capture_pane_uv_wide(Cpu *c) {
    extern bool widescreen_allowed(void);
    extern float widescreen_factor(void);
    if (!widescreen_allowed()) return 0;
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
    return 0;
}
static int fix_fade_w8(Cpu *c) { return fade_step(c, 8); }
static int fix_fade_w10(Cpu *c) { return fade_step(c, 10); }
typedef struct { int version; uint64_t addr, alt; uint32_t word; int (*fn)(Cpu *); const char *what; } Fix;
typedef struct { uint64_t bits; float near_v, far_v; uint64_t last_frame; } RevzNfEnt;
static pthread_mutex_t g_revz_nf_mu = PTHREAD_MUTEX_INITIALIZER;
static RevzNfEnt g_revz_nf_tab[8];
static uint64_t g_revz_nf_export[4];  // sorted far DESC: (near bits | far bits << 32)
static uint64_t g_revz_nf_prune_frame;
static uint32_t g_revz_nf_gen;
RT_ON_RESET(totk_revz_probe_reset) {
    pthread_mutex_lock(&g_revz_nf_mu);
    memset(g_revz_nf_tab, 0, sizeof g_revz_nf_tab);
    memset(g_revz_nf_export, 0, sizeof g_revz_nf_export);
    g_revz_nf_prune_frame = 0;
    __atomic_fetch_add(&g_revz_nf_gen, 1u, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_revz_nf_mu);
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
static int fix_viewinfo_proj(Cpu *c) {
    static int enabled = -1;
    if (enabled < 0) enabled = getenv("LARECOMP_REVZ") && atoi(getenv("LARECOMP_REVZ"));
    if (!enabled) return 0;
    uint64_t view = c->x[19];
    if (view < GUEST_LO || view > GUEST_HI - 0x1d8) return 0;
    float p22 = 0.0f, p23 = 0.0f, p32 = 0.0f, p33 = 0.0f, near_v = 0.0f, far_v = 0.0f;
    memcpy(&p22, (const void *)(uintptr_t)(view + 0x170), 4);
    memcpy(&p23, (const void *)(uintptr_t)(view + 0x174), 4);
    memcpy(&p32, (const void *)(uintptr_t)(view + 0x180), 4);
    memcpy(&p33, (const void *)(uintptr_t)(view + 0x184), 4);
    memcpy(&near_v, (const void *)(uintptr_t)(view + 0x1c8), 4);
    memcpy(&far_v, (const void *)(uintptr_t)(view + 0x1cc), 4);
    if (!(fabsf(p32 + 1.0f) < 1e-4f && fabsf(p33) < 1e-4f)) return 0;
    {
        if (near_v > 0.001f && far_v >= 500.0f && far_v < 1e7f && far_v > near_v * 2.0f) {
            float exp_p22 = -(far_v + near_v) / (far_v - near_v);
            float exp_p23 = -2.0f * far_v * near_v / (far_v - near_v);
            if (fabsf(p22 - exp_p22) < 1e-3f && fabsf(p23 - exp_p23) < 1e-3f) {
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
        return 0;
    }
}

static const Fix fixes[] = {  // (canonical addresses, 0x7000000000 + the offset in main)
    {143, 0x700064a498, 0, 0xbd400fe0, fix_viewinfo_proj, "ViewInfo projection"},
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
    {143, 0x7000a5a188, 0, 0xf9401008, fix_cutscene3, "cutscene mark"},
    {143, 0x7000a5a670, 0, 0xb9001a6a, fix_camera_done, "camera animation done"},
    {143, 0x70002db238, 0, 0x52800788, fix_interval_pick, "the interval picked (2 in cutscenes)"},
    {143, 0x7000628c74, 0, 0xbd414260, fix_aspect_cam, "camera aspect (update)"},
    {143, 0x7000b43460, 0, 0xbd406ac0, fix_aspect_setup, "camera aspect (setup)"},
    {143, 0x7001ff04f4, 0, 0x1e211800, fix_aspect_view, "camera aspect (viewport)"},
    {143, 0x700253fbb0, 0, 0x1e211800, fix_aspect_view, "camera aspect (viewport)"},
    {143, 0x70002b036c, 0, 0x0f016681, fix_cooldown, "equipment-switch cooldown"},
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
    {143, 0x70001c030c, 0, 0x1e261946, fix_capture_pane_uv_wide, "CapturePane 20:9 UV (nn::ui2d)"},
};
// The words around the shadow cap hooks, only checked (a different build stops the start, as a changed fix word does):
// the cascade update's loads and stores of w15 / w16, and the point shadow pool's call.
// The opt-in fixes' own guards are checked only when their switch is on (NULL: always)
typedef struct { uint64_t addr; uint32_t word; int (*fn)(Cpu *); } Guard;
static const Guard guards[] = {
    {0x700064a48c, 0xbd01ba62, fix_viewinfo_proj}, {0x700064a494, 0xbd01be62, fix_viewinfo_proj}, {0x700064a49c, 0x1e202008, fix_viewinfo_proj}, {0x700064a4a8, 0xbd01da60, fix_viewinfo_proj}, {0x700064a4ac, 0xbd41d260, fix_viewinfo_proj},
    {0x7000683418, 0xb940fc0f}, {0x70006834f8, 0x2a0f03f0}, {0x70006834fc, 0xaa0903f1}, {0x7000683504, 0x3800ce30},
    {0x7000683518, 0x6b01009f}, {0x700068351c, 0x1a9f8024}, {0x700068362c, 0xb904da0f},
    {0x7000b866b0, 0x940003a8}, {0x7000b866b8, 0xaa1703e0}, {0x7000b866bc, 0xaa1403e2}, {0x7000b866c0, 0xaa1303e3},
    {0x7000b866c4, 0x94000c6d}, {0x7000b87574, 0x91013260},
#define G(a, w, f) {a, w, f}
    G(0x7000683694, 0x5280002e, fix_shadow_mode_c0), G(0x7000683698, 0xbd0d5107, fix_shadow_mode_c0),
    G(0x70006836a0, 0xf941b492, fix_shadow_mode_c0), G(0x70006836a4, 0x0a711dd1, fix_shadow_mode_c0),
    G(0x70006836cc, 0x91355106, fix_shadow_mode_c0),
    G(0x7000683714, 0x0a7819d8, fix_shadow_mode_cn), G(0x7000683720, 0x9b1668e7, fix_shadow_mode_cn),
    G(0x70000c40e4, 0x1e2638b1, fix_shadow_snap), G(0x70000c40e8, 0x1e243850, fix_shadow_snap),
    G(0x70000c40fc, 0x7a400904, fix_shadow_snap), G(0x70000c417c, 0x36001bc8, fix_shadow_snap),
    G(0x70006836fc, 0xbd000711, fix_shadow_cull_far), G(0x7000683704, 0xb9400219, fix_shadow_cull_far),
    G(0x70006287bc, 0x2d074a91, fix_near_plane), G(0x70006287c8, 0x2d084a91, fix_near_plane),
    G(0x70006287d4, 0x2d094a91, fix_near_plane), G(0x7000628c14, 0xf9400e68, fix_near_plane),
    G(0x7000628c24, 0xf9400914, fix_near_plane), G(0x7000628ca4, 0xf9400e69, fix_near_plane),
    G(0x7000628ca8, 0xf9400529, fix_near_plane),
    G(0x70000bf354, 0xf940f800, fix_cubemap_throttle), G(0x70000bf358, 0xb40003e0, fix_cubemap_throttle),
    G(0x70000bf35c, 0xf9400668, fix_cubemap_throttle), G(0x70000bf364, 0x34000388, fix_cubemap_throttle),
    G(0x70000bf36c, 0x94000451, fix_cubemap_throttle),
    G(0x7000760cb8, 0xf9459680, fix_atmo_throttle), G(0x7000760cbc, 0x7100033f, fix_atmo_throttle),
    G(0x7000760cc4, 0x121e0108, fix_atmo_throttle), G(0x7000760cc8, 0x7a400904, fix_atmo_throttle),
    G(0x7000760ccc, 0x54000100, fix_atmo_throttle),
    G(0x70001c02ec, 0x2d454106, fix_capture_pane_uv_wide), G(0x70001c0300, 0x1e2418c4, fix_capture_pane_uv_wide),
    G(0x70001c0318, 0x1e301922, fix_capture_pane_uv_wide), G(0x70001c0324, 0x2d070be6, fix_capture_pane_uv_wide),
    G(0x70001c0328, 0x1e2a1821, fix_capture_pane_uv_wide),
#undef G
};
// After the fixes' numbers: the touch camera's sites (hle/cam_direct.c), in TOTK 1.4.3's main
#define NFIX (sizeof fixes / sizeof *fixes)
int native_patch_c(Cpu *c, uint32_t i) { return i < NFIX ? fixes[i].fn(c) : cam_direct_hook(c, i - (uint32_t)NFIX); }
// The opt-in fixes are installed only when switched on (off, the site stays the game's own instruction)
static bool env_pos(const char *name, double min) { const char *e = getenv(name); return e && *e && atof(e) > min; }
static bool fn_wanted(int (*fn)(Cpu *)) {
    if (fn == fix_viewinfo_proj) return env_pos("LARECOMP_REVZ", 0);
    if (fn == fix_shadow_mode_c0 || fn == fix_shadow_snap) return shadow_stable_on();
    if (fn == fix_shadow_mode_cn) return shadow_force_ortho_on();
    if (fn == fix_near_plane) return env_pos("LARECOMP_NEAR_MIN", 0);
    if (fn == fix_shadow_cull_far) return env_pos("LARECOMP_SHADOW_CULL_SCALE", 0);
    if (fn == fix_cubemap_throttle) return env_pos("LARECOMP_CUBEMAP_DIV", 1);
    if (fn == fix_atmo_throttle) return env_pos("LARECOMP_ATMO_DIV", 1);
    if (fn == fix_capture_pane_uv_wide) return env_pos("LARECOMP_CAPTURE_PANE_WIDE", 0);  // (opt-in until 20:9 screenshots)
    return true;
}
static bool fix_wanted(const Fix *f) { return fn_wanted(f->fn); }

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
        if (guards[f].fn && !fn_wanted(guards[f].fn)) continue;
        uint32_t gw = *(const uint32_t *)(uintptr_t)(MAIN_BASE + (guards[f].addr - 0x7000000000ull));
        if (gw != guards[f].word) FATAL("[native] main+%llx: %08x, not %08x\n",
                                        (unsigned long long)(guards[f].addr - 0x7000000000ull), gw, guards[f].word);
    }
    for (uint32_t f = 0; is_main && f < nfix; f++) {
        if (fixes[f].version != g_game_version || !fix_wanted(&fixes[f])) continue;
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
    memcpy(&t[2], &(uint64_t){(uint64_t)(uintptr_t)native_hle_gate}, 8);
    __builtin___clear_cache((char *)(uintptr_t)HLE_BASE, (char *)(uintptr_t)(HLE_BASE + size));
    if (mprotect((void *)(uintptr_t)HLE_BASE, size, PROT_READ | PROT_EXEC))
        FATAL("[native] the HLE slots can't be made executable (errno %d)\n", errno);
}

void native_prepare(void) {
    if (!native_on()) return;
    tick_init();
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
uint32_t rt_totk_revz_nf_gen(void) { return 0; }
int rt_totk_revz_active_nf(float *a, float *b, int n) { (void)a; (void)b; (void)n; return 0; }
#endif
