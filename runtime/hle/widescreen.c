// Widescreen: what the renderers ask about the output's shape. With Video > Aspect ratio "Unlocked", 1.8.2 fills a
// window of another shape: its cameras' sead::PerspectiveProjection objects take the output's aspect where the game
// rebuilds their matrix and where it asks for their aspect (rt_persp_update / rt_persp_aspect below, hooked into its
// game code by tools/patches.py), so the view widens - and its culling with it. The HUD, drawn through such a camera
// too, would sit in the centred 16:9 part; its panes nearer the sides move out to the screen's edges
// (widescreen_hud_shift: vulkan/exec.c cbuf_info moves them, scissor_rect their scissors). The renderers set the wide
// factor (output aspect / 16:9) each frame. 1.0.0 and 1.6.0 have no hooks: 16:9 with bars (LARECOMP_WIDESCREEN=1
// forces the wide targets there for tests: the image stretches); LARECOMP_NO_WIDESCREEN=1: never.
// How the main camera was found (2026-10-23): LARECOMP_FIND_PROJ (vulkan/exec.c) found its projection in the G-buffer
// vertex shaders' first constant buffer (0x920 bytes, P at +0x70: fovy 50 degrees, 16:9, near 1, far 25000), from a
// sead::PerspectiveProjection (vtable 0x101ba4438): +8 mDirty, +9 mDeviceDirty, +0xC mMatrix, +0x4C mDeviceMatrix,
// +0x98 near, far, fovy, sin, cos, tan, +0xB0 mAspect. The game sets 16:9 again before every rebuild (writing the field
// from the render thread, LARECOMP_CAM_PROJ, didn't hold), and the lighting asks for the aspect in between (with the
// matrix alone, trees came out dark with black specks). 1.8.2's one 16:9 constant (main 0x158afc8, read at
// 0x7001381c34: rt_aspect_bits) is some other cameras', not the main one's.
// The title and loading screens keep 16:9 with bars (widescreen_present_crop).
// TOTK 1.4.3 also fills a screen taller than 16:9 (16:10 tablets, 4:3): the camera keeps the 16:9 view's width and
// sees more above and below (Vert+: rt_widen_fov), the layouts stay in the middle 16:9 band (vulkan/exec.c cbuf_info)
// and the HUD's top and bottom pieces move out to the screen's edges (widescreen_hud_shift_v_143).
#include <math.h>
#include <stdbool.h>
#include <stdint.h>

#include <string.h>

#include "../framepace.h"
#include "../hle.h"
#include "../rt.h"
#include "../settings.h"
#include "../paths.h"

static float g_wide = 1.0f;   // the output's shape the renderers use: its aspect divided by 16:9 (1 = normal)
static float g_shape = 1.0f;  // the window's, whether widened or not (widescreen_set_shape: the cameras from the start)

void widescreen_set_factor(float f) { g_wide = f; }
float widescreen_factor(void) { return g_wide; }
void widescreen_set_shape(float f) { g_shape = f; }

static bool g_allowed;  // (widescreen_set_allowed: tests)
static volatile bool g_hooked;  // (the game code calls rt_persp_update: built with the hooks)
static int g_boot_aspect = -1;  // (the setting this boot of the game started with)
bool widescreen_allowed(void) {
    // 1.8.2 once its game code shows the hooks (one built before them would stretch the image: it stays 16:9), with
    // the setting the game started with: the layouts' camera takes its aspect once, early on (a copy of a projection
    // built on the stack, never rebuilt), so a change applies when the game starts again (a reboot: widescreen_reset)
    int boot_aspect = g_boot_aspect;
    if (boot_aspect < 0 && g_hooked) g_boot_aspect = boot_aspect = g_settings.aspect;
    bool game = (g_game_version == 182 || g_game_version == GAME_V_143) && g_hooked && boot_aspect == ASPECT_UNLOCKED;
    bool test = (g_allowed || ENV("LARECOMP_WIDESCREEN")) && g_settings.aspect == ASPECT_UNLOCKED;
    return (game || test) && !ENV("LARECOMP_NO_WIDESCREEN");
}
float widescreen_shape(void) { return widescreen_allowed() && g_shape > 1.001f ? g_shape : 1.0f; }  // (the cameras' aspect over 16:9)
void widescreen_set_allowed(bool on) { g_allowed = on; }

