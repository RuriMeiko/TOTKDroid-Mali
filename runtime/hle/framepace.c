// Frame rate for BOTW 1.8.2: 30, 60 or no limit (Video > Frame rate), and the game's clock the same at every one of
// them - from SavageWindRecomp (MIT, runtime/hle/framepace.c), which worked this out for its PC port of 1.8.2.
//
// How BOTW 1.8.2 keeps time (main module, canonical addresses):
//   - Its frame loop (sead GameFrameworkNx, 0x700101287c) asks for a present interval of 2 vsyncs (30 fps), 3 (20 fps)
//     after three slow frames in a row. The frame loop's own vsync wait (0x7000d811fc) only runs for the first frames
//     after start-up; the present keeps the pace.
//   - ksys::VFR (the instance at [0x7001d32010]) turns that interval into the game's time step: one "delta frame" is
//     1/30 s. Every frame VFR::updateInterval (0x7001409230) sets the interval ratio (interval / 2: 1.0 at 30 fps,
//     1.5 at 20 fps), and delta frame = ratio x the slowest active time multiplier (slow motion). About 1600 call
//     sites read it: the time of day, the Blood Moon timer, the Havok step, stamina, animation, AI.
//   - The paused game (pause menu, map: the state at 0x7001cb48a4 is 2, 0 while playing) updates VFR twice a frame.
// So the game already runs at any frame rate as long as VFR is told how long a frame really took. The runtime:
//   - paces the presents at the chosen rate on a steady grid (nvnQueuePresentTexture, framepace_period_ns), and skips
//     the frame loop's vsync wait (rt_frame_wait, tools/patches.py);
//   - tells VFR how long the frame really took (rt_vfr_update, inside updateInterval after the game set its ratio):
//     ratio = seconds x 30, changing by a few percent a frame at most, and whatever it gave more or less than the
//     real time is paid back over the next frames. The interval follows the frame rate averaged over ~20 frames (1
//     above ~43 fps, 2 below ~35, 3 below ~23). A step is 1/20 s at most: frames slower than that for long slow the
//     game down, as on the console, instead of taking steps big enough to break the physics;
//   - holds 30 fps in the menus (title screen, pause menu, map), the events (cutscenes, talks: some of their waits
//     count frames) and while a movie plays (movie.c);
//   - steps the controllers' hold counters by the frame's length (CONTROLLER_STEP).
// Switches:
//   LARECOMP_FPS=<n>             frame rate instead of the setting (0: no limit)
//   LARECOMP_FRAMEPACE=0         the game's own pacing and clock (its 30 / 20 fps, as before)
//   LARECOMP_MOVIE_FPS / LARECOMP_MENU_FPS / LARECOMP_EVENT_FPS=<n>  the frame rate there (default 30; 0: the chosen one)
//   LARECOMP_LOG_FRAMEPACE=<n>   every n clock updates: target, frame length, VFR ratio and interval
//   LARECOMP_NO_CONTROLLER_STEP=1  the controllers count presented frames (as the game does)
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "../platform.h"
#include "../settings.h"
#include "../framepace.h"

extern volatile int g_movie_playing;  // runtime/hle/movie.c: video decoders running

// a canonical address of 1.8.2's main (0x7000000000 + offset) where the guest window is
#define GA(a) ((uint64_t)(a) - 0x7000000000ull + GUEST_LO)
#define VF(T, base, off) (*(T *)(uintptr_t)((base) + (off)))
#define PAUSE_STATE GA(0x7001cb48a4ull)  // (u32: 0 playing, 2 in the pause menu or the map)

static int env_int(const char *name, int def) {
    const char *e = getenv(name);
    return e && *e ? atoi(e) : def;
}

bool framepace_on(void) {
    static int on = -1;
    if (on < 0) on = g_game_version == 182 && env_int("LARECOMP_FRAMEPACE", 1) != 0;
    return on;
}

// ------------------------------------------------------------------ the frame rate
// The menus: the game is paused (pause menu, map), or the title screen's menu is up (screen 1 in the UI screen
// manager [0x7001c05d88]: +0x28 count, +0x30 screens by id).
static bool in_menu(void) {
    if (*(uint32_t *)(uintptr_t)PAUSE_STATE) return true;
    uint64_t mgr = *(uint64_t *)(uintptr_t)*(uint64_t *)(uintptr_t)GA(0x7001c05d88ull);
    return mgr && VF(uint32_t, mgr, 0x28) > 1 && VF(uint64_t, mgr, 0x30) &&
           *(uint64_t *)(uintptr_t)(VF(uint64_t, mgr, 0x30) + 8);
}

// (widescreen.c: the HUD stays in place in the menus)
bool framepace_in_menu(void) { return g_game_version == 182 && in_menu(); }

// (widescreen.c) the title screen's menu is up - screen 1 in the UI screen manager, as in_menu - and the game isn't paused
bool framepace_on_title(void) {
    if (g_game_version != 182) return false;
    uint64_t holder = *(uint64_t *)(uintptr_t)GA(0x7001c05d88ull);
    uint64_t mgr = holder ? *(uint64_t *)(uintptr_t)holder : 0;
    bool on = mgr && !*(uint32_t *)(uintptr_t)PAUSE_STATE && VF(uint32_t, mgr, 0x28) > 1 && VF(uint64_t, mgr, 0x30) &&
              *(uint64_t *)(uintptr_t)(VF(uint64_t, mgr, 0x30) + 8);
    static int last = -1;
    if (getenv("LARECOMP_LOG_TITLE") && on != last) {
        last = on;
        LOG("[framepace] title screen %d (screens %u, menu %d)\n", on, mgr ? VF(uint32_t, mgr, 0x28) : 0, in_menu());
    }
    return on;
}

