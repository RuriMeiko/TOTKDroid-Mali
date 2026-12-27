// In-game overlay menu built with Dear ImGui (Metal renderer on macOS, Vulkan elsewhere; input fed from SDL events).
//
// Threads: SDL events arrive on the main thread and are queued; the menu is laid out and drawn on the
// render thread inside backend_present, after the game image, into the same drawable.
#ifdef __APPLE__
#import <Metal/Metal.h>
#endif
#include <SDL3/SDL.h>
#include <ctype.h>
#include <math.h>
#include <pthread.h>
#include <atomic>
#include <string>
#include <vector>

#include "i18n.h"
#include "imgui.h"
#include "option_rows.h"
#include "ui_theme.h"
#include "imgui_internal.h"  // (NavCursorVisible)
#include "osk.h"
#include "coop_menu.h"
#ifdef __APPLE__
#include "imgui_impl_metal.h"
#else
#include "imgui_impl_vulkan.h"
extern "C" bool vk_imgui_backend_init(void);  // runtime/nvn/vulkan/imgui_glue.cpp
extern "C" bool vk_low_ram(void);                // runtime/nvn/vulkan/exec.c: RAM saving as the app started
extern "C" bool vk_low_ram_auto(long *total_mb); // (what Automatic picks on this device)
#endif

extern "C" {
#include "../hle.h"
#include "../settings.h"
#include "menu.h"
void input_reset(void);
void controls_bindings_draw(float scale);  // controls_ui.mm
#include "../input_bind.h"
#include "../paths.h"
}

// ------------------------------------------------------------------ state shared with the main thread
static std::atomic<bool> g_open{false};
static std::atomic<bool> g_text_busy{false};  // a text field / the on-screen keyboard has the keys (render thread: ui_text_busy)
static std::atomic<bool> g_want_fullscreen_apply{false};

struct QEvent {
    enum { KEY, ANALOG, MOUSE_POS, MOUSE_BUTTON, WHEEL, TEXT } kind;
    ImGuiKey key;
    bool down;
    bool touch;  // (MOUSE_POS / MOUSE_BUTTON) SDL's mouse events made from a finger
    float value, x, y;
    int button;
    char text[32];
};
static pthread_mutex_t q_lock = PTHREAD_MUTEX_INITIALIZER;
static std::vector<QEvent> q_events;
static float g_pixel_density = 1;
float g_screen_dp = 0;  // the screen's density (Android: px a dp) and height in pixels, for ui/perf_overlay.mm
int g_screen_h_px = 0;

static void push(const QEvent &e) {
    pthread_mutex_lock(&q_lock);
    q_events.push_back(e);
    pthread_mutex_unlock(&q_lock);
}

bool menu_is_open(void) { return g_open.load(); }
#ifdef __ANDROID__
extern "C" bool touch_controls_visible(void);  // ui/touch_controls.mm
extern "C" const char *vk_fg_status(void);      // nvn/vulkan/framegen.c
extern "C" bool vk_fg_built(void);
extern "C" int vk_framegen_status(const char **why);  // nvn/vulkan/s2nfg.c: LSFG or S2NFG
extern "C" bool vk_nsr_offered(const char **why);      // nvn/vulkan/s2nsr.c: the NPU upscaler
extern "C" int vk_nsr_status(const char **why);
// Frame generation's state (framegen.c, in English) in the menu's language; nothing while it's off (not in the game yet)
static std::string fg_status_text(const char *s) {
    if (!strcmp(s, "off")) return "";
    int n;
    char b[900], path[512];
    if (sscanf(s, "generating: %d frame", &n) == 1) {
        snprintf(b, sizeof b, tr(n > 1 ? "generating: %d frames per game frame" : "generating: %d frame per game frame"), n);
        return b;
    }
    const char *lead = "unavailable: Android doesn't let the app open ", *e = strstr(s, " (no All files access)");
    if (!strncmp(s, lead, strlen(lead)) && e) {
        snprintf(path, sizeof path, "%.*s", (int)(e - s - (ptrdiff_t)strlen(lead)), s + strlen(lead));
        snprintf(b, sizeof b, tr("unavailable: Android doesn't let the app open %s (no All files access): import it with "
                                 "Import Lossless.dll below, or allow TOTKDroid All files access in Android's settings"), path);
        return b;
    }
    return tr(s);
}
extern "C" void touch_controls_draw(ImVec2 display, ImFont *font);
#endif
static void set_open(bool open);
extern "C" int nfp_reader_state(void);  // (services/nfp.c: the game looks for an amiibo)
extern "C" void menu_test_open(void) {
    set_open(true);
    if (getenv("LARECOMP_MENU_TAB")) { extern int g_tab_request_ext; g_tab_request_ext = atoi(getenv("LARECOMP_MENU_TAB")); }
}

void menu_tabs_focus(bool first_tab);
#ifdef __ANDROID__
static void set_open(bool open);
extern "C" void menu_request_close(void) { set_open(false); }  // (ui/touch_controls.mm: editing the layout)
#endif
static void set_open(bool open) {
    if (open == g_open.load()) return;
    g_open.store(open);
    input_reset();  // nothing held while the menu had focus leaks into the game
    bind_capture_cancel();
    if (open) {
        static bool opened;  // the controller's cursor: the first tab (Controls) the first time this session, later the
        menu_tabs_focus(!opened);  // selected one
        opened = true;
        extern int g_tab_request_ext;
        if (nfp_reader_state() == 1) g_tab_request_ext = 8;  // (the game looks for an amiibo: Controls, amiibo on top)
    }
    else { settings_save(); osk_cancel(); g_text_busy = false; coop_menu_leave(); }
}

static ImGuiKey key_from_scancode(SDL_Scancode sc) {
    switch (sc) {
    case SDL_SCANCODE_UP: return ImGuiKey_UpArrow;
    case SDL_SCANCODE_DOWN: return ImGuiKey_DownArrow;
    case SDL_SCANCODE_LEFT: return ImGuiKey_LeftArrow;
    case SDL_SCANCODE_RIGHT: return ImGuiKey_RightArrow;
    case SDL_SCANCODE_RETURN: return ImGuiKey_Enter;
    case SDL_SCANCODE_KP_ENTER: return ImGuiKey_KeypadEnter;
    case SDL_SCANCODE_SPACE: return ImGuiKey_Space;
    case SDL_SCANCODE_TAB: return ImGuiKey_Tab;
    case SDL_SCANCODE_BACKSPACE: return ImGuiKey_Backspace;
    case SDL_SCANCODE_DELETE: return ImGuiKey_Delete;
    case SDL_SCANCODE_HOME: return ImGuiKey_Home;
    case SDL_SCANCODE_END: return ImGuiKey_End;
    case SDL_SCANCODE_PAGEUP: return ImGuiKey_PageUp;
    case SDL_SCANCODE_PAGEDOWN: return ImGuiKey_PageDown;
    case SDL_SCANCODE_LSHIFT: return ImGuiKey_LeftShift;
    case SDL_SCANCODE_RSHIFT: return ImGuiKey_RightShift;
    case SDL_SCANCODE_LCTRL: return ImGuiKey_LeftCtrl;
    case SDL_SCANCODE_RCTRL: return ImGuiKey_RightCtrl;
    case SDL_SCANCODE_LGUI: return ImGuiKey_LeftSuper;
    case SDL_SCANCODE_RGUI: return ImGuiKey_RightSuper;
    case SDL_SCANCODE_A: return ImGuiKey_A;
    case SDL_SCANCODE_C: return ImGuiKey_C;
    case SDL_SCANCODE_V: return ImGuiKey_V;
    case SDL_SCANCODE_X: return ImGuiKey_X;
    case SDL_SCANCODE_Z: return ImGuiKey_Z;
    case SDL_SCANCODE_Q: return ImGuiKey_Q;  // previous tab
    case SDL_SCANCODE_E: return ImGuiKey_E;  // next tab
    default: return ImGuiKey_None;
    }
}

// Nintendo layout: the right face button (A) confirms, the bottom one (B) goes back.
static ImGuiKey key_from_pad(Uint8 b) {
    switch (b) {
    case SDL_GAMEPAD_BUTTON_EAST: return ImGuiKey_GamepadFaceDown;   // activate
    case SDL_GAMEPAD_BUTTON_SOUTH: return ImGuiKey_GamepadFaceRight; // cancel / back
    case SDL_GAMEPAD_BUTTON_NORTH: return ImGuiKey_GamepadFaceUp;
    case SDL_GAMEPAD_BUTTON_WEST: return ImGuiKey_GamepadFaceLeft;
    case SDL_GAMEPAD_BUTTON_DPAD_UP: return ImGuiKey_GamepadDpadUp;
    case SDL_GAMEPAD_BUTTON_DPAD_DOWN: return ImGuiKey_GamepadDpadDown;
    case SDL_GAMEPAD_BUTTON_DPAD_LEFT: return ImGuiKey_GamepadDpadLeft;
    case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: return ImGuiKey_GamepadDpadRight;
    case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: return ImGuiKey_GamepadL1;
    case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: return ImGuiKey_GamepadR1;
    case SDL_GAMEPAD_BUTTON_START: return ImGuiKey_GamepadStart;
    case SDL_GAMEPAD_BUTTON_BACK: return ImGuiKey_GamepadBack;
    default: return ImGuiKey_None;
    }
}

// ---- software keyboard (runtime/hle/swkbd.c: the game's name entry etc.) --------------------------------------
// The game thread waits in menu_keyboard_run (re-presenting the last frame); this dialog takes the text: typed
// directly when the player last used a keyboard, an on-screen keyboard (d-pad + A, B deletes, Start / + OK) when
// they last used a controller.
static std::atomic<int> g_kbd{0};  // 1 open, 2 confirmed, 3 cancelled
static std::atomic<bool> g_last_pad{false};
static char g_kbd_text[260], g_kbd_prompt[260];  // (UTF-8: up to 64 characters; the prompt is the game's header)
static int g_kbd_max = 8;
static bool capturing() { return g_open.load() || g_kbd.load() == 1; }
// The game gets no input while this is true (runtime/hle/input.c): menu or name entry up.
extern "C" bool menu_input_captured(void) { return capturing(); }

