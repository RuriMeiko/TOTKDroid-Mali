#pragma once
// Pure closed-loop ADPF target-duration controller for 30.43 fps (32.87 ms period) Native 30 and 2x FG modes.
// Kept dependency-free so both runtime/platform/android.c and host ASan/UBSan unit tests run the exact same logic.
//
// Physics rationale (measured on OPPO Find X8 Dimensity 9400 / Mali-G925):
// - Fixed 23.0 ms target on a 32.87 ms frame caused actual > target on every 24 ms Lookout Landing frame, pinning
//   Mali-G925 & Cortex-X4 at max OPP (7.0-10.55 W) -> SKIN 44.8 C in 55s -> ColorOS Stage 10 hard 2.6 W clamp (14 FPS).
// - Fixed 29.5 ms target starved clocks on heavy 5,000-draw Lookout Landing frames (ren 28.96 ms, dipping to 22-26 FPS).
// - Closed-loop cruise at 26.5-28.0 ms leaves 4.9-6.4 ms real headroom inside 32.87 ms while letting CPU/GPU run at
//   mid-OPP (~3.5-5.0 W) during normal frames, and instantaneously tightens toward 23.0 ms ONLY when actual/EMA frame
//   work approaches the 32.87 ms deadline (with a thermal safety floor at tl>=3 / hot chassis to prevent SOC runaway).
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    float ema_ms;
    int tgt_us;
    uint32_t relax_ticks;
} AdpfFm1AutoState;

static inline int adpf_fm1_auto_target_us(AdpfFm1AutoState *st, float cur_ms, bool fg_hr,
                                          int tl, int hm, int bt) {
    if (cur_ms < 0.0f) cur_ms = 0.0f;
    if (cur_ms > 80.0f) cur_ms = 80.0f;

    // Fast attack (~3 frames) on load spikes, smooth release (~16 frames) on recovery.
    if (st->ema_ms <= 0.0f) st->ema_ms = cur_ms;
    else if (cur_ms > st->ema_ms) st->ema_ms = st->ema_ms * 0.70f + cur_ms * 0.30f;
    else st->ema_ms = st->ema_ms * 0.94f + cur_ms * 0.06f;

    // Thermal-safe cruise target calibrated by silicon A/B on OPPO Find X8's ~4.5 W passive ceiling (ColorOS horae
    // Stage 10 triggers a hard 2.6 W / 15 FPS clamp at SKIN ~44.8 C):
    // - cool (tl<=1 && bt<390): v100d_real_fg60_novid proved 25.0/25.5 ms cruise + 23.0 ms attack holds 29.88/30.40 p50
    //   -> 59.11/59.85 p50 FG across all 7 zones while staying status 0 (BAT 34.2->37.5 C, SKIN <= 44.25 C).
    // - warm (tl==2 || bt>=390): v100c_fg60_novid proved 26.5/27.5 ms cruise + 24.5 ms attack holds SKIN <= 44.66 C
    //   (BAT +0.2 C, 29.47/30.25 p50 fps) even while AC charging; nudging warm to 23.5 ms (v100d) crossed 45.18 C Stage 10.
    // - hot (tl>=3 || hm>=750 || bt>=405): 27.5/29.5 ms cruise + 25.5/26.5 ms floor guarantees zero thermal runaway.
    // v103: Native 30 (!fg_hr, LSFG OFF) has ~2.5 ms more slack inside 32.87 ms than 2x FG; giving it cooler cruise/attack
    // targets and earlier warm transition (bt>=380) prevents 1.20x Native 30 from slowly climbing into horae Stage 10 (12 FPS).
    bool is_hot  = (tl >= 3 || hm >= 750 || (bt > 0 && bt >= (fg_hr ? 405 : 400)));
    bool is_warm = !is_hot && (tl == 2 || (bt > 0 && bt >= (fg_hr ? 390 : 380)));
    int cruise_us = fg_hr
                  ? (is_hot ? 27500 : (is_warm ? 26500 : 25000))
                  : (is_hot ? 29500 : (is_warm ? 28500 : 27000));
    int attack_us = fg_hr
                  ? (is_hot ? 25500 : (is_warm ? 24500 : 23000))
                  : (is_hot ? 26500 : (is_warm ? 25500 : 24500));
    float spike_ms   = fg_hr
                     ? (is_hot ? 29.0f : (is_warm ? 28.5f : 27.5f))
                     : (is_hot ? 30.0f : (is_warm ? 29.5f : 29.0f));
    float ramp_lo_ms = fg_hr
                     ? (is_hot ? 25.0f : (is_warm ? 24.5f : 23.5f))
                     : (is_hot ? 26.5f : (is_warm ? 26.0f : 25.0f));
    float ramp_hi_ms = fg_hr
                     ? (is_hot ? 28.0f : (is_warm ? 27.5f : 26.0f))
                     : (is_hot ? 29.0f : (is_warm ? 28.5f : 27.5f));

    int want_us = cruise_us;
    if (cur_ms >= spike_ms || st->ema_ms >= ramp_hi_ms) {
        want_us = attack_us;
    } else if (st->ema_ms > ramp_lo_ms) {
        // Linearly tighten from cruise_us -> attack_us across [ramp_lo_ms, ramp_hi_ms].
        float frac = (st->ema_ms - ramp_lo_ms) / (ramp_hi_ms - ramp_lo_ms);
        if (frac < 0.0f) frac = 0.0f;
        if (frac > 1.0f) frac = 1.0f;
        want_us = (int)((float)cruise_us - frac * (float)(cruise_us - attack_us));
    }

    // Hard thermal floor protects against punching through ColorOS horae Stage 10 (SKIN 44.8 C).
    int floor_us = attack_us;
    if (want_us < floor_us) want_us = floor_us;

    // Quantize to 500 us steps to avoid spamming Android Binder retarget() calls.
    want_us = ((want_us + 250) / 500) * 500;
    if (want_us < floor_us) want_us = floor_us;
    if (want_us > 31500) want_us = 31500;

    if (st->tgt_us <= 0) {
        st->tgt_us = want_us;
        st->relax_ticks = 0;
        return st->tgt_us;
    }
    if (want_us < st->tgt_us) {
        // Immediate tighten on load increase to protect 30.43 / 60.87 FPS cadence.
        st->tgt_us = want_us;
        st->relax_ticks = 0;
    } else if (want_us > st->tgt_us) {
        // Gradual relaxation (+500 us every 12 frames = ~0.4 s) once load drops.
        if (++st->relax_ticks >= 12u) {
            st->relax_ticks = 0;
            st->tgt_us += 500;
            if (st->tgt_us > want_us) st->tgt_us = want_us;
        }
    } else {
        st->relax_ticks = 0;
    }
    return st->tgt_us;
}
