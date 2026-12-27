#include "settings.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hle.h"
#include "input_bind.h"
#ifdef __ANDROID__
#include <SDL3/SDL.h>
#include <sys/system_properties.h>
#endif

#define SETTINGS_FILE settings_file()

// LARECOMP_SETTINGS=<path>: another settings file (test runs never touch the player's larecomp.ini)
static const char *settings_file(void) {
    const char *e = getenv("LARECOMP_SETTINGS");
    if (e && *e) return e;
    return "totkrecompandroid.ini";
}

Settings g_settings = {
    .aspect = ASPECT_UNLOCKED,
    .fullscreen = false,
    .volume = 1.0f,
    .reverb = true,
    .movie_audio = true,
    .autoplay = true,
    .motion = true,
    .rumble = 100,
    .game_fxaa = 1,
    .shadows = true,
    .lsfg_mult = 2,
    .lsfg_flow = 75,
#ifdef __ANDROID__
    .show_fps = true,  // (the performance overlay, ui/perf_overlay.mm: on until turned off in the menu)
    .touch_controls = true,
    .overlay_pos = {-1, -1},
    .overlay_scale = 75,
    .overlay_opacity = 100,
    .overlay_bg = 100,
    .overlay_items = OVERLAY_ALL,
    .touch_pos = {{-1, -1}, {-1, -1}, {-1, -1}, {-1, -1}, {-1, -1}, {-1, -1}, {-1, -1}, {-1, -1}, {-1, -1}, {-1, -1},
                  {-1, -1}, {-1, -1}, {-1, -1}, {-1, -1}, {-1, -1}, {-1, -1}, {-1, -1}, {-1, -1}, {-1, -1}},
    .touch_scheme = 1,
    .touch_pos2 = {{-1, -1}, {-1, -1}, {-1, -1}, {-1, -1}, {-1, -1}, {-1, -1}, {-1, -1}, {-1, -1}, {-1, -1}, {-1, -1},
                   {-1, -1}, {-1, -1}, {-1, -1}, {-1, -1}, {-1, -1}, {-1, -1}, {-1, -1}, {-1, -1}, {-1, -1}, {-1, -1}, {-1, -1},
                   {-1, -1}},
    .touch_scale = 1.0f,
    .touch_opacity = 1.0f,
    .touch_drag_sens = 1.0f,
    .touch_direct = true,
    .touch_cam_sens = 1.0f,
    .touch_cam_vert = 0.75f,
    .touch_cam_aim = 1.0f,
    .touch_aim_sens = 1.0f,
    .touch_talk = true,
    .touch_minimap_top = true,
    .gpu_heap = -1,
    .low_ram = -1,
    .inplace_reads = -1,
    .turnip_lrz = -1,
    .fps_mode = 1,  // (30: the game's own choice dropped the overworld to 20, where the GPU's clocks settled low)
    .res_mode = 1,  // (1x: the Switch's 900p scene, the HUD at the screen's resolution - Match display drew the scene at
                    // 2560x1440 on the POCO F7 Ultra: 22 fps)
#else
    .show_fps = false,
#endif
#ifdef __ANDROID__
    .upscaler = UPSCALE_SGSR1,  // (one pass: ~1 ms on the Adreno 830 to 2560x1440, FSR 1's two ~2.7 ms; 40 fps against 38)
    .native_code = true,        // (the game's own code on the CPU, runtime/native.c. Same walk in the prologue cave, 2026-10-30:
                                // recompiled 27.7 fps, frame time sd 7.4 ms, 25% of frames over 36 ms, 1.5 cores of game
                                // threads; native 30.0 fps, sd 0.6 ms, none over 36 ms, 0.86 cores)
    .pipe_prewarm = false,      // (vulkan/pipeline_prewarm.inc; LARECOMP_PIPE_PREWARM=0 / 1 wins. Off: in TOTK a world
                                // program exists only after its first draw - 12 of 256 records ready at a load, 2026-11-27)
    .shader_wait = false,       // (off: draws skipped while their shader is built; LARECOMP_SYNC_SHADERS wins)
    .sync_lag = true,           // (the CPU's reads of GPU results a frame old - nvn/objects.c nvnSyncWait - so the game's next
                                // frame overlaps the render thread and the GPU: +16.9% in TOTK, 22.0 -> 25.7 fps on the POCO
                                // F7 Ultra, Great Sky Island, LARECOMP_AB=120:synclag in one launch, 2026-10-30; it starts
                                // 300 frames after each load. BOTW saw Link's legs sink with it: to check in TOTK's play)
    .out_lines = OUT_AUTO,      // (POCO F7 Ultra, 3200x1440, 1.8.2's Great Plateau: GPU 22.8 ms a frame at the screen's,
                                // 18.6 at 1080 lines with a larger scene - the final image's passes over 2.2x the pixels)
    .out_display = false,       // (the GPU, as before; the display - Note 12 Pro+, Mali-G68, 2026-12-11, medians: 720p 7.7 GPU /
                                // 7.8 display fps, 540p 8.9 / 9.2, the menus' text visibly rougher - docs/MALI-DICAS-OUTROS-PORTS)
    .scale_filter = SCALE_FILTER_BILINEAR,  // (the present's bilinear sampling, as it always was)
#else
    .upscaler = UPSCALE_SHARP,  // (MetalFX on macOS, AMD FSR 1 on Windows)
#endif
};

