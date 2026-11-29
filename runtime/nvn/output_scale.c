// Output resolution, shared by the Metal and Vulkan backends (each calls output_scale() once per presented frame).
// BOTW draws its 3D scene into targets of 1600x900 (docked; its own dynamic resolution goes down to 1280x720) and
// composes it into its final 1920x1080 image with the HUD. The final image's targets are allocated at (sx, sy) times
// their size - the window's resolution, so the HUD is sharp - and the scene's at (scene_sx, scene_sy) times theirs
// (vulkan/textures.c RS_OUT / RS_SCENE); the image is then drawn into (vx, vy, vw, vh) of the window. Video tab
// "Internal resolution" (g_settings.res_mode) sets the scene's, "Output resolution" (g_settings.out_lines) caps the
// final image's (else the window's):
//   Match display  the scene at the size it takes in the final image
//   1x .. 4x       N times the Switch's docked scene: 900 lines x N; capped to the GPU's 16384-pixel texture limit
//   .75x / .50x / .25x  of Match display
//   Dynamic        Match display, lowered in steps while the GPU can't hold the frame rate and raised again when it
//                  can (each change reallocates the render targets: a short hitch, so it changes rarely, with hysteresis)
// Test overrides: LARECOMP_SCALE=<f> (the scene's height = 900 x f), LARECOMP_WIDE_TEST=<f> (a window of that shape -
// its aspect over 16:9 - in the middle of the real one, as if the screen were that).
#include <math.h>
#include <stdlib.h>

#include "../hle.h"
#include "../settings.h"
#include "output_scale.h"
#include "../framepace.h"

#define MAX_TEX 16384.0
#define SCENE_LINES 900.0  // (BOTW's docked 3D scene: 1600x900)

int g_present_vsyncs;  // (nvn/objects.c: the vsyncs the last present waited for, 0 before the first)

// Dynamic resolution: a factor on the Match display scale, 0.5 .. 1 in 0.05 steps.
static double g_dyn = 1.0;
static double g_dyn_gpu_sum, g_dyn_dt_sum, g_last_t;
static int g_dyn_n, g_dyn_gpu_n, g_dyn_good;
static double g_dyn_cool_until, g_dyn_probe_wait = 5.0, g_dyn_probe_at;
static double g_dyn_last_raise = -100;

static void dyn_update(double now, double gpu_ms) {
    double dt = g_last_t > 0 ? (now - g_last_t) * 1000.0 : 16.7;
    g_last_t = now;
    if (dt > 250) return;  // (loading, menus, a stall: not the GPU's steady state)
    // (ms a frame: BOTW's pacer's target, else the present's interval - TOTK at 60 presents every vsync; with 30 ms
    // assumed there, frames of 19-22 ms looked like room and its dynamic resolution rose to the top, 2026-10-31)
    double want = framepace_on() && framepace_target() > 0 ? 1000.0 / framepace_target()
                : g_present_vsyncs > 0 ? 1000.0 / 60 * g_present_vsyncs : 1000.0 / 30;
#ifdef __ANDROID__
    if (g_settings.fps_mode == 3) want = 50.0;
    else if (g_settings.fps_mode == 4) { extern int vk_between_fps(void); want = 1000.0 / vk_between_fps(); }
    else if (g_settings.fps_mode == 5) { extern int vk_unlocked_fps(void); want = 1000.0 / vk_unlocked_fps(); }
#endif
    g_dyn_dt_sum += dt;
    g_dyn_n++;
    if (gpu_ms >= 0) { g_dyn_gpu_sum += gpu_ms; g_dyn_gpu_n++; }
    if (g_dyn_n < 30) return;  // decide every ~half second
    double avg_dt = g_dyn_dt_sum / g_dyn_n, avg_gpu = g_dyn_gpu_n ? g_dyn_gpu_sum / g_dyn_gpu_n : -1;
    g_dyn_dt_sum = g_dyn_gpu_sum = 0;
    g_dyn_n = g_dyn_gpu_n = 0;
    if (now < g_dyn_cool_until) return;
    double prev = g_dyn;
    bool slow = avg_dt > want * 1.04 || (avg_gpu >= 0 && avg_gpu > want * 0.87);
    if (slow) {
        g_dyn = fmax(0.5, g_dyn - (avg_dt > want * 1.3 ? 0.1 : 0.05));
        g_dyn_good = 0;
        if (now - g_dyn_last_raise < 3.0) g_dyn_probe_wait = fmin(g_dyn_probe_wait * 2, 60.0);  // raised too eagerly
    } else if (g_dyn < 1.0) {
        g_dyn_good++;
        // with GPU timing: raise when there is clear headroom; without (Vulkan): probe upwards now and then
        bool room = avg_gpu >= 0 ? avg_gpu < want * 0.63 && g_dyn_good >= 4 : now >= g_dyn_probe_at && g_dyn_good >= 2 * (int)g_dyn_probe_wait;
        if (room) { g_dyn = fmin(1.0, g_dyn + 0.05); g_dyn_good = 0; g_dyn_last_raise = now; g_dyn_probe_at = now + g_dyn_probe_wait; }
    }
    g_dyn = round(g_dyn * 20) / 20;
    if (g_dyn != prev) {
        g_dyn_cool_until = now + 1.5;
        LOG("[dynres] %.2f -> %.2f (frame %.1f ms, gpu %.1f ms)\n", prev, g_dyn, avg_dt, avg_gpu);
    }
}

