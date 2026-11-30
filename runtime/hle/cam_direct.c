// The player's camera turned by a finger's drag in degrees (ui/touch_controls.mm), TOTK 1.4.3.
//
// Adapted from totk-pc-recomp's runtime/mouse_direct.c (https://github.com/valentderah/totk-pc-recomp, MIT License,
// Copyright (c) 2026 Valiantsin Dzerakh; NOTICE.md), which does this for a mouse: its sites in main, its layout of the
// camera's objects and its way through the camera modes. Changed here: fingers instead of a mouse's counts, only 1.4.3,
// the hooks through runtime/native.c's stubs, the aim's own sensitivity, no reading of the player's verbs.
//
// The camera's input update (main+0x874c1c) turns the stick into a radial dead zone and a clamp; the free camera
// (main+0x18e444) then raises it to a power and smooths the speed it gives twice. A drag sent as a stick goes through
// all of it. Here the drag enters after that:
//  - camera_input, at the update's store of x (main+0x874cb4), takes the drag since the last step. For camera modes
//    without hooks of their own the drag is added there as a processed stick, linear on both axes.
//  - the free camera: that part is removed again (orbit_begin) and the drag is added as degrees at its final yaw and
//    pitch (orbit_angles).
//  - aiming, the scope, abilities, horses, climbing, lock-on, talks...: two loads per axis (load_sites): the stick the
//    turn is computed from gives the controller's part only, the angle it is added to gives the drag's degrees too.
//  - Ultrahand's held object: added after that controller's power curves (hand_input).
// The game stays responsible for collision, lock-on, limits, aiming and scripted cameras; a camera that runs none of the
// hooks (Autobuild's placement) sends the drag back to the right stick (cam_direct_active false). With no drag and no
// pitch held by one, every hook leaves the game's values as they are: a controller keeps the game's own response.
//
// Settings > Controls > "Direct camera" (g_settings.touch_direct), LARECOMP_TOUCH_DIRECT=0 / 1 over it.
// LARECOMP_CAM_LOG=1: one line per camera step ([cam]: time, the drag taken, the stick, the camera's pitch and yaw).
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include <SDL3/SDL.h>

#include "../hle.h"
#include "../settings.h"
#include "cam_direct.h"

#define ALIVE_NS 400000000ull  // (the camera's steps come at least this often: 2.5 fps)
// The other cameras' turn per unit of processed stick, per 30 Hz step: yaw 70 / 30 degrees, pitch 51 / 30
#define STICK_PER_DEG (30.0f / 70.0f)
#define PITCH_GAIN (70.0f / 51.0f)
// Ultrahand's held object: full tilts of its post-curve input per degree, over the frame ratio; at most HAND_MAX a step
#define HAND_PER_DEG 0.25f
#define HAND_MAX 3.0f
// Aiming (bow, throw, scope, Purah Pad camera) turns by this share of the free camera's degrees at its sensitivity 1
#define AIM_SHARE 0.5f

enum { BTN_R = 7, BTN_ZR = 9 };
uint64_t input_buttons_now(void);        // hle/input.c
float rt_frame_ratio30(float nominal);   // nvn/objects.c: the world step over 1/30 s
float widescreen_shape(void);            // hle/widescreen.c

static bool on(void) {
    const char *e = ENV("LARECOMP_TOUCH_DIRECT");
#ifdef __ANDROID__
    return e && *e ? atoi(e) != 0 : g_settings.touch_direct;
#else
    return e && *e && atoi(e) != 0;
#endif
}
static uint64_t now_ns(void) { return SDL_GetTicksNS(); }

static float gfloat(uint64_t at) { float f; memcpy(&f, (const void *)(uintptr_t)at, 4); return f; }
static void gfloat_set(uint64_t at, float f) { memcpy((void *)(uintptr_t)at, &f, 4); }
static uint32_t gu32(uint64_t at) { uint32_t v; memcpy(&v, (const void *)(uintptr_t)at, 4); return v; }
static uint64_t gu64(uint64_t at) { uint64_t v; memcpy(&v, (const void *)(uintptr_t)at, 8); return v; }
static float vget(const Cpu *c, int r) { float f; memcpy(&f, &c->v[r], 4); return f; }
static void vset(Cpu *c, int r, float f) { c->v[r] = 0; memcpy(&c->v[r], &f, 4); }
static float wrap(float a) { return remainderf(a, 360.0f); }
static float share(float v) { return v > 0.04f && v < 20 ? v : 1.0f; }  // (a sensitivity setting; unset or not a number: 1)

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

// ---- the drag, from the touch thread
static float drag_x, drag_y;   // (lock) degrees at sensitivity 1 since the last step
static uint64_t drag_ns;       // (lock) the newest
static _Atomic uint64_t step_ns, hand_ns;  // the last camera step, the last Ultrahand step
static atomic_bool accepting;  // the last step accepts input
static _Atomic int unhooked;   // camera steps in a row that ran none of the hooks (2: the drag is the stick's)
static atomic_bool step_hooked;
static _Atomic int shake_side;