// The game's own text languages: its RomFS carries one message archive per region and language (Mals/USen, USes,
// USfr, USpt, EUen, EUde, EUes, EUfr, EUit, EUnl, EUru, JPja, KRko, CNzh, TWzh: .Product.142.sarc.zs), and the game
// picks one from the system language it reads back (runtime/services/am.c), exactly as it does on the console. Codes as
// the Switch reports them. TOTK has all of them, Brazilian Portuguese (USpt) included.
// Chinese is zh-Hans / zh-Hant, as GetDesiredLanguage answers since system 4.0 (and Eden): the older zh-CN / zh-TW
// gave Japanese text (BOTWRecompAndroid issue #15).
// "es" / "fr" give Spain's and France's text (regionEU); Latin America's Spanish and Canada's French are the region US
// ones (Pack/Bootup_USes.pack, Bootup_USfr.pack, in every version), told as es-419 / fr-CA (BOTWRecompAndroid issue #128).
const char *const g_language_codes[N_LANGUAGES] = {"auto", "ja", "en-US", "es", "fr", "de", "it", "nl", "ru", "ko",
                                                   "zh-Hans", "zh-Hant", "pt-BR", "es-419", "fr-CA"};
const char *const g_language_names[N_LANGUAGES] = {"Auto", "Japanese", "English", "Spanish", "French", "German",
                                                   "Italian", "Dutch", "Russian", "Korean", "Chinese (Simplified)",
                                                   "Chinese (Traditional)", "Portuguese (Brazil)",
                                                   "Spanish (Latin America)", "French (Canada)"};

// The app's own menus (ui/i18n.mm): the game's Language when one is chosen - one setting for both, read once (the menus
// change when the app starts again) - else the phone's first preferred language, which is the app's own when Android
// 13+ has one set for it (res/xml/locales_config.xml)
const char *settings_menu_language(void) {
#ifdef __ANDROID__
    static const char *lang;
    if (!lang) {
        char l[16] = "", country[16] = "";
        const char *e = getenv("LARECOMP_HOST_LANG");
        int chosen = g_settings.language;
        if (!(e && *e) && chosen > LANG_AUTO && chosen < N_LANGUAGES) {
            static const char *const menu[N_LANGUAGES] = {"en", "ja", "en", "es", "fr", "de", "it", "nl", "ru", "ko",
                                                          "zh-Hans", "zh-Hant", "pt", "es", "fr"};  // (g_language_codes' order)
            return lang = menu[chosen];
        }
        if (e && *e) {
            snprintf(l, sizeof l, "%s", e);
            char *dash = strchr(l, '-');
            if (dash) snprintf(country, sizeof country, "%s", dash + 1), *dash = 0;
        } else {  // (the phone's first preferred language, through SDL)
            int n = 0;
            SDL_Locale **loc = SDL_GetPreferredLocales(&n);
            if (loc && n > 0 && loc[0]->language) {
                snprintf(l, sizeof l, "%s", loc[0]->language);
                if (loc[0]->country) snprintf(country, sizeof country, "%s", loc[0]->country);
            }
            SDL_free(loc);
        }
        static const char *const own[] = {"pt", "es", "fr", "de", "it", "nl", "ru", "ja", "ko"};
        lang = "en";
        for (size_t i = 0; i < sizeof own / sizeof *own; i++)
            if (!strcmp(l, own[i])) lang = own[i];
        if (!strcmp(l, "zh"))  // (Taiwan, Hong Kong, Macau: traditional characters)
            lang = !strcmp(country, "TW") || !strcmp(country, "HK") || !strcmp(country, "MO") || !strcmp(country, "Hant")
                       ? "zh-Hant" : "zh-Hans";
    }
    return lang;
#else
    return "en";
#endif
}

bool settings_host_portuguese(void) { return !strcmp(settings_menu_language(), "pt"); }