// A window of this shape (its aspect over 16:9) is a taller one the game fills (TOTK 1.4.3, Unlocked): from 0.5 (as
// tall as wide, a bit past) to just under 16:9. Before (LARECOMP_TALL=0: still) such screens showed the 16:9 image
// with bars above and below, as with Original 16:9 (#164: a 16:10 tablet). nvn/output_scale.c reshapes the image by it.
bool widescreen_tall_shape(double shape) {
    static int on = -1;
    if (on < 0) on = !ENV("LARECOMP_TALL") || atoi(ENV("LARECOMP_TALL")) != 0;
    return on && g_game_version == GAME_V_143 && shape < 0.995 && shape >= 0.5;
}

// In the world: the 3D scene was drawn a moment ago (vulkan/exec.c vk_scene_frame), or the game is paused over it
// (pause menu, map). Not on the title screen - its artwork reaches past the 16:9 part while the darker layer over it
// doesn't, an edge on each side - nor on loading screens: those keep 16:9 with bars (widescreen_present_crop) and
// the HUD stays put (widescreen_hud_shift).
static bool in_world(void) {
    extern uint64_t vk_scene_frame(void);
    extern uint64_t renderer_present_count(void);
    if (framepace_on_title()) return false;
    uint64_t seen = vk_scene_frame(), now = renderer_present_count();
    return seen && (now - seen < 20 || framepace_in_menu());
}

// A camera aspect at a patched site: 16:9 times the output's shape (g_wide: 1 unless widened)
uint32_t rt_aspect_bits(int site) {
    float a = 16.0f / 9.0f * (widescreen_allowed() ? g_wide : 1.0f);
    if (ENV("LARECOMP_LOG_ASPECT")) LOG("[widescreen] camera aspect %.4f (site %d)\n", a, site);
    uint32_t u;
    memcpy(&u, &a, 4);
    return u;
}

// sead::PerspectiveProjection::doUpdateMatrix (1.8.2: 0x7000da13f4, tools/patches.py), as it starts building a
// projection's matrix: a 16:9 one takes the window's shape (mAspect at +0xB0) - the game sets 16:9 again before each
// rebuild, so this is where the main camera (and its frustum's culling, from that matrix) widens.
static volatile bool g_widened;  // (rt_persp_update has widened a camera)
static uint64_t scope_seen_frame;
static bool is_16_9(float a) { return a > 1.7767f && a < 1.7789f; }
RT_ON_RESET(widescreen_reset) { g_boot_aspect = -1, g_hooked = false, g_widened = false, scope_seen_frame = 0; }  // (Return to start: a new boot)
void rt_persp_update(uint64_t proj) {
    g_hooked = true;
    if (!proj || !widescreen_allowed() || g_shape <= 1.001f) return;
    float *aspect = (float *)(uintptr_t)(proj + 0xB0);
    if (ENV("LARECOMP_LOG_ASPECT")) {  // (each projection rebuilt, once: near, far, fovy, aspect)
        static uint64_t seen[256];
        static int nseen;
        bool found = false;
        for (int i = 0; i < nseen && !found; i++) found = seen[i] == proj;
        if (!found && nseen < 256) {
            seen[nseen++] = proj;
            extern uint64_t renderer_present_count(void);
            const float *p = (const float *)(uintptr_t)(proj + 0x98);
            LOG("[widescreen] frame %llu: projection %llx near %.2f far %.0f fovy %.1f deg aspect %.4f\n",
                (unsigned long long)renderer_present_count(), (unsigned long long)proj, p[0], p[1], p[2] * 57.29578f, *aspect);
        }
    }
    if (!is_16_9(*aspect)) return;
    *aspect = 16.0f / 9.0f * g_shape;
    g_widened = true;
    static int n;
    if (ENV("LARECOMP_LOG_ASPECT") && n++ < 20) LOG("[widescreen] projection %llx: aspect %.4f\n", (unsigned long long)proj, *aspect);
}

// TOTK 1.4.3 (runtime/native.c: the four places it hands a camera its aspect): a ratio near 16:9 - the game's own, or
// a viewport's 1600 / 896 - times the window's shape, so the view widens instead of stretching. On a taller window the
// ratio narrows the same way, and rt_widen_fov opens the view upwards and downwards to match.
static bool near_16_9(float a) { return a > 1.74f && a < 1.81f; }
float rt_widen_aspect(float a) {
    g_hooked = true;
    static int nlog;
    if (ENV("LARECOMP_LOG_ASPECT") && nlog++ < 20)
        LOG("[widescreen] a camera's aspect %.4f (allowed %d, shape %.3f, setting %d)\n", a, widescreen_allowed(), g_shape,
            g_settings.aspect);
    if (!widescreen_allowed() || !(g_shape > 1.001f || widescreen_tall_shape(g_shape)) || !near_16_9(a)) return a;
    g_widened = true;
    static int n;
    if (ENV("LARECOMP_LOG_ASPECT") && n++ < 40) LOG("[widescreen] camera aspect %.4f -> %.4f\n", a, a * g_shape);
    return a * g_shape;
}