static bool recent(_Atomic uint64_t *at, uint64_t now, uint64_t span) {
    uint64_t t = atomic_load(at);
    return t && now - t < span;
}
static bool hand_active(uint64_t now) { return recent(&hand_ns, now, 250000000ull); }

bool cam_direct_active(void) {
    uint64_t now = now_ns();
    return on() && (atomic_load(&accepting) || hand_active(now)) && recent(&step_ns, now, ALIVE_NS) && atomic_load(&unhooked) < 2;
}
void cam_direct_drag(float x, float y) {
    pthread_mutex_lock(&lock);
    drag_x += x, drag_y += y, drag_ns = now_ns();
    pthread_mutex_unlock(&lock);
}
int cam_direct_shake(void) { return atomic_load(&shake_side); }

static void drag_take(bool use, float *x, float *y) {
    uint64_t now = now_ns();
    pthread_mutex_lock(&lock);
    use = use && drag_ns && now - drag_ns < ALIVE_NS;  // (older: from before a pause or a menu)
    *x = use ? drag_x : 0, *y = use ? drag_y : 0;
    drag_x = drag_y = 0;
    pthread_mutex_unlock(&lock);
}

// ---- one camera step's sample
typedef struct {
    uint64_t object, generation, when;
    float pad[2];     // the stick as the game stores it (after its inversion)
    float motion[2];  // Ultrahand's held object
    float angle[2];   // degrees of yaw / pitch for a camera ...
    float aim[2];     // ... and for an aiming one
    bool enabled, swing;  // swing: a shake swings the right stick in this step or did in the last
} Sample;
static Sample sample;  // (lock)
static Sample sample_read(void) {
    pthread_mutex_lock(&lock);
    Sample s = sample;
    pthread_mutex_unlock(&lock);
    return s;
}
static _Thread_local uint64_t active_object;  // camera_input -> camera_activity

// The game detaches a fused part when the right stick swings left and right a few times; a drag never reaches that
// stick, so once a finger shakes (horizontal swings of at least 10 degrees of turn, changing direction twice within
// 350 ms) the stick follows it, each side held 67 ms (two frames at 30 fps), until the finger rests
#define SHAKE_SWING_DEG 10.0f
#define SHAKE_TURNS 2
typedef struct { int dir, turns, side; float swing; uint64_t first, side_from, moved; } Shake;
static int shake_step(Shake *s, float deg, uint64_t now) {
    bool following = s->turns >= SHAKE_TURNS;
    if (!following && s->turns && now - s->first > 350000000ull) s->turns = 0;
    if (deg != 0) {
        int d = deg > 0 ? 1 : -1;
        s->moved = now;
        if (d == s->dir) {
            s->swing += fabsf(deg);
        } else {
            if (following || (s->dir && s->swing >= SHAKE_SWING_DEG)) {
                if (!s->turns) s->first = now;
                s->turns++;
            } else {
                s->turns = 0;
            }
            s->dir = d, s->swing = fabsf(deg);
        }
        following = s->turns >= SHAKE_TURNS;
    } else if (following && now - s->moved >= 150000000ull) {
        *s = (Shake){0};
        return 0;
    }
    if (!following) return 0;
    if (s->side && now - s->side_from < 66666667ull) return s->side;
    int want = deg != 0 ? s->dir : 0;
    if (want != s->side) s->side = want, s->side_from = now;
    return s->side;
}

