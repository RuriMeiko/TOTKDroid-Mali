// TOTKDroid entry: load modules, set up the kernel, run nn::init::Start on the main thread.
#include <SDL3/SDL.h>
#ifdef __ANDROID__
#include <SDL3/SDL_main.h>  // (main() becomes SDL_main, which SDLActivity runs)
#include <sys/system_properties.h>
#include <unistd.h>
#endif
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "gamelib.h"
#include "paths.h"
#include "settings.h"
#include "hle.h"
#include "kernel.h"

const char *g_romfs_dir;
const char *g_romfs_link;

// rtld normally passes these to nn::init::Start: run every module's init/fini arrays.
static void run_array(Cpu *c, uint64_t arr, uint64_t size) {
    for (uint64_t i = 0; i < size / 8; i++) {
        uint64_t fn = ((uint64_t *)arr)[i];
        if (fn) guest_call(c, fn);
    }
}

// nn::init::Start calls x2 right after nnosInitialize and x3 after nninitStartup, just before
// nnMain: SDK constructors run early, the game's run once nninitStartup has set up its heap.
// rtld runs a module's DT_INIT, which registers it (and its TLS template) with musl via
// __nnmusl_init_dso and then runs its init_array; fall back to the array if there is no DT_INIT.
static void module_init(Cpu *c, Module *m) {
    LOG("init %s (DT_INIT %llx, %llu init_array entries)\n", m->name, m->init, m->init_array_sz / 8);
    if (m->init) guest_call(c, m->init);
    else run_array(c, m->init_array, m->init_array_sz);
}

static void rtld_init_sdk(Cpu *c) { module_init(c, &g_modules[1]); }
static void rtld_init_main(Cpu *c) { module_init(c, &g_modules[0]); }

// Newer SDKs (BOTW 1.8.2's) also take x4, called if nnMain returns, before nninitFinalizeSdkModule and nnosQuickExit:
// the finalizers of what x3 set up - DT_FINI, else the fini_array backwards (SavageWindRecomp, MIT)
static void rtld_fini_main(Cpu *c) {
    Module *m = &g_modules[0];
    LOG("nnMain returned: fini %s\n", m->name);
    if (m->fini) { guest_call(c, m->fini); return; }
    for (uint64_t i = m->fini_array_sz / 8; i-- > 0;) {
        uint64_t fn = ((uint64_t *)m->fini_array)[i];
        if (fn) guest_call(c, fn);
    }
}

static void call_sym(Cpu *c, const char *name, bool required) {
    uint64_t a = loader_find_symbol(name);
    if (!a) {
        if (required) FATAL("%s not found\n", name);
        return;
    }
    LOG("[boot] %s\n", name);
    guest_call(c, a);
}

// SDKs before nn::init::Start (BOTW 1.0.0, 2017): there rtld ran the startup sequence itself, calling these by name
// (BOTW's rtld from 0x70: its own imports, resolved against the loaded modules) - the main thread starts here with
// rtld's entry registers (x0 = 0: no exception, x1 = the main thread's handle). Module initializers (DT_INIT) run
// together after __nnDetailInitLibc2, in rtld's module list order (by address: main, then sdk). nnosInitialize's
// second argument is the process argument region (right after rtld there); 0 makes it skip the arguments, as on the
// nn::init::Start path.
static void rtld_start_legacy(Cpu *c) {
    uint64_t handle = c->x[1];
    call_sym(c, "__nnDetailInitLibc0", true);
    c->x[0] = handle, c->x[1] = 0;
    call_sym(c, "nnosInitialize", true);
    call_sym(c, "__nnDetailInitLibc1", true);
    call_sym(c, "nndiagStartup", true);
    call_sym(c, "nninitInitializeSdkModule", false);
    call_sym(c, "nninitInitializeAbortObserver", false);
    call_sym(c, "nninitStartup", true);
    call_sym(c, "__nnDetailInitLibc2", true);
    for (int i = 0; i < g_nmodules; i++) module_init(c, &g_modules[i]);
    { extern void watch_arm(void); watch_arm(); }  // (LARECOMP_WATCH from the start)
    call_sym(c, "nnMain", true);
    call_sym(c, "nninitFinalizeSdkModule", false);
    call_sym(c, "nnosQuickExit", true);
}

#ifdef __ANDROID__
static bool g_ctor_bda;
static bool android_want_mali_bda(void) {
    const char *e = getenv("LARECOMP_MALI_BDA_HEAP");
    if (e && *e) return atoi(e) != 0;
    if (access("/dev/mali0", F_OK) != 0) return false;
    char prop[PROP_VALUE_MAX] = {0};
    __system_property_get("ro.soc.model", prop);
    if (strcasestr(prop, "MT6991") || strcasestr(prop, "Dimensity 9400")) return true;
    prop[0] = 0;
    __system_property_get("ro.board.platform", prop);
    return strcasestr(prop, "mt6991") != NULL;
}
#endif