// An event is running: a cutscene, a talk, an item fanfare (ksys::evt::Manager [0x7001cd8db8]: its active event at
// +0x1d2b8). Some of their waits count frames: the new game's opening gave Link control 2 s early at 60 fps.
static bool in_event(void) {
    uint64_t evt = *(uint64_t *)(uintptr_t)GA(0x7001cd8db8ull);
    return evt && *(uint64_t *)(uintptr_t)(evt + 0x1d2b8);
}

int framepace_target(void) {
    static int forced = -2, movie = -2, menu = -2, event = -2;
    if (forced == -2) {
        forced = env_int("LARECOMP_FPS", -1);
        if (forced < 0) forced = env_int("LARECOMP_TARGET_FPS", -1);
    }
    if (movie == -2) movie = env_int("LARECOMP_MOVIE_FPS", 30);
    if (menu == -2) menu = env_int("LARECOMP_MENU_FPS", 30);
    if (event == -2) event = env_int("LARECOMP_EVENT_FPS", 30);
    // (Video > Frame rate: 30, 60; Auto is 60 here - the clock follows whatever the frames really take)
    int fps = forced >= 0 ? forced : g_settings.fps_mode == 1 ? 30 : g_settings.fps_mode == 3 ? 20 : 60;
    if (forced < 0 && g_settings.fps_mode == 4) {
        extern int vk_between_fps(void);
        fps = vk_between_fps();
    }
    if (movie > 0 && __atomic_load_n(&g_movie_playing, __ATOMIC_RELAXED) > 0 && (fps == 0 || fps > movie)) fps = movie;
    if (menu > 0 && (fps == 0 || fps > menu) && in_menu()) fps = menu;
    if (event > 0 && (fps == 0 || fps > event) && in_event()) fps = event;
    return fps;
}

// No limit still stops at 300 fps: shorter steps lose precision in the game's float clocks (the time of day, 0..360,
// takes 1/30 of a minute times the step each frame).
#define FPS_CEILING 300

uint64_t framepace_period_ns(void) {
    int fps = framepace_target();
    return 1000000000ull / (uint64_t)(fps > 0 ? fps : FPS_CEILING);
}

// The frame loop's vsync wait: the present keeps the pace instead (1: skipped; 0: the game's own wait).
int rt_frame_wait(void) { return framepace_on(); }

// ------------------------------------------------------------------ presents
// The controllers (sead::ControllerBase::updateDerivativeParams_, 0x7000d9d8a0) count how long each button has been
// held, in frames, by a step the game keeps at 1 (a float at 0x7001c4ba40, read there only): the runtime sets it to
// the frame's length in console frames, so holds last as long as on the console.
#define CONTROLLER_STEP GA(0x7001c4ba40ull)
static float g_step = 1;   // the last frame's length between presents, in console frames
static int g_grid_streak;  // presents in a row that kept the pace

void framepace_presented(uint64_t t, bool on_grid) {
    if (!framepace_on()) return;
    static uint64_t prev;
    static double smooth;
    double s = prev && t > prev ? (t - prev) / 1e9 : 1.0 / 30;
    prev = t;
    if (s > 0.25) s = 0.25;
    smooth = smooth > 0 ? smooth + (s - smooth) * 0.25 : s;
    float step = (float)((on_grid ? s : smooth) * 30);
    g_step = step < 0.1f ? 0.1f : step > 1.5f ? 1.5f : step;
    g_grid_streak = on_grid ? g_grid_streak + 1 : 0;
    static int fixed = -1;
    if (fixed < 0) fixed = env_int("LARECOMP_NO_CONTROLLER_STEP", 0);
    if (!fixed) *(float *)(uintptr_t)CONTROLLER_STEP = g_step;
}

// ------------------------------------------------------------------ the game's clock (ksys::VFR)
// VFR fields (1.8.2; the layout of zeldaret's ksys::VFR): +0x28 interval changed, +0x29 interval override on,
// +0x30 new interval ratio, +0x34 interval, +0x3c interval ratio.
#define VFR_CHANGED 0x28
#define VFR_OVERRIDE 0x29
#define VFR_NEW_RATIO 0x30
#define VFR_INTERVAL 0x34
#define VFR_RATIO 0x3c