bool menu_handle_event(const SDL_Event *e) {
    static bool back_down, start_down;
    {   // LARECOMP_LOG_POINTER=1 (debugging touch in the menu): the pointer events the menu gets
        static int logp = -1;
        if (logp < 0) logp = getenv("LARECOMP_LOG_POINTER") != NULL;
        if (logp && (e->type == SDL_EVENT_MOUSE_MOTION || e->type == SDL_EVENT_MOUSE_BUTTON_DOWN || e->type == SDL_EVENT_MOUSE_BUTTON_UP ||
                     e->type == SDL_EVENT_FINGER_DOWN || e->type == SDL_EVENT_FINGER_UP))
            LOG("[menu] event %#x which %u button %d at %.0f %.0f (open %d)\n", e->type, (unsigned)e->button.which, e->button.button,
                e->type == SDL_EVENT_FINGER_DOWN || e->type == SDL_EVENT_FINGER_UP ? e->tfinger.x : e->button.x,
                e->type == SDL_EVENT_FINGER_DOWN || e->type == SDL_EVENT_FINGER_UP ? e->tfinger.y : e->button.y, (int)g_open.load());
    }
    if (g_open.load() && bind_capture_event(e)) return true;  // Controls tab waiting for a new binding: it takes the press
    if (e->type == SDL_EVENT_KEY_DOWN) g_last_pad = false;
    if (e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN) g_last_pad = true;
    if (g_kbd.load() == 1 && e->type == SDL_EVENT_KEY_DOWN && !e->key.repeat) {  // Enter confirms, Esc cancels
        if (e->key.scancode == SDL_SCANCODE_RETURN || e->key.scancode == SDL_SCANCODE_KP_ENTER) { g_kbd = 2; return true; }
        if (e->key.scancode == SDL_SCANCODE_ESCAPE) { g_kbd = 3; return true; }
    }
    if (g_kbd.load() == 1 && e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN && e->gbutton.button == SDL_GAMEPAD_BUTTON_START) {
        g_kbd = 2;
        return true;
    }
    // typing (a text field, the on-screen keyboard, the name entry): keys are text, not menu shortcuts
    bool typing = g_kbd.load() == 1 || (g_open.load() && g_text_busy.load());
    switch (e->type) {
    case SDL_EVENT_KEY_DOWN:
        if (!e->key.repeat && (e->key.scancode == SDL_SCANCODE_F1 ||
                               (e->key.scancode == SDL_SCANCODE_ESCAPE && !g_open.load()))) {
            if (!typing) set_open(!g_open.load());  // (Esc with the menu open goes to ImGui below: it cancels a field)
            return true;
        }
        if (!e->key.repeat && (e->key.scancode == SDL_SCANCODE_F11 ||
                               (e->key.scancode == SDL_SCANCODE_RETURN && (e->key.mod & (SDL_KMOD_ALT | SDL_KMOD_GUI))) ||
                               (e->key.scancode == SDL_SCANCODE_F && (e->key.mod & SDL_KMOD_GUI) && (e->key.mod & SDL_KMOD_CTRL)))) {
            g_settings.fullscreen = !g_settings.fullscreen;
            g_want_fullscreen_apply.store(true);
            settings_save();
            return true;
        }
        /* fallthrough */
    case SDL_EVENT_KEY_UP: {
        if (!capturing()) return false;
        bool down = e->type == SDL_EVENT_KEY_DOWN;
        if (down && e->key.scancode == SDL_SCANCODE_ESCAPE) {  // Esc: back out of popups, else close
            QEvent q = {};
            q.kind = QEvent::KEY; q.key = ImGuiKey_Escape; q.down = true; push(q);
            q.down = false; push(q);
            return true;
        }
        ImGuiKey k = key_from_scancode(e->key.scancode);
        if (k != ImGuiKey_None) { QEvent q = {}; q.kind = QEvent::KEY; q.key = k; q.down = down; push(q); }
        return true;
    }
    case SDL_EVENT_TEXT_INPUT:
        if (!capturing()) return false;
        { QEvent q = {}; q.kind = QEvent::TEXT; strlcpy(q.text, e->text.text, sizeof q.text); push(q); }
        return true;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN: case SDL_EVENT_GAMEPAD_BUTTON_UP: {
        bool down = e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN;
        if (e->gbutton.button == SDL_GAMEPAD_BUTTON_BACK) back_down = down;
        if (e->gbutton.button == SDL_GAMEPAD_BUTTON_START) start_down = down;
        if (down && !typing && ((back_down && start_down) || e->gbutton.button == SDL_GAMEPAD_BUTTON_GUIDE)) {
            set_open(!g_open.load());
            return true;
        }
        if (!capturing()) return false;
        ImGuiKey k = key_from_pad(e->gbutton.button);
        if (k != ImGuiKey_None) { QEvent q = {}; q.kind = QEvent::KEY; q.key = k; q.down = down; push(q); }
        return true;
    }
    case SDL_EVENT_GAMEPAD_AXIS_MOTION: {
        if (!capturing()) return false;
        float v = e->gaxis.value / 32767.0f;
        QEvent q = {};
        q.kind = QEvent::ANALOG;
        switch (e->gaxis.axis) {
        case SDL_GAMEPAD_AXIS_LEFTX:
            q.key = ImGuiKey_GamepadLStickLeft; q.value = v < -0.3f ? -v : 0; push(q);
            q.key = ImGuiKey_GamepadLStickRight; q.value = v > 0.3f ? v : 0; push(q);
            break;
        case SDL_GAMEPAD_AXIS_LEFTY:
            q.key = ImGuiKey_GamepadLStickUp; q.value = v < -0.3f ? -v : 0; push(q);
            q.key = ImGuiKey_GamepadLStickDown; q.value = v > 0.3f ? v : 0; push(q);
            break;
        case SDL_GAMEPAD_AXIS_LEFT_TRIGGER: q.key = ImGuiKey_GamepadL2; q.value = v; push(q); break;
        case SDL_GAMEPAD_AXIS_RIGHT_TRIGGER: q.key = ImGuiKey_GamepadR2; q.value = v; push(q); break;
        default: break;
        }
        return true;
    }
    case SDL_EVENT_MOUSE_MOTION:
        if (!capturing()) return false;
        {
            QEvent q = {};
            q.kind = QEvent::MOUSE_POS;
            q.x = e->motion.x * g_pixel_density, q.y = e->motion.y * g_pixel_density;
            q.touch = e->motion.which == SDL_TOUCH_MOUSEID;
            push(q);
        }
        return true;
    case SDL_EVENT_MOUSE_BUTTON_DOWN: case SDL_EVENT_MOUSE_BUTTON_UP:
        if (!capturing()) return false;
        {
            QEvent q = {};
            q.kind = QEvent::MOUSE_BUTTON;
            q.touch = e->button.which == SDL_TOUCH_MOUSEID;
            q.button = e->button.button == SDL_BUTTON_LEFT ? 0 : e->button.button == SDL_BUTTON_RIGHT ? 1 : 2;
            q.down = e->type == SDL_EVENT_MOUSE_BUTTON_DOWN;
            q.touch = e->button.which == SDL_TOUCH_MOUSEID;
            push(q);
        }
        return true;
    case SDL_EVENT_MOUSE_WHEEL:
        if (!capturing()) return false;
        { QEvent q = {}; q.kind = QEvent::WHEEL; q.x = e->wheel.x; q.y = e->wheel.y; push(q); }
        return true;
    default:
        return false;
    }
}

void menu_apply_window_requests(void *win) {
    SDL_Window *w = (SDL_Window *)win;
    g_pixel_density = SDL_GetWindowPixelDensity(w);
    {  // (the performance overlay sizes itself in Android's dp, as Swap2-Native's: ui/perf_overlay.mm)
        int pw = 0, ph = 0;
        SDL_GetWindowSizeInPixels(w, &pw, &ph);
        g_screen_h_px = ph;
        g_screen_dp = SDL_GetDisplayContentScale(SDL_GetDisplayForWindow(w));
        // the safe area (camera cutout, gesture bar) as fractions of the window: the menus keep their controls inside it
        SDL_Rect safe;
        int ww = 0, wh = 0;
        SDL_GetWindowSize(w, &ww, &wh);
        if (ww > 0 && wh > 0 && SDL_GetWindowSafeArea(w, &safe))
            ui::set_insets((float)safe.x / ww, (float)safe.y / wh, (float)(ww - safe.x - safe.w) / ww,
                           (float)(wh - safe.y - safe.h) / wh);
    }
    static bool text_input;
    bool want_text = capturing();
#ifdef __ANDROID__
    // With a controller, the in-app keyboard only: Android's own keyboard would open over it, and while it is up it
    // takes the controller's stick and d-pad (after naming Link the stick no longer moved him; buttons still worked)
    if (want_text && input_pad_present()) want_text = false;
    // ... and otherwise only while a text field is being typed in, without the in-app keyboard (the name entry has
    // it): with the menu merely open, Android's keyboard came up over it every time
    extern bool osk_is_open(void);
    if (want_text && (!g_text_busy.load() || osk_is_open())) want_text = false;
#endif
    if (want_text != text_input) {
        if (want_text) SDL_StartTextInput(w);
        else SDL_StopTextInput(w);
        text_input = want_text;
    }
    static bool first = true;
    if (first || g_want_fullscreen_apply.exchange(false)) {
        first = false;
#ifdef __ANDROID__
        SDL_SetWindowFullscreen(w, true);  // (always: there is no window to go back to)
#else
        SDL_SetWindowFullscreen(w, g_settings.fullscreen);
#endif
    }
}

// ------------------------------------------------------------------ render thread
static bool g_inited, g_init_failed;
static bool g_drawn_frame;  // (menu_render drew the overlay last frame: menu_render_again)
float g_menu_init_h;
static ImGuiContext *g_ctx;  // ours: the start screen (back to it after a reboot) has its own context
static ImFont *g_font, *g_font_big;
ImFont *g_overlay_font;  // the performance overlay's (Android's Roboto, as Swap2-Native's): ui/perf_overlay.mm
static ImFont *g_menu_font, *g_menu_font_big;  // the menu window (Baloo 2); everything else keeps g_font
static int g_tab, g_tab_request = -2;  // (-2: no request; -1 is the Prelaunch tab)
static int g_focus_tab = -99;  // put the nav cursor on this tab next frame (-100: the selected one; -99: none)
static int g_focus_frames;

// The start screen's Settings opening: the controller's cursor starts on the first tab the first time in a session,
// later on the tab that's selected
void menu_tabs_focus(bool first_tab) { g_focus_tab = first_tab ? -1 : -100, g_focus_frames = 0; }
int g_tab_request_ext = -2;  // (a test's tab: -1 Files / Prelaunch; -2 none)

static void style_init(void) {
    ImGuiStyle &s = ImGui::GetStyle();
    ImGui::StyleColorsDark();
    s.WindowRounding = 14; s.FrameRounding = 8; s.GrabRounding = 8; s.TabRounding = 8; s.ChildRounding = 10;
    s.WindowPadding = ImVec2(28, 24); s.FramePadding = ImVec2(14, 8); s.ItemSpacing = ImVec2(14, 12);
    s.WindowBorderSize = 0; s.ScrollbarSize = 18;
    ImVec4 *c = s.Colors;
    ImVec4 gold(0.93f, 0.76f, 0.33f, 1), gold_dim(0.62f, 0.49f, 0.20f, 1), green(0.15f, 0.36f, 0.25f, 1);
    c[ImGuiCol_WindowBg] = ImVec4(0.06f, 0.09f, 0.08f, 0.94f);
    c[ImGuiCol_ChildBg] = ImVec4(0.09f, 0.13f, 0.11f, 0.85f);
    c[ImGuiCol_PopupBg] = ImVec4(0.07f, 0.10f, 0.09f, 0.98f);
    c[ImGuiCol_Text] = ImVec4(0.96f, 0.94f, 0.88f, 1);
    c[ImGuiCol_TextDisabled] = ImVec4(0.62f, 0.64f, 0.58f, 1);
    c[ImGuiCol_FrameBg] = ImVec4(0.13f, 0.19f, 0.16f, 1);
    c[ImGuiCol_FrameBgHovered] = green;
    c[ImGuiCol_FrameBgActive] = ImVec4(0.19f, 0.45f, 0.31f, 1);
    c[ImGuiCol_Button] = ImVec4(0.14f, 0.22f, 0.18f, 1);
    c[ImGuiCol_ButtonHovered] = green;
    c[ImGuiCol_ButtonActive] = ImVec4(0.21f, 0.50f, 0.34f, 1);
    c[ImGuiCol_Header] = green;
    c[ImGuiCol_HeaderHovered] = ImVec4(0.19f, 0.45f, 0.31f, 1);
    c[ImGuiCol_HeaderActive] = ImVec4(0.21f, 0.50f, 0.34f, 1);
    c[ImGuiCol_Tab] = ImVec4(0.12f, 0.18f, 0.15f, 1);
    c[ImGuiCol_TabHovered] = green;
    c[ImGuiCol_TabSelected] = ImVec4(0.21f, 0.44f, 0.31f, 1);
    c[ImGuiCol_TabSelectedOverline] = gold;
    c[ImGuiCol_CheckMark] = gold;
    c[ImGuiCol_SliderGrab] = gold_dim;
    c[ImGuiCol_SliderGrabActive] = gold;
    c[ImGuiCol_NavCursor] = gold;
    c[ImGuiCol_Separator] = ImVec4(0.30f, 0.36f, 0.30f, 1);
    c[ImGuiCol_TitleBg] = c[ImGuiCol_TitleBgActive] = c[ImGuiCol_WindowBg];
#ifdef __ANDROID__  // (the Zonai look, assets/artwork/zonai-menu-concept-v1.png: forest-green stone, jade where something is picked)
    ImVec4 teal(0.05f, 0.12f, 0.08f, 0.95f), teal_hot(0.08f, 0.28f, 0.18f, 1), teal_on(0.10f, 0.38f, 0.24f, 1), jade(0.36f, 0.88f, 0.65f, 1);
    c[ImGuiCol_WindowBg] = ImVec4(0.035f, 0.075f, 0.055f, 0.92f);
    c[ImGuiCol_ChildBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_PopupBg] = ImVec4(0.035f, 0.075f, 0.055f, 0.98f);
    c[ImGuiCol_Text] = ImVec4(0.94f, 0.92f, 0.85f, 1);
    c[ImGuiCol_Border] = ImVec4(0.73f, 0.62f, 0.38f, 0.55f);
    c[ImGuiCol_FrameBg] = teal;
    c[ImGuiCol_FrameBgHovered] = teal_hot;
    c[ImGuiCol_FrameBgActive] = teal_on;
    c[ImGuiCol_Button] = teal;
    c[ImGuiCol_ButtonHovered] = teal_hot;
    c[ImGuiCol_ButtonActive] = teal_on;
    c[ImGuiCol_Header] = teal_hot;
    c[ImGuiCol_HeaderHovered] = teal_on;
    c[ImGuiCol_HeaderActive] = teal_on;
    c[ImGuiCol_CheckMark] = jade;
    c[ImGuiCol_SliderGrab] = ImVec4(0.25f, 0.70f, 0.48f, 1);
    c[ImGuiCol_SliderGrabActive] = jade;
    c[ImGuiCol_NavCursor] = jade;
    c[ImGuiCol_Separator] = ImVec4(0.73f, 0.62f, 0.38f, 0.45f);
    c[ImGuiCol_ScrollbarGrab] = ImVec4(0.30f, 0.33f, 0.32f, 0.8f);
    s.FrameRounding = 4; s.ChildRounding = 4; s.WindowRounding = 6;
    s.FrameBorderSize = 1;
#endif
}