// main+0x874cb4, str s9, [x20, #0x420]: s9 / s10 the processed stick, w21 the flags (bit 0 no input now, bits 1 / 2
// the game's X / Y inversion), x20 the camera's input object. Its camera's pitch / yaw (degrees) at +0x410 / +0x414.
static int camera_input(Cpu *c) {
    uint64_t now = now_ns();
    uint32_t flags = (uint32_t)c->x[21];
    bool accept = !(flags & 1), direct = on();
    active_object = 0;
    atomic_store(&accepting, accept);
    atomic_store(&step_ns, now);
    bool hooked = atomic_exchange(&step_hooked, false);
    int n = hooked ? 0 : atomic_load(&unhooked) < 2 ? atomic_load(&unhooked) + 1 : 2;
    if (direct && (n >= 2) != (atomic_load(&unhooked) >= 2)) {
        static int lines;
        if (lines < 8) lines++, LOG(n >= 2 ? "[cam] this camera has no direct hook: a drag is the right stick\n"
                                           : "[cam] a drag turns the camera directly\n");
    }
    atomic_store(&unhooked, n);
    Sample s = {.object = c->x[20], .when = now, .enabled = accept};
    s.pad[0] = vget(c, 9), s.pad[1] = vget(c, 10);
    if (flags & 2) s.pad[0] = -s.pad[0];
    if (flags & 4) s.pad[1] = -s.pad[1];
    float dx = 0, dy = 0;
    if (direct) drag_take(n < 2 && (accept || hand_active(now)), &dx, &dy);
    float hy = dy;  // (Ultrahand's held object: both axes alike)
#ifdef __ANDROID__
    float sens = share(g_settings.touch_cam_sens), aim = share(g_settings.touch_cam_aim) * AIM_SHARE;
    dy *= share(g_settings.touch_cam_vert);
#else
    float sens = 1, aim = AIM_SHARE;
#endif
    static Shake shake;
    static int last_side;
    int side = 0;
    if (direct && n < 2 && hand_active(now)) side = shake_step(&shake, dx * sens, now);
    else shake = (Shake){0};
    atomic_store(&shake_side, side);
    if (side || last_side) s.pad[0] = 0, s.swing = true;  // (that swing is the finger's own: the camera has its degrees)
    last_side = side;
    if (dx != 0 || dy != 0) {
        float ratio = rt_frame_ratio30(1.0f);
        if (!(ratio > 0.05f)) ratio = 1;
        float ix = flags & 2 ? -1 : 1, iy = flags & 4 ? -1 : 1, hand = HAND_PER_DEG * sens / ratio;
        s.motion[0] = fminf(HAND_MAX, fmaxf(-HAND_MAX, dx * hand * ix));
        s.motion[1] = fminf(HAND_MAX, fmaxf(-HAND_MAX, -hy * hand * iy));
        s.angle[0] = -dx * sens * ix, s.angle[1] = dy * sens * iy;
        s.aim[0] = -dx * aim * ix, s.aim[1] = dy * aim * iy;
        if (accept) {
            float k = STICK_PER_DEG * sens / ratio;
            vset(c, 9, vget(c, 9) + dx * k);
            vset(c, 10, vget(c, 10) - dy * k * PITCH_GAIN);
            active_object = c->x[20];
        }
    }
    pthread_mutex_lock(&lock);
    s.generation = sample.generation + 1;
    sample = s;
    pthread_mutex_unlock(&lock);
    if (ENV("LARECOMP_CAM_LOG"))
        LOG("[cam] t %.1f drag %.3f %.3f pad %.3f %.3f pitch %.3f yaw %.3f ratio %.3f flags %x unhooked %d hand %d\n",
            (double)now / 1e6, dx, dy, s.pad[0], s.pad[1], gfloat(c->x[20] + 0x410), gfloat(c->x[20] + 0x414),
            rt_frame_ratio30(1.0f), flags, n, hand_active(now));
    gfloat_set(c->x[20] + 0x420, vget(c, 9));
    return 3;
}

// main+0x874d7c, ldp d9, d8, [sp, #8], before the store of the input flags in w8 (bit 0 raw input, bit 4 any input, bits
// 3 and 5 below the threshold): a drag counts as input, however small.
static int camera_activity(Cpu *c) {
    if (active_object && active_object == c->x[20]) c->x[8] = ((uint32_t)c->x[8] | 0x11u) & ~0x28u;
    active_object = 0;
    return 0;
}

// ---- the free camera (main+0x18e444 ..): x0 / x20 its object, +0x20 the input object
typedef struct { uint64_t object, generation, input, seen; float pitch; bool hold, resume; } Track;  // (seen: its last step's sample)
static Track tracks[16];  // (lock: cameras blending between their outputs live side by side)
static _Thread_local struct { uint64_t object; Sample s; } orbit;

static Track *track_of(uint64_t object) {
    int old = 0;
    for (int i = 0; i < 16; i++) {
        if (tracks[i].object == object) return &tracks[i];
        if (tracks[i].generation < tracks[old].generation) old = i;
    }
    tracks[old] = (Track){.object = object};
    return &tracks[old];
}
// The output adds (1 - [+0x88]) * [+0x10c] to the filtered pitch at +0x108
static float pitch_offset(uint64_t o) { return (1 - gfloat(o + 0x88)) * gfloat(o + 0x10c); }

static int orbit_begin(Cpu *c) {  // ldr x8, [x0, #8]
    uint64_t o = c->x[0];
    orbit.object = 0;
    atomic_store(&step_hooked, true);
    if (!on()) return 0;
    Sample s = sample_read();
    uint64_t input = gu64(o + 0x20);
    if (s.object != input || !s.enabled) return 0;
    bool moved = s.angle[0] != 0 || s.angle[1] != 0, take;
    uint64_t held = gu64(input + 0x148);
    uint8_t over = *(const uint8_t *)(uintptr_t)(input + 0x15c);
    pthread_mutex_lock(&lock);
    Track *t = track_of(o);
    if (t->input != input) t->hold = t->resume = false;
    // A controller's vertical input gives the pitch back to the game's own target; the game's lock-on or override
    // (aiming) drives the camera itself, and after it the pitch goes on from where that left it
    if (s.pad[1] != 0) t->hold = t->resume = false;
    else if ((held & 0x20) || (over & 0x40)) {
        if (t->hold) t->hold = false, t->resume = true;
    } else if (t->resume || (t->hold && s.generation - t->seen > 3)) {
        t->pitch = wrap(gfloat(o + 0x108) + pitch_offset(o)), t->hold = true, t->resume = false;
    }
    t->seen = s.generation;
    take = moved || t->hold;
    if (take) t->input = input;
    pthread_mutex_unlock(&lock);
    if (moved) gfloat_set(input + 0x420, s.pad[0]), gfloat_set(input + 0x424, s.pad[1]);
    if (take) orbit.object = o, orbit.s = s;
    return 0;
}