// Claim the guest address range before anything else can map there. The host allocator places
// regions at random addresses in the same window; on a collision, re-exec for a fresh layout.
__attribute__((constructor(101))) static void reserve_guest_space(void) {
#ifdef __ANDROID__
    bool want_bda = android_want_mali_bda();
    g_ctor_bda = want_bda;
    uint64_t hi = want_bda ? GUEST_STATIC_HI : (GUEST_LO + 0x0320000000ull);
    g_heap_relocated = want_bda;
#else
    uint64_t hi = GUEST_HI;
#endif
    if (plat_reserve_guest(GUEST_LO, hi)) {
#ifdef __ANDROID__
        g_heap_base = HEAP_BASE_DEFAULT;
        g_heap_max = HEAP_MAX_DEFAULT;
#endif
        return;
    }
    const char *tries = getenv("LARECOMP_REEXEC");
    int n = tries ? atoi(tries) : 0;
    if (n >= 20) {
        fprintf(stderr, "FATAL: guest address range %llx-%llx is not free\n", GUEST_LO, hi);
        exit(1);
    }
    char buf[16];
    snprintf(buf, sizeof buf, "%d", n + 1);
    setenv("LARECOMP_REEXEC", buf, 1);
    plat_exec(NULL);
    perror("re-exec");
    exit(1);
}

// ------------------------------------------------------------------ boot / in-place reboot
// Restarting the game and going back to the start screen reboot the game inside this process: the window,
// GPU device, settings and shader caches stay. rt_request_reboot (menu, any thread) makes ui_run return on the
// main thread, which then: stops every guest thread (kernel_stop_threads: each unwinds at its next svc / HLE call /
// wait), resets the renderer (textures, address-keyed caches) and all per-boot host state (RT_ON_RESET hooks:
// services, HLE features, audio), empties the kernel, wipes guest memory, and boots again.
static _Atomic int g_reboot;
static _Atomic unsigned g_reboots;  // (requests so far)
void rt_request_reboot(int kind) {
    LOG("[reboot] requested (%s)\n", kind == RT_REBOOT_TITLE ? "start screen" : "boot");
    g_reboot = kind;
    g_reboots++;
}
int rt_reboot_requested(void) { return g_reboot; }
unsigned rt_reboot_count(void) { return g_reboots; }  // (the watchdog: a reboot between two of its looks, vulkan/watchdog.c)

// LARECOMP_REBOOT_AT=<frame>:<game | title>[,...] (test): at that presented frame, restart the game in place, or go
// back to the start screen (with LARECOMP_LAUNCHER_AUTOPLAY it plays again).
// Frames count on across reboots. Called by the presenter every frame.
void reboot_test_frame(uint64_t frame) {
    static const char *next;
    static int init;
    if (!init) { init = 1; next = getenv("LARECOMP_REBOOT_AT"); }
    long at;
    char what[128];
    if (!next || !*next || sscanf(next, "%ld:%127[^,]", &at, what) != 2 || (long)frame < at) return;
    next = strchr(next, ',');
    if (next) next++;
    rt_request_reboot(!strcmp(what, "title") ? RT_REBOOT_TITLE : RT_REBOOT_GAME);
}

#ifdef __APPLE__
extern const ResetFn __start_resets[] __asm__("section$start$__DATA$__rt_reset");
extern const ResetFn __stop_resets[] __asm__("section$end$__DATA$__rt_reset");
#elif defined(__linux__)
extern const ResetFn __start_resets[], __stop_resets[];  // (ELF: defined by the linker)
#else
// PE/COFF: .rst$a < .rst$m (entries, hle.h) < .rst$z (the linker sorts by the text after '$')
__attribute__((section(".rst$a"), used)) static const ResetFn __start_resets[1];
__attribute__((section(".rst$z"), used)) static const ResetFn __stop_resets[1];
#endif

void backend_reset(void);             // renderer: GPU idle, game textures and address-keyed caches dropped
void backend_guest_memory_reset(void);  // renderer: guest memory was replaced (re-wrap the heap)
void backend_clear_window(void);      // a black frame while the game is down
void audio_stop(void);                // services/audio.c: its threads read guest memory the renderer's reset may free