#ifdef __APPLE__
static void init(id<MTLDevice> dev) {
#else
static void init(void) {
#endif
    extern float g_menu_init_h;  // (the target's height: the v2 fonts are baked for its density)
    IMGUI_CHECKVERSION();
    g_ctx = ImGui::CreateContext();
    ImGui::SetCurrentContext(g_ctx);
    ImGuiIO &io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
    io.IniFilename = NULL;
    io.ConfigDebugHighlightIdConflicts = false;  // (a message for programmers: not over a player's menu)
    ImFontConfig cfg;
    cfg.OversampleH = 2;
    const char *paths[] = {"/System/Library/Fonts/Avenir Next.ttc", "/System/Library/Fonts/Helvetica.ttc",
                           "C:/Windows/Fonts/segoeui.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
                           "/usr/share/fonts/TTF/DejaVuSans.ttf", "/usr/share/fonts/dejavu-sans-fonts/DejaVuSans.ttf"};
    for (const char *p : paths) {
        if (FILE *f = fopen(p, "rb")) fclose(f);  // a missing file is an assertion in ImGui, not a NULL return
        else continue;
        if (!g_font) g_font = io.Fonts->AddFontFromFileTTF(p, 34, &cfg);
        if (g_font && !g_font_big) { ImFontConfig b = cfg; b.FontNo = 0; g_font_big = io.Fonts->AddFontFromFileTTF(p, 56, &b); }
    }
    // the menu window itself: Baloo 2 SemiBold, as on the start screen (shipped, OFL), at its Settings window's sizes; the
    // FPS counter, overlays and on-screen keyboard keep the fonts above
    char baloo[1024];
    if (const char *f = getenv("LARECOMP_MENU_FONT")) strlcpy(baloo, f, sizeof baloo);  // (test) another weight / face
    if (getenv("LARECOMP_MENU_FONT") || rt_resource("Baloo2-SemiBold.ttf", "third_party/fonts/Baloo2/Baloo2-SemiBold.ttf", baloo, sizeof baloo)) {
        g_menu_font = io.Fonts->AddFontFromFileTTF(baloo, 39, &cfg);
        i18n_merge_fonts(io.Fonts, 39);  // (the menu language's other letters: ui/i18n.mm)
        g_menu_font_big = io.Fonts->AddFontFromFileTTF(baloo, 72, &cfg);
        i18n_merge_fonts(io.Fonts, 72);
    }
#ifdef __ANDROID__
    ui::add_fonts(io.Fonts, ui::px_per_dp(g_menu_init_h));  // (the menu's Karla faces: ui/ui_theme.mm)
    for (const char *p : {"/system/fonts/RobotoStatic-Regular.ttf", "/system/fonts/Roboto-Regular.ttf"}) {
        if (FILE *f = fopen(p, "rb")) fclose(f);
        else continue;
        g_overlay_font = io.Fonts->AddFontFromFileTTF(p, 48, &cfg);
        break;
    }
#endif
    // (Android has none of the files above: the touch controls' letters came out of ImGui's 13 px bitmap font, enlarged
    // to a button's size - blurred, #167. The menu's own faces instead, with the menu language's letters)
    if (!g_font && g_menu_font && g_menu_font_big) g_font = g_menu_font, g_font_big = g_menu_font_big;
    if (!g_font) g_font = io.Fonts->AddFontDefault();
    if (!g_font_big) g_font_big = g_font;
    if (!g_menu_font || !g_menu_font_big) g_menu_font = g_font, g_menu_font_big = g_font_big;
    if (!io.Fonts->Build()) {  // (a font ImGui couldn't read left the atlas empty: its upload crashed - ImGui's own font)
        fprintf(stderr, "[ui] the menu's fonts didn't build: ImGui's default font instead\n");
        io.Fonts->Clear();
        g_font = g_font_big = g_menu_font = g_menu_font_big = io.Fonts->AddFontDefault();
    } else io.Fonts->ClearInputData();  // (the font files, each face's own copy: a phone's CJK one is ~20 MB, seven faces)
    style_init();
#ifdef __APPLE__
    ImGui_ImplMetal_Init(dev);
#else
    vk_imgui_backend_init();
#endif
    g_inited = true;
}

static void drain_events(ImGuiIO &io) {
    pthread_mutex_lock(&q_lock);
    std::vector<QEvent> ev;
    ev.swap(q_events);
    pthread_mutex_unlock(&q_lock);
    for (const QEvent &q : ev) {
        switch (q.kind) {
        case QEvent::KEY: io.AddKeyEvent(q.key, q.down); break;
        case QEvent::ANALOG: io.AddKeyAnalogEvent(q.key, q.value > 0.1f, q.value); break;
        // (a finger: ImGui's touch source - it gives the item a frame under the pointer before the press; a tab,
        // which needs to have been hovered the frame before (overlap), ignored quick taps as a mouse's clicks)
        case QEvent::MOUSE_POS: {
            // (the window's pixels; the menus are drawn at the window images' size, smaller with Output resolution's
            // "Scaling to the screen: Display" - nvn/vulkan/device.c swap_size)
            float k = g_screen_h_px > 0 && io.DisplaySize.y > 0 ? io.DisplaySize.y / (float)g_screen_h_px : 1.0f;
            io.AddMouseSourceEvent(q.touch ? ImGuiMouseSource_TouchScreen : ImGuiMouseSource_Mouse);
            io.AddMousePosEvent(q.x * k, q.y * k);
            break;
        }
        case QEvent::MOUSE_BUTTON:
            io.AddMouseSourceEvent(q.touch ? ImGuiMouseSource_TouchScreen : ImGuiMouseSource_Mouse);
            io.AddMouseButtonEvent(q.button, q.down);
            break;
        case QEvent::WHEEL: io.AddMouseWheelEvent(q.x, q.y); break;
        case QEvent::TEXT: io.AddInputCharactersUTF8(q.text); break;
        }
    }
}

// Section header in the big font (Android: the Zonai look's heading).
static void header(const char *t) {
#ifdef __ANDROID__
    ui_zonai_heading(t, ImGui::GetFontSize() / 34);
    return;
#endif
    ImGui::PushFont(g_font_big);
    ImGui::TextColored(ImVec4(0.93f, 0.76f, 0.33f, 1), "%s", tr(t));
    ImGui::PopFont();
    ImGui::Separator();
    ImGui::Spacing();
}

static void hint(const char *t) {
    ImGui::PushTextWrapPos(0);
    ImGui::TextDisabled("%s", tr(t));
    ImGui::PopTextWrapPos();
}

// A row with a label on the left and a choice of options on the right (dpad left/right cycles).
// reserve: room kept free right of the combo (a button on the same line)
static bool choice(const char *label, int *value, const char *const *names, int n, float reserve = 0) {
    ImGui::PushID(label);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(tr(label));
    ImGui::SameLine(ImGui::GetContentRegionAvail().x * 0.45f);
    bool changed = false;
    ImGui::SetNextItemWidth(reserve > 0 ? -reserve : -1);
    // (the open list: taller, its scrollbar wide and its grab long enough for a finger, and it scrolls with a finger)
    ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, ImGui::GetFontSize() * 0.9f);
    ImGui::PushStyleVar(ImGuiStyleVar_GrabMinSize, ImGui::GetFontSize() * 2.0f);
    bool open_list = ImGui::BeginCombo("##c", tr(names[*value]), ImGuiComboFlags_HeightLarge);
    ImGui::PopStyleVar(2);
    if (open_list) {
        ui_touch_scroll();
        for (int i = 0; i < n; i++) {
            ImGui::PushID(i);  // (the shown names may repeat once translated)
            if (ImGui::Selectable(tr(names[i]), i == *value)) { *value = i; changed = true; }
            ImGui::PopID();
            if (i == *value) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    if (ImGui::IsItemFocused() && !ImGui::IsPopupOpen("##c")) {
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadRight) || ImGui::IsKeyPressed(ImGuiKey_RightArrow)) {
            *value = (*value + 1) % n; changed = true;
        }
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadLeft) || ImGui::IsKeyPressed(ImGuiKey_LeftArrow)) {
            *value = (*value + n - 1) % n; changed = true;
        }
    }
    ImGui::PopID();
    return changed;
}

static bool toggle(const char *label, bool *v) {
    const char *names[] = {"Off", "On"};
    int i = *v;
    bool ch = choice(label, &i, names, 2);
    *v = i;
    return ch;
}

extern "C" void renderer_get_scene_scale(float *sx, float *sy);  // (vulkan/textures.c: the 3D scene's)
extern "C" void renderer_get_scale(float *sx, float *sy);        // (the final image's)
extern "C" int input_pad_family(void);  // runtime/hle/input.c
extern "C" double output_scale_dynamic_factor(void);
extern "C" bool vk_present_scaled(void);  // (vulkan/exec.c: the last present scaled the final image up - Scaling filter)