// LANG_AUTO: the host's own language (LANG=es_ES.UTF-8 -> es), en-US when it is none of the game's. Linux only:
// macOS / Windows apps get no locale variables from the system, so Auto is English there (pick one in settings).
static const char *host_language(void) {
#ifndef __linux__
    return "en-US";
#endif
#ifdef __ANDROID__
    // (Android: no locale variables. The app's preferred language first - the phone's, or the app's own one set in
    // Android 13+'s per-app languages - then the system's as a property, "pt-BR", "es-US", "zh-Hant-TW")
    static char prop[PROP_VALUE_MAX];
    if (!prop[0]) {
        int n = 0;
        SDL_Locale **loc = SDL_GetPreferredLocales(&n);
        if (loc && n > 0 && loc[0]->language)
            snprintf(prop, sizeof prop, "%s%s%s", loc[0]->language, loc[0]->country ? "-" : "",
                     loc[0]->country ? loc[0]->country : "");
        SDL_free(loc);
    }
    if (!prop[0] && __system_property_get("persist.sys.locale", prop) <= 0) __system_property_get("ro.product.locale", prop);
    const char *e = prop;
#else
    const char *e = getenv("LC_ALL");
#endif
#ifndef __ANDROID__
    if (!e || !*e) e = getenv("LC_MESSAGES");
    if (!e || !*e) e = getenv("LANG");
#endif
    if (!e || !*e || !strcmp(e, "C") || !strcmp(e, "POSIX")) return "en-US";
    char l[8] = {0};
    size_t n = 0;
    for (const char *p = e; *p && *p != '.' && *p != '@' && *p != '_' && *p != '-' && n < sizeof l - 1; p++) l[n++] = *p;
    // (the country after the language: "es-MX", "es_AR.UTF-8", "es-419")
    char country[8] = {0};
    const char *sep = e + n;
    if (*sep == '_' || *sep == '-')
        for (size_t k = 0; sep[k + 1] && sep[k + 1] != '.' && sep[k + 1] != '@' && sep[k + 1] != '-' && k < sizeof country - 1; k++)
            country[k] = sep[k + 1];
    if (!strcmp(l, "es")) return country[0] && strcmp(country, "ES") ? "es-419" : "es";  // (Spain's, else the Americas')
    if (!strcmp(l, "fr")) return !strcmp(country, "CA") ? "fr-CA" : "fr";
    static const struct { const char *loc, *code; } map[] = {{"ja", "ja"}, {"ko", "ko"}, {"ru", "ru"}, {"nl", "nl"},
                                                             {"de", "de"}, {"it", "it"}};
    for (size_t i = 0; i < sizeof map / sizeof *map; i++)
        if (!strcmp(l, map[i].loc)) return map[i].code;
    if (!strcmp(l, "zh"))  // (TW / HK, Hant: traditional)
        return strstr(e, "TW") || strstr(e, "HK") || strstr(e, "Hant") ? "zh-Hant" : "zh-Hans";
    if (!strcmp(l, "pt")) return "pt-BR";  // (the only Portuguese the game has)
    return "en-US";
}

const char *settings_language(void) {
    int i = g_settings.language;
    const char *code = i > LANG_AUTO && i < N_LANGUAGES ? g_language_codes[i] : host_language();
    return code;
}

const char *settings_language_name(void) {
    const char *c = settings_language();
    for (int i = 0; i < N_LANGUAGES; i++)
        if (!strcmp(c, g_language_codes[i])) return g_language_names[i];
    return "English";
}

static Settings g_defaults;  // (the defaults above, kept before the file overrides them: settings_reset_defaults)
static bool g_have_defaults;

void settings_reset_defaults(void) {
    if (!g_have_defaults) return;
    const Settings *d = &g_defaults;
    g_settings.aspect = d->aspect;
    g_settings.fullscreen = d->fullscreen;
    g_settings.res_mode = d->res_mode;
    g_settings.upscaler = d->upscaler;
    g_settings.out_lines = d->out_lines;
    g_settings.out_display = d->out_display;
    g_settings.scale_filter = d->scale_filter;
    g_settings.antialias = d->antialias;
    g_settings.volume = d->volume;
    g_settings.reverb = d->reverb;
    g_settings.movie_audio = d->movie_audio;
    g_settings.show_fps = d->show_fps;
    g_settings.lsfg = d->lsfg;
    g_settings.lsfg_mult = d->lsfg_mult;
    g_settings.lsfg_flow = d->lsfg_flow;
    g_settings.fg_engine = d->fg_engine;
    g_settings.motion = d->motion;
    g_settings.rumble = d->rumble;
    g_settings.shadow_res = d->shadow_res;
    g_settings.game_fxaa = d->game_fxaa;
    g_settings.shadows = d->shadows;
    g_settings.far_clip = d->far_clip;
    g_settings.shadow_cascades = d->shadow_cascades;
    g_settings.point_shadows = d->point_shadows;
    g_settings.motion_source = d->motion_source;
    g_settings.motion_flat = d->motion_flat;
#ifdef __ANDROID__
    g_settings.touch_controls = d->touch_controls;
    g_settings.overlay_style = d->overlay_style;
    g_settings.overlay_scale = d->overlay_scale;
    g_settings.overlay_opacity = d->overlay_opacity;
    g_settings.overlay_bg = d->overlay_bg;
    g_settings.overlay_fps_color = d->overlay_fps_color;
    g_settings.overlay_items = d->overlay_items;
    g_settings.fps_mode = d->fps_mode;
    g_settings.fps60_hysteresis = d->fps60_hysteresis;
    g_settings.shader_int32 = d->shader_int32;
    g_settings.sync_lag = d->sync_lag;
    g_settings.pipe_prewarm = d->pipe_prewarm;
    g_settings.shader_wait = d->shader_wait;
    g_settings.low_ram = d->low_ram;
    g_settings.files_in_place = d->files_in_place;
    g_settings.native_code = d->native_code;
#endif
}