// ... and on a taller window (Vert+) the projection's vertical field of view: the tangent of its half over the shape,
// so the 16:9 view's width stays and it sees more above and below (the matrix and its frustum's culling are built from
// these). At the camera's update and setup the game has just copied the camera's fovy there (+0xA0) with the sine,
// cosine and tangent of its half (+0xA4..+0xAC); a viewport division sets only the aspect and finds what was there
// before, which may be ours: the table keeps each projection's own tangent beside the one written, so the view never
// opens twice. A projection whose fovy and tangent disagree isn't sead's (left alone).
void rt_widen_fov(uint64_t proj, float game_aspect) {
    if (!proj || !widescreen_allowed() || !widescreen_tall_shape(g_shape) || !near_16_9(game_aspect)) return;
    float *p = (float *)(uintptr_t)(proj + 0xA0), t = p[3];
    if (!(p[0] > 0.01f && p[0] < 3.0f && t > 0.0f) || fabsf(tanf(p[0] * 0.5f) - t) > 1e-3f * t ||
        fabsf(sinf(p[0] * 0.5f) - p[1]) > 1e-3f)
        return;
    static struct { uint64_t proj; float own, ours; } tab[64];
    static unsigned next;
    static volatile char lock;
    while (__atomic_test_and_set(&lock, __ATOMIC_ACQUIRE)) {}
    int i = 0;
    while (i < 64 && tab[i].proj != proj) i++;
    if (i < 64 && t == tab[i].ours) t = tab[i].own;  // (still ours from before)
    if (i == 64) i = (int)(next++ & 63);
    float t2 = t / g_shape, h = atanf(t2);
    tab[i].proj = proj, tab[i].own = t, tab[i].ours = t2;
    __atomic_clear(&lock, __ATOMIC_RELEASE);
    p[0] = 2.0f * h, p[1] = sinf(h), p[2] = cosf(h), p[3] = t2;
    *(volatile uint8_t *)(uintptr_t)(proj + 8) = 1;  // (mDirty: the matrix again)
    static int n;
    if (ENV("LARECOMP_LOG_ASPECT") && n++ < 60)
        LOG("[widescreen] projection %llx: fovy %.2f -> %.2f deg (shape %.3f)\n", (unsigned long long)proj,
            2.0f * atanf(t) * 57.29578f, 2.0f * h * 57.29578f, g_shape);
}

// sead::PerspectiveProjection::getAspect (1.8.2: 0x7000da13d8, tools/patches.py): the widened aspect for a 16:9 one,
// also between the game setting 16:9 again and the next rebuild (rt_persp_update), so what asks the projection for its
// aspect agrees with its matrix. The float's bits.
uint32_t rt_persp_aspect(uint64_t proj) {
    float a = *(const float *)(uintptr_t)(proj + 0xB0);
    if (widescreen_allowed() && g_shape > 1.001f && is_16_9(a)) a = 16.0f / 9.0f * g_shape;
    uint32_t u;
    memcpy(&u, &a, 4);
    return u;
}

// The game's cameras are widened (the 1.8.2 hooks above): its HUD, drawn through one, lands in the centred 16:9 part
// of a wide final image (exec.c scissor_rect maps the HUD's scissors there).
bool widescreen_ui_centred(void) { return widescreen_allowed() && g_wide != 1.0f && g_widened; }

// The HUD out to the screen's edges: how far a pane of the game's 1280x720 layouts moves, from its centre x in
// layout units (-640..640). The widened layout camera draws the layout in the middle 16:9 part; panes nearer its sides
// than its middle (the hearts, the location name, the minimap and its gauges) move out by that part's distance to the
// screen edge, the middle ones (dialogs, prompts) stay, a blend in between. Only in the world, not in its menus
// (pause, map), whose panes make up grids across the middle. Panes placed over things in the world (an enemy's health
// bar) move the same way.
// A menu open, or until 30 frames after: turning from one of its pages to another the game says it isn't for some
// frames - the hearts and rupees moved out to the screen's edges and the pages past its sides showed (2026-10-28;
// 8 frames weren't enough)
bool widescreen_in_menu(void) {
    extern uint64_t renderer_present_count(void);
    static uint64_t last;
    uint64_t now = renderer_present_count();
    if (framepace_in_menu()) last = now + 1;
    return last && now < last + 30;
}