static void tab_display(void) {
    float scale = ImGui::GetFontSize() / 34;
    opt_begin("##video", scale);
    opt_page("Video", "Adjust the picture and the performance on your device.");
    opt_section("Display");
    const char *aspects[] = {"Unlocked", "Original 16:9", "Stretched"};
    opt_choice("Aspect ratio", &g_settings.aspect, aspects, 3, ASPECT_UNLOCKED,
               "Unlocked: the view widens to fill screens wider than 16:9, and with game version 1.4.3 it also fills "
               "taller ones (16:10, 4:3), showing more above and below. Original 16:9: the game's own framing, with "
               "bars. Stretched: the 16:9 image stretched to fill the screen, for 4:3 and other narrower screens. "
               "Applies when the game starts again.");
#ifndef __ANDROID__  // (Android: always the whole screen)
    bool fs = g_settings.fullscreen;
    if (opt_toggle("Fullscreen", &fs, false, "Fills the screen. Also: F11, Alt+Enter or Cmd+Ctrl+F.")) {
        g_settings.fullscreen = fs;
        g_want_fullscreen_apply.store(true);
    }
#endif
#ifdef __ANDROID__
    opt_toggle("Show FPS", &g_settings.show_fps, false,
               "Shows the performance overlay: the frame rate and how the phone is doing. Drag it with a finger to move it; "
               "double-tap it to switch detailed / compact / frame rate only.");
    // (folded by default: nine rows under Show FPS crowded the page. The what-it-shows rows: the detailed style's six,
    // the compact line's three - frame rate, memory, temperatures; the frame rate alone has none)
    static bool overlay_open;
    if (g_settings.show_fps) {  // (ui/perf_overlay.mm; LASRecompAndroid's, with Swap2-Native's overlay's settings - BOTW's)
        opt_indent(1);
        if (opt_action("Overlay settings", overlay_open ? "Hide" : "Show",
                       "The overlay's style, size, opacity and background, and what it shows."))
            overlay_open = !overlay_open;
    }
    if (g_settings.show_fps && overlay_open) {
        static const char *styles[] = {"Detailed", "Compact", "Frame rate only"};
        if (g_settings.overlay_style < 0 || g_settings.overlay_style > 2) g_settings.overlay_style = 0;
        opt_choice("Overlay style", &g_settings.overlay_style, styles, 3, 0,
                   "Detailed: the GPU, frame rate and frame time with 48 s charts, CPU clock caps, temperatures, battery, "
                   "free memory and thermal state. Compact: one line - frame rate, frame time, RAM and temperatures, each "
                   "of them can be hidden below. Frame rate only: just the number. Double-tap the overlay to switch; drag "
                   "it to move it.");
        if (g_settings.overlay_scale < 40 || g_settings.overlay_scale > 150) g_settings.overlay_scale = 75;
        if (g_settings.overlay_opacity < 20 || g_settings.overlay_opacity > 100) g_settings.overlay_opacity = 100;
        if (g_settings.overlay_bg < 0 || g_settings.overlay_bg > 100) g_settings.overlay_bg = 100;
        opt_int("Overlay size", &g_settings.overlay_scale, 40, 150, 5, 75, "%d%%", "How big the overlay's text is.");
        opt_int("Overlay opacity", &g_settings.overlay_opacity, 20, 100, 5, 100, "%d%%",
                "How see-through the overlay is: lower lets more of the game show through.");
        opt_int("Overlay background", &g_settings.overlay_bg, 0, 100, 10, 100, "%d%%",
                "The panel behind the text: 0% leaves the text alone over the game, with a dark outline to keep it "
                "readable. The opacity above still applies to all of it.");
        opt_toggle("Color the frame rate", &g_settings.overlay_fps_color, false,
                   "The frame rate in green while it holds the rate chosen in Frame rate, yellow a little below it, red "
                   "well below it.");
        static const struct { int bit; const char *label, *desc; } items[] = {
            {OVERLAY_FPS, "Frame rate and frame time", "The game's frames a second and the time of one; with frame "
                                                       "generation, the game's > the shown rate."},
            {OVERLAY_THROTTLE, "Thermal state", "Android's thermal state, T: 0 (none) to 6 (shutdown): how much the phone is "
                                                "holding back for heat."},
            {OVERLAY_GPU, "GPU time", "The GPU's time for one frame."},
            {OVERLAY_CPU, "CPU clock caps", "Each CPU cluster's current top clock against its highest."},
            {OVERLAY_BATTERY, "Battery and temperatures", "The SoC's and the battery's temperature, and the battery's level."},
            {OVERLAY_MEMORY, "Memory", "The game's memory (and its chart) and the phone's free memory."},
        };
        if (g_settings.overlay_style != 2)
            for (const auto &it : items) {
                if (g_settings.overlay_style == 1 && !(it.bit & (OVERLAY_FPS | OVERLAY_BATTERY | OVERLAY_MEMORY)))
                    continue;  // (not on the compact line)
                bool on = (g_settings.overlay_items & it.bit) != 0;
                if (opt_toggle(it.label, &on, true, it.desc))
                    g_settings.overlay_items = on ? g_settings.overlay_items | it.bit : g_settings.overlay_items & ~it.bit;
            }
        // (detailed and compact - the line shows it after the frame time - and off by default: settings.h; Frame rate
        // only stays the number alone)
        if (g_settings.overlay_style != 2) {
            bool on = (g_settings.overlay_items & OVERLAY_LOW1) != 0;
            if (opt_toggle("1% Low", &on, false,
                           "The frame rate of the slowest 1% of the game's frames over the last 10 s: it drops with the "
                           "stutters a steady average hides. Shows -- until 100 frames; starts over after the menu, the "
                           "background or a restart."))
                g_settings.overlay_items = on ? g_settings.overlay_items | OVERLAY_LOW1 : g_settings.overlay_items & ~OVERLAY_LOW1;
        }
    }
    if (g_settings.show_fps) opt_indent(-1);
#else
    opt_toggle("Show FPS", &g_settings.show_fps, false, "Shows the frame rate in the top right corner.");
#endif
#ifdef __ANDROID__
    opt_toggle("Touch controls", &g_settings.touch_controls, false,
               "On-screen buttons and stick while no controller is connected. The back button opens this menu.");
    {
        // BOTW 1.8.2: up to 60 (hle/framepace.c keeps the game's clock right at any rate). TOTK 1.4.3 (30 on the
        // Switch): its frame controller may pick 60 and the world steps by the measured time (nvn/objects.c rt_fps60).
        extern int g_game_version;
        // (before the game loads - the menu on the start screen - its version is 0: the data root's, 1.4.3, so a 60
        // isn't shown missing and set back to 30)
        int version = g_game_version ? g_game_version : 143;
        bool sixty = version == 182 || version == 143;
        if (!sixty && g_settings.fps_mode > 1) g_settings.fps_mode = 1;
        if (version != 143 && g_settings.fps_mode == 5) g_settings.fps_mode = 2;  // (Unlocked: TOTK only)
        static const char *fr[] = {"Auto (20 / 30)", "30 fps"};
        static const char *fr60[] = {"Auto (30 / 60)", "30 fps", "60 fps", "20 fps", "40 / 45 fps", "Unlocked (up to 120 fps)"};
        opt_choice("Frame rate", &g_settings.fps_mode, sixty ? fr60 : fr, sixty ? (version == 143 ? 6 : 5) : 2, 1,
                   sixty ? "Auto: 60 fps where your device keeps up, 30 where it doesn't (the game's clock stays right "
                           "either way). 30 fps: steady and cooler - the phone heats less. 60 fps: always aims for 60."
                         : "Auto: the game's own pacing, as on the Switch. 30 fps: never more than 30 frames a "
                           "second.");
        // (the game's own 60 / 30 pick, where it decides - Auto, 60, 40 / 45: native.c fix_hyst_*, totk-android's)
        if (sixty && g_settings.fps_mode != 1 && g_settings.fps_mode != 3)
            opt_toggle("Hold 60 fps through short dips", &g_settings.fps60_hysteresis, false,
                       "The game drops from 60 to 30 fps after 3 late frames in a row. On: only after 7 in a row, and it "
                       "tries 60 again sooner, so short dips stay at 60. It measured worse on some devices: try it and keep "
                       "it if the game feels smoother.");
    }
#endif

#ifdef __ANDROID__
    if (g_settings.fps_mode == 4) ImGui::TextWrapped("%s", tr("40 fps on a 120 Hz display, 45 on 90 Hz, 30 on 60 Hz."));
    if (g_settings.fps_mode == 5)
        ImGui::TextWrapped("%s", tr("As fast as your device draws, up to the screen's fastest refresh (at most 120 fps). The game's clock "
                                    "stays right. Cutscenes stay at 30. The phone works harder and heats more."));
    {   // S2NFG (nvn/vulkan/s2nfg.c): frames from the game's own depth and camera, in LSFG's place
        bool on = g_settings.lsfg && g_settings.fg_engine == FG_S2NFG;
        const char *why = "";
        int st = vk_framegen_status(&why);
        char d[1536];
        snprintf(d, sizeof d, "%s\n\n%s: %s", tr("Experimental. Shows one frame made between the game's own, from the game's own depth and "
                 "camera, for smoother motion as the camera moves. Needs no file and doesn't hold the game's frame back; what moves by "
                 "itself (characters, animals) stays at the game's frame rate. It takes LSFG's place."), tr("State"),
                 !on || !st ? tr("off") : st == 1 ? tr("generating") : st == 2 ? tr("on, waiting for the game's 3D world")
                 : st == 3 ? tr("on: the display has no refresh left for a generated frame") : why);
        if (opt_toggle("Neural frame generation (S2NFG)", &on, false, d)) {
            g_settings.lsfg = on;
            g_settings.fg_engine = on ? FG_S2NFG : FG_LSFG;
        }
    }
    {   // Frame generation (Lossless Scaling's LSFG with the player's own Lossless.dll: nvn/vulkan/framegen.c)
        static const char *fg[] = {"Off", "2x", "3x", "4x"};
        bool lsfg = g_settings.lsfg && g_settings.fg_engine == FG_LSFG;
        int v = lsfg ? g_settings.lsfg_mult - 1 : 0;
        if (opt_choice("Frame generation (LSFG)", &v, fg, 4, 0,
                       "Shows frames made between the game's own, for smoother motion (Lossless Scaling's frame "
                       "generation). Needs your own Lossless.dll from Lossless Scaling: put it in the LSFG or Download folder "
                       "of the phone's storage. Adds a little delay and needs a spare GPU; 2x on 30 fps shows 60.")) {
            g_settings.lsfg = lsfg = v > 0;
            g_settings.fg_engine = FG_LSFG;
            if (v > 0) g_settings.lsfg_mult = v + 1;
        }
        if (lsfg) {
            static const char *fl[] = {"Auto", "25%", "50%", "75%", "100%"};
            static const int flv[] = {0, 25, 50, 75, 100};
            int k = 0;
            for (int i = 0; i < 5; i++) if (flv[i] == g_settings.lsfg_flow) k = i;
            if (opt_choice("Motion estimation", &k, fl, 5, 3,
                           "The resolution the motion between frames is measured at: lower is faster, higher looks cleaner. "
                           "Auto: the game's own."))
                g_settings.lsfg_flow = flv[k];
            std::string fgs = vk_fg_built() ? fg_status_text(vk_fg_status()) : tr("Not in this build.");
            if (!fgs.empty()) opt_info("Frame generation (LSFG)", "", fgs.c_str());
            if (vk_fg_built()) {  // (a copy in the app's own files: read without All files access; BOTWRecomp e3ccd7a)
                void launcher_pick_lsfg_dll(void);
                std::string launcher_lsfg_import_msg(void);
                std::string m = launcher_lsfg_import_msg();
                char id[900];
                snprintf(id, sizeof id, "%s%s%s", tr("Picks your Lossless.dll with Android's file picker and keeps a copy "
                         "in the app's own files, which the app can always read - for when it says it can't open the "
                         "file where you put it."), m.empty() ? "" : "\n\n", m.c_str());
                if (opt_button("Import Lossless.dll", id, "Import")) launcher_pick_lsfg_dll();
            }
        }
    }
#endif
    opt_section("Rendering");
    // display order -> RES_* (the ini / enum order predates the menu order)
    // (up to 4x: 7680 x 4320, 8K - more only ran out of GPU memory, and sat next to 75% in the list)
    // (Match display in the middle: left from it 75% / 50% / 25%, right Dynamic then 1x-4x; user 2026-10-11)
#ifdef __ANDROID__  // (3x / 4x: 4K / 8K, beyond a phone)
    static const char *res[] = {"25%", "50%", "75%", "Match display", "Dynamic", "1x", "2x"};
    static const int res_mode[] = {RES_Q25, RES_Q50, RES_Q75, RES_MATCH, RES_DYNAMIC, 1, 2};
#else
    static const char *res[] = {"25%", "50%", "75%", "Match display", "Dynamic", "1x", "2x", "3x", "4x"};
    static const int res_mode[] = {RES_Q25, RES_Q50, RES_Q75, RES_MATCH, RES_DYNAMIC, 1, 2, 3, 4};
#endif
    enum { RES_MATCH_AT = 3 };
    enum { NRES = sizeof res_mode / sizeof res_mode[0] };
    {
        int ri = RES_MATCH_AT;
        for (int i = 0; i < NRES; i++) if (res_mode[i] == g_settings.res_mode) ri = i;
        float sx, sy;
        renderer_get_scene_scale(&sx, &sy);
        char d[1280];  // (Russian: 642 bytes before the Dynamic part)
        int n = snprintf(d, sizeof d, tr("How sharp the 3D image is (the HUD is drawn at the Output resolution). Match "
                                         "display: the final image's resolution (your screen's, unless Output resolution is "
                                         "lower). Dynamic: as sharp as your GPU keeps at "
                                         "full speed. 1x-2x: the Switch's 900p times that. 75%% / 50%% / 25%%: a share of the "
                                         "display, for slower devices.\n\nRendering the 3D image at %.0f x %.0f."),
                         1600.0 * sx, 900.0 * sy);
        if (g_settings.res_mode == RES_DYNAMIC && n > 0 && n < (int)sizeof d)
            snprintf(d + n, sizeof d - n, tr(" Dynamic: %.0f%% of the display right now."), output_scale_dynamic_factor() * 100);
        if (opt_choice("Internal resolution", &ri, res, NRES, RES_MATCH_AT, d, false)) g_settings.res_mode = res_mode[ri];
    }
    {   // bilinear next to each OS's own upscaler (MetalFX on macOS) or AMD FSR 1 and Snapdragon GSR 1 (Vulkan)
#ifdef __APPLE__
        static const char *ups[] = {"Bilinear", "MetalFX"};
        static const int up_mode[] = {UPSCALE_BILINEAR, UPSCALE_METALFX};
        const char *ud = "How the image is scaled up to the window when it renders at a lower resolution. MetalFX: Apple's "
                         "upscaler, sharper. Bilinear: plain and soft.";
#else
#ifdef __ANDROID__
        static const char *ups[] = {"Bilinear", "AMD FSR 1", "Snapdragon GSR 1", "S2NSR"};
        static const int up_mode[] = {UPSCALE_BILINEAR, UPSCALE_FSR1, UPSCALE_SGSR1, UPSCALE_S2NSR};
#else
        static const char *ups[] = {"Bilinear", "AMD FSR 1", "Snapdragon GSR 1"};
        static const int up_mode[] = {UPSCALE_BILINEAR, UPSCALE_FSR1, UPSCALE_SGSR1};
#endif
        const char *ud = "How the 3D image is scaled up to the screen when it renders at a lower resolution. AMD FSR 1: "
                         "edge-aware upscaling and sharpening, the sharpest, two passes. Snapdragon GSR 1: one light pass, "
                         "softer and more natural, the faster (made for phones, works on any GPU). Bilinear: plain and soft.";
#endif
        int NUP = sizeof up_mode / sizeof up_mode[0];
        int ui = 1;
        char udm[2048];
#ifdef __ANDROID__
        {   // (S2NSR last: only with the NPU's helper in this APK and an NPU it knows; chosen without them, SGSR 1 is used)
            const char *no = "";
            if (!vk_nsr_offered(NULL)) {
                NUP--;
                if (g_settings.upscaler == UPSCALE_S2NSR) ui = 2;
            } else {
                int n = snprintf(udm, sizeof udm, "%s\n\n%s", tr(ud),
                                 tr("S2NSR (experimental): Swap2 Neural Super Resolution, the upscale corrected by a "
                                    "small network on the Snapdragon's NPU, trained on this game. Without its weights "
                                    "file it only sharpens."));
                if (g_settings.upscaler == UPSCALE_S2NSR && vk_nsr_status(&no) < 0 && n > 0 && n < (int)sizeof udm - 2) {
                    n += snprintf(udm + n, sizeof udm - n, "\n\n");
                    snprintf(udm + n, sizeof udm - n, tr("S2NSR isn't working (Snapdragon GSR 1 is used instead): %s"), no);
                }
                ud = udm;
            }
        }
#endif
        for (int i = 0; i < NUP; i++) if (up_mode[i] == g_settings.upscaler) ui = i;
        char udm2[2560];
        if (g_settings.res_mode == RES_MATCH) {  // (renders at the window's size: nothing to scale up)
            snprintf(udm2, sizeof udm2, tr("%s\n\nNot used at Match display: the game already renders at your display's resolution."), tr(ud));
            ud = udm2;
            opt_disable_next();
        }
#ifdef __ANDROID__
        enum { UP_DEFAULT = 2 };  // (Snapdragon GSR 1: settings.c)
#else
        enum { UP_DEFAULT = 1 };
#endif
        if (opt_choice("Upscaler", &ui, ups, NUP, UP_DEFAULT, ud)) g_settings.upscaler = up_mode[ui];
    }
    {   // the final image's lines (nvn/output_scale.c): the screen's, or fewer, scaled up to it when presented
        static const char *outs[] = {"Auto", "Screen", "1080p", "900p", "720p", "540p"};
        static const int out_lines[] = {OUT_AUTO, 0, 1080, 900, 720, 540};
        int oi = 1;
        for (int i = 0; i < 6; i++) if (out_lines[i] == g_settings.out_lines) oi = i;
        float ox, oy;
        renderer_get_scale(&ox, &oy);
        char od[2048];
        int on = snprintf(od, sizeof od, tr("How many pixels the final image has - the 3D scene once scaled up, and the HUD - before "
                                   "it reaches the screen. Screen: your screen's own, the sharpest. 1080p / 900p / 720p: "
                                   "fewer, scaled up at the very end: the game's last passes and the upscaler cost less "
                                   "(most on big and wide screens), the HUD and text are a little softer. Match display "
                                   "(Internal resolution) follows it.\n\nThe final image is %.0f x %.0f."),
                 1920.0 * ox, 1080.0 * oy);
        if (on > 0 && on < (int)sizeof od)
            snprintf(od + on, sizeof od - on, "\n\n%s", vk_low_ram()
                         ? tr("Auto: 720p at most, with RAM saving on - on these devices the GPU is the limit, and the "
                              "last passes at more lines cost it frames.")
                         : tr("Auto: 1080p on screens with more lines than that, where it costs the GPU the most; the "
                              "screen's own on the others."));
#ifdef __ANDROID__
        enum { OUT_DEFAULT = 0 };  // (Auto: settings.c)
#else
        enum { OUT_DEFAULT = 1 };
#endif
        if (opt_choice("Output resolution", &oi, outs, 6, OUT_DEFAULT, od, false)) g_settings.out_lines = out_lines[oi];
#ifdef __ANDROID__
        {   // who scales that image up to the screen (nvn/vulkan/device.c swap_size): the GPU's last pass, or the display
            static const char *scalers[] = {"GPU", "Display"};
            int si = g_settings.out_display ? 1 : 0;
            if (g_settings.out_lines == 0) opt_disable_next();  // (Screen: nothing to scale)
            if (opt_choice("Scaling to the screen", &si, scalers, 2, 0,
                           "How Output resolution's image is scaled up to the screen. GPU: in the game's last pass, at "
                           "the screen's resolution. Display: the screen's own hardware scales it, so the last pass and "
                           "the menus are drawn with fewer pixels and the GPU has a little more room (about 3% on a "
                           "Mali-G68 at 540p). The menus and touch controls look a little softer. Only applies when "
                           "Output resolution has fewer lines than the screen.", false))
                g_settings.out_display = si == 1;
        }
        {   // the GPU's resize of that image to the screen (nvn/vulkan/exec.c vk_present_draw): the present's own filter
            static const char *filters[] = {"Nearest neighbor", "Bilinear", "Bicubic", "AMD FSR 1"};
            static const int filter_id[] = {SCALE_FILTER_NEAREST, SCALE_FILTER_BILINEAR, SCALE_FILTER_BICUBIC, SCALE_FILTER_FSR1};
            enum { NFILTER = sizeof filter_id / sizeof filter_id[0], FILTER_DEFAULT = 1 };  // (Bilinear: settings.c)
            int fi = FILTER_DEFAULT;
            for (int i = 0; i < NFILTER; i++) if (filter_id[i] == g_settings.scale_filter) fi = i;
            const char *fd = "How the GPU resizes the final image - the 3D scene and the HUD - to the screen when Output "
                             "resolution has fewer lines than it. Bilinear: smooth, the default. Bicubic: sharper edges and "
                             "text, more GPU work: about 6 ms on a Mali-G68 at 1920 x 1080 (9.3 to 8.8 fps). Nearest "
                             "neighbor: no smoothing, hard pixels, uneven at most "
                             "sizes. AMD FSR 1: AMD FidelityFX's edge-aware upscaling and sharpening, the sharpest, two more "
                             "passes over the whole screen: about 1 ms of a Snapdragon 8 Elite's frame at 2560 x 1440, but "
                             "about 18 ms on a Mali-G68 at 1920 x 1080, where it lowers the frame rate (9.5 to 8.1 fps). The "
                             "3D scene's own upscale is the Upscaler's.";  // (Mali: docs/FILTROS-ESCALA-2026-12-13.md)
            char fdm[2048];
            // (Display at work: the menus' - the window images' - lines below the screen's, device.c swap_size)
            bool by_display = g_screen_h_px > 0 && ImGui::GetIO().DisplaySize.y + 1 < (float)g_screen_h_px;
            if (by_display || !vk_present_scaled()) {  // (drawn 1:1: the present's bilinear, the choice kept)
                snprintf(fdm, sizeof fdm, "%s\n\n%s", tr(fd),
                         by_display ? tr("Not used with Scaling to the screen: Display - the screen's hardware scales the "
                                         "image with its own filter.")
                                    : tr("Not used now: the final image already has your screen's resolution."));
                fd = fdm;
                opt_disable_next();
            }
            if (opt_choice("Scaling filter", &fi, filters, NFILTER, FILTER_DEFAULT, fd, false))
                g_settings.scale_filter = filter_id[fi];
        }
#endif
    }
    static const char *aa[] = {"Off", "SMAA", "FXAA"};
    opt_choice("Anti-aliasing", &g_settings.antialias, aa, 3, AA_OFF,
               "Smooths jagged edges of the game image before it is scaled to the window. SMAA: finds the edges and "
               "blends only along them, so textures stay sharp. FXAA: a single, cheaper pass that also softens the image "
               "a little. Most useful at a lower internal resolution.");
    {   // The game's own rendering costs (runtime/native.c: shadow map size, its FXAA, the far plane). They apply at once.
        static const char *shadows[] = {"Game", "Lower", "Lowest"};
        static const int shadow_px[] = {0, 288, 256};
        int si = g_settings.shadow_res == 288 ? 1 : g_settings.shadow_res == 256 ? 2 : 0;
        if (opt_choice("Shadow quality", &si, shadows, 3, 0,
                       "The size of the sun's shadow maps. Lower ones cost the GPU less, with softer, blockier shadows. "
                       "It may help a weaker GPU; on a Snapdragon 8 Elite it made no difference.", false))
            g_settings.shadow_res = shadow_px[si];
        opt_toggle("Shadows", &g_settings.shadows, true,
                   "The game's shadows: of the sun, of Link and of everything around. Off: none are drawn - the picture is "
                   "flatter and evenly lit, for a little less GPU work each frame; only worth it on a phone at its limit. "
                   "Applies at once.");
        opt_toggle("Game's anti-aliasing", &g_settings.game_fxaa, true,
                   "The game's own FXAA pass, apart from the Anti-aliasing above. Off saves a little GPU time; edges and "
                   "grass shimmer more.");
        static const char *dists[] = {"Game", "12 km", "8 km", "5 km"};
        static const int dist_m[] = {0, 12000, 8000, 5000};
        int di = g_settings.far_clip == 12000 ? 1 : g_settings.far_clip == 8000 ? 2 : g_settings.far_clip == 5000 ? 3 : 0;
        if (opt_choice("Draw distance", &di, dists, 4, 0,
                       "How far the camera draws; the game's goes to 25 km. Shorter can cut the farthest scenery from view. "
                       "The world, its objects and their behavior are not changed, only what is drawn.", false))
            g_settings.far_clip = dist_m[di];
        // The shadow passes the drawing thread records (native.c fix_shadow_cascades / fix_point_shadows): off by default, no
        // measurement of their cost in looks or in frames yet (totk-android's patches)
        static const char *casc[] = {"Game", "3", "2", "1"};
        static const int casc_n[] = {0, 3, 2, 1};
        int ci = g_settings.shadow_cascades == 3 ? 1 : g_settings.shadow_cascades == 2 ? 2 : g_settings.shadow_cascades == 1 ? 3 : 0;
        if (opt_choice("Sun shadow cascades", &ci, casc, 4, 0,
                       "The sun's shadow is drawn in 4 cascades, each a ring of the world around you at its own sharpness. Fewer "
                       "cascades are fewer shadow draws for the CPU, but the shadow reaches less far and the farther ground "
                       "goes unshadowed. It can help where the CPU is the limit.", false))
            g_settings.shadow_cascades = casc_n[ci];
        static const char *pts[] = {"Game", "4", "2", "1"};
        static const int pts_n[] = {0, 4, 2, 1};
        int pi = g_settings.point_shadows == 4 ? 1 : g_settings.point_shadows == 2 ? 2 : g_settings.point_shadows == 1 ? 3 : 0;
        if (opt_choice("Point light shadows", &pi, pts, 4, 0,
                       "How many torches, lamps and fires at once cast a shadow; the game's own number is the limit, this only "
                       "lowers it. Fewer are fewer shadow draws for the CPU, and lights past the limit cast none. Applies the "
                       "next time the game sets up its lights: restart TOTKDroid.", false))
            g_settings.point_shadows = pts_n[pi];
    }
#ifdef __ANDROID__
    opt_toggle("Sync lag", &g_settings.sync_lag, true,
               "The game starts its next frame while the GPU still finishes the last one: a few more fps. What the game reads "
               "back from the GPU then comes a frame late, and Link's legs can sink into the ground while he stands "
               "still. Turn it off if that bothers you. Applies at once.");
    opt_toggle("Wait for shaders", &g_settings.shader_wait, false,
               "On: a draw waits for its shader to be built - nothing flickers or pops in, but the game stops for a moment "
               "when a new one is built. Off: it's skipped until its shader is ready - smoother, but scenery, grass or "
               "shadows may be missing for a few frames. Applies the next time the game starts.");
    opt_toggle("Pipeline prewarming", &g_settings.pipe_prewarm, false,
               "Records the graphics pipelines used in the world and builds them on background workers while the game "
               "loads, so fewer draws are skipped or wait when you enter the world. Off by default: in this game it helps little yet. Applies the next time "
               "the game starts.");
    opt_toggle("32-bit shader math", &g_settings.shader_int32, false,
               "Translates the game's shaders with 32-bit address math, the path used for drivers without 64-bit "
               "integers (Adreno 6xx / 7xx and Mali stock drivers). Try it if lighting, grass or text are missing or wrong "
               "on your GPU. Applies to shaders translated from now on: restart the app for all of them.");
    {   // RAM saving (vulkan/exec.c vk_low_ram): read once as the app starts
        void launcher_restart_app(void);  // (ui/launcher.mm)
        static const char *ram[] = {"Automatic", "On", "Off"};  // display order -> low_ram -1 / 1 / 0
        int ri = g_settings.low_ram < 0 ? 0 : g_settings.low_ram ? 1 : 2;
        bool autolow = vk_low_ram_auto(NULL);
        if (opt_choice("RAM saving", &ri, ram, 3, 0,
                       autolow ? "For devices with 4 GB of RAM or less, where Android closes the game when memory runs out: "
                                 "smaller GPU buffers, compressed textures at "
                                 "half size, and the drawing thread on a fast core. Uses less memory and is faster on such "
                                 "devices; textures can look a little softer. Automatic: on for this device. Applies when "
                                 "TOTKDroid restarts."
                               : "For devices with 4 GB of RAM or less, where Android closes the game when memory runs out: "
                                 "smaller GPU buffers, compressed textures at "
                                 "half size, and the drawing thread on a fast core. Uses less memory and is faster on such "
                                 "devices; textures can look a little softer. Automatic: off for this device (more than 4 GB). "
                                 "Applies when TOTKDroid restarts."))
            g_settings.low_ram = ri == 0 ? -1 : ri == 1 ? 1 : 0;
        bool want = g_settings.low_ram < 0 ? autolow : g_settings.low_ram != 0;
        if (want != vk_low_ram() && !getenv("LARECOMP_LOW_RAM") &&
            opt_button("Restart to apply RAM saving", "Closes TOTKDroid and opens it again with the new setting. "
                                                      "Progress since the game's last save is lost.", "Restart"))
            ImGui::OpenPopup("##ram_restart");
        if (ui::confirm("##ram_restart", "Restart the app?", "TOTKDroid closes and opens again with the new setting. "
                        "Progress since the game's last save is lost.", "Restart", true) == 1)
            launcher_restart_app();
    }
#endif
    opt_end();
}