static void reboot_idle(void) {  // (main thread, while guest threads stop) keep the window alive
    SDL_Event e;
    while (SDL_PollEvent(&e))
#ifdef __ANDROID__
        if (e.type == SDL_EVENT_QUIT) { extern void rt_window_closed(void); rt_window_closed(); }  // (vulkan/device.c)
#else
        if (e.type == SDL_EVENT_QUIT) { LOG("window closed\n"); exit(0); }
#endif
}

static void teardown(void) {
    uint64_t t0 = plat_now_ns();
    kernel_stop_threads(reboot_idle);
    audio_stop();
    backend_clear_window();
    backend_reset();
    const ResetFn *start = __start_resets, *stop = __stop_resets;
    __asm__("" : "+r"(start), "+r"(stop));  // separate objects: keep the compiler from reasoning about them
    int n = 0;
    for (const ResetFn *p = start; p < stop; p++)
        if (*p) { (*p)(); n++; }
    uint64_t hsz = kernel_heap_size();
    kernel_reset();
    if (!plat_reset_guest(GUEST_LO, GUEST_HI)) FATAL("cannot reset guest memory\n");
#ifdef __ANDROID__
    if (g_heap_relocated && g_heap_base && hsz) {
        plat_write_prepare(g_heap_base, hsz);
        memset((void *)(uintptr_t)g_heap_base, 0, hsz);
    }
#else
    (void)hsz;
#endif
    backend_guest_memory_reset();
    g_nmodules = 0;
    g_reboot = RT_REBOOT_NONE;
    LOG("[reboot] game torn down in %llums (%d reset hooks)\n", (unsigned long long)((plat_now_ns() - t0) / 1000000), n);
}