// The minimap's disc (vulkan/exec.c: its pane's shader) was drawn this frame or in the last few: the minimap is on screen.
static uint64_t minimap_frame;
void widescreen_minimap_seen(void) {
    extern uint64_t renderer_present_count(void);
    minimap_frame = renderer_present_count();
}
static bool minimap_on(void) {
    extern uint64_t renderer_present_count(void);
    return minimap_frame && renderer_present_count() - minimap_frame <= 3;
}

// The first heart at the top left (vulkan/exec.c): the HUD without the minimap - the Pro HUD, the opening before the
// map (issue #62: the touch controls stayed on the classic layout there). LARECOMP_HUD_HEARTS=0: the minimap alone;
// 2 (test): the hearts alone.
static uint64_t hearts_frame;
void widescreen_hearts_seen(void) {
    extern uint64_t renderer_present_count(void);
    hearts_frame = renderer_present_count();
}
static bool hud_on(void) {
    extern uint64_t renderer_present_count(void);
    static int mode = -1;
    if (mode < 0) mode = ENV("LARECOMP_HUD_HEARTS") ? atoi(ENV("LARECOMP_HUD_HEARTS")) : 1;
    bool hearts = hearts_frame && renderer_present_count() - hearts_frame <= 3;
    return mode == 2 ? hearts : minimap_on() || (mode && hearts);
}

// Playing in the world: not the title or a loading screen, no menu of the game's up (pause, map) - the touch controls'
// icon layout (ui/touch_controls.mm); the classic one stays in the menus. TOTK's menus aren't told apart from the world
// by the game's state (framepace_in_menu is 1.8.2's): its HUD is the sign - the minimap on screen, which the inventory,
// the map, the loading screens and the events hide. (Until exec.c knows its pane: the 3D scene drawn a moment ago.)
bool widescreen_world_play(void) {
    extern bool vk_minimap_known(void);
    if (!in_world() || widescreen_in_menu()) return false;
    return g_game_version != GAME_V_143 || !vk_minimap_known() || hud_on();
}

// A talk's box (vulkan/exec.c: its pane) was drawn this frame or in the last few
static uint64_t talk_frame;
void widescreen_talk_seen(void) {
    extern uint64_t renderer_present_count(void);
    talk_frame = renderer_present_count();
}
void widescreen_scope_seen(void) {
    extern uint64_t renderer_present_count(void);
    scope_seen_frame = renderer_present_count();
}
bool widescreen_in_scope(void) {
    extern uint64_t renderer_present_count(void);
    return scope_seen_frame && renderer_present_count() - scope_seen_frame <= 1 && in_world();
}

// The minimap group up at the top right while the on-screen controls are up (ui/touch_controls.mm touch_hud_top: their
// buttons sat over it) and the player is in the world with the minimap on screen: a pane of the HUD's layout in its lower
// right (TOTK's 1920x1080 units, y up: x > HUD_TOP_X, y < HUD_TOP_Y - the minimap, its coordinates, the clock, the
// weather, the temperature and noise gauges: 488..910, -219..-521, 2026-11-03) goes up this many layout units, its top near
// the screen's; 0 elsewhere. vulkan/exec.c moves those panes, their texts and scissors.
#define HUD_TOP_X 430.0f
#define HUD_TOP_Y (-210.0f)
#define HUD_TOP_DY 740.0f
float widescreen_hud_top(float x, float y) {
    extern bool touch_hud_top(void);
    if (x < HUD_TOP_X || y > HUD_TOP_Y || !touch_hud_top() || !widescreen_world_play() || !minimap_on()) return 0;
    return HUD_TOP_DY;
}
float widescreen_hud_top_x(float x, float y) {
    if (widescreen_hud_top(x, y) == 0 || !widescreen_in_scope() || g_wide <= 1.001f) return 0;
    return 960.0f * (g_wide - 1.0f) * 0.55f;
}

// A talk's box is on screen (in the world): the touch controls give way to it (ui/touch_controls.mm)
bool widescreen_talk(void) {
    extern uint64_t renderer_present_count(void);
    return talk_frame && renderer_present_count() - talk_frame <= 3 && widescreen_world_play();
}