static void tab_audio(void) {
    opt_begin("##audio", ImGui::GetFontSize() / 34);
    opt_page("Audio", "The game's sound, its places and its cutscenes.");
    opt_section("Sound");
    float pct = roundf(g_settings.volume * 100);
    if (opt_slider("Volume", &pct, 0, 200, 5, 100, "%g%%",
                   "The game's volume. 100% is the game's own level; above it, louder."))
        g_settings.volume = pct / 100.0f;
    opt_toggle("Reverb", &g_settings.reverb, true,
               "The game's reverb effect (echo in caves and big rooms).");
    opt_toggle("Movie audio", &g_settings.movie_audio, true,
               "Sound in the game's movies (cutscenes played as video). Applies the next time a movie starts.");
    opt_end();
}

// Quit: back to the start screen (in game: the game reboots to it) or out to the desktop. Each asks first (progress
// since the last save is lost); B / Esc or Cancel backs out.
extern "C" void rt_request_reboot(int kind);  // runtime/main.c (RT_REBOOT_TITLE = 2: the start screen)
static void tab_quit(float scale, bool in_game) {
    const char *lost = in_game ? tr(" Progress since your last save is lost.") : "";
    char d1[320], d2[320];
    snprintf(d1, sizeof d1, tr("Leaves the game and goes back to the TOTKDroid start screen.%s"), lost);
    snprintf(d2, sizeof d2, tr("Closes TOTKDroid.%s"), lost);
    opt_begin("##quit", scale);
    opt_page("Quit", "Choose where to go.");
    opt_section("Quit");
    if (!in_game) opt_disable_next();  // (already on it)
    if (opt_button("Return to start", in_game ? d1 : "You're on the start screen.", "Return", ui::Z_HOME))
        ImGui::OpenPopup("##quit_start");
    if (opt_button("Close app", d2, "Close", ui::Z_EXIT)) ImGui::OpenPopup("##quit_app");
    opt_end();
    // (each asks first: progress since the last save is lost; Cancel, B or back keeps the game)
    bool start = ui::confirm("##quit_start", "Return to the start screen?", d1, "Return to start", true) == 1;
    bool app = ui::confirm("##quit_app", "Close TOTKDroid?", d2, "Close app", true) == 1;
    if (start || app) {
        settings_save();
        if (start) {
            rt_request_reboot(2);
            set_open(false);
        } else {
            SDL_Event q = {};
            q.type = SDL_EVENT_QUIT;
            SDL_PushEvent(&q);
        }
    }
}

// amiibo (services/nfp.c, ported from BOTWRecomp): a figure picked here is "touched" on the game's virtual reader. At the
// top of Controls while the game looks for one (the Purah Pad's amiibo ability: a second tap on the touch controls' power
// opens the menu here), lower down otherwise.
extern "C" int nfp_amiibo_count(void);
extern "C" const char *nfp_amiibo_name(int i);
extern "C" void nfp_touch(int i);
extern "C" void nfp_lift(void);
static void amiibo_section(int state) {
    static int pick;
    static std::vector<const char *> names;
    if (names.empty())
        for (int i = 0; i < nfp_amiibo_count(); i++) names.push_back(nfp_amiibo_name(i));
    opt_section("amiibo");
    if (!names.empty())
        opt_choice("amiibo", &pick, names.data(), (int)names.size(), 0,
                   state == 1 ? "The game is looking for an amiibo: pick one and touch it."
                   : state == 2 ? "An amiibo is on the reader."
                                : "Choose the amiibo ability on the Purah Pad (the ability wheel) and aim it, then open this "
                                  "menu and touch an amiibo here. Each figure gives its items once a day, as on the Switch.");
    if (state == 1 && opt_button("Touch the amiibo", "", "Touch")) {
        nfp_touch(pick);
        set_open(false);  // (back to the game, which reads it)
    }
    if (state == 2 && opt_button("Lift the amiibo", "", "Lift")) nfp_lift();
}

