// LAS Recomp entry: load modules, set up the kernel, run nn::init::Start on the main thread.
#include <SDL3/SDL.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "gamelib.h"
#include "gamesetup.h"
#include "paths.h"
#include "platform.h"
#include "settings.h"
#include "hle.h"
#include "kernel.h"

const char *g_romfs_dir;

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

static void rtld_init_sdk(Cpu *c) {  // the SDK, then the subsdk modules that link against it
    for (int i = 1; i < g_nmodules; i++) module_init(c, &g_modules[i]);
}
static void rtld_init_main(Cpu *c) { module_init(c, &g_modules[0]); }

// Claim the guest address range before anything else can map there. The host allocator places
// regions at random addresses in the same window; on a collision, re-exec for a fresh layout.
__attribute__((constructor(101))) static void reserve_guest_space(void) {
    plat_watch_writes(HEAP_BASE);  // (the heap's written pages: vertex data the GPU ring keeps from one frame to the next, exec.c)
    if (plat_reserve_guest(GUEST_LO, GUEST_HI)) return;
    const char *tries = getenv("LARECOMP_REEXEC");
    int n = tries ? atoi(tries) : 0;
    if (n >= 20) {
        fprintf(stderr, "FATAL: guest address range %llx-%llx is not free\n", GUEST_LO, GUEST_HI);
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
// Switching seeds (or vanilla) and going back to the start screen reboot the game inside this process: the window,
// GPU device, settings and shader caches stay. rt_request_reboot (menu, any thread) makes ui_run return on the
// main thread, which then: stops every guest thread (kernel_stop_threads: each unwinds at its next svc / HLE call /
// wait), resets the renderer (textures, address-keyed caches) and all per-boot host state (RT_ON_RESET hooks:
// services, HLE features, seed data, audio), empties the kernel, wipes guest memory, and boots again.
static _Atomic int g_reboot;
void rt_request_reboot(int kind) {
    LOG("[reboot] requested (%s)\n", kind == RT_REBOOT_TITLE ? "start screen" : "boot");
    g_reboot = kind;
}
int rt_reboot_requested(void) { return g_reboot; }

// LARECOMP_REBOOT_AT=<frame>:<seed | vanilla | title>[,...] (test): at that presented frame, switch to the seed /
// vanilla in place, or go back to the start screen (with LARECOMP_LAUNCHER_AUTOPLAY it plays the saved choice).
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
    if (!strcmp(what, "title")) { rt_request_reboot(RT_REBOOT_TITLE); return; }
    rt_request_reboot(RT_REBOOT_GAME);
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

static void reboot_idle(void) {  // (main thread, while guest threads stop) keep the window alive
    SDL_Event e;
    while (SDL_PollEvent(&e))
        if (e.type == SDL_EVENT_QUIT) { LOG("window closed\n"); exit(0); }
}

static void teardown(void) {
    uint64_t t0 = plat_now_ns();
    kernel_stop_threads(reboot_idle);
    backend_clear_window();
    backend_reset();
    const ResetFn *start = __start_resets, *stop = __stop_resets;
    __asm__("" : "+r"(start), "+r"(stop));  // separate objects: keep the compiler from reasoning about them
    int n = 0;
    for (const ResetFn *p = start; p < stop; p++)
        if (*p) { (*p)(); n++; }
    kernel_reset();
    if (!plat_reset_guest(GUEST_LO, GUEST_HI)) FATAL("cannot reset guest memory\n");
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
    if (!g_romfs_dir) g_romfs_dir = strdup(romfs);

    char why[512];
    if (!gamelib_load(root, why, sizeof why)) FATAL("%s\n", why);
    loader_load(exefs);
    { extern void settings_load(void); settings_load(); }
    { extern void lan_start(void); lan_start(); }  // (local wireless over the LAN: others see this game from the start)
    kernel_init();
    dispatch_init();

    uint32_t stack_size = 0x100000;
    int prio = 44;
    FILE *f = fopen(npdm_path, "rb");
    if (f) {
        uint8_t meta[0x80];
        if (fread(meta, 1, sizeof meta, f) == sizeof meta && !memcmp(meta, "META", 4)) {
            prio = meta[0xE];
            stack_size = *(uint32_t *)(meta + 0x1C);
            uint8_t aci[0x18];  // ACI0 (offset at META+0x70): the program id at +0x10 (svcGetInfo 18)
            if (!fseek(f, *(uint32_t *)(meta + 0x70), SEEK_SET) && fread(aci, 1, sizeof aci, f) == sizeof aci &&
                !memcmp(aci, "ACI0", 4))
                g_program_id = *(uint64_t *)(aci + 0x10);
        }
        fclose(f);
    }
    LOG("main thread: prio %d, stack 0x%x, program id %016llx\n", prio, stack_size, (unsigned long long)g_program_id);

    uint64_t start = loader_find_symbol("_ZN2nn4init5StartEmmPFvvES2_");
    if (!start) FATAL("nn::init::Start not found\n");
    uint64_t init_fn = hle_register("<rtld_init_sdk>", rtld_init_sdk);
    uint64_t fini_fn = hle_register("<rtld_init_main>", rtld_init_main);
    KThread *t = kernel_create_main_thread(start, stack_size, prio);
    kernel_run_main(t, t->handle, 0, init_fn, fini_fn);  // nn::init::Start(thread_handle, args_region, init, fini)
}

// ---- RecompLauncher's setup step (recomplauncher.json "prepare"): `--prepare [--game=<folder>]`, no window. Sets the
// game up from the player's extracted folder into <data root>/extracted and builds the game code, like the start
// screen's setup (runtime/gamesetup.c), printing "progress <0..1> <text>" lines on stdout. Without --game it rebuilds
// from the files a setup kept there (a new release). Exit 0: ready; a wrong folder: "wrong-input game <why>", exit 2.
static int prepare_fail(int code, const char *input, const char *why) {
    if (input) printf("wrong-input %s %s\n", input, why);
    else printf("%s\n", why);
    fflush(stdout);
    return code;
}

static int prepare_main(const char *game) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    printf("progress 0 Checking your game files\n");
    fflush(stdout);
    if (game && *game) {
        struct stat st;
        if (stat(game, &st) != 0 || !S_ISDIR(st.st_mode))
            return prepare_fail(2, "game", "Pick the folder with your extracted game (exefs and romfs inside).");
        if (setup_done_from(game)) return printf("progress 1 Already built\n"), fflush(stdout), 0;
        setup_start(game);
    } else if (setup_done()) {
        return printf("progress 1 Already built\n"), fflush(stdout), 0;
    } else if (setup_needs_build() || setup_ready()) {
        setup_start(NULL);
    } else {
        return prepare_fail(2, NULL, "No game files are set up yet. Pick your extracted game folder (exefs and romfs).");
    }
    static const char *const step[] = {
        [SETUP_LOOKING] = "Looking for the game files",  [SETUP_COPYING] = "Copying the game files",
        [SETUP_IMAGE] = "Building the game data image",  [SETUP_READING] = "Translating the game code",
        [SETUP_COMPILING] = "Compiling the game code",   [SETUP_FINISHING] = "Linking the game code",
    };
    int last_state = -1, last_pct = -1;
    uint64_t last_print = 0;
    SDL_Delay(50);
    while (setup_running()) {
        int state = setup_state(), pct = (int)(setup_progress() * 100);
        uint64_t now = SDL_GetTicks();
        if (state != last_state || pct != last_pct || now - last_print > 60000) {
            const char *text = state >= 0 && state < (int)(sizeof step / sizeof *step) && step[state] ? step[state] : "Working";
            printf("progress %.2f %s\n", pct / 100.0, text);
            fflush(stdout);
            last_state = state, last_pct = pct, last_print = now;
        }
        SDL_Delay(250);
    }
    switch (setup_state()) {
    case SETUP_DONE:
        printf("progress 1 Ready to play\n");
        fflush(stdout);
        return 0;
    case SETUP_FAIL_NOT_FOUND:
        return prepare_fail(2, "game", "No exefs (main, main.npdm) and romfs found in that folder. Pick the folder you "
                                       "extracted your game to, with exefs and romfs (or romfs.bin) inside.");
    case SETUP_FAIL_PACKAGE:
        return prepare_fail(2, "game", "That folder has an .xci or .nsp, not extracted files. Extract exefs and romfs "
                                       "first (Ryujinx: Extract Data, or hactool with your own keys) and pick that folder.");
    case SETUP_FAIL_VERSION:
        return prepare_fail(2, "game", "This isn't Pokemon: Let's Go, Pikachu! or Let's Go, Eevee! (main.npdm has "
                                       "another program id).");
    case SETUP_FAIL_IMAGE:
        return prepare_fail(2, "game", "The game data (romfs) can't be read: it's cut short or in another format. "
                                       "Extract it again.");
    case SETUP_FAIL_COPY:
        return prepare_fail(3, NULL, "Copying the game files failed. Is the drive full? Free some space and set up again.");
    case SETUP_FAIL_TOOLS:
        return prepare_fail(4, NULL, "This copy of " RT_APP_NAME " is missing its build tools (lasgen, zig). Reinstall it.");
    default:
        printf("The game code didn't build. The details are in lasrecomp.log in the game's data folder.\n");
        fflush(stdout);
        return 5;
    }
}

int main(int argc, char **argv) {
    const char *prepare_game = NULL;
    bool prepare = false;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--prepare")) prepare = true;
        else if (!strncmp(argv[i], "--game=", 7)) prepare_game = argv[i] + 7;
        else if (!strcmp(argv[i], "--game") && i + 1 < argc) prepare_game = argv[++i];
    }
    g_plat_keep_stdout = prepare;  // (the log file takes stderr only: stdout is the progress lines)
    plat_init();
#ifdef _WIN32
    setvbuf(stderr, NULL, _IONBF, 0);  // the Windows CRT treats _IOLBF as full buffering
#else
    setvbuf(stderr, NULL, _IOLBF, 0);
#endif
    const char *root = "extracted";  // (in the data root)
    bool skip_launcher = getenv("LARECOMP_NO_LAUNCHER") || getenv("LARECOMP_INPUT");  // tests boot straight in
    static char arg_root[1024];
    if (prepare) {
        static char game_abs[4096];
        if (prepare_game && *prepare_game && realpath(prepare_game, game_abs)) prepare_game = game_abs;  // (before the chdir)
        rt_paths_init();
        int code = prepare_main(prepare_game);
        fflush(stderr);
        exit(code);
    }
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--game")) { i++; continue; }  // (RecompLauncher: --game is --prepare's only)
        if (!strcmp(argv[i], "--play")) skip_launcher = true;
        else if (argv[i][0] != '-' && !realpath(argv[i], arg_root)) root = argv[i];  // (relative to where we started)
        else if (argv[i][0] != '-') root = arg_root;
    }
    rt_paths_init();  // the data root becomes the working directory (runtime/paths.h)
    for (bool title = !skip_launcher;;) {
        if (title) {  // start screen: resolution, fullscreen, anti-aliasing, translation, keys (runtime/ui/launcher_lg.mm)
            extern void launcher_lg_run(const char *root);
            launcher_lg_run(root);
        }
        {  // (runtime/fnhook.c: the runtime's hooks, in the address tables of the known builds)
            extern void rt_fnhook_set_build(int build);
            char exefs[1100];
            snprintf(exefs, sizeof exefs, "%s/exefs", root);
            int build = game_build(exefs);
            rt_fnhook_set_build(build);
            extern const char *g_game_version;  // (runtime/services/am.c)
            g_game_version = game_version(exefs);
            if (build == GAME_BUILD_OTHER) LOG("[boot] %s: a build without address tables, 60 fps, wild battles and the controller skip stay off\n", exefs);
        }
        { extern void fps60_configure(void); fps60_configure(); }  // (runtime/hle/fps60.c: the launcher's 60 fps option)
        { extern void wildbattle_configure(void); wildbattle_configure(); }  // (runtime/hle/wildbattle.c: the wild battles option)
        { extern void coop_configure(void); coop_configure(); }  // (runtime/hle/coop.c: online co-op)
        { extern void controller_skip_configure(void); controller_skip_configure(); }  // (runtime/hle/controller_skip.c)
        { extern void cutscene_configure(void); cutscene_configure(); }  // (runtime/hle/cutscene.c)
        { extern void file_heap_configure(void); file_heap_configure(); }  // (runtime/hle/file_heap.c: issue #55)
        boot(root);
        int kind = ui_run();  // window and input on the main thread; returns when a reboot is requested
        teardown();
        title = kind == RT_REBOOT_TITLE;
    }
}