float widescreen_hud_shift(float x) {
    // (TOTK: its menus aren't told apart from the world yet - framepace_in_menu is 1.8.2's - so the HUD stays in the
    // middle 16:9 part there, where the inventory's grids keep together; LARECOMP_TOTK_HUD_EDGES=1 tries the edges)
    if (g_game_version == GAME_V_143 && !ENV("LARECOMP_TOTK_HUD_EDGES")) return 0;
    if (!widescreen_ui_centred() || framepace_in_menu() || !in_world()) return 0;
    float ax = x < 0 ? -x : x, t = (ax - 180.0f) / (260.0f - 180.0f);
    if (t <= 0) return 0;
    if (t > 1) t = 1;
    t = t * t * (3 - 2 * t);
    float d = 640.0f * (g_wide - 1.0f) * t;
    return x < 0 ? -d : d;
}

// TOTK 1.4.3 (vulkan/exec.c cbuf_info, its 1920x1080 layouts kept in the middle 16:9 part): how far a HUD pane moves,
// from its centre x in layout units (-960..960), while playing in the world (widescreen_world_play: the minimap's disc on
// screen - TOTK's menus, talks and loading screens hide it, so their grids stay together). As 1.8.2's above: panes
// nearer the sides than the middle (the hearts, the minimap, the stamina wheel's corner) move out by the middle part's
// distance to the screen's edge, the middle ones (prompts, the location name) stay, a blend in between. Before, the
// whole HUD stayed in the middle 16:9 part on a wide screen. LARECOMP_TOTK_HUD_EDGES=0: as before.
static bool hud_edges_143(void) {
    static int on = -1;
    if (on < 0) on = !ENV("LARECOMP_TOTK_HUD_EDGES") || atoi(ENV("LARECOMP_TOTK_HUD_EDGES")) != 0;
    return on;
}
float widescreen_hud_shift_143(float x) {
    if (!hud_edges_143() || g_wide <= 1.001f || !widescreen_world_play()) return 0;
    // (a step, not 1.8.2's blend: a lone piece in a blend - the yellow heart after two rows of red ones in the 100% save
    // - moved part of the way and stood apart from its row. The middle ones - prompts, the location name - stay)
    if ((x < 0 ? -x : x) < 200.0f) return 0;
    float d = 960.0f * (g_wide - 1.0f);
    return x < 0 ? -d : d;
}

// ... and on a taller screen (the layouts in its middle 16:9 band), up and down: from a pane's y in layout units
// (-540..540 from the middle, either way up), the pieces nearer the top or the bottom than the middle (the hearts, the
// weapon and ability icons, the minimap group: -219..-521) move out by the band's distance to the screen's edge, the
// middle ones (prompts, the stamina wheel) stay. Also a step, as across. While playing in the world only, as across:
// the menus, talks and loading screens stay together in the band.
float widescreen_hud_shift_v_143(float y) {
    if (!hud_edges_143() || g_wide >= 0.999f || !widescreen_tall_shape(g_wide) || !widescreen_world_play()) return 0;
    if ((y < 0 ? -y : y) < 200.0f) return 0;
    float d = 540.0f * (1.0f / g_wide - 1.0f);
    return y < 0 ? -d : d;
}

void widescreen_frame_end(uint64_t frame) { (void)frame; }

// Draws to stretch with the wide view (identified by fragment shader hash): none.
float widescreen_effect_stretch(uint64_t fs_hash) { (void)fs_hash; return 1.0f; }

void widescreen_backdrop_seen(uint64_t hash) { (void)hash; }
void widescreen_scene_ubo(const float *u, uint64_t size) { (void)u, (void)size; }

// Presented part of the image (crop: uv origin and size) and its place in the window: the whole image. Out of the
// world, in the middle 16:9 part of the window with bars: on the title screen the image's middle 16:9 part (its layout
// there, through the widened layout camera, its artwork past it); on loading screens the whole image squeezed back
// (drawn across all of it through a 16:9 camera of their own: cropped, their sides were cut off).
void widescreen_present_crop(uint64_t frame, double shape, float crop[4], double *vx, double *vy, double *vw, double *vh) {
    (void)frame, (void)vy, (void)vh;
    crop[0] = crop[1] = 0, crop[2] = crop[3] = 1;
    if (shape <= 1.001 || !widescreen_allowed() || in_world()) return;
    // (TOTK: the whole image - its layouts are kept in their proportions as they're drawn, vulkan/exec.c cbuf_info;
    // squeezed back here, the save list, the loading screens and the menus had bars)
    if (g_game_version == GAME_V_143) return;
    if (framepace_on_title()) crop[2] = (float)(1.0 / shape), crop[0] = (1.0f - crop[2]) * 0.5f;
    double w = *vw / shape;
    *vx += (*vw - w) * 0.5, *vw = w;
}