static void tab_about(void) {
    float scale = ImGui::GetFontSize() / 34;
    opt_begin("##controls", scale);
    opt_page("Controls", "Touch, motion and the connected devices.");
    int nfp_state = nfp_reader_state();
    if (nfp_state) amiibo_section(nfp_state);
    opt_section("System language");
    {
        // what the game is told the console's language is: its text follows this (runtime/settings.c)
        char autol[96];
        snprintf(autol, sizeof autol, tr("Auto (%s)"), tr(settings_language_name()));
        const char *names[N_LANGUAGES];
        names[0] = autol;
        for (int i = 1; i < N_LANGUAGES; i++) names[i] = g_language_names[i];
        if (opt_choice("Language", &g_settings.language, names, N_LANGUAGES, 0,
                       "The game's text language, as its own system setting, and the app's menus' too (Auto: the phone's). "
                       "The game's text changes when the game restarts (Quit -> Title screen, then Play); the menus when "
                       "the app starts again."))
            settings_save();
    }
    opt_section("Controls");
    if (opt_toggle("Motion controls", &g_settings.motion, true,  // (runtime/hle/motion.c)
                   "The phone's gyroscope - or a controller's that has one - aims the bow and the Purah Pad's camera and "
                   "tilts the shrines' motion puzzles, as the Switch's motion controls do. The game's own options can turn "
                   "motion aiming off."))
        settings_save();
    {
        static const char *const sources[] = {"Auto", "Phone", "Controller"};
        if (opt_choice("Motion sensor", &g_settings.motion_source, sources, 3, 0,
                       "Auto: a controller's gyroscope once it sends live readings, the phone's otherwise. Phone: always the "
                       "phone's - for a controller that says it has a gyroscope but doesn't. Controller: only the controller's."))
            settings_save();  // (runtime/hle/motion.c)
    }
    if (opt_toggle("Phone motion like the Switch's screen", &g_settings.motion_flat, false,  // (hle/motion.c, #211 #247)
                   "Off: the phone moves the aim as a controller would. On: as the Switch's own screen in handheld mode - "
                   "try it if tilting the phone turns the aim, and turning it tilts."))
        settings_save();
    if (g_settings.rumble < 0 || g_settings.rumble > 300) g_settings.rumble = 100;
    if (opt_int("Vibration", &g_settings.rumble, 0, 300, 25, 100, "%d%%",
                "The game's rumble: on the controller's motors, or the phone's own vibrator without a controller. 0%: off."))
        settings_save();
    if (!nfp_state) amiibo_section(0);
    opt_group_end();
    controls_bindings_draw(scale);
    opt_section("Menu");
#ifdef __ANDROID__
    opt_info("Open and close", "", "The menu button on the screen, the back button, or the controller's Home / Xbox / "
                                   "PlayStation button, or Back + Start.");
    opt_info("Controller", "", "L / R switch tabs; B goes back.");
#else
    opt_info("Open and close", "", "F1, Esc, the controller's Home / Xbox / PlayStation button, or Back + Start.");
    opt_info("Controller", "", "L / R (Q / E) switch tabs; B (Esc) goes back. Fullscreen: F11 / Alt+Enter.");
#endif
    opt_end();
}

// Reboot (runtime/main.c): the game is gone - menu and name dialog close; the ImGui context stays.
RT_ON_RESET(menu_reset) {
    set_open(false);
    g_kbd = 0;
    osk_cancel();
    pthread_mutex_lock(&q_lock);
    q_events.clear();
    pthread_mutex_unlock(&q_lock);
}

static int name_filter(ImGuiInputTextCallbackData *d) { return d->EventChar < 0x20 ? 1 : 0; }
// The name's length in characters, not bytes (UTF-8: an accented letter is two), and cut to max of them
static int u8_len(const char *s) { int n = 0; for (; *s; s++) n += ((unsigned char)*s & 0xc0) != 0x80; return n; }
static void u8_cut(char *s, int max) {
    for (int n = 0; *s; s++)
        if (((unsigned char)*s & 0xc0) != 0x80 && n++ == max) { *s = 0; return; }
}
static const char *kbd_title(void) { return g_kbd_prompt[0] ? g_kbd_prompt : tr("Enter your name"); }

#ifdef __ANDROID__
// Touch (no controller): typed with Android's keyboard, which covers the lower half - so at the top, in the menu's
// larger font, with OK / Cancel buttons (there's no Enter / Esc to press; the keyboard's own Enter still confirms)
static void keyboard_draw_touch(ImGuiIO &io, float scale, bool appearing) {
    float w = fminf(io.DisplaySize.x * 0.8f, 1700 * scale);
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.04f), ImGuiCond_Always, ImVec2(0.5f, 0));
    ImGui::SetNextWindowSize(ImVec2(w, 0), ImGuiCond_Always);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(36 * scale, 28 * scale));
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(24 * scale, 14 * scale));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(24 * scale, 20 * scale));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 18 * scale);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 12 * scale);
    ImGui::Begin("##kbd", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                                    ImGuiWindowFlags_AlwaysAutoResize);
    ImFont *big = g_menu_font_big ? g_menu_font_big : g_font_big, *small = g_menu_font ? g_menu_font : g_font;
    ImGui::PushFont(big);
    ImGui::TextColored(ImVec4(0.93f, 0.76f, 0.33f, 1), "%s", kbd_title());
    if (appearing) ImGui::SetKeyboardFocusHere();
    ImGui::SetNextItemWidth(-1);
    ImGui::InputText("##name", g_kbd_text, (size_t)(g_kbd_max * 4 + 1 < (int)sizeof g_kbd_text ? g_kbd_max * 4 + 1 : sizeof g_kbd_text),
                     ImGuiInputTextFlags_CallbackCharFilter, name_filter);
    ImGui::PopFont();
    u8_cut(g_kbd_text, g_kbd_max);
    float bw = 340 * scale, bh = 120 * scale, sp = ImGui::GetStyle().ItemSpacing.x;
    // one row: the count at the left, the buttons at the right (placed, not SameLine: the same top for both)
    float y = ImGui::GetCursorPosY(), x0 = ImGui::GetCursorPosX(), xr = ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x;
    ImGui::PushFont(big);
    ImGui::SetCursorPos(ImVec2(xr - 2 * bw - sp, y));
    if (ImGui::Button(tr("Cancel"), ImVec2(bw, bh))) g_kbd = 3;
    ImGui::SetCursorPos(ImVec2(xr - bw, y));
    if (ImGui::Button(tr("OK"), ImVec2(bw, bh))) g_kbd = 2;
    ImGui::PopFont();
    ImGui::PushFont(small);
    ImGui::SetCursorPos(ImVec2(x0, y + (bh - ImGui::GetTextLineHeight()) * 0.5f));
    ImGui::TextDisabled("%d / %d", u8_len(g_kbd_text), g_kbd_max);
    ImGui::PopFont();
    ImGui::End();
    ImGui::PopStyleVar(5);
}
#endif

static void keyboard_draw(ImGuiIO &io, float scale) {
    ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0, 0), io.DisplaySize, IM_COL32(0, 0, 0, 120));
    static bool was_open, was_pad;
    bool pad = g_last_pad.load(), appearing = !was_open || pad != was_pad;  // (switching device: focus the new one)
    was_open = true, was_pad = pad;
#ifdef __ANDROID__
    if (!pad) {
        keyboard_draw_touch(io, scale, appearing);
        if (g_kbd.load() != 1) was_open = false;
        return;
    }
#endif
    float w = fminf(io.DisplaySize.x * 0.9f, 1100 * scale);
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(w, 0), ImGuiCond_Always);
    ImGui::Begin("##kbd", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                                    ImGuiWindowFlags_AlwaysAutoResize);
    ImGui::PushFont(g_font_big);
    ImGui::TextColored(ImVec4(0.93f, 0.76f, 0.33f, 1), "%s", kbd_title());
    ImGui::PopFont();
    if (!pad) {  // keyboard: type straight into the field
        if (appearing) ImGui::SetKeyboardFocusHere();
        ImGui::SetNextItemWidth(-1);
        ImGui::PushFont(g_font_big);
        ImGui::InputText("##name", g_kbd_text, (size_t)(g_kbd_max * 4 + 1 < (int)sizeof g_kbd_text ? g_kbd_max * 4 + 1 : sizeof g_kbd_text),
                         ImGuiInputTextFlags_CallbackCharFilter, name_filter);
        ImGui::PopFont();
        u8_cut(g_kbd_text, g_kbd_max);
        ImGui::TextDisabled("Enter  confirm      Esc  cancel      (%d / %d)", u8_len(g_kbd_text), g_kbd_max);
    } else {  // controller: on-screen keyboard (osk.mm, shared with our menus' text fields)
        int r = osk_keys(g_kbd_text, sizeof g_kbd_text, g_kbd_max, appearing, scale, g_font_big);
        if (r) g_kbd = r > 0 ? 2 : 3;  // (Start / + confirms in menu_handle_event too)
    }
    ImGui::End();
    if (g_kbd.load() != 1) was_open = false;
}

// Game thread (runtime/hle/swkbd.c): show the dialog, re-present the last frame until it's answered.
// Returns 1 confirmed (out = text, UTF-8), 0 cancelled.
extern "C" int menu_keyboard_run(const char *prompt, const char *initial, int max_len, char *out, int cap) {
    extern void backend_represent(void);
    snprintf(g_kbd_prompt, sizeof g_kbd_prompt, "%s", prompt ? prompt : "");
    snprintf(g_kbd_text, sizeof g_kbd_text, "%s", initial ? initial : "");
    g_kbd_max = max_len > 0 && max_len <= (int)(sizeof g_kbd_text - 1) / 4 ? max_len : 8;
    u8_cut(g_kbd_text, g_kbd_max);
    input_reset();
    g_kbd = 1;
    // (test) LARECOMP_KBD_AUTO=<text>: answer at once
    if (getenv("LARECOMP_KBD_AUTO")) { snprintf(g_kbd_text, sizeof g_kbd_text, "%s", getenv("LARECOMP_KBD_AUTO")); g_kbd = 2; }
    while (g_kbd.load() == 1 && !g_rt_unwind) {  // ~60 Hz (a reboot cancels)
        uint64_t t0 = SDL_GetTicks();
        backend_represent();
        uint64_t dt = SDL_GetTicks() - t0;
        if (dt < 16) SDL_Delay((uint32_t)(16 - dt));
    }
    bool ok = g_kbd.load() == 2 && g_kbd_text[0];
    if (ok) snprintf(out, cap, "%s", g_kbd_text);
    g_kbd = 0;
    input_reset();
    return ok;
}

// The tab bar and its pages, into the current window: the in-game menu, and the start screen's Settings (in_game
// false: nothing of the game is loaded yet - the tabs that need it are greyed out; prelaunch: the start screen's own
// first tab, game files and fonts, drawn by launcher.mm).
#ifdef __ANDROID__
extern "C" void mods_tab_draw(float scale);  // ui/mods_tab.mm
#endif
static void settings_page(int id, float scale, bool in_game, void (*prelaunch)(float)) {
    switch (id) {
    case -1: prelaunch(scale); break;
    case 0: tab_display(); break;
    case 1: tab_audio(); break;
    case 8: tab_about(); break;
    case 9: tab_quit(scale, in_game); break;
#ifdef __ANDROID__
    case 10: mods_tab_draw(scale); break;  // (ui/mods_tab.mm)
#endif
    case 11: coop_menu_draw(scale, in_game); break;  // (ui/coop_menu.mm: co-op, 1.4.3)
    }
}

#ifdef __ANDROID__
static bool g_touch_settings_back;
extern "C" bool menu_settings_back_requested() { bool back = g_touch_settings_back; g_touch_settings_back = false; return back; }
#endif

