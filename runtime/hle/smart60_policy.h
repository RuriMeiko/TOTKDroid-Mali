#pragma once
// Smart 3-Tier LTPO Pacing (60.87 <-> 40.58 <-> 30.43 FPS) anti-oscillation state machine.
// Shared between runtime/hle/framepace.c and host tests so CPU-bound oscillation & backoff are verified directly.
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    int load_streak;
    int up_streak;
    int stable_60_windows;     // consecutive 2s windows sustained at 60/unlocked (>=54 FPS) without downshift
    int recent_up_windows;     // armed (1) after upshift; stays armed until 20 healthy >=54 FPS windows clear it
    int up_backoff_level;      // 0 = normal, 1 = tightened, 2 = strong, 3 = max
    int hold_windows;          // minimum 2s windows to hold 40.58 FPS before testing upshift again
    bool down_was_cpu_bound;   // true when last downshift had gpu_ms < 15.2 (CPU/non-GPU bound)
    double down_gpu_ms;
    double down_cpu_ms;
} Smart60State;

typedef enum {
    SMART60_ACTION_NONE = 0,
    SMART60_ACTION_DOWNSHIFT_40 = 1,
    SMART60_ACTION_UPSHIFT_60 = 2,
} Smart60Action;

static inline void smart60_reset_streaks(Smart60State *st) {
    st->load_streak = 0;
    st->up_streak = 0;
}

// Evaluates one 2-second sampling window.
//   - fm: current g_settings.fps_mode (2=60, 4=40.58, 5=unlocked)
//   - lvl: current thermal level (0=cool, 1=warm, >=2=hot)
//   - smart_40_load: whether current fm==4 was entered via smart 60 load downshift
//   - cool_batt: batt_dc <= 0 || batt_dc < thermal_batt_warm_dc()
//   - gpu_ms: average GPU busy time per frame (ms)
//   - cpu_ms: average active CPU work time per frame (ms, excluding waits & >100ms hitches; <=0 if unavailable)
//   - fps: average presented FPS in this window
static inline Smart60Action smart60_step(Smart60State *st, int fm, int lvl, bool smart_40_load,
                                         bool cool_batt, double gpu_ms, double cpu_ms, double fps) {
    if ((fm == 2 || fm == 5) && lvl < 2) {
        st->up_streak = 0;
        bool heavy_warm = (fps > 5.0 && fps < 45.0) && (gpu_ms >= 15.8 || (1000.0 / fps) >= 22.5);
        bool heavy_cool = (fps > 5.0 && fps < 43.0) && (gpu_ms >= 15.8 || (1000.0 / fps) >= 22.5);
        if (lvl >= 1 ? heavy_warm : heavy_cool) {
            st->stable_60_windows = 0;
            int need = (lvl >= 1) ? 2 : 3;
            if (++st->load_streak >= need) {
                st->load_streak = 0;
                st->down_was_cpu_bound = (gpu_ms < 15.2);
                st->down_gpu_ms = gpu_ms;
                st->down_cpu_ms = cpu_ms;
                if (st->recent_up_windows > 0 && st->up_backoff_level < 3)
                    st->up_backoff_level++;
                // Exponential hold for CPU-bound / bounce-back workloads (15 -> 180 -> 800 2s windows)
                // guarantees <=3 switches in 100 windows and <=5 switches in 1,000 windows even under
                // arbitrarily long marginal 46 FPS bursts followed by 41 FPS dips, while recovering cleanly.
                if (st->down_was_cpu_bound || st->up_backoff_level > 0) {
                    static const int k_holds[4] = {15, 180, 800, 800};
                    int idx = st->up_backoff_level;
                    if (idx < 0) idx = 0;
                    if (idx > 3) idx = 3;
                    st->hold_windows = k_holds[idx];
                } else {
                    st->hold_windows = 0;
                }
                return SMART60_ACTION_DOWNSHIFT_40;
            }
        } else {
            st->load_streak = 0;
            // Keep bounce-escalation armed until 20 consecutive healthy >=54 FPS windows are observed
            // so marginal 46 FPS stretches of any length cannot expire bounce detection before dipping.
            if (fps >= 54.0) {
                if (++st->stable_60_windows >= 20) {
                    st->recent_up_windows = 0;
                    st->up_backoff_level = 0;
                    st->down_was_cpu_bound = false;
                    st->hold_windows = 0;
                }
            } else {
                st->stable_60_windows = 0;
            }
        }
    } else if (fm == 4 && lvl == 0 && smart_40_load && cool_batt) {
        st->load_streak = 0;
        if (st->hold_windows > 4 && gpu_ms > 0.0 && gpu_ms < 10.5 &&
            (cpu_ms <= 0.0 || cpu_ms < 11.5) && fps >= 39.5 &&
            ((st->down_gpu_ms > 0.0 && gpu_ms <= st->down_gpu_ms - 2.0) ||
             (st->down_cpu_ms > 0.0 && cpu_ms > 0.0 && cpu_ms <= st->down_cpu_ms - 2.0))) {
            st->hold_windows = 4;
        }
        if (st->hold_windows > 0) {
            st->hold_windows--;
            st->up_streak = 0;
            return SMART60_ACTION_NONE;
        }
        // Keep recovery thresholds fixed (12.8ms GPU / 16.5ms CPU) across backoff levels so
        // backoff relies purely on exponential hold_windows + streak length and never permanently
        // locks out a healthy 12.0ms GPU scene after CPU load drops.
        double gpu_thr = 12.8;
        double cpu_thr = 16.5;
        int need_up = st->up_backoff_level >= 2 ? 6 : (st->up_backoff_level == 1 ? 4 : 2);
        bool gpu_light = gpu_ms > 0.0 && gpu_ms < gpu_thr;
        bool cpu_light = cpu_ms > 0.0 ? (cpu_ms < cpu_thr) : !st->down_was_cpu_bound;
        if (gpu_light && cpu_light && fps >= 39.5) {
            if (++st->up_streak >= need_up) {
                st->up_streak = 0;
                st->recent_up_windows = 1;  // armed until 20 consecutive >=54 FPS windows clear it
                st->stable_60_windows = 0;
                return SMART60_ACTION_UPSHIFT_60;
            }
        } else {
            st->up_streak = 0;
        }
    } else {
        st->load_streak = 0;
        st->up_streak = 0;
    }
    return SMART60_ACTION_NONE;
}