static void boot(const char *root) {
    char exefs[1024], romfs[1024], npdm_path[1024];
    snprintf(exefs, sizeof exefs, "%s/exefs", root);
    snprintf(romfs, sizeof romfs, "%s/romfs", root);
    snprintf(npdm_path, sizeof npdm_path, "%s/main.npdm", exefs);
    {   // the game files used in place: romfs.link names the player's own romfs/ (no romfs.bin; the movies from there
        // too) - or their own romfs.bin, read as ours would be (the movies taken out of it into romfs/ at setup)
        char link[1024], target[1024] = "";
        snprintf(link, sizeof link, "%s/romfs.link", root);
        FILE *f = fopen(link, "rb");
        if (f) {
            size_t n = fread(target, 1, sizeof target - 1, f);
            fclose(f);
            target[n] = 0;
            while (n && (target[n - 1] == '\n' || target[n - 1] == '\r')) target[--n] = 0;
            struct stat st;
            if (n) g_romfs_link = strdup(target);
            if (n && !(stat(target, &st) == 0 && S_ISREG(st.st_mode))) g_romfs_dir = g_romfs_link;
        }
    }
    if (!g_romfs_dir) g_romfs_dir = strdup(romfs);

    char why[512];
    // (the settings first: Native game code is one of them. Booting straight in - no start screen, which loads them
    // before this - chose before they were read: the setting on, the game recompiled anyway)
    { extern void settings_load(void); settings_load(); }
#ifdef __ANDROID__
    g_heap_base = HEAP_BASE_DEFAULT;
    g_heap_max = HEAP_MAX_DEFAULT;
    static bool fallback_reserved;
    const char *ahb_mode = getenv("LARECOMP_VK_MEMFD_AHB");
    bool want_block_heap = env_flag("LARECOMP_VK_MEMFD", false) && ahb_mode && atoi(ahb_mode) == 3;
    if (!android_want_mali_bda()) LOG("[main] Mali BDA heap off (LARECOMP_MALI_BDA_HEAP=0 or not a G925)\n");
    if (android_want_mali_bda() && !want_block_heap) {
        extern bool vk_prealloc_mali_heap(uint64_t *base_out, uint64_t *size_out);
        uint64_t hb = 0, hs = 0;
        if (vk_prealloc_mali_heap(&hb, &hs) && hb && hs >= 0x86000000ull) {
            g_heap_base = hb;
            g_heap_max = hs;
            g_heap_relocated = true;
            LOG("[main] Mali BDA heap at %#llx (%llu MB)\n",
                (unsigned long long)g_heap_base, (unsigned long long)(g_heap_max >> 20));
        } else {
            g_heap_relocated = false;
            if (!fallback_reserved) {
                if (!plat_reserve_guest(HEAP_BASE_DEFAULT, HEAP_BASE_DEFAULT + HEAP_MAX_DEFAULT))
                    FATAL("cannot reserve fallback guest heap %#llx\n", (unsigned long long)HEAP_BASE_DEFAULT);
                fallback_reserved = true;
            }
        }
    } else {
        g_heap_relocated = false;
        // Constructor saw /dev/mali0 and skipped HEAP_BASE_DEFAULT before intent env LARECOMP_MALI_BDA_HEAP=0 arrived.
        if (g_ctor_bda && !fallback_reserved) {
            if (!plat_reserve_guest(HEAP_BASE_DEFAULT, HEAP_BASE_DEFAULT + HEAP_MAX_DEFAULT))
                FATAL("cannot reserve fallback guest heap %#llx\n", (unsigned long long)HEAP_BASE_DEFAULT);
            fallback_reserved = true;
        }
    }
#endif
    native_begin_boot();  // (Native game code: the game's own code runs, no totkgame.so - runtime/native.c)
    if (!native_on() && !gamelib_load(root, why, sizeof why)) FATAL("%s\n", why);
    loader_load(exefs);
    kernel_init();
    if (!native_on()) dispatch_init();
    native_prepare();

    uint32_t stack_size = 0x100000;
    int prio = 44;
    FILE *f = fopen(npdm_path, "rb");
    if (f) {
        uint8_t meta[0x80];
        if (fread(meta, 1, sizeof meta, f) == sizeof meta && !memcmp(meta, "META", 4)) {
            prio = meta[0xE];
            stack_size = *(uint32_t *)(meta + 0x1C);
            g_system_resource_size = *(uint32_t *)(meta + 0x14);
            uint8_t aci[0x18];  // ACI0 (its offset at 0x70): the program id at +0x10
            if (!fseek(f, *(uint32_t *)(meta + 0x70), SEEK_SET) && fread(aci, 1, sizeof aci, f) == sizeof aci &&
                !memcmp(aci, "ACI0", 4))
                memcpy(&g_program_id, aci + 0x10, 8);
        }
        fclose(f);
    }
    LOG("main thread: prio %d, stack 0x%x, program id %016llx, system resource 0x%llx\n", prio, stack_size,
        (unsigned long long)g_program_id, (unsigned long long)g_system_resource_size);

    // nn::init::Start(thread_handle, args_region, init_sdk, init_main[, fini_main]): with x4 in newer SDKs (1.8.2)
    uint64_t start = loader_find_symbol("_ZN2nn4init5StartEmmPFvvES2_S2_");
    bool has_fini = start != 0;
    if (!start) start = loader_find_symbol("_ZN2nn4init5StartEmmPFvvES2_");
    if (!start) {  // an older SDK: rtld's own startup sequence
        LOG("no nn::init::Start: the older SDK's startup (rtld_start_legacy)\n");
        KThread *t = kernel_create_main_thread(hle_register("<rtld_start_legacy>", rtld_start_legacy), stack_size, prio);
        kernel_run_main(t, 0, t->handle, 0, 0, 0);
        return;
    }
    uint64_t init_fn = hle_register("<rtld_init_sdk>", rtld_init_sdk);
    uint64_t fini_fn = hle_register("<rtld_init_main>", rtld_init_main);
    KThread *t = kernel_create_main_thread(start, stack_size, prio);
    uint64_t fini_main = has_fini ? hle_register("<rtld_fini_main>", rtld_fini_main) : 0;
    LOG("nn::init::Start at %llx (%s)\n", (unsigned long long)start, has_fini ? "init, init, fini" : "init, init");
    kernel_run_main(t, t->handle, 0, init_fn, fini_fn, fini_main);
}

int main(int argc, char **argv) {
    plat_init();
#ifdef _WIN32
    setvbuf(stderr, NULL, _IONBF, 0);  // the Windows CRT treats _IOLBF as full buffering
#else
    setvbuf(stderr, NULL, _IOLBF, 0);
#endif
    const char *root = "extracted";  // (in the data root)
    bool skip_launcher = getenv("LARECOMP_NO_LAUNCHER") || getenv("LARECOMP_INPUT");  // tests boot straight in
    static char arg_root[4096];  // (>= PATH_MAX: Bionic's fortified realpath checks)
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--play")) skip_launcher = true;
        else if (argv[i][0] != '-' && !realpath(argv[i], arg_root)) root = argv[i];  // (relative to where we started)
        else if (argv[i][0] != '-') root = arg_root;
    }
    rt_paths_init();  // the data root becomes the working directory (runtime/paths.h)
    for (bool title = !skip_launcher;;) {
        if (title) {  // start screen (runtime/ui/launcher.mm): game files setup, settings
            extern void launcher_run(const char *root);
            launcher_run(root);
        }
        boot(root);
        int kind = ui_run();  // window and input on the main thread; returns when a reboot is requested
        teardown();
        title = kind == RT_REBOOT_TITLE;
    }
}