static void tabs_body(float scale, bool in_game, void (*prelaunch)(float)) {
    // (id: the page; -1 = Prelaunch)
    struct Tab { const char *name; int id; bool on; };
    Tab tabs[10];
    int ntabs = 0;
    if (prelaunch) tabs[ntabs++] = {"Prelaunch", -1, true};
    // ids (test hooks: LARECOMP_MENU_TAB) as in LAS Recomp, whose game-specific tabs (2-7) are gone
    static const char *names[] = {"Video", "Audio", "", "", "", "", "", "", "Controls", "Quit", "Mods", "Multiplayer"};
#ifdef __ANDROID__
    static const int order[] = {0, 1, 8, 10, 11, 9};  // Video, Audio, Controls, Mods (runtime/mods.c), Multiplayer, Quit
#else
    static const int order[] = {8, 0, 1, 11, 9};  // Controls, Video, Audio, Multiplayer, Quit
#endif
    for (int i : order)  // (Quit: in game only - the start screen has its own QUIT; Multiplayer: 1.4.3 only)
        if ((i != 9 || !prelaunch) && (i != 11 || coop_menu_available())) tabs[ntabs++] = {names[i], i, true};
#ifdef __ANDROID__
    // The TOTKDroid Zonai Mobile UI frame (design/mobile-menu-v2, ui/ui_theme.h; BOTWRecomp's v2.1 layout): the Hyrule
    // sky islands art under its gradient over the whole screen; in the safe area a header (the Zonai crest, the app's
    // name, "Settings", the session), the tabs (sideways when they don't fit), the page (option rows: option_rows.mm) and
    // a footer - Back, and Restore defaults on Video and Audio (asks first). The page ids stay (LARECOMP_MENU_TAB, the
    // controller's L / R).
    if (g_tab_request_ext != -2) { g_tab_request = g_tab_request_ext; g_tab_request_ext = -2; }
    for (int i = 0; i < ntabs; i++) if (tabs[i].id == g_tab_request && tabs[i].on) g_tab = tabs[i].id;
    bool available = false;
    for (int i = 0; i < ntabs; i++) available |= tabs[i].id == g_tab && tabs[i].on;
    if (!available) g_tab = prelaunch ? -1 : 0;
    static int shown_tab = -99;  // (the tab bar scrolls to a newly picked tab)
    bool popup = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId);
    if (!popup && !ui_text_busy()) {
        int step = ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false) ? 1 : ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false) ? -1 : 0;
        if (step) {
            int index = 0;
            for (int i = 0; i < ntabs; i++) if (tabs[i].id == g_tab) index = i;
            do index = (index + step + ntabs) % ntabs; while (!tabs[index].on);
            g_tab = tabs[index].id;
        }
    }
    using namespace ui;
    ImGuiIO &io = ImGui::GetIO();
    frame_begin(io.DisplaySize.y);
    ImDrawList *wdl = ImGui::GetWindowDrawList();
    ImVec2 wp = ImGui::GetWindowPos(), ws = ImGui::GetWindowSize();
    background(wdl, wp, ImVec2(wp.x + ws.x, wp.y + ws.y));
    ImVec4 in = insets();
    ImVec2 A(wp.x + in.x, wp.y + in.y), B(wp.x + ws.x - in.z, wp.y + ws.y - in.w);
    float W = B.x - A.x, H = B.y - A.y;
    bool nar = io.DisplaySize.x / k < 700, low = H / k < 600;  // (style.css @media 700; a low landscape screen: tighter)

    // ---- header: the Zonai crest in its box, "TOTKDroid" over "Settings"; the session on the right
    // (tighter than style.css's 24 32 20 on a phone: the user, 2026-11-28 - more of the screen for the page)
    float hx = (nar ? 16 : 20) * k, ht = (low ? 8 : 14) * k, hb = (low ? 8 : 12) * k;
    float crest = (low ? 36 : 44) * k;
    float lab_h = size(F_APP), h1_h = size(F_HEADER), id_h = lab_h + 2 * k + h1_h, inner = fmaxf(crest, id_h);
    float head_h = ht + inner + hb;
    {
        ImVec2 c0(A.x + hx, A.y + ht + (inner - crest) * 0.5f);
        wdl->AddRectFilled(c0, ImVec2(c0.x + crest, c0.y + crest), col::crest_fill, 13 * k);
        wdl->AddRect(c0, ImVec2(c0.x + crest, c0.y + crest), col::crest_border, 13 * k, 0, fmaxf(1, k));
        zicon(wdl, Z_CREST, ImVec2(c0.x + crest * 0.5f, c0.y + crest * 0.5f), low ? 28 : 34);  // (Image Gen, its own colours)
        float tx = c0.x + crest + 17 * k, ty = A.y + ht + (inner - id_h) * 0.5f;
        text(wdl, F_APP, ImVec2(tx, ty), col::app_label, "TOTKDroid", 0, 0, 1.2f);
        text(wdl, F_HEADER, ImVec2(tx, ty + lab_h + 2 * k), col::text_primary, tr("Settings"), 0, 0, -0.7f);
        // the ports' Discord server at the right end, the session before it
        float right_x = B.x - hx, sy = A.y + ht + inner * 0.5f;
        {
            float dh = fminf(40 * k, inner);
            ImVec2 dsz = discord_size(dh);
            if (discord_button(ImVec2(right_x - dsz.x, sy - dh * 0.5f), dh)) SDL_OpenURL(DISCORD_INVITE);
            right_x -= dsz.x + 20 * k;
        }
        if (!nar) {
            const char *sess = tr(in_game ? "Game in progress" : "Before playing");
            float sw = text_size(F_SESSION, sess).x;
            text(wdl, F_SESSION, ImVec2(right_x - sw, sy - size(F_SESSION) * 0.5f), col::session_text, sess);
            wdl->AddCircleFilled(ImVec2(right_x - sw - 8 * k - 3.5f * k, sy), 3.5f * k, col::status_online, 12);
        }
        wdl->AddLine(ImVec2(wp.x, A.y + head_h), ImVec2(wp.x + ws.x, A.y + head_h), col::header_border, fmaxf(1, k));
    }

    // ---- tabs: 17 / 600, padding 14 20 17, min 54 tall; the open one in light gold, underlined, a faint glow
    float tab_h = fmaxf(48 * k, (12 + 14) * k + size(F_TAB)), tabs_top = A.y + head_h, tabs_pad = 4 * k;
    float tabs_x = (nar ? 8 : 12) * k;
    {
        ImGui::SetCursorScreenPos(ImVec2(A.x, tabs_top));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(tabs_x, 0));
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(6 * k, 0));
        ImGui::BeginChild("##tabs", ImVec2(W, tabs_pad + tab_h), ImGuiChildFlags_AlwaysUseWindowPadding,
                          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NavFlattened);
        ImGui::PopStyleVar(2);
        {   // (a finger dragged sideways scrolls the tabs; a drag never picks one)
            static float x0, s0;
            static bool hdrag;
            if (io.MouseSource == ImGuiMouseSource_TouchScreen) {
                if (ImGui::IsMouseClicked(0) && ImGui::IsWindowHovered()) x0 = io.MousePos.x, s0 = ImGui::GetScrollX(), hdrag = false;
                if (io.MouseDown[0] && ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem) &&
                    fabsf(io.MousePos.x - x0) > 8 * k && ImGui::GetScrollMaxX() > 0)
                    hdrag = true;
                if (hdrag && io.MouseDown[0]) ImGui::ClearActiveID(), ImGui::SetScrollX(s0 - (io.MousePos.x - x0));
                if (!io.MouseDown[0]) hdrag = false;
            }
        }
        ImDrawList *dl = ImGui::GetWindowDrawList();
        ImGui::SetCursorPosY(tabs_pad);
        for (int i = 0; i < ntabs; i++) {
            const Tab &t = tabs[i];
            if (i) ImGui::SameLine();
            ImGui::PushID(t.id);
            const char *nm = tr(t.id == -1 ? "Files" : t.name);
            // (the Zonai icon before the name: Files, Video, Audio, Controls, Mods, Quit)
            ZonaiIcon ti = t.id == -1 ? Z_FILES : t.id == 0 ? Z_VIDEO : t.id == 1 ? Z_AUDIO : t.id == 8 ? Z_CONTROLS
                         : t.id == 10 ? Z_MODS : t.id == 9 ? Z_EXIT : Z_NONE;
            float iw = ti != Z_NONE ? (32 + 10) * k : 0;
            float tw = text_size(F_TAB, nm).x + 40 * k + iw;
            ImVec2 a = ImGui::GetCursorScreenPos(), b(a.x + tw, a.y + tab_h);
            if (g_focus_tab == t.id || (g_focus_tab == -100 && t.id == g_tab) || (g_focus_tab == -1 && i == 0)) {
                ImGui::SetKeyboardFocusHere();
                g_focus_tab = -99;
            }
            ImGui::BeginDisabled(!t.on);
            ImGui::PushStyleColor(ImGuiCol_NavCursor, 0);
            if (ImGui::InvisibleButton("##tab", ImVec2(tw, tab_h), ImGuiButtonFlags_EnableNav)) g_tab = t.id;
            ImGui::PopStyleColor();
            bool foc = nav_focused(), hov = ImGui::IsItemHovered() && io.MouseSource == ImGuiMouseSource_Mouse;
            ImGui::EndDisabled();
            bool open = g_tab == t.id;
            if (open && shown_tab != g_tab) ImGui::SetScrollHereX(0.5f), shown_tab = g_tab;
            if (open) {
                dl->AddRectFilledMultiColor(a, b, 0, 0, col::tab_glow, col::tab_glow);
                dl->AddRectFilled(ImVec2(a.x, b.y - 3 * k), b, col::tab_underline);
            }
            ImU32 c = !t.on ? alpha(col::tab_idle, 0.4f) : open ? col::tab_selected : hov ? IM_COL32_WHITE : col::tab_idle;
            if (iw > 0) zicon(dl, ti, ImVec2(a.x + 20 * k + 16 * k, a.y + tab_h * 0.5f - 1.5f * k), 32, t.on ? 1.0f : 0.4f);
            text(dl, F_TAB, ImVec2(a.x + 20 * k + iw, a.y + (tab_h - size(F_TAB)) * 0.5f - 1.5f * k), c, nm);
            if (foc) focus_ring(dl, ImVec2(a.x + 4.5f * k, a.y + 4.5f * k), ImVec2(b.x - 4.5f * k, b.y - 4.5f * k), 9 * k);
            ImGui::PopID();
        }
        ImGui::EndChild();
    }

    // ---- footer (76 tall, padding 12 28): Back on the left; Restore defaults on Video and Audio on the right
    float foot_h = 62 * k, foot_y = B.y - foot_h, fx = (nar ? 12 : 20) * k;
    // ---- the page: padding 24 32 32 (narrow 20 16), rows 0 apart, a thin scrollbar
    {
        float top = tabs_top + tabs_pad + tab_h;
        ImGui::SetCursorScreenPos(ImVec2(A.x, top));
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 0));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2((nar ? 16 : 24) * k, 14 * k));
        ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, 8 * k);
        ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarRounding, 4 * k);
        ImGui::PushStyleColor(ImGuiCol_ScrollbarBg, 0);
        ImGui::PushStyleColor(ImGuiCol_ScrollbarGrab, UI_RGBA(0x4E, 0x72, 0x70, 0xFF));
        ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabHovered, UI_RGBA(0x5E, 0x86, 0x83, 0xFF));
        ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabActive, UI_RGBA(0x6E, 0x96, 0x93, 0xFF));
        ImGui::BeginChild("##touchpage", ImVec2(W, fmaxf(1, foot_y - top)), ImGuiChildFlags_AlwaysUseWindowPadding,
                          ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NavFlattened);
        ImGui::PopStyleColor(4);
        ImGui::PopStyleVar(3);  // (ItemSpacing stays 0 for the page)
        ui_touch_scroll();
        {   // (one child for every page: another tab starts at its top, not where the last one was scrolled to)
            static int scrolled_tab = -99;
            if (scrolled_tab != g_tab) ImGui::SetScrollY(0), scrolled_tab = g_tab;
        }
        ImGui::PushFont(font(F_VALUE));  // (pages not yet made of option rows: the menu's text face)
        ImGui::PushID(g_tab);
        settings_page(g_tab, scale, in_game, prelaunch);
        opt_group_end();  // (a page that left its panel open)
        ImGui::PopID();
        ImGui::Dummy(ImVec2(0, 8 * k));  // (32 under the last row: 24 of padding + 8)
        ImGui::PopFont();
        if (const char *t = getenv("LARECOMP_PAGE_SCROLL")) ImGui::SetScrollY(ImGui::GetScrollMaxY() * (float)atof(t));  // (test)
        ImGui::EndChild();
        ImGui::PopStyleVar();
    }
    {
        wdl->AddRectFilled(ImVec2(wp.x, foot_y), ImVec2(wp.x + ws.x, wp.y + ws.y), col::footer_fill);
        wdl->AddLine(ImVec2(wp.x, foot_y), ImVec2(wp.x + ws.x, foot_y), col::header_border, fmaxf(1, k));
        float by = foot_y + (foot_h - 48 * k) * 0.5f;
        ImGui::SetCursorScreenPos(ImVec2(A.x + fx, by));
        if (button(in_game ? "Back to game" : "Back", B_BACK, I_ARROW_LEFT)) {
            if (prelaunch) g_touch_settings_back = true;
            else set_open(false);
        }
        if (!nar) {  // (the middle: settings apply and save as they change)
            const char *note = tr("Settings are saved automatically");
            float nw = text_size(F_APP, note).x;
            text(wdl, F_APP, ImVec2(A.x + (W - nw) * 0.5f, foot_y + (foot_h - size(F_APP)) * 0.5f), col::footer_note, note);
        }
        if (g_tab == 0 || g_tab == 1) {
            ImVec2 rs = button_size("Restore defaults", B_SUBTLE);
            ImGui::SetCursorScreenPos(ImVec2(B.x - fx - rs.x, by));
            if (button("Restore defaults", B_SUBTLE)) ImGui::OpenPopup("##restore");
        }
        if (confirm("##restore", "Restore video and audio?",
                    "Restores the video and audio settings together, as before. Saves, game files, mods, drivers and the "
                    "controls stay as they are.",
                    "Restore") == 1) {
            settings_reset_defaults();
            settings_save();
        }
    }
    toast_draw();
    g_tab_request = -2;
    opt_focus_first(false);
    return;