double output_scale_dynamic_factor(void) { return g_dyn; }

void output_scale(double dw, double dh, bool reshape_allowed, double now, double gpu_ms, OutScale *o) {
    double fit = fmin(dw / 1920.0, dh / 1080.0);
    static double forced = -1, wide_test = -1;
    if (forced < 0) forced = getenv("LARECOMP_SCALE") ? atof(getenv("LARECOMP_SCALE")) : 0;
    if (wide_test < 0) wide_test = getenv("LARECOMP_WIDE_TEST") ? atof(getenv("LARECOMP_WIDE_TEST")) : 0;
    double ox = 0, oy = 0;  // (LARECOMP_WIDE_TEST: a window of that shape in the middle of the real one, as a screen)
    if (wide_test > 0) {
        double ww = fmin(dw, dh * 16.0 / 9.0 * wide_test), wh = ww / (16.0 / 9.0 * wide_test);
        ox = (dw - ww) / 2, oy = (dh - wh) / 2, dw = ww, dh = wh;
        fit = fmin(dw / 1920.0, dh / 1080.0);
    }
    double shape = (dw / dh) / (16.0 / 9.0);
    // Only wider than 16:9: the game's cameras widen to the window (hle/widescreen.c rt_persp_update), and its HUD and
    // menus move out to the sides. Narrower (4:3, 16:10), nothing narrows them: the 16:9 view went into a narrower
    // image, squeezed from the sides (an Anbernic RG477M, 4:3). There the 16:9 image fits the window with bars above
    // and below, as with Original.
    bool reshape = reshape_allowed && shape > 1.005;
    if (!reshape) shape = 1.0;
    // the final image: the window's resolution, in units of the Switch's 1080 lines
    double h = fmax(reshape ? dh / 1080.0 : fit, 0.1);
    double sx = h * shape, sy = h, h_screen = h;
    bool out_auto = false;
    {   // Video tab "Output resolution" (g_settings.out_lines): the final image at most that many lines, scaled up to the
        // window when presented - the game's last passes and the scene's upscale over fewer pixels, the HUD softer
        // (LARECOMP_OUT_LINES=<n> for tests: the same, over the setting)
        static double env_lines = -1;
        if (env_lines < 0) env_lines = getenv("LARECOMP_OUT_LINES") ? atof(getenv("LARECOMP_OUT_LINES")) : 0;
        out_auto = env_lines <= 0 && g_settings.out_lines == OUT_AUTO;  // (Auto: 1080 lines at most)
        // Auto with RAM saving on (vulkan/exec.c vk_low_ram - the weak devices): 720. On a Galaxy Tab A9+ (Adreno 619,
        // 1920x1200) the scene's upscale and the final image's passes at 1080 lines took ~23 of the frame's ~74 ms of
        // GPU; 720 lines: 13.2 -> 14.7 fps in the world (2026-11-14)
        extern bool vk_low_ram(void);
        double auto_lines = vk_low_ram() ? 720 : 1080;
        double out_lines = env_lines > 0 ? env_lines : out_auto ? auto_lines : g_settings.out_lines;
        if (out_lines > 0 && sy * 1080.0 > out_lines) { double k = out_lines / (sy * 1080.0); sx *= k; sy *= k; }
    }
    h = sy;  // (Match display below: the final image's size, which is the screen's unless Output resolution is lower)
    double cap = fmin(MAX_TEX / (1920.0 * sx), MAX_TEX / (1080.0 * sy));
    if (cap < 1.0) { sx *= cap; sy *= cap; }
    o->sx = sx; o->sy = sy; o->shape = shape;
    // the 3D scene, in units of its own 900 lines: the size it takes in the final image (Match display), or N times
    // the Switch's
    double hs;
    int mode = g_settings.res_mode;
    if (forced > 0) hs = forced;
    else if (mode == 1 && g_settings.scene_scale > 0.5f && g_settings.scene_scale < 4.0f &&
             fabsf(g_settings.scene_scale - 1.0f) > 0.01f)
        hs = g_settings.scene_scale;
    else if (mode == 1) {
        // 1x, at most the final image's lines: with Output resolution under 900 lines the 900-line scene was drawn
        // only to be scaled down to it.
        hs = fmin(1.0, h * 1080.0 / SCENE_LINES);
    }
    else if (mode >= 2 && mode <= 8) hs = mode;
    else {
        hs = h * 1080.0 / SCENE_LINES;  // Match display
        // (Auto output: the shares below are of the screen's lines, as they were before it - only the final image is
        // smaller - and at most the scene's size in it: 50% on a 1440-line screen stays 720 lines, 75% is 1080)
        double base = out_auto ? h_screen * 1080.0 / SCENE_LINES : hs, share = 1.0;
        if (mode == RES_DYNAMIC) { dyn_update(now, gpu_ms); share = g_dyn; }
        else if (mode == RES_Q75) share = 0.75;
        else if (mode == RES_Q25) share = 0.25;
        else if (mode == RES_Q50) share = 0.5;
        if (mode != RES_MATCH) hs = fmin(base * share, hs);
    }
    hs = fmax(hs, 0.1);
    o->scene_sx = hs * shape; o->scene_sy = hs;
    {   // The scene's scale per axis snapped to a quarter: every image of its chain (1600x896 down to 100x56) is then a
        // whole number of pixels at exactly that scale. Rounded each on its own (1600x896 at 1.48 x 1.2 -> 2373x1075, its
        // 400x224 -> 593x269, 200x112 -> 296x134), they were enlarged by slightly different factors; the shaders work in
        // the game's pixels (the translator rescales gl_FragCoord by the pass's scale) and look up per-tile data and
        // smaller buffers by them, so every few dozen pixels a lookup fell on the neighbouring texel: a brick grid of
        // thin lines over TOTK's ground (Find X8, 2026-11-19; 1.25 x 1.25, 1.5 x 1.25, 1.5 x 1.5, 1.75 x 1.5 and 2 x 1
        // all clean at the same spot, 1.48 x 1.2 ~100 line segments a frame). LARECOMP_SCENE_SNAP=0: as before.
        static int snap = -1;
        if (snap < 0) snap = !getenv("LARECOMP_SCENE_SNAP") || atoi(getenv("LARECOMP_SCENE_SNAP")) != 0;
        if (snap) {
            double qx = round(o->scene_sx * 4) / 4, qy = round(o->scene_sy * 4) / 4;
            o->scene_sx = qx >= 0.25 ? qx : 0.25;
            o->scene_sy = qy >= 0.25 ? qy : 0.25;
        }
    }
    {   // LARECOMP_SCENE_SXY=<x>,<y> (test): the scene's scale per axis, apart from the screen's shape - whole numbers keep
        // the game's texel grid (the scene is drawn into 900-line targets N times over and stretched to the screen at the
        // end, its camera still the screen's shape). With 1.48 x 1.2 a pass on 64-pixel tiles left a brick pattern of
        // lines over TOTK's grass (Find X8, 2026-11-19), gone at 1 x 1 (Original aspect).
        static double fx = -1, fy;
        if (fx < 0) {
            const char *e = getenv("LARECOMP_SCENE_SXY");
            fx = 0;
            if (e && sscanf(e, "%lf%*[,:x]%lf", &fx, &fy) != 2) fx = 0;  // (x,y / x:y / xXy: a launch env list is comma-separated)
        }
        if (fx > 0 && fy > 0) { o->scene_sx = fx; o->scene_sy = fy; }
        else if (forced <= 0 && mode == 1 && g_settings.scene_sx > 0 && g_settings.scene_sy > 0 && reshape) {
            o->scene_sx = g_settings.scene_sx; o->scene_sy = g_settings.scene_sy;
        }
    }
    {   // thermal resolution notches (hle/framepace.c): a quarter off both axes each, not under 1 x 1 (or the setting)
        extern int framepace_res_notch(void);
        int n = framepace_res_notch();
        if (n > 0) {
            double fx = fmax(fmin(o->scene_sx, 1.0), o->scene_sx - 0.25 * n), fy = fmax(fmin(o->scene_sy, 1.0), o->scene_sy - 0.25 * n);
            o->scene_sx = fx, o->scene_sy = fy;
        }
    }
    double scap = fmin(MAX_TEX / (1920.0 * o->scene_sx), MAX_TEX / (1080.0 * o->scene_sy));
    if (scap < 1.0) { o->scene_sx *= scap; o->scene_sy *= scap; }
    // where the image goes in the window: fills it when reshaped, else a fitted 16:9 box
    // (Stretched, #59: the 16:9 image over the whole window - on a 4:3 screen, no bars above and below)
    if (reshape || g_settings.aspect == ASPECT_STRETCH) { o->vw = dw; o->vh = dh; }
    else { o->vw = 1920.0 * fit; o->vh = 1080.0 * fit; }
    o->vx = ox + (dw - o->vw) / 2; o->vy = oy + (dh - o->vh) / 2;
}