void rt_vfr_update(uint64_t vfr) {
    if (!framepace_on()) return;
    static uint64_t last_t;
    static double real, given;  // seconds of real time and of game time handed out (only their gap matters)
    static double smooth;       // seconds between updates, averaged over about 20
    static double last_step;    // the step handed out last, seconds (0: none yet)
    static int last_target = -1;
    static double slow = 1;     // the step in console frames, averaged over about 20 (the interval follows it)
    static uint32_t last_iv;
    static int log_every = -1;
    static uint64_t nframe;
    if (log_every < 0) log_every = env_int("LARECOMP_LOG_FRAMEPACE", 0);
    uint64_t now = plat_now_ns();
    double s = last_t && now > last_t ? (now - last_t) / 1e9 : 1.0 / 30;
    last_t = now;
    float ratio;
    bool paused = *(uint32_t *)(uintptr_t)PAUSE_STATE != 0;
    if (paused) {
        // paused (it updates twice a frame): the frame's length between presents, nothing owed
        ratio = g_step;
        real = given = 0;
        last_target = -1;
    } else {
        if (s > 0.25) s = 0.25;  // (a load: not owed)
        double period = framepace_period_ns() / 1e9;
        int target = framepace_target();
        if (target != last_target) smooth = period, last_step = 0;  // (a new pace: start from it)
        last_target = target;
        smooth += (s - smooth) * 0.05;
        real += s;
        // The step changes slowly: the game reads some deltas a frame late, and a step that jumps between frames
        // moves the camera and Link apart. One period once the presents have kept the pace for half a second, else
        // the average of ~20 frames; plus a fiftieth of what is owed; and at most 3% away from the last step.
        double step = (g_grid_streak >= 30 ? period : smooth) + (real - given) * 0.02;
        if (last_step > 0 && step > last_step * 1.03) step = last_step * 1.03;
        if (last_step > 0 && step < last_step * 0.97) step = last_step * 0.97;
        if (step < 1.0 / FPS_CEILING) step = 1.0 / FPS_CEILING;
        if (step > 0.05) step = 0.05;
        last_step = step;
        ratio = (float)(step * 30);
    }
    bool held = VF(uint8_t, vfr, VFR_OVERRIDE) && ratio > 1;  // (stage loading: the game asks for single steps)
    if (held) ratio = 1;
    if (!paused) {
        given += ratio / 30.0;
        if (held || fabs(real - given) > 0.25) real = given;  // (nothing owed for a deliberate slow down)
    }
    // The interval switches some of the game's code between its 60 fps and 30 fps ways: only on a lasting change of
    // the frame rate, never back and forth from one frame to the next.
    slow += (ratio - slow) * 0.05;
    static uint32_t iv = 2;
    if (iv == 1 && slow > 0.85) iv = 2;
    else if (iv == 2 && slow < 0.7) iv = 1;
    else if (iv == 2 && slow > 1.3) iv = 3;
    else if (iv == 3 && slow < 1.15) iv = 2;
    VF(float, vfr, VFR_RATIO) = ratio;
    VF(float, vfr, VFR_NEW_RATIO) = ratio;
    VF(uint32_t, vfr, VFR_INTERVAL) = iv;
    VF(uint8_t, vfr, VFR_CHANGED) = last_iv && iv != last_iv;
    last_iv = iv;
    if (log_every > 0 && nframe++ % (uint64_t)log_every == 0)
        LOG("[framepace] target %d fps, %.2f ms since the last update (avg %.2f), ratio %.3f, interval %u, owed "
            "%.2f ms%s%s\n", framepace_target(), s * 1e3, smooth * 1e3, ratio, iv, (real - given) * 1e3,
            paused ? ", paused" : "", g_movie_playing > 0 ? ", movie" : "");
}

// ---- thermal cap (after BOTWRecompAndroid's 0.4.1 / totk-android's thermal_step): at 45 / 60 fps the phone heats
// until Android lowers its clocks (a Mali-G925 reached 80-90 C in 2.5 minutes at 45 fps), and the frame rate then
// wanders; held at 30 it runs steadier, cooler and on less power. Android's own reading once a second
// (platform/android.c nativeDeviceStats): thermal status at THERMAL_AT or worse (default MODERATE, 2 - ColorOS reports
// it at a ~43 C skin) or the 10 s headroom forecast at 0.95 or more -> the frame rate setting held at 30; back after 30
// readings in a row below both (status under the line, headroom under 0.85). Only from the 60 and 45 fps modes. The
// player's choice stays the one saved (settings.c: framepace_user_fps_mode). LARECOMP_THERMAL_CAP=0: off;
// LARECOMP_THERMAL_AT=<n>: another status line.
static volatile int g_thermal_hot;     // (1: capped now)
static volatile int g_thermal_level;   // (0: cool, 1: warm proactive backoff, 2: hot cap)
static volatile int g_smart_40_load;   // (1: stepped 60/unlocked -> 40.58 fps due to heavy scene load while cool)
static int g_gpu_sat_req;              // (atomic latch from render thread when Mode 4 is GPU-saturated while warm)
static double g_gpu_sat_ms, g_gpu_sat_fps;
static int g_smart40_down_req, g_smart40_up_req;  // (atomic latches for 60 <-> 40 LTPO scene-load tiering)
static double g_smart40_down_ms, g_smart40_down_fps, g_smart40_up_ms, g_smart40_up_fps;
static int g_thermal_saved = -1;       // (the player's mode while capped)
static int g_thermal_applied = -1;     // (the mode applied by the thermal cap)