// The manual state (4) integrates pitch and distance from the stick; entered during the way back from aiming while a
// drag holds the pitch it could keep the close-up's distance: the automatic-distance state (3) instead
static int orbit_state(Cpu *c) {  // ldr w8, [x20, #0x188]
    uint64_t o = c->x[20];
    if (!on() || (uint32_t)c->x[10] != 4 || gu32(o + 0x188)) return 0;
    Sample s = sample_read();
    uint64_t input = gu64(o + 0x20);
    if (s.object != input || !s.enabled || now_ns() - s.when >= ALIVE_NS || s.pad[0] != 0 || s.pad[1] != 0) return 0;
    if (input_buttons_now() & (1ull << BTN_ZR | 1ull << BTN_R)) return 0;
    uint64_t held = gu64(input + 0x148);
    uint8_t over = *(const uint8_t *)(uintptr_t)(input + 0x15c);
    pthread_mutex_lock(&lock);
    Track *t = track_of(o);
    bool owned = t->input == input && t->hold;
    pthread_mutex_unlock(&lock);
    if (owned && !(held & 0x20) && !(over & 0x40)) c->x[10] = 3;
    return 0;
}

static int orbit_angles(Cpu *c) {  // ldr s12, [sp, #0x44]: the final pitch there, the final yaw at [sp, #0x48]
    uint64_t o = c->x[20], pitch_at = c->sp + 0x44, yaw_at = c->sp + 0x48;
    if (orbit.object != o) return 0;
    orbit.object = 0;
    float dyaw = orbit.s.angle[0], dpitch = orbit.s.angle[1];
    pthread_mutex_lock(&lock);
    Track *t = track_of(o);
    if (t->generation == orbit.s.generation || now_ns() - orbit.s.when >= ALIVE_NS) dyaw = dpitch = 0;  // (once a step)
    t->generation = orbit.s.generation;
    if (t->hold || dyaw != 0 || dpitch != 0) {
        float lo = gfloat(o + 0xf8), hi = gfloat(o + 0xfc);
        if (!isfinite(lo) || !isfinite(hi) || lo >= hi) lo = -89.9f, hi = 89.9f;
        lo = fmaxf(-89.9f, lo), hi = fminf(89.9f, hi);
        // (the game may have worked its pitch out again since: on from the angle asked for last)
        float p = fminf(hi, fmaxf(lo, (t->hold ? t->pitch : gfloat(pitch_at)) + dpitch));
        gfloat_set(pitch_at, p);
        gfloat_set(yaw_at, wrap(gfloat(yaw_at) + dyaw));
        gfloat_set(o + 0x108, wrap(p - pitch_offset(o)));
        gfloat_set(o + 0x120, wrap(gfloat(o + 0x120) + dyaw));
        t->pitch = p, t->input = orbit.s.object, t->hold = true;
    }
    pthread_mutex_unlock(&lock);
    return 0;  // (the instruction loads the new pitch)
}

// Ultrahand's held object: x at [sp, #0x60], y in s15, after their power curves (main+0x1d59460, str w8, [sp, #0x48])
static int hand_input(Cpu *c) {
    static _Thread_local uint64_t object, generation;
    atomic_store(&hand_ns, now_ns());
    atomic_store(&step_hooked, true);
    if (!on()) return 0;
    Sample s = sample_read();
    if ((s.motion[0] == 0 && s.motion[1] == 0) || (s.generation == generation && object == c->x[19])) return 0;
    object = c->x[19], generation = s.generation;
    gfloat_set(c->sp + 0x60, gfloat(c->sp + 0x60) + s.motion[0]);
    vset(c, 15, vget(c, 15) + s.motion[1]);
    return 0;
}

// ---- the other cameras: per axis, the stick load its turn is computed from and the load of the angle it is added to.
// Flags. EPSILON: the stick load is also the test for input: +-1e-12 for a drag with the stick at rest. KEEP: the value
// stays, the drag and all (other parameters follow it), and the turn it makes is cut to the stick's share (R_SHARE).
// LIMIT: past the pitch's limits the rest moves the camera's distance, as the stick does. NO_OFF / OFF: not / only in the
// ability camera's offset mode (Recall's cursor, input +0x15c bit 8).
enum { R_STICK, R_BASE, R_SCALE, R_WATCH, R_KEEP, R_SHARE };
enum { LIMIT = 1, NO_OFF = 2, OFF = 4, EPSILON = 8, KEEP = 16 };
enum { M_AIM, M_SCOPE, M_ABILITY, M_HORSE, M_RECALL, M_FINDER, M_CLIMB, M_WAKE, M_FALL, M_TAIL, M_LOCK, M_LOCKAIM,
       M_HORSELOCK, M_TALK, M_TALKMAN, M_SURF, M_N };