#endif
    int cur = 0;  // g_tab / g_tab_request hold ids
    for (int i = 0; i < ntabs; i++) if (tabs[i].id == g_tab) cur = i;
    if (!tabs[cur].on) cur = 0;
    // L/R (or Q/E) switch tabs, skipping greyed-out ones (not while typing: Q / E are letters then, and the on-screen
    // keyboard has the controller)
    if (g_tab_request_ext != -2) { g_tab_request = g_tab_request_ext; g_tab_request_ext = -2; }
    bool any_popup = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId), typing = ui_text_busy();
    static int focused_tab = -99;  // the tab the controller's cursor is on (from the frame before; -99: none)
    if (!any_popup && !typing) {
        int step = ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false) || ImGui::IsKeyPressed(ImGuiKey_E, false) ? 1
                 : ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false) || ImGui::IsKeyPressed(ImGuiKey_Q, false) ? -1 : 0;
        if (step) {
            int i = cur;
            do i = (i + step + ntabs) % ntabs; while (!tabs[i].on);
            g_tab_request = tabs[i].id;
            // the cursor on the tab bar goes along (left behind, A on it switched straight back; user 2026-10-11)
            if (focused_tab != -99) g_focus_tab = tabs[i].id, g_focus_frames = 0;
        }
    }
    // Down with the cursor on the tab bar: the page's first row (option rows; other pages keep ImGui's own pick)
    bool down_from_tab = focused_tab != -99 && ImGui::GetCurrentContext()->NavCursorVisible && !any_popup &&
                         (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadDown) || ImGui::IsKeyPressed(ImGuiKey_GamepadLStickDown) ||
                          ImGui::IsKeyPressed(ImGuiKey_DownArrow));
    opt_focus_first(down_from_tab);
    if (ImGui::BeginTabBar("##tabs", ImGuiTabBarFlags_NoTabListScrollingButtons)) {
        for (int k = 0; k < ntabs; k++) {
            const Tab &t = tabs[k];
            ImGuiTabItemFlags f = g_tab_request == t.id && t.on ? ImGuiTabItemFlags_SetSelected : 0;
            char lbl[64];
            snprintf(lbl, sizeof lbl, prelaunch ? " %s " : "  %s  ", t.name);
            ImGui::BeginDisabled(!t.on);
            // focus (controller / keyboard): the tab lights up a little with a gold bar along its bottom, instead of
            // ImGui's outline (it sits 4 px outside the tab and the tab bar's clipping could cut its top off on macOS)
            // (focused_tab: from the frame before - colours go in before the tab is drawn)
            bool lit = focused_tab == t.id && ImGui::GetCurrentContext()->NavCursorVisible;
            ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0, 0, 0, 0));
            if (lit) {
                ImGui::PushStyleColor(ImGuiCol_Tab, ImVec4(0.19f, 0.27f, 0.22f, 1));
                ImGui::PushStyleColor(ImGuiCol_TabHovered, ImVec4(0.19f, 0.27f, 0.22f, 1));
            }
            if (g_focus_tab == -1 && !prelaunch) g_focus_tab = 8;  // (no Prelaunch in game: Controls, the first tab)
            bool focus_here = g_focus_tab == t.id || (g_focus_tab == -100 && t.id == g_tab);
            bool open = ImGui::BeginTabItem(lbl, NULL, f);
            ImGui::PopStyleColor(lit ? 3 : 1);
            if (focus_here) {  // the controller's cursor starts on this tab (SetKeyboardFocusHere skips tabs: no tab stop)
                ImGui::SetFocusID(ImGui::GetItemID(), ImGui::GetCurrentWindow());
                ImGui::SetNavCursorVisible(true);
                // a few frames: the page's child window appearing makes ImGui pick its first widget once it's laid out
                if (++g_focus_frames >= 4) g_focus_tab = -99, g_focus_frames = 0;
                else g_focus_tab = t.id;
            }
            if (lit) {
                ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
                float h = 4 * scale > 2 ? 4 * scale : 2;
                ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(a.x + 2, b.y - h), ImVec2(b.x - 2, b.y),
                                                          IM_COL32(236, 194, 84, 255));  // (the menu's gold)
            }
            if (ImGui::IsItemFocused()) focused_tab = t.id;
            else if (focused_tab == t.id) focused_tab = -99;
            ImGui::EndDisabled();
            if (open) {
                g_tab = t.id;
                ImGui::Spacing();
                ImGui::BeginChild("##page", ImVec2(0, 0), ImGuiChildFlags_None,  // (the rest of the window: no hint line)
                                  ImGuiWindowFlags_NavFlattened);
                // Down from the tab bar, pages that aren't option rows (Prelaunch, Controls): their first control
                // (option-row pages: opt_focus_first)
                if (down_from_tab && (t.id == -1 || t.id == 8)) {
                    opt_focus_first(false);
                    ImGui::SetKeyboardFocusHere();
                    ImGui::SetNavCursorVisible(true);
                }
                settings_page(t.id, scale, in_game, prelaunch);
                {   // a finger dragged up / down scrolls the page (ImGui scrolls with a wheel or the scrollbar only); a
                    // vertical drag that started on a button or a row lets go of it (sliders are dragged sideways)
                    ImGuiIO &tio = ImGui::GetIO();
                    static bool drag_scroll;
                    if (!tio.MouseDown[0]) drag_scroll = false;
                    else if (tio.MouseSource == ImGuiMouseSource_TouchScreen && !drag_scroll &&
                             ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows | ImGuiHoveredFlags_AllowWhenBlockedByActiveItem) &&
                             ImGui::IsMouseDragging(0, 12 * scale)) {
                        ImVec2 d = ImGui::GetMouseDragDelta(0);
                        if (fabsf(d.y) > 2 * fabsf(d.x)) { drag_scroll = true; ImGui::ClearActiveID(); }
                    }
                    if (drag_scroll) ImGui::SetScrollY(ImGui::GetScrollY() - tio.MouseDelta.y);
                }
                static const char *scroll_test = getenv("LARECOMP_MENU_SCROLL");  // test hook: page scroll, 0..1
                if (scroll_test) ImGui::SetScrollY(ImGui::GetScrollMaxY() * (float)atof(scroll_test));
                ImGui::EndChild();
                ImGui::EndTabItem();
            }
        }
        g_tab_request = -2;
        opt_focus_first(false);  // (a page without option rows: nothing took it)
        ImGui::EndTabBar();
    }
}

void menu_tabs_draw(float scale, ImFont *font, ImFont *font_big, bool in_game, void (*prelaunch)(float)) {
    ImFont *f0 = g_font, *f1 = g_font_big;
    g_font = font, g_font_big = font_big;
    ImGuiStyle saved = ImGui::GetStyle();  // the menu's look (the start screen has its own style)
    style_init();
    ImGui::GetStyle().ScaleAllSizes(scale);
    tabs_body(scale, in_game, prelaunch);
    ImGui::GetStyle() = saved;
    g_font = f0, g_font_big = f1;
}

#ifdef __APPLE__
void menu_render(id<MTLDevice> dev, id<MTLCommandBuffer> cb, id<MTLTexture> target) {
    const double tw = target.width, th = target.height;
#else
void menu_render(void *cmd, uint32_t target_w, uint32_t target_h) {
    const double tw = target_w, th = target_h;
#endif
    bool open = g_open.load();
    bool kbd = g_kbd.load() == 1;
#ifdef __ANDROID__
    bool touch = touch_controls_visible();
#else
    bool touch = false;
#endif
    if (!open && !kbd && !g_settings.show_fps && !touch) {
        if (g_inited) { pthread_mutex_lock(&q_lock); q_events.clear(); pthread_mutex_unlock(&q_lock); }
#ifndef __APPLE__
        g_drawn_frame = false;  // (nothing on screen: menu_render_again draws nothing either)
#endif
        return;
    }
#ifdef __APPLE__
    if (!g_inited) init(dev);
#else
    g_menu_init_h = (float)th;
    if (!g_inited && !g_init_failed) init();
#endif
    ImGui::SetCurrentContext(g_ctx);
    ImGuiIO &io = ImGui::GetIO();
    io.DisplaySize = ImVec2((float)tw, (float)th);
    io.DisplayFramebufferScale = ImVec2(1, 1);
    static double last;
    double now = SDL_GetTicks() / 1000.0;
    io.DeltaTime = last > 0 && now > last ? (float)(now - last) : 1.0f / 60;
    last = now;
    drain_events(io);
    // fonts are built at 34/56 px for a ~1080 px tall output; scale to the window
    float scale = (float)(th / 1080.0);
    if (scale < 0.45f) scale = 0.45f;
    io.FontGlobalScale = scale;

#ifdef __APPLE__
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = target;
    rp.colorAttachments[0].loadAction = MTLLoadActionLoad;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
#endif
    // spacing/rounding follow the output size too (style tuned for 1080 p)
    static ImGuiStyle base;
    static float style_scale = -1;
    if (style_scale < 0) base = ImGui::GetStyle();
    if (fabsf(style_scale - scale) > 0.01f) {
        ImGui::GetStyle() = base;
        ImGui::GetStyle().ScaleAllSizes(scale);
        style_scale = scale;
    }
#ifdef __APPLE__
    ImGui_ImplMetal_NewFrame(rp);
#else
    ImGui_ImplVulkan_NewFrame();
#endif
    ImGui::NewFrame();

#ifdef __ANDROID__
    if (g_settings.show_fps) {  // (the full performance overlay: ui/perf_overlay.mm)
        extern void perf_overlay_draw(ImVec2 display, float scale, bool menu_open);
        perf_overlay_draw(io.DisplaySize, scale, open);
    }
#else
    if (g_settings.show_fps) {
        ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x - 16 * scale, 16 * scale), 0, ImVec2(1, 0));
        ImGui::SetNextWindowBgAlpha(0.5f);
        ImGui::Begin("##fps", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                        ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing);
        ImGui::Text("%.0f fps", io.Framerate);
        ImGui::End();
    }
#endif

#ifdef __ANDROID__
    {   // (on top of the game, under the menu: hidden while it is open)
        touch_controls_draw(io.DisplaySize, g_font_big ? g_font_big : ImGui::GetFont());
    }
#endif

    if (open) {
#ifdef __ANDROID__
        // the whole screen: tabs_body draws the art and its gradient, and keeps the controls in the safe area
        ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always);
        ImGui::SetNextWindowSize(io.DisplaySize, ImGuiCond_Always);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0);
        ImGui::Begin("##menu", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                                         ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollWithMouse);
        ImGui::PopStyleVar(2);
#else
        // dim the game behind the menu
        ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0, 0), io.DisplaySize, IM_COL32(0, 0, 0, 110));
        float w = fminf(io.DisplaySize.x * 0.9f, 1500 * scale), h = io.DisplaySize.y - 2 * 18 * scale;
        ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
        ImGui::SetNextWindowSize(ImVec2(w, h), ImGuiCond_Always);
        ImGui::Begin("##menu", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
#endif
        ImFont *keep_big = g_font_big;  // (the window in the menu's font; header() uses g_font_big)
        g_font_big = g_menu_font_big;
        ImGui::PushFont(g_menu_font);
        // header as on the start screen's Settings: the title, and a close X in the corner (B / Esc too). ("Title
        // screen" - rt_request_reboot(RT_REBOOT_TITLE) - is to find a new home; user 2026-10-11.) Android: the
        // Zonai frame's own title and BACK (tabs_body)
#ifndef __ANDROID__
        ImGui::PushFont(g_font_big);
        ImGui::TextColored(ImVec4(0.93f, 0.76f, 0.33f, 1), "%s", tr("Settings"));
        ImGui::PopFont();
        {
            float bx = 44 * scale;
            ImGui::SameLine(ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - bx);
            ImVec2 p = ImGui::GetCursorScreenPos();
            ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0, 0, 0, 0));
            bool close = ImGui::InvisibleButton("##close", ImVec2(bx, bx), ImGuiButtonFlags_EnableNav);
            ImGui::PopStyleColor();
            bool hot = ImGui::IsItemHovered() || ImGui::IsItemFocused();
            ImU32 col = hot ? IM_COL32(236, 194, 84, 255) : IM_COL32(220, 216, 205, 255);
            float m = bx * 0.3f, t = (hot ? 3.0f : 2.4f) * scale * 1.5f;
            ImDrawList *dl = ImGui::GetWindowDrawList();
            if (hot) dl->AddRectFilled(p, ImVec2(p.x + bx, p.y + bx), IM_COL32(255, 255, 255, 20), 8 * scale);
            dl->AddLine(ImVec2(p.x + m, p.y + m), ImVec2(p.x + bx - m, p.y + bx - m), col, t);
            dl->AddLine(ImVec2(p.x + bx - m, p.y + m), ImVec2(p.x + m, p.y + bx - m), col, t);
            if (close) set_open(false);
        }
#endif

        bool any_popup = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId), typing = ui_text_busy();  // (before the
        tabs_body(scale, true, NULL);                                                                          //  pages run)
        // B with nothing focused-deeper closes the menu (not the Esc / B that ends typing: typing is from the frame
        // before, so it's still true the frame a field lets go)
        if (!any_popup && !typing && !ui_text_busy() && ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) &&
            (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false)))
            set_open(false);
        ImGui::PopFont();
        g_font_big = keep_big;
        ImGui::End();
        osk_draw(g_font_big, scale);  // (a text field activated with the controller)
    }

    if (kbd) keyboard_draw(io, scale);
    ImGui::Render();
#ifdef __ANDROID__
    g_text_busy = (open || kbd) && ui_text_busy();  // (the name entry too: Android's keyboard for its field)
#else
    g_text_busy = open && ui_text_busy();
#endif
#ifdef __APPLE__
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
    ImGui_ImplMetal_RenderDrawData(ImGui::GetDrawData(), cb, enc);
    [enc endEncoding];
#else
    ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), (VkCommandBuffer)cmd);  // inside the window image's rendering
    g_drawn_frame = true;
#endif
}

#ifndef __APPLE__
// The overlay as the last menu_render drew it, again (a generated frame between two game frames: nvn/vulkan/framegen.c):
// its draw lists stay as they were until the next frame's
void menu_render_again(void *cmd) {
    if (!g_inited || !g_drawn_frame) return;
    ImGui::SetCurrentContext(g_ctx);
    ImDrawData *d = ImGui::GetDrawData();
    if (d && d->Valid) ImGui_ImplVulkan_RenderDrawData(d, (VkCommandBuffer)cmd);
}
#endif