static bool thermal_cap_on(void) {
    static int on = -1;
    if (on < 0) on = !getenv("LARECOMP_THERMAL_CAP") || atoi(getenv("LARECOMP_THERMAL_CAP")) != 0;
    return on != 0;
}
static bool thermal_step_on(void) {
    static int step_mode = -1;
    if (step_mode < 0) {
#ifdef __ANDROID__
        enum { THERMAL_STEP_DEF = 1 };
#else
        enum { THERMAL_STEP_DEF = 0 };
#endif
        const char *sm = getenv("LARECOMP_THERMAL_STEP");
        step_mode = sm && *sm ? atoi(sm) != 0 : THERMAL_STEP_DEF;
    }
    return step_mode != 0;
}
static bool smart_60_on(void) {
    static int s60 = -1;
    if (s60 < 0) s60 = env_flag("LARECOMP_SMART_60_PACE", true);
    return s60 != 0 && thermal_cap_on() && thermal_step_on();
}
static int thermal_batt_warm_dc(void) {
    static int batt_warm_at = -1;
    if (batt_warm_at < 0)
        batt_warm_at = getenv("LARECOMP_THERMAL_BATT_WARM_DC") ? atoi(getenv("LARECOMP_THERMAL_BATT_WARM_DC")) : 376;
    return batt_warm_at;
}
int framepace_user_fps_mode(void) {
    return g_thermal_hot && g_thermal_saved >= 0 && g_settings.fps_mode == g_thermal_applied ? g_thermal_saved : g_settings.fps_mode;
}
bool framepace_thermal_capped(void) { return g_thermal_hot && g_thermal_saved >= 0; }
int framepace_thermal_level(void) { return __atomic_load_n(&g_thermal_level, __ATOMIC_RELAXED); }
// ---- thermal resolution steps: hold the phone at ColorOS's status 1 (light) at most, at 40 fps. Before the frame
// rate goes to 30 (level 2 above) the scene's resolution comes down a notch - each a quarter of the Switch's docked
// scene off both axes (output_scale.c: 1.5 x 1.25 -> 1.25 x 1 -> 1 x 1, whole quarters, no brick seams): about a third
// of the GPU's pixels a notch, so the clocks Android would have taken it lowers itself, and the frame rate stays. Down a
// notch after 3 readings (~3 s) at status 2 or more or a 10 s headroom forecast of HR_DOWN (0.72) or more; up again
// after 60 readings in a row at status 0 under HR_UP (0.55), at most once a minute (each change reallocates the
// scene's targets: a short hitch). LARECOMP_THERMAL_RES=0: off; LARECOMP_THERMAL_RES_HR=<down>,<up>.
static volatile int g_res_notch;
static volatile int g_low_fps_hot;
int framepace_res_notch(void) { return __atomic_load_n(&g_res_notch, __ATOMIC_RELAXED); }
static void thermal_res_sample(int thermal, float headroom) {
    static int on = -1, down, up;
    static float hr_down = 0.82f, hr_up = 0.60f;
    static uint64_t last_change;
    if (on < 0) {
        on = env_flag("LARECOMP_THERMAL_RES", false);  // opt-in: keep crisp scene res by default
        const char *e = getenv("LARECOMP_THERMAL_RES_HR");
        if (e) sscanf(e, "%f%*[,:]%f", &hr_down, &hr_up);
    }
    if (!on || thermal < 0) return;
    int lvl = __atomic_load_n(&g_thermal_level, __ATOMIC_RELAXED);
#ifdef __ANDROID__
    int batt_dc = plat_batt_deci_c();
#else
    int batt_dc = 0;
#endif
    bool have_hr = headroom >= 0.0f;
    bool hotter = (lvl >= 2) && (thermal >= 3 || (batt_dc >= 404) || lvl >= 3);
    bool cooler = (lvl < 2) && (thermal >= 0 && thermal <= 1) && (batt_dc <= 0 || batt_dc <= 386) && (!have_hr || headroom < hr_up);
    down = hotter ? down + 1 : 0;
    up = cooler ? up + 1 : 0;
    uint64_t now = plat_now_ns();
    int n = g_res_notch;
    int max_n = (lvl >= 3 && (thermal >= 3 || batt_dc >= 418)) ? 2 : 1;
    if (down >= 5 && n < max_n && (!last_change || now - last_change > 20000000000ull)) n++;
    else if (up >= 45 && n > 0 && now - last_change > 60000000000ull) n--;
    else return;
    LOG("[framepace] thermal resolution notch %d -> %d (lvl %d, status %d, headroom %.2f, batt %.1fC)\n",
        g_res_notch, n, lvl, thermal, headroom, batt_dc / 10.0f);
    __atomic_store_n(&g_res_notch, n, __ATOMIC_RELAXED);
    last_change = now, down = up = 0;
}