static const char *const mode_name[M_N] = {
    "aiming", "scope", "ability", "horse", "Recall's cursor", "Purah Pad camera", "climbing an object", "wakeboard",
    "waterfall", "climbing", "lock-on", "bow lock-on", "horse lock-on", "talk", "talk (manual)", "shield surfing"};
typedef struct { uint32_t offset, word; uint8_t mode, axis, role, input, flags; } LoadSite;
static const LoadSite loads[] = {
    {0x23beb94, 0xbd4426c1, M_AIM, 1, R_STICK, 22, 0},             // ldr s1, [x22, #0x424]
    {0x23bebc8, 0xbd415e61, M_AIM, 1, R_BASE, 0, 0},               // ldr s1, [x19, #0x15c]
    {0x23bee2c, 0xbd4422c1, M_AIM, 0, R_STICK, 22, 0},             // ldr s1, [x22, #0x420]
    {0x23beeec, 0xbc5b83a1, M_AIM, 0, R_BASE, 0, 0},               // ldur s1, [x29, #-0x48]
    {0x23c0a10, 0xbd4422e0, M_SCOPE, 0, R_STICK, 23, 0},           // ldr s0, [x23, #0x420]
    {0x23c0a1c, 0xbd4426eb, M_SCOPE, 1, R_STICK, 23, LIMIT},       // ldr s11, [x23, #0x424]
    {0x23c0b00, 0xbd416260, M_SCOPE, 1, R_BASE, 0, 0},             // ldr s0, [x19, #0x160]
    {0x23c0e80, 0xbd405be1, M_SCOPE, 0, R_BASE, 0, 0},             // ldr s1, [sp, #0x58]
    {0x23d2eec, 0xbd4422e8, M_ABILITY, 0, R_STICK, 23, NO_OFF},            // ldr s8, [x23, #0x420]
    {0x23d2ef4, 0xbd4426ee, M_ABILITY, 1, R_STICK, 23, NO_OFF | LIMIT},    // ldr s14, [x23, #0x424]
    {0x23d3158, 0xbd416260, M_ABILITY, 1, R_BASE, 0, 0},           // ldr s0, [x19, #0x160]
    {0x23d34cc, 0xbc5b03a1, M_ABILITY, 0, R_BASE, 0, 0},           // ldur s1, [x29, #-0x50]
    {0x23cb274, 0xbd442288, M_HORSE, 0, R_STICK, 20, 0},           // ldr s8, [x20, #0x420]
    {0x23cb2a0, 0xbd406a61, M_HORSE, 0, R_BASE, 0, 0},             // ldr s1, [x19, #0x68]
    {0x23cb3f8, 0xbd4426a8, M_HORSE, 1, R_STICK, 21, 0},           // ldr s8, [x21, #0x424]
    {0x23cb424, 0xbd406661, M_HORSE, 1, R_BASE, 0, 0},             // ldr s1, [x19, #0x64]
    {0x23d2f30, 0xbd4422e8, M_RECALL, 0, R_STICK, 23, OFF},        // ldr s8, [x23, #0x420]
    {0x23d2f5c, 0xbd41da62, M_RECALL, 0, R_BASE, 0, 0},            // ldr s2, [x19, #0x1d8]
    {0x23d2f6c, 0xbd4426e8, M_RECALL, 1, R_STICK, 23, OFF},        // ldr s8, [x23, #0x424]
    {0x23d2f98, 0xbd41de62, M_RECALL, 1, R_BASE, 0, 0},            // ldr s2, [x19, #0x1dc]
    {0x23d3210, 0xbd400400, M_RECALL, 1, R_SCALE, 0, 0},           // ldr s0, [x0, #0x4] (P.y)
    {0x23c2890, 0xbd4426ad, M_FINDER, 1, R_STICK, 21, 0},          // ldr s13, [x21, #0x424]
    {0x23c28b4, 0xbd405261, M_FINDER, 1, R_BASE, 0, 0},            // ldr s1, [x19, #0x50]
    {0x23c2934, 0xbd4422ad, M_FINDER, 0, R_STICK, 21, 0},          // ldr s13, [x21, #0x420]
    {0x23c2964, 0xbd404be1, M_FINDER, 0, R_BASE, 0, 0},            // ldr s1, [sp, #0x48]
    {0x23c3dd0, 0xbd442301, M_CLIMB, 0, R_STICK, 24, 0},           // ldr s1, [x24, #0x420]
    {0x23c3dd8, 0xbd409261, M_CLIMB, 0, R_BASE, 0, 0},             // ldr s1, [x19, #0x90]
    {0x23c3d64, 0xbd442701, M_CLIMB, 1, R_STICK, 24, 0},           // ldr s1, [x24, #0x424]
    {0x23c3d70, 0xbc488ec1, M_CLIMB, 1, R_BASE, 0, 0},             // ldr s1, [x22, #0x88]! (its write-back done here)
    {0x23da694, 0xbd4422c1, M_WAKE, 0, R_STICK, 22, EPSILON},      // ldr s1, [x22, #0x420]
    {0x23da698, 0xbd4426c0, M_WAKE, 1, R_STICK, 22, KEEP},         // ldr s0, [x22, #0x424]
    {0x23da840, 0xbd40da60, M_WAKE, 1, R_BASE, 0, 0},              // ldr s0, [x19, #0xd8]
    {0x23da894, 0xbd4017e0, M_WAKE, 1, R_SHARE, 0, 0},             // ldr s0, [sp, #0x14]
    {0x23daed8, 0xbd403fe9, M_WAKE, 0, R_BASE, 0, 0},              // ldr s9, [sp, #0x3c]
    {0x23d0100, 0xbd4422c1, M_SURF, 0, R_STICK, 22, EPSILON},      // ldr s1, [x22, #0x420]
    {0x23d0104, 0xbd4426c0, M_SURF, 1, R_STICK, 22, KEEP},         // ldr s0, [x22, #0x424]
    {0x23d02ac, 0xbd40de60, M_SURF, 1, R_BASE, 0, 0},              // ldr s0, [x19, #0xdc]
    {0x23d0a34, 0xbd4013e0, M_SURF, 1, R_SHARE, 0, 0},             // ldr s0, [sp, #0x10]
    {0x23d087c, 0xbd403fe9, M_SURF, 0, R_BASE, 0, 0},              // ldr s9, [sp, #0x3c]
    {0x23dced8, 0xbd4422cd, M_FALL, 0, R_STICK, 22, 0},            // ldr s13, [x22, #0x420]
    {0x23dd070, 0xb85cc3a8, M_FALL, 0, R_BASE, 0, 0},              // ldur w8, [x29, #-0x34] (a float's bits)
    {0x23dd008, 0xbd4426c9, M_FALL, 1, R_WATCH, 22, 0},            // ldr s9, [x22, #0x424] (height: the stick's)
    {0x23d4b14, 0xbd44228c, M_TAIL, 0, R_STICK, 20, 0},            // ldr s12, [x20, #0x420]
    {0x23d4b1c, 0xbd44268d, M_TAIL, 1, R_STICK, 20, 0},            // ldr s13, [x20, #0x424]
    {0x23d4f34, 0xbd40c260, M_TAIL, 0, R_BASE, 0, 0},              // ldr s0, [x19, #0xc0]
    {0x23d5028, 0xbd40b661, M_TAIL, 1, R_BASE, 0, 0},              // ldr s1, [x19, #0xb4]
    {0x23d756c, 0xbd442300, M_LOCK, 0, R_WATCH, 24, 0},            // ldr s0, [x24, #0x420] (the input test)
    {0x23d7594, 0xbd442301, M_LOCK, 0, R_STICK, 24, 0},            // ldr s1, [x24, #0x420]
    {0x23d75b4, 0xbd4023e0, M_LOCK, 0, R_KEEP, 0, 0},              // ldr s0, [sp, #0x20] (the yaw's turn)
    {0x23d75c4, 0xbd4023e9, M_LOCK, 0, R_BASE, 0, 0},              // ldr s9, [sp, #0x20]
    {0x23d7998, 0xbd442701, M_LOCK, 1, R_STICK, 24, 0},            // ldr s1, [x24, #0x424]
    {0x23d79b8, 0xbd4023e0, M_LOCK, 1, R_KEEP, 0, 0},              // ldr s0, [sp, #0x20] (the pitch's turn)
    {0x23d79c8, 0xbd4023ea, M_LOCK, 1, R_BASE, 0, 0},              // ldr s10, [sp, #0x20]
    {0x23cecb4, 0xbd4426a9, M_LOCKAIM, 1, R_STICK, 21, 0},         // ldr s9, [x21, #0x424]
    {0x23cecf8, 0xbd419a61, M_LOCKAIM, 1, R_BASE, 0, 0},           // ldr s1, [x19, #0x198]
    {0x23ced0c, 0xbd4422a9, M_LOCKAIM, 0, R_STICK, 21, 0},         // ldr s9, [x21, #0x420]
    {0x23ced4c, 0xbd419e61, M_LOCKAIM, 0, R_BASE, 0, 0},           // ldr s1, [x19, #0x19c]
    {0x23cc4b4, 0xbd44232b, M_HORSELOCK, 0, R_WATCH, 25, 0},       // ldr s11, [x25, #0x420] (the stick's)
    {0x23c542c, 0xbd4426eb, M_TALK, 1, R_STICK, 23, 0},            // ldr s11, [x23, #0x424]
    {0x23c546c, 0xbd405e61, M_TALK, 1, R_BASE, 0, 0},              // ldr s1, [x19, #0x5c]
    {0x23c54d4, 0xbd4422eb, M_TALK, 0, R_STICK, 23, EPSILON},      // ldr s11, [x23, #0x420]
    {0x23c5554, 0xbd406661, M_TALK, 0, R_BASE, 0, 0},              // ldr s1, [x19, #0x64]
    {0x23c90ac, 0xbd442709, M_TALKMAN, 1, R_STICK, 24, 0},         // ldr s9, [x24, #0x424]
    {0x23c90d8, 0xbd407661, M_TALKMAN, 1, R_BASE, 0, 0},           // ldr s1, [x19, #0x74]
    {0x23c9140, 0xbd442309, M_TALKMAN, 0, R_STICK, 24, 0},         // ldr s9, [x24, #0x420]
    {0x23c9170, 0xbd407e61, M_TALKMAN, 0, R_BASE, 0, 0},           // ldr s1, [x19, #0x7c]
};
#define NLOADS (sizeof loads / sizeof *loads)