void settings_load(void) {
    static bool loaded;
    if (!g_have_defaults) g_defaults = g_settings, g_have_defaults = true;
    if (loaded) return;
    loaded = true;
    FILE *f = fopen(SETTINGS_FILE, "r");
    if (!f) return;
#ifdef __ANDROID__
    char line[640];  // (touch_layout: 24 numbers)
#else
    char line[256];
#endif
    bool tip_key = false, aspect_key = false, output_key = false;
    while (fgets(line, sizeof line, f)) {
        char key[64];
#ifdef __ANDROID__
        char val[512] = "";  // (a key with nothing after "=": mods_off when every mod is on)
        if (sscanf(line, " %63[^= ] = %511[^\r\n]", key, val) < 1) continue; val[strcspn(val, "\r\n")] = 0;
#else
        char val[128] = "";
        if (sscanf(line, " %63[^= ] = %127[^\r\n]", key, val) < 1) continue; val[strcspn(val, "\r\n")] = 0;
#endif
        if (!strcmp(key, "aspect"))
            g_settings.aspect = !strcmp(val, "original") ? ASPECT_ORIGINAL : !strcmp(val, "stretch") ? ASPECT_STRETCH : ASPECT_UNLOCKED;
        else if (!strcmp(key, "fullscreen")) g_settings.fullscreen = atoi(val) != 0;
        else if (!strcmp(key, "volume")) g_settings.volume = (float)atof(val);
        else if (!strcmp(key, "reverb")) g_settings.reverb = atoi(val) != 0;
        else if (!strcmp(key, "movie_audio")) g_settings.movie_audio = atoi(val) != 0;
        else if (!strcmp(key, "show_fps")) g_settings.show_fps = atoi(val) != 0;
        else if (!strcmp(key, "frame_generation_engine")) g_settings.fg_engine = !strcmp(val, "s2nfg") ? FG_S2NFG : FG_LSFG;
        else if (!strcmp(key, "lsfg")) g_settings.lsfg = atoi(val) != 0;
        else if (!strcmp(key, "lsfg_mult")) g_settings.lsfg_mult = atoi(val) < 2 ? 2 : atoi(val) > 4 ? 4 : atoi(val);
        else if (!strcmp(key, "lsfg_flow")) g_settings.lsfg_flow = atoi(val) <= 0 ? 0 : atoi(val) < 25 ? 25 : atoi(val) > 100 ? 100 : atoi(val);
        else if (!strcmp(key, "motion")) g_settings.motion = atoi(val) != 0;
        else if (!strcmp(key, "rumble")) g_settings.rumble = atoi(val) >= 0 && atoi(val) <= 300 ? atoi(val) : 100;
        else if (!strcmp(key, "shadow_res")) g_settings.shadow_res = atoi(val) == 288 || atoi(val) == 256 ? atoi(val) : 0;
        else if (!strcmp(key, "game_fxaa")) g_settings.game_fxaa = atoi(val) != 0;
        else if (!strcmp(key, "shadows")) g_settings.shadows = atoi(val) != 0;
        else if (!strcmp(key, "far_clip")) g_settings.far_clip = atoi(val) >= 1000 && atoi(val) <= 100000 ? atoi(val) : 0;
        else if (!strcmp(key, "shadow_cascades")) g_settings.shadow_cascades = atoi(val) >= 1 && atoi(val) <= 3 ? atoi(val) : 0;
        else if (!strcmp(key, "point_shadows")) g_settings.point_shadows = atoi(val) >= 1 && atoi(val) <= 64 ? atoi(val) : 0;
        else if (!strcmp(key, "motion_source")) g_settings.motion_source = atoi(val) >= 0 && atoi(val) <= 2 ? atoi(val) : 0;
        else if (!strcmp(key, "motion_flat")) g_settings.motion_flat = atoi(val) != 0;
#ifdef __ANDROID__
        else if (!strcmp(key, "overlay")) g_settings.overlay_style = !strcmp(val, "compact") ? 1 : !strcmp(val, "fps") ? 2 : 0;
        else if (!strcmp(key, "overlay_bg")) g_settings.overlay_bg = atoi(val);
        else if (!strcmp(key, "overlay_fps_color")) g_settings.overlay_fps_color = atoi(val) != 0;
        else if (!strcmp(key, "overlay_scale")) g_settings.overlay_scale = atoi(val);
        else if (!strcmp(key, "overlay_opacity")) g_settings.overlay_opacity = atoi(val);
        else if (!strcmp(key, "overlay_items")) g_settings.overlay_items = atoi(val);
        else if (!strcmp(key, "overlay_pos")) sscanf(val, "%f,%f", &g_settings.overlay_pos[0], &g_settings.overlay_pos[1]);
#endif
#ifdef __ANDROID__
        else if (!strcmp(key, "touch_controls")) g_settings.touch_controls = atoi(val) != 0;
        else if (!strcmp(key, "fps60_hysteresis")) g_settings.fps60_hysteresis = atoi(val) != 0;
        else if (!strcmp(key, "frame_rate")) g_settings.fps_mode = !strcmp(val, "30") ? 1 : !strcmp(val, "60") ? 2 : !strcmp(val, "20") ? 3 : (!strcmp(val, "40") || !strcmp(val, "45")) ? 4 : !strcmp(val, "unlocked") ? 5 : 0;
        else if (!strcmp(key, "shader_int32")) g_settings.shader_int32 = atoi(val) != 0;
        else if (!strcmp(key, "sync_lag")) g_settings.sync_lag = atoi(val) != 0;
        else if (!strcmp(key, "pipe_prewarm")) g_settings.pipe_prewarm = atoi(val) != 0;
        else if (!strcmp(key, "shader_wait")) g_settings.shader_wait = atoi(val) != 0;
        else if (!strcmp(key, "files_in_place")) g_settings.files_in_place = atoi(val) != 0;
        else if (!strcmp(key, "native_code")) g_settings.native_code = atoi(val) != 0;
        else if (!strcmp(key, "gpu_heap")) g_settings.gpu_heap = !strcmp(val, "auto") ? -1 : atoi(val) != 0;
        else if (!strcmp(key, "heap_file")) g_settings.heap_file = atoi(val) != 0;
        else if (!strcmp(key, "low_ram")) g_settings.low_ram = !strcmp(val, "auto") ? -1 : atoi(val) != 0;
        else if (!strcmp(key, "inplace_reads")) g_settings.inplace_reads = !strcmp(val, "auto") ? -1 : atoi(val) != 0;
        else if (!strcmp(key, "turnip_lrz")) g_settings.turnip_lrz = !strcmp(val, "auto") ? -1 : atoi(val) != 0;
        else if (!strcmp(key, "log_file")) g_settings.log_file = atoi(val) != 0;
        else if (!strcmp(key, "gpu_model")) snprintf(g_settings.gpu_model, sizeof g_settings.gpu_model, "%s", val);
        else if (!strcmp(key, "driver_env")) snprintf(g_settings.driver_env, sizeof g_settings.driver_env, "%s", val);
        else if (!strcmp(key, "touch_scale")) g_settings.touch_scale = (float)atof(val);
        else if (!strcmp(key, "touch_opacity")) g_settings.touch_opacity = (float)atof(val);
        else if (!strcmp(key, "touch_drag_camera")) g_settings.touch_drag_camera = atoi(val) != 0;
        else if (!strcmp(key, "touch_direct")) g_settings.touch_direct = atoi(val) != 0;
        else if (!strcmp(key, "touch_cam_sens")) g_settings.touch_cam_sens = (float)atof(val);
        else if (!strcmp(key, "touch_cam_vert")) g_settings.touch_cam_vert = (float)atof(val);
        else if (!strcmp(key, "touch_cam_aim")) g_settings.touch_cam_aim = (float)atof(val);
        else if (!strcmp(key, "touch_drag_sens")) g_settings.touch_drag_sens = (float)atof(val);
        else if (!strcmp(key, "stick_deadzone")) g_settings.stick_deadzone = fminf(fmaxf((float)atof(val), 0), 0.4f);
        else if (!strcmp(key, "touch_sticks_hidden")) g_settings.touch_sticks_hidden = atoi(val) != 0;
        else if (!strcmp(key, "touch_half_areas")) g_settings.touch_half_areas = atoi(val) != 0;
        else if (!strcmp(key, "touch_layout")) {  // x,y per control (a share of the screen; negative: default)
            char *q = val;
            for (int i = 0; i < TOUCH_NCTL * 2 && *q; i++) {
                g_settings.touch_pos[i / 2][i % 2] = strtof(q, &q);
                while (*q == ',' || *q == ' ') q++;
            }
        }
        else if (!strcmp(key, "touch_scheme")) g_settings.touch_scheme = atoi(val);
        else if (!strcmp(key, "touch_aim_sens")) g_settings.touch_aim_sens = (float)atof(val);
        else if (!strcmp(key, "touch_talk")) g_settings.touch_talk = atoi(val) != 0;
        else if (!strcmp(key, "touch_minimap_top")) g_settings.touch_minimap_top = atoi(val) != 0;
        else if (!strcmp(key, "touch_sizes") || !strcmp(key, "touch_icons_sizes")) {  // (a size per control)
            bool two = key[6] == 'i';
            float *s = two ? g_settings.touch_size2 : g_settings.touch_size;
            int n = two ? TOUCH_NCTL2 : TOUCH_NCTL;
            char *q = val;
            for (int i = 0; i < n && *q; i++) {
                s[i] = strtof(q, &q);
                while (*q == ',' || *q == ' ') q++;
            }
        }
        else if (!strcmp(key, "touch_icons_layout")) {  // (the icon layout's: as touch_layout)
            char *q = val;
            for (int i = 0; i < TOUCH_NCTL2 * 2 && *q; i++) {
                g_settings.touch_pos2[i / 2][i % 2] = strtof(q, &q);
                while (*q == ',' || *q == ' ') q++;
            }
        }
#endif
        else if (!strcmp(key, "resolution")) {
            int n = atoi(val);
            g_settings.res_mode = !strcmp(val, "dynamic") ? RES_DYNAMIC : (!strcmp(val, "75%") || !strcmp(val, "67%")) ? RES_Q75 :
                                  !strcmp(val, "50%") ? RES_Q50 : !strcmp(val, "25%") ? RES_Q25 :
                                  (n >= 1 && n <= 4) ? n : n > 4 ? 4 : RES_MATCH;  // (5x-8x were removed)
        }
        else if (!strcmp(key, "upscaler"))  // (metalfx / fsr1: this OS's sharp one)
            g_settings.upscaler = !strcmp(val, "bilinear") ? UPSCALE_BILINEAR
#ifndef __APPLE__
                                : !strcmp(val, "sgsr1") ? UPSCALE_SGSR1
#ifdef __ANDROID__
                                : !strcmp(val, "s2nsr") ? UPSCALE_S2NSR
#endif
#endif
                                : UPSCALE_SHARP;
        else if (!strcmp(key, "output")) {  // ("auto", "screen", or the final image's lines: 1080 / 900 / 720)
            int n = atoi(val);
            g_settings.out_lines = !strcmp(val, "auto") ? OUT_AUTO : n == 1080 || n == 900 || n == 720 || n == 540 ? n : 0;
            output_key = true;
        }
        else if (!strcmp(key, "output_scaling")) g_settings.out_display = !strcmp(val, "display");  // ("gpu" / "display")
        else if (!strcmp(key, "scaling_filter"))  // (absent or unknown: bilinear, the present's own before the setting)
            g_settings.scale_filter = !strcmp(val, "nearest") ? SCALE_FILTER_NEAREST : !strcmp(val, "bicubic") ? SCALE_FILTER_BICUBIC
                                    : !strcmp(val, "fsr1") ? SCALE_FILTER_FSR1 : SCALE_FILTER_BILINEAR;
        else if (!strcmp(key, "output_resolution") && !output_key) {  // (0.1.11 and before: "screen" was only the default,
            int n = atoi(val);                                         // written by every save - read as Auto now)
            g_settings.out_lines = n == 1080 || n == 900 || n == 720 ? n : g_defaults.out_lines;
        }
        else if (!strcmp(key, "antialias")) g_settings.antialias = !strcmp(val, "off") ? AA_OFF : !strcmp(val, "fxaa") ? AA_FXAA : AA_SMAA;
        else if (!strcmp(key, "language")) {  // ("auto" or one of the game's codes; anything else: auto)
            g_settings.language = LANG_AUTO;
            const char *v = !strcmp(val, "zh-CN") ? "zh-Hans" : !strcmp(val, "zh-TW") ? "zh-Hant" : val;  // (saved before #15)
            for (int i = 1; i < N_LANGUAGES; i++)
                if (!strcmp(v, g_language_codes[i])) g_settings.language = i;
        }
        else if (!strcmp(key, "autoplay")) g_settings.autoplay = atoi(val) != 0;
        else if (!strcmp(key, "menu_tip_seen")) g_settings.menu_tip_seen = atoi(val) != 0, tip_key = true;
        else if (!strcmp(key, "mods_off")) snprintf(g_settings.mods_off, sizeof g_settings.mods_off, "%s", val);
        else if (!strcmp(key, "coop_enabled")) g_settings.coop_enabled = atoi(val) != 0;
        else if (!strcmp(key, "coop_name")) snprintf(g_settings.coop_name, sizeof g_settings.coop_name, "%s", val);
        else if (!strcmp(key, "coop_addr")) snprintf(g_settings.coop_addr, sizeof g_settings.coop_addr, "%s", val);
        else if (!strcmp(key, "coop_port")) g_settings.coop_port = atoi(val);
        else if (!strcmp(key, "coop_room")) snprintf(g_settings.coop_room, sizeof g_settings.coop_room, "%s", val);
        else if (!strcmp(key, "aspect_asked")) g_settings.aspect_asked = atoi(val) != 0, aspect_key = true;
        else bind_settings_load(key, val);  // bind_pad_* / bind_key_*: runtime/hle/bindings.c
    }
    fclose(f);
    if (!tip_key) g_settings.menu_tip_seen = true;  // (a settings file from before the note: not a first launch)
    if (!aspect_key) g_settings.aspect_asked = true;  // (likewise: the aspect ratio was chosen already)
    if (g_settings.volume < 0) g_settings.volume = 0;
    if (g_settings.volume > 2) g_settings.volume = 2;
    LOG("[settings] loaded %s\n", SETTINGS_FILE);
}