void framepace_thermal_sample(int thermal, float headroom) {
    static int at = -1, warm_at = -1, no30 = -1, cool_need = -1;
    static float warm_hr = -1, hot_hr = -1;
    if (at < 0) {
        at = getenv("LARECOMP_THERMAL_AT") ? atoi(getenv("LARECOMP_THERMAL_AT")) : 2;
        warm_at = getenv("LARECOMP_THERMAL_WARM_AT") ? atoi(getenv("LARECOMP_THERMAL_WARM_AT")) : 1;
        const char *wh = getenv("LARECOMP_THERMAL_WARM_HR");
        warm_hr = wh && *wh ? (float)atof(wh) : 0.75f;
        const char *hh = getenv("LARECOMP_THERMAL_HOT_HR");
        hot_hr = hh && *hh ? (float)atof(hh) : 0.88f;
        no30 = (getenv("LARECOMP_THERMAL_NO30") && atoi(getenv("LARECOMP_THERMAL_NO30")) != 0) ||
               (getenv("LARECOMP_NO_THERMAL_30") && atoi(getenv("LARECOMP_NO_THERMAL_30")) != 0);
        cool_need = getenv("LARECOMP_THERMAL_COOL_N") ? atoi(getenv("LARECOMP_THERMAL_COOL_N")) : 20;
        if (cool_need < 1) cool_need = 1;
    }
    bool on = thermal_cap_on();
    bool step_mode = thermal_step_on();
    if (!on) { thermal_res_sample(thermal, headroom); return; }
    static uint64_t last_ns;
    static int cool;
    uint64_t now = plat_now_ns();
    if (last_ns && now - last_ns > 2000000000ull) cool = 0;
    last_ns = now;
    if (g_thermal_hot && g_settings.fps_mode != g_thermal_applied) {
        // The player picked another frame rate in the menu while capped: don't clobber it later.
        g_thermal_hot = 0;
        g_thermal_saved = -1;
        g_thermal_applied = -1;
        __atomic_store_n(&g_smart_40_load, 0, __ATOMIC_RELAXED);
        cool = 0;
    }
    {   // (every 30 readings: what Android says, to tune the line - android/autotest.sh logs)
        static unsigned n;
        if (n++ % 30 == 0) {
#ifdef __ANDROID__
            LOG("[thermal] status %d, headroom %.2f, batt %.1fC, lvl %d%s\n", thermal, headroom,
                plat_batt_deci_c() / 10.0f, g_thermal_level, g_thermal_hot ? ", capped" : "");
#else
            LOG("[thermal] status %d, headroom %.2f, lvl %d%s\n", thermal, headroom, g_thermal_level,
                g_thermal_hot ? ", capped" : "");
#endif
        }
    }
    bool have_hr = headroom >= 0.0f;
    int sev_at = at > 3 ? at : 3;
    if (!step_mode) {
        // On Android 12+ where headroom is available, USB charging can report status 2 (MODERATE) while
        // real SoC headroom is ~0.45-0.55; require headroom >= 0.88 (or status >= 3 SEVERE) to cap to 30 fps.
        bool hot = (thermal >= sev_at) || (have_hr ? (headroom >= hot_hr || (thermal >= at && headroom >= 0.85f)) : (thermal >= at));
        bool cold = (thermal >= 0 && thermal < sev_at) && (have_hr ? (headroom < 0.80f) : (thermal < at));
        if (hot) {
            cool = 0;
            __atomic_store_n(&g_thermal_level, 2, __ATOMIC_RELAXED);
            if (!g_thermal_hot && (g_settings.fps_mode == 2 || g_settings.fps_mode == 4)) {
                g_thermal_saved = g_settings.fps_mode;
                g_settings.fps_mode = 1;
                g_thermal_applied = 1;
                g_thermal_hot = 1;
                LOG("[framepace] the phone is hot (thermal status %d, headroom %.2f): 30 fps until it cools\n", thermal, headroom);
            }
        } else if (cold && g_thermal_hot && ++cool >= 30) {
            if (g_settings.fps_mode == 1 && g_thermal_saved >= 0) g_settings.fps_mode = g_thermal_saved;  // (unless changed meanwhile)
            g_thermal_hot = 0, cool = 0, g_thermal_saved = -1, g_thermal_applied = -1;
            __atomic_store_n(&g_thermal_level, 0, __ATOMIC_RELAXED);
            LOG("[framepace] the phone has cooled (thermal status %d, headroom %.2f): the chosen frame rate again\n", thermal, headroom);
        } else if (cold && !g_thermal_hot) {
            __atomic_store_n(&g_thermal_level, 0, __ATOMIC_RELAXED);
        }
        thermal_res_sample(thermal, headroom);
        return;
    }

    // Proactive multi-step governor (LARECOMP_THERMAL_STEP=1):
    //   level 0 (cool): full performance (user fps_mode, full ADPF/X925)
    //   level 1 (warm): headroom >= 0.75 (or status >= warm_at / batt >= 38.3 C) -> 40/45 (mode 4) + ADPF backoff
    //   level 2 (hot):  thermal >= 2 or batt >= 39.0 C or sustained Mode 4 <35 fps saturation while warm -> step down 40.6 -> 30.4 fps
    //   level 3 (survival): sustained heat >= 41.6 C or ColorOS <22 fps clamp -> 30 fps cruise
    static int hot_streak, hot3_streak, hot_need = -1, batt_hot_at = -1, batt_cool_at = -1;
    if (hot_need < 0) {
        hot_need = getenv("LARECOMP_THERMAL_HOT_N") ? atoi(getenv("LARECOMP_THERMAL_HOT_N")) : 3;
        if (hot_need < 1) hot_need = 1;
        batt_hot_at = getenv("LARECOMP_THERMAL_BATT_HOT_DC") ? atoi(getenv("LARECOMP_THERMAL_BATT_HOT_DC")) : 385;
        batt_cool_at = getenv("LARECOMP_THERMAL_BATT_COOL_DC") ? atoi(getenv("LARECOMP_THERMAL_BATT_COOL_DC")) : 370;
    }
    int batt_warm_at = thermal_batt_warm_dc();
#ifdef __ANDROID__
    int batt_dc = plat_batt_deci_c();
#else
    int batt_dc = 0;
#endif
    bool status_hot = (thermal >= at) && (batt_dc <= 0 || batt_dc >= batt_cool_at || (have_hr && headroom >= 0.70f));
    bool skin_cliff = status_hot || (batt_dc > 0 && batt_dc >= batt_hot_at);
    hot_streak = skin_cliff ? (hot_streak < 1000 ? hot_streak + 1 : hot_streak) : 0;
    bool hr_hot  = have_hr && thermal >= 1 && headroom >= hot_hr;
    bool hr_warm = have_hr && thermal >= 1 && headroom >= warm_hr;
    bool gpu_sat = __atomic_exchange_n(&g_gpu_sat_req, 0, __ATOMIC_ACQ_REL) != 0;
    bool low_fps_hot = __atomic_exchange_n(&g_low_fps_hot, 0, __ATOMIC_ACQ_REL) != 0;
    bool smart40_down = __atomic_exchange_n(&g_smart40_down_req, 0, __ATOMIC_ACQ_REL) != 0;
    bool smart40_up = __atomic_exchange_n(&g_smart40_up_req, 0, __ATOMIC_ACQ_REL) != 0;
    int lvl = __atomic_load_n(&g_thermal_level, __ATOMIC_RELAXED);
    bool crit3 = (thermal >= 3) || (batt_dc > 0 && batt_dc >= 416) || (have_hr && thermal >= 2 && headroom >= 0.94f) || low_fps_hot;
    hot3_streak = crit3 ? (hot3_streak < 1000 ? hot3_streak + 1 : hot3_streak) : 0;
    bool hot3 = low_fps_hot || (lvl >= 2 && hot3_streak >= 5) || (batt_dc >= 425 && hot3_streak >= 3);
    bool hot2 = (thermal >= sev_at) || hr_hot || (hot_streak >= hot_need) || gpu_sat;
    bool warm1 = (thermal >= warm_at) || hr_warm || (batt_dc > 0 && batt_dc >= batt_warm_at);
    bool batt_ok = batt_dc <= 0 || batt_dc <= batt_cool_at;
    bool cool3 = (thermal >= 0 && thermal < 3) && (batt_dc <= 0 || batt_dc <= 402) && (!have_hr || headroom < 0.85f);
    bool cool1 = (thermal >= 0 && thermal < at) && batt_ok && (thermal == 0 || !have_hr || headroom < hot_hr - 0.08f);
    bool cool0 = (thermal == 0) && batt_ok;

    if (hot3) {
        cool = 0;
        __atomic_store_n(&g_smart_40_load, 0, __ATOMIC_RELAXED);
        if (lvl < 3) {
            __atomic_store_n(&g_thermal_level, 3, __ATOMIC_RELAXED);
            if (!no30 && (g_settings.fps_mode == 0 || g_settings.fps_mode == 2 || g_settings.fps_mode == 4 ||
                          g_settings.fps_mode == 5)) {
                if (!g_thermal_hot) g_thermal_saved = g_settings.fps_mode;
                __atomic_store_n(&g_settings.fps_mode, 1, __ATOMIC_RELAXED);
                g_thermal_applied = 1;
                g_thermal_hot = 1;
            }
            LOG("[framepace] thermal step 3 (long-session survival: status %d, headroom %.2f, batt %.1fC): 30 fps cruise\n",
                thermal, headroom, batt_dc / 10.0f);
        }
    } else if (lvl == 3) {
        if (cool3 && ++cool >= cool_need) {
            cool = 0;
            __atomic_store_n(&g_thermal_level, 2, __ATOMIC_RELAXED);
            LOG("[framepace] thermal step 3 -> 2 (status %d, headroom %.2f, batt %.1fC): 30 fps\n",
                thermal, headroom, batt_dc / 10.0f);
        } else if (!cool3) {
            cool = 0;
        }
    } else if (hot2) {
        cool = 0;
        __atomic_store_n(&g_smart_40_load, 0, __ATOMIC_RELAXED);
        if (lvl < 2) {
            __atomic_store_n(&g_thermal_level, 2, __ATOMIC_RELAXED);
            if (!no30 && (g_settings.fps_mode == 0 || g_settings.fps_mode == 2 || g_settings.fps_mode == 4 ||
                          g_settings.fps_mode == 5)) {
                if (!g_thermal_hot) g_thermal_saved = g_settings.fps_mode;
                __atomic_store_n(&g_settings.fps_mode, 1, __ATOMIC_RELAXED);
                g_thermal_applied = 1;
                g_thermal_hot = 1;
                if (gpu_sat)
                    LOG("[framepace] thermal step 2 (saturated %.1f ms/f gpu, %.1f fps, status %d, batt %.1fC): 30 fps\n",
                        g_gpu_sat_ms, g_gpu_sat_fps, thermal, batt_dc / 10.0f);
                else
                    LOG("[framepace] thermal step 2 (status %d, headroom %.2f, batt %.1fC): 30 fps\n",
                        thermal, headroom, batt_dc / 10.0f);
            } else {
                LOG("[framepace] thermal step 2 (status %d, headroom %.2f, batt %.1fC): CPU/ADPF backoff (keeping mode %d)\n",
                    thermal, headroom, batt_dc / 10.0f, g_settings.fps_mode);
            }
        }
    } else if (warm1) {
        if (lvl == 2 && cool1 && ++cool >= cool_need) {
            cool = 0;
            __atomic_store_n(&g_thermal_level, 1, __ATOMIC_RELAXED);
            __atomic_store_n(&g_smart_40_load, 0, __ATOMIC_RELAXED);
            if (g_thermal_hot && g_thermal_applied == 1) {
                if (g_thermal_saved == 4) {
                    __atomic_store_n(&g_settings.fps_mode, 4, __ATOMIC_RELAXED);
                    g_thermal_hot = 0;
                    g_thermal_saved = -1;
                    g_thermal_applied = -1;
                } else {
                    __atomic_store_n(&g_settings.fps_mode, 4, __ATOMIC_RELAXED);
                    g_thermal_applied = 4;
                }
            }
            LOG("[framepace] thermal step 2 -> 1 (status %d, headroom %.2f): 40/45 fps\n", thermal, headroom);
        } else if (lvl == 0) {
            cool = 0;
            __atomic_store_n(&g_thermal_level, 1, __ATOMIC_RELAXED);
            if (!g_thermal_hot && (g_settings.fps_mode == 0 || g_settings.fps_mode == 2 || g_settings.fps_mode == 5)) {
                g_thermal_saved = g_settings.fps_mode;
                __atomic_store_n(&g_settings.fps_mode, 4, __ATOMIC_RELAXED);
                g_thermal_applied = 4;
                g_thermal_hot = 1;
                __atomic_store_n(&g_smart_40_load, 0, __ATOMIC_RELAXED);
                LOG("[framepace] thermal step 1 (status %d, headroom %.2f): proactive 40/45 fps\n", thermal, headroom);
            } else {
                __atomic_store_n(&g_smart_40_load, 0, __ATOMIC_RELAXED);
                LOG("[framepace] thermal step 1 (status %d, headroom %.2f): proactive CPU/ADPF backoff\n", thermal, headroom);
            }
        } else if (lvl == 2 && !cool1) {
            cool = 0;
        } else if (lvl == 1 && smart40_down && !g_thermal_hot && (g_settings.fps_mode == 2 || g_settings.fps_mode == 5)) {
            g_thermal_saved = g_settings.fps_mode;
            __atomic_store_n(&g_settings.fps_mode, 4, __ATOMIC_RELAXED);
            g_thermal_applied = 4;
            g_thermal_hot = 1;
            __atomic_store_n(&g_smart_40_load, 0, __ATOMIC_RELAXED);
            LOG("[framepace] smart 3-tier pace (warm load %.1f ms/f gpu, %.1f fps, lvl 1): 40.58 fps LTPO\n",
                g_smart40_down_ms, g_smart40_down_fps);
        }
    } else if (lvl > 0 && cool0 && ++cool >= cool_need) {
        cool = 0;
        if (lvl == 2 && !cool1) { thermal_res_sample(thermal, headroom); return; }
        __atomic_store_n(&g_thermal_level, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&g_smart_40_load, 0, __ATOMIC_RELAXED);
        if (g_thermal_hot && g_thermal_saved >= 0 && g_settings.fps_mode == g_thermal_applied)
            __atomic_store_n(&g_settings.fps_mode, g_thermal_saved, __ATOMIC_RELAXED);
        g_thermal_hot = 0;
        g_thermal_saved = -1;
        g_thermal_applied = -1;
        LOG("[framepace] thermal step -> 0 cooled (status %d, headroom %.2f): full pace\n", thermal, headroom);
    } else if (lvl > 0 && !cool0) {
        cool = 0;
    } else if (lvl == 0) {
        if (smart40_down && !g_thermal_hot && (g_settings.fps_mode == 2 || g_settings.fps_mode == 5)) {
            g_thermal_saved = g_settings.fps_mode;
            __atomic_store_n(&g_settings.fps_mode, 4, __ATOMIC_RELAXED);
            g_thermal_applied = 4;
            g_thermal_hot = 1;
            __atomic_store_n(&g_smart_40_load, 1, __ATOMIC_RELAXED);
            LOG("[framepace] smart 3-tier pace (heavy scene %.1f ms/f gpu, %.1f fps): 40.58 fps LTPO\n",
                g_smart40_down_ms, g_smart40_down_fps);
        } else if (smart40_up && __atomic_load_n(&g_smart_40_load, __ATOMIC_RELAXED)) {
            if (g_thermal_hot && g_thermal_applied == 4 && g_settings.fps_mode == 4 && g_thermal_saved >= 0)
                __atomic_store_n(&g_settings.fps_mode, g_thermal_saved, __ATOMIC_RELAXED);
            int restored = g_settings.fps_mode;
            g_thermal_hot = 0;
            g_thermal_saved = -1;
            g_thermal_applied = -1;
            __atomic_store_n(&g_smart_40_load, 0, __ATOMIC_RELAXED);
            LOG("[framepace] smart 3-tier pace (light scene %.1f ms/f gpu, %.1f fps, cool): %s\n",
                g_smart40_up_ms, g_smart40_up_fps, restored == 5 ? "unlocked" : "60.87 fps");
        }
    }
    thermal_res_sample(thermal, headroom);
}