static _Thread_local struct { uint64_t object; float degrees; } pending[M_N][2];  // a stick load's, for its base load
static _Thread_local struct { uint64_t object; float pad, total; } kept[M_N][2];  // a KEEP load's, for its R_SHARE
static struct { uint64_t object, generation[2]; } taken[16];  // (lock) the sample each camera's axis took its degrees from
static struct { uint64_t object; float scale[2]; } recall;    // (lock) Recall's range P, as its camera's last step read it

static bool take_once(uint64_t object, int axis, uint64_t generation) {
    pthread_mutex_lock(&lock);
    int k = -1, old = 0;
    for (int i = 0; i < 16 && k < 0; i++) {
        if (taken[i].object == object) k = i;
        else if (taken[i].generation[0] + taken[i].generation[1] < taken[old].generation[0] + taken[old].generation[1]) old = i;
    }
    if (k < 0) k = old, taken[k].object = object, taken[k].generation[0] = taken[k].generation[1] = 0;
    bool fresh = taken[k].generation[axis] != generation;
    taken[k].generation[axis] = generation;
    pthread_mutex_unlock(&lock);
    return fresh;
}

// The change of Recall's cursor offset o (+0x1d8 / +0x1dc) that moves its aim by `degrees`: the aim is the camera's
// follow, o * range degrees, plus the cursor's angle from the screen's centre, atan(o * t). Its view: 50 degrees high.
#define PI_F 3.14159265f
static float recall_offset(float o, float range, float t, float degrees) {
    const float k = 180 / PI_F;
    float target = o * range + atanf(o * t) * k + degrees, n = o;
    for (int i = 0; i < 5; i++) n -= (n * range + atanf(n * t) * k - target) / (range + k * t / (1 + n * n * t * t));
    return isfinite(n) ? n - o : 0;
}