void settings_save(void) {
    FILE *f = fopen(SETTINGS_FILE, "w");
    if (!f) { LOG("[settings] cannot write %s\n", SETTINGS_FILE); return; }
    fprintf(f, "# TOTKDroid settings (edited from the in-game menu: F1, Esc, or Minus+Plus on a controller)\n");
    fprintf(f, "aspect = %s\n", g_settings.aspect == ASPECT_ORIGINAL ? "original"
                                    : g_settings.aspect == ASPECT_STRETCH ? "stretch" : "unlocked");
    fprintf(f, "fullscreen = %d\n", g_settings.fullscreen);
    fprintf(f, "volume = %.2f\n", g_settings.volume);
    fprintf(f, "reverb = %d\n", g_settings.reverb);
    fprintf(f, "movie_audio = %d\n", g_settings.movie_audio);
    fprintf(f, "show_fps = %d\n", g_settings.show_fps);
    fprintf(f, "lsfg = %d\nlsfg_mult = %d\nlsfg_flow = %d\n", g_settings.lsfg, g_settings.lsfg_mult, g_settings.lsfg_flow);
    fprintf(f, "frame_generation_engine = %s\n", g_settings.fg_engine == FG_S2NFG ? "s2nfg" : "lsfg");
    fprintf(f, "rumble = %d\n", g_settings.rumble);
    fprintf(f, "shadow_res = %d\n", g_settings.shadow_res);
    fprintf(f, "game_fxaa = %d\n", g_settings.game_fxaa);
    fprintf(f, "shadows = %d\n", g_settings.shadows ? 1 : 0);
    fprintf(f, "far_clip = %d\n", g_settings.far_clip);
    fprintf(f, "shadow_cascades = %d\n", g_settings.shadow_cascades);
    fprintf(f, "point_shadows = %d\n", g_settings.point_shadows);
    fprintf(f, "motion = %d\nmotion_source = %d\nmotion_flat = %d\n", g_settings.motion, g_settings.motion_source,
            g_settings.motion_flat);
#ifdef __ANDROID__
    fprintf(f, "overlay = %s\noverlay_scale = %d\noverlay_opacity = %d\noverlay_items = %d\n",
            g_settings.overlay_style == 1 ? "compact" : g_settings.overlay_style == 2 ? "fps" : "full", g_settings.overlay_scale,
            g_settings.overlay_opacity, g_settings.overlay_items);
    fprintf(f, "overlay_bg = %d\noverlay_fps_color = %d\n", g_settings.overlay_bg, g_settings.overlay_fps_color ? 1 : 0);
    fprintf(f, "overlay_pos = %.4f,%.4f\n", g_settings.overlay_pos[0], g_settings.overlay_pos[1]);
#endif
#ifdef __ANDROID__
    fprintf(f, "touch_controls = %d\n", g_settings.touch_controls);
    fprintf(f, "fps60_hysteresis = %d\n", g_settings.fps60_hysteresis);
    fprintf(f, "frame_rate = %s\n", g_settings.fps_mode == 1 ? "30" : g_settings.fps_mode == 2 ? "60" : g_settings.fps_mode == 3 ? "20" : g_settings.fps_mode == 4 ? "45" : g_settings.fps_mode == 5 ? "unlocked" : "auto");
    fprintf(f, "shader_int32 = %d\nsync_lag = %d\nfiles_in_place = %d\nnative_code = %d\n", g_settings.shader_int32,
            g_settings.sync_lag, g_settings.files_in_place, g_settings.native_code);
    fprintf(f, "pipe_prewarm = %d\nshader_wait = %d\n", g_settings.pipe_prewarm ? 1 : 0, g_settings.shader_wait ? 1 : 0);
    static const char *const tri[] = {"auto", "0", "1"};  // (-1 / 0 / 1)
#define TRI(v) tri[(v) < 0 ? 0 : (v) ? 2 : 1]
    fprintf(f, "gpu_heap = %s\nheap_file = %d\ninplace_reads = %s\nturnip_lrz = %s\nlog_file = %d\ngpu_model = %s\n",
            TRI(g_settings.gpu_heap), g_settings.heap_file, TRI(g_settings.inplace_reads), TRI(g_settings.turnip_lrz),
            g_settings.log_file, g_settings.gpu_model);
    fprintf(f, "driver_env = %s\n", g_settings.driver_env);
    fprintf(f, "low_ram = %s\n", TRI(g_settings.low_ram));
#undef TRI
    fprintf(f, "touch_direct = %d\ntouch_cam_sens = %.2f\ntouch_cam_vert = %.2f\ntouch_cam_aim = %.2f\n",
            g_settings.touch_direct ? 1 : 0, g_settings.touch_cam_sens, g_settings.touch_cam_vert, g_settings.touch_cam_aim);
    fprintf(f, "touch_drag_camera = %d\ntouch_drag_sens = %.2f\ntouch_sticks_hidden = %d\ntouch_half_areas = %d\n",
            g_settings.touch_drag_camera, g_settings.touch_drag_sens, g_settings.touch_sticks_hidden,
            g_settings.touch_half_areas);
    fprintf(f, "touch_minimap_top = %d\n", g_settings.touch_minimap_top ? 1 : 0);
    fprintf(f, "stick_deadzone = %.2f\n", g_settings.stick_deadzone);
    fprintf(f, "touch_scale = %.2f\ntouch_opacity = %.2f\ntouch_layout = ", g_settings.touch_scale, g_settings.touch_opacity);
    for (int i = 0; i < TOUCH_NCTL; i++)
        fprintf(f, "%s%.4f,%.4f", i ? "," : "", g_settings.touch_pos[i][0], g_settings.touch_pos[i][1]);
    fprintf(f, "\ntouch_scheme = %d\ntouch_aim_sens = %.2f\ntouch_talk = %d\ntouch_icons_layout = ", g_settings.touch_scheme,
            g_settings.touch_aim_sens, g_settings.touch_talk ? 1 : 0);
    for (int i = 0; i < TOUCH_NCTL2; i++)
        fprintf(f, "%s%.4f,%.4f", i ? "," : "", g_settings.touch_pos2[i][0], g_settings.touch_pos2[i][1]);
    fprintf(f, "\ntouch_sizes = ");
    for (int i = 0; i < TOUCH_NCTL; i++) fprintf(f, "%s%.2f", i ? "," : "", g_settings.touch_size[i]);
    fprintf(f, "\ntouch_icons_sizes = ");
    for (int i = 0; i < TOUCH_NCTL2; i++) fprintf(f, "%s%.2f", i ? "," : "", g_settings.touch_size2[i]);
    fprintf(f, "\n");
#endif
    fprintf(f, "upscaler = %s\n", g_settings.upscaler == UPSCALE_METALFX ? "metalfx" : g_settings.upscaler == UPSCALE_FSR1 ? "fsr1" :
                                   g_settings.upscaler == UPSCALE_SGSR1 ? "sgsr1" :
                                   g_settings.upscaler == UPSCALE_S2NSR ? "s2nsr" : "bilinear");
    if (g_settings.out_lines > 0) fprintf(f, "output = %d\n", g_settings.out_lines);
    else fprintf(f, "output = %s\n", g_settings.out_lines == OUT_AUTO ? "auto" : "screen");
#ifdef __ANDROID__
    fprintf(f, "output_scaling = %s\n", g_settings.out_display ? "display" : "gpu");
    fprintf(f, "scaling_filter = %s\n", g_settings.scale_filter == SCALE_FILTER_NEAREST ? "nearest"
                                        : g_settings.scale_filter == SCALE_FILTER_BICUBIC ? "bicubic"
                                        : g_settings.scale_filter == SCALE_FILTER_FSR1 ? "fsr1" : "bilinear");
#endif
    fprintf(f, "antialias = %s\n", g_settings.antialias == AA_SMAA ? "smaa" : g_settings.antialias == AA_FXAA ? "fxaa" : "off");
    if (g_settings.res_mode == RES_DYNAMIC) fprintf(f, "resolution = dynamic\n");
    else if (g_settings.res_mode == RES_Q75) fprintf(f, "resolution = 75%%\n");
    else if (g_settings.res_mode == RES_Q25) fprintf(f, "resolution = 25%%\n");
    else if (g_settings.res_mode == RES_Q50) fprintf(f, "resolution = 50%%\n");
    else if (g_settings.res_mode >= 1 && g_settings.res_mode <= 8) fprintf(f, "resolution = %dx\n", g_settings.res_mode);
    else fprintf(f, "resolution = match\n");
    fprintf(f, "language = %s\n", g_language_codes[g_settings.language > LANG_AUTO && g_settings.language < N_LANGUAGES
                                                     ? g_settings.language : LANG_AUTO]);
    fprintf(f, "aspect_asked = %d\n", g_settings.aspect_asked);
    fprintf(f, "menu_tip_seen = %d\n", g_settings.menu_tip_seen);
    fprintf(f, "autoplay = %d\n", g_settings.autoplay);
    fprintf(f, "mods_off = %s\n", g_settings.mods_off);
    fprintf(f, "coop_enabled = %d\n", g_settings.coop_enabled);
    fprintf(f, "coop_name = %s\n", g_settings.coop_name);
    fprintf(f, "coop_addr = %s\n", g_settings.coop_addr);
    fprintf(f, "coop_port = %d\n", g_settings.coop_port);
    fprintf(f, "coop_room = %s\n", g_settings.coop_room);
    bind_settings_save(f);
    fclose(f);
}