// Secondary thermal safety net when OEM Game Mode hides HAL thermal status (status == 0 up to 53C SKIN) and
// BatteryManager lags behind SOC rise (30-33C bat while SOC hits 91C): if Mode 4 (40 FPS) is CPU- or
// GPU-saturated (FPS < 35 with gpu >= 22 ms/f or frame time >= 28.5 ms) for 3 consecutive 2s windows (~6s),
// cleanly step down to 30.43 FPS before ADPF slams X925 clocks; if already at lvl == 2 and FPS falls below 22,
// escalate to lvl 3 survival mode (30 fps cruise + 1.0x res). Also manages Smart 3-Tier LTPO Pacing
// (60.87 <-> 40.58 <-> 30.43 FPS) when user selects 60 FPS (fm == 2) or Unlocked (fm == 5).
// LARECOMP_GPU_SAT_STEP=0 / LARECOMP_SMART_60_PACE=0 / LARECOMP_THERMAL_STEP=0: off.
void framepace_gpu_sat_sample(double gpu_ms_per_frame, double fps) {
    static int on = -1, sat_batt_dc = -1, streak, low_streak, load_streak, up_streak;
    if (on < 0) {
        on = !getenv("LARECOMP_GPU_SAT_STEP") || atoi(getenv("LARECOMP_GPU_SAT_STEP")) != 0;
        const char *be = getenv("LARECOMP_GPU_SAT_BATT_DC");
        sat_batt_dc = be && *be ? atoi(be) : 365;
    }
    if (!on || !thermal_cap_on() || !thermal_step_on()) {
        streak = low_streak = load_streak = up_streak = 0;
        return;
    }
    int fm = __atomic_load_n(&g_settings.fps_mode, __ATOMIC_RELAXED);
    int lvl = __atomic_load_n(&g_thermal_level, __ATOMIC_RELAXED);
#ifdef __ANDROID__
    int batt_dc = plat_batt_deci_c();
#else
    int batt_dc = 0;
#endif
    if (lvl == 2 && fps > 3.0 && fps < 22.0 && (batt_dc <= 0 || batt_dc >= 400)) {
        if (++low_streak >= 3) {
            low_streak = 0;
            __atomic_store_n(&g_low_fps_hot, 1, __ATOMIC_RELEASE);
        }
    } else {
        low_streak = 0;
    }
    extern bool rt_in_cutscene(void);
    extern int g_present_interval;
    if (rt_in_cutscene() || __atomic_load_n(&g_present_interval, __ATOMIC_RELAXED) >= 2 ||
        __atomic_load_n(&g_movie_playing, __ATOMIC_RELAXED) > 0) {
        streak = load_streak = up_streak = 0;
        return;
    }
    if (smart_60_on()) {
        if ((fm == 2 || fm == 5) && lvl < 2) {
            up_streak = 0;
            bool heavy_warm = (fps > 5.0 && fps < 45.0) && (gpu_ms_per_frame >= 15.8 || (1000.0 / fps) >= 22.5);
            bool heavy_cool = (fps > 5.0 && fps < 43.0) && (gpu_ms_per_frame >= 15.8 || (1000.0 / fps) >= 22.5);
            if (lvl >= 1 ? heavy_warm : heavy_cool) {
                int need = (lvl >= 1) ? 2 : 3;
                if (++load_streak >= need) {
                    load_streak = 0;
                    g_smart40_down_ms = gpu_ms_per_frame;
                    g_smart40_down_fps = fps;
                    __atomic_store_n(&g_smart40_down_req, 1, __ATOMIC_RELEASE);
                }
            } else {
                load_streak = 0;
            }
        } else if (fm == 4 && lvl == 0 && __atomic_load_n(&g_smart_40_load, __ATOMIC_RELAXED) &&
                   (batt_dc <= 0 || batt_dc < thermal_batt_warm_dc())) {
            load_streak = 0;
            if (gpu_ms_per_frame > 0.0 && gpu_ms_per_frame < 12.8 && fps >= 39.5) {
                if (++up_streak >= 2) {
                    up_streak = 0;
                    g_smart40_up_ms = gpu_ms_per_frame;
                    g_smart40_up_fps = fps;
                    __atomic_store_n(&g_smart40_up_req, 1, __ATOMIC_RELEASE);
                }
            } else {
                up_streak = 0;
            }
        } else {
            load_streak = up_streak = 0;
        }
    } else {
        load_streak = up_streak = 0;
    }
    if (fm != 4 || lvl >= 2 || (batt_dc > 0 ? batt_dc < sat_batt_dc : lvl < 1)) {
        streak = 0;
        return;
    }
    bool saturated = (fps > 5.0 && fps < 35.0) && (gpu_ms_per_frame >= 22.0 || (1000.0 / fps) >= 28.5);
    if (saturated) {
        if (++streak >= 3) {
            streak = 0;
            g_gpu_sat_ms = gpu_ms_per_frame;
            g_gpu_sat_fps = fps;
            __atomic_store_n(&g_gpu_sat_req, 1, __ATOMIC_RELEASE);
        }
    } else {
        streak = 0;
    }
}