static float load_stick(const LoadSite *s, Cpu *c, float f) {
    uint64_t object = c->x[19], input = c->x[s->input];
    int m = s->mode, a = s->axis;
    pending[m][a].object = kept[m][a].object = 0;
    Sample d = sample_read();
    if (d.object != input || !d.enabled || now_ns() - d.when >= ALIVE_NS) return f;
    if (d.angle[0] == 0 && d.angle[1] == 0 && !d.swing) return f;  // (no drag in this step: the game's value)
    float range = 1;
    if (s->flags & (NO_OFF | OFF)) {
        bool off = (gu32(input + 0x15c) & 0x100) != 0;
        if ((s->flags & NO_OFF ? 1 : 0) == off) return f;
        if (s->flags & OFF) {
            pthread_mutex_lock(&lock);
            range = recall.object == object ? recall.scale[a] : 0;
            pthread_mutex_unlock(&lock);
            if (!isfinite(range) || fabsf(range) < 1e-4f) return f;  // (not read yet: the stick)
        }
    }
    bool aiming = m == M_AIM || m == M_SCOPE || m == M_FINDER || m == M_LOCKAIM;
    float mouse = f - d.pad[a], degrees = aiming ? d.aim[a] : d.angle[a], out = d.pad[a];
    if (s->flags & KEEP) {
        out = f;
        kept[m][a].object = object, kept[m][a].pad = d.pad[a], kept[m][a].total = f;
    } else if ((s->flags & EPSILON) && out == 0 && mouse != 0) {
        out = copysignf(1e-12f, mouse);
    }
    if (degrees == 0 || !take_once(object, a, d.generation)) degrees = 0;
    if ((s->flags & OFF) && degrees != 0) {
        float t = tanf(25.0f * PI_F / 180) * (a ? 1 : 16.0f / 9.0f * widescreen_shape());
        degrees = recall_offset(gfloat(object + (a ? 0x1dc : 0x1d8)), range, t, -degrees);
    }
    if ((s->flags & LIMIT) && degrees != 0) {
        float p = gfloat(object + 0x160), lo = gfloat(object + 0x1ac), hi = gfloat(object + 0x1b0);
        if (isfinite(p) && isfinite(lo) && isfinite(hi)) {
            if (lo > hi) { float t = lo; lo = hi, hi = t; }
            float want = p + degrees, in = fminf(hi, fmaxf(lo, want));
            if (in != want) out += mouse * ((want - in) / degrees), degrees = in - p;
        }
    }
    pending[m][a].object = object, pending[m][a].degrees = degrees;
    return out;
}

static float load_base(const LoadSite *s, Cpu *c, float f) {
    int m = s->mode, a = s->axis;
    if (pending[m][a].object != c->x[19]) return f;
    if (s->role != R_KEEP) pending[m][a].object = 0;
    float degrees = pending[m][a].degrees;
    if (degrees == 0) return f;
    static atomic_bool logged[M_N];
    if (!atomic_exchange(&logged[m], true)) LOG("[cam] a drag turns the camera directly (%s)\n", mode_name[m]);
    return f + degrees;
}

// (shield surfing, wakeboard: the pitch's turn is K * -y|y|)
static float load_share(const LoadSite *s, Cpu *c, float f) {
    int m = s->mode, a = s->axis;
    if (kept[m][a].object != c->x[19]) return f;
    kept[m][a].object = 0;
    float p = kept[m][a].pad, t = kept[m][a].total;
    return t != 0 && isfinite(f) ? f * (p * fabsf(p)) / (t * fabsf(t)) : f;
}

static int load_hook(Cpu *c, const LoadSite *s) {
    atomic_store(&step_hooked, true);
    if (!on() || s->role == R_WATCH) return 0;
    uint32_t w = s->word;
    unsigned n = (w >> 5) & 31, t = w & 31;
    uint64_t base = n == 31 ? c->sp : c->x[n], at;
    bool unsigned_off = (w & 0x3b000000u) == 0x39000000u, pre = !unsigned_off && (w & 0xc00u) == 0xc00u;
    int32_t imm9 = (int32_t)(w << 11) >> 23;
    at = unsigned_off ? base + (((w >> 10) & 0xfff) << 2) : base + (int64_t)imm9;
    float f = gfloat(at), g = f;
    if (s->role == R_SCALE) {
        pthread_mutex_lock(&lock);
        recall.object = c->x[19], recall.scale[0] = gfloat(at - 4), recall.scale[1] = f;
        pthread_mutex_unlock(&lock);
        return 0;
    }
    g = s->role == R_STICK ? load_stick(s, c, f) : s->role == R_SHARE ? load_share(s, c, f) : load_base(s, c, f);
    if (memcmp(&g, &f, 4) == 0) return 0;  // (the game's own value: its instruction)
    if (pre) c->x[n] = at;
    if (w & 0x04000000u) {
        vset(c, (int)t, g);
    } else {
        uint32_t bits;
        memcpy(&bits, &g, 4);
        c->x[t] = bits;
    }
    return 3;
}

// ---- the sites
static const struct { CamDirectSite at; int (*fn)(Cpu *); } hooks[] = {
    {{0x874cb4, 0xbd042289}, camera_input},
    {{0x874d7c, 0x6d40a3e9}, camera_activity},
    {{0x18e444, 0xf9400408}, orbit_begin},
    {{0x18ea34, 0xb9418a88}, orbit_state},
    {{0x18f108, 0xbd4047ec}, orbit_angles},
    {{0x1d59460, 0xb9004be8}, hand_input},
};
#define NHOOKS (sizeof hooks / sizeof *hooks)

const CamDirectSite *cam_direct_sites(uint32_t *count) {
    static CamDirectSite all[NHOOKS + NLOADS];
    for (uint32_t i = 0; i < NHOOKS; i++) all[i] = hooks[i].at;
    for (uint32_t i = 0; i < NLOADS; i++) all[NHOOKS + i] = (CamDirectSite){loads[i].offset, loads[i].word};
    *count = NHOOKS + NLOADS;
    return all;
}
int cam_direct_hook(Cpu *c, uint32_t i) { return i < NHOOKS ? hooks[i].fn(c) : load_hook(c, &loads[i - NHOOKS]); }

RT_ON_RESET(cam_direct_reset) {
    pthread_mutex_lock(&lock);
    memset(tracks, 0, sizeof tracks), memset(taken, 0, sizeof taken), memset(&recall, 0, sizeof recall);
    uint64_t g = sample.generation;
    sample = (Sample){.generation = g};
    drag_x = drag_y = 0;
    pthread_mutex_unlock(&lock);
    step_ns = hand_ns = 0, accepting = false, unhooked = 0, shake_side = 0;
}
