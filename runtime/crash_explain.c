// A fatal error, explained to the player: the crash dialog (plat_fatal_notice) says what went wrong in plain words
// and what to do about it; the technical lines (FATAL / signal, backtrace, registers) stay in the log for bug reports.
// Known causes are recognised from what the runtime knows when it stops: the fatal line, where the crash was (the
// game code, LAS Recomp itself, the graphics driver), and the game files.
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#include "platform.h"
#include "rt.h"
#include "settings.h"

const char *codemods_at(uint64_t pc);  // runtime/codemods.c
static char g_line[512];   // the first fatal line (FATAL message / "signal 11 accessing 0x10")
static uint64_t g_pc;      // a crash's host pc (0: a FATAL)
static bool g_no_mem;      // no memory was left when it stopped: whatever failed then, that is why
bool rt_game_data_bad;
bool rt_game_huge_alloc;
bool rt_romfs_foreign;
int rt_mods_on;
int rt_gpu_bad_code;
int rt_romfs_files = -1;   // the game's own RomFS files (runtime/services/fs.c; -1: not read yet)
enum { ROMFS_FILES = 3836 };  // (every supported version: runtime/ui/launcher.mm counts the same)

// Was there no memory left when this thread stopped? Asked once: a thread's crash is looked at in several places
// (vulkan/device.c, the report), and with other threads giving memory back a second answer could be another
static __thread int t_no_mem = -1;
bool rt_crash_no_mem(void) {
    if (t_no_mem < 0) t_no_mem = plat_mem_out();
    return t_no_mem;
}

void rt_fatal_msg(const char *fmt, ...) {
    char b[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    fprintf(stderr, "FATAL: %s", b);
    if (!g_line[0]) g_no_mem = rt_crash_no_mem(), snprintf(g_line, sizeof g_line, "%s", b);
}

void rt_crash_fault(const char *what, uint64_t fa, uint64_t pc) {
    if (!g_line[0]) g_no_mem = rt_crash_no_mem(), snprintf(g_line, sizeof g_line, "%s accessing %#llx", what, (unsigned long long)fa);
    if (!g_pc) g_pc = pc;
}

static uint64_t g_stop;    // where the game's or a mod's code stopped itself (brk, svcBreak), its address there
void rt_stopped_at(uint64_t guest_pc) { if (!g_line[0] && !g_stop) g_stop = guest_pc; }  // (before its FATAL)

static bool has(const char *s) { return strstr(g_line, s) != NULL; }

const char *rt_host_fn_name(uint64_t pc, uint64_t *offset);  // runtime/dispatch.c: inside the game code?
// (2.0.2's f_700096d570 reads the first entry of an empty list of boot data objects: none came from the data packs, #392)
static bool za_boot_data_null(void) {
    uint64_t off = 0;
    const char *fn = g_pc ? rt_host_fn_name(g_pc, &off) : NULL;
    return fn && !strcmp(fn, "f_700096d570") && has("accessing 0");
}

static bool contains_nocase(const char *hay, const char *needle) {  // (no strcasestr on Windows)
    for (; *hay; hay++) {
        size_t i = 0;
        while (needle[i] && tolower((unsigned char)hay[i]) == tolower((unsigned char)needle[i])) i++;
        if (!needle[i]) return true;
    }
    return false;
}

// The graphics driver's own code (the crash was inside it, not in LAS Recomp): Vulkan drivers on Windows / Linux,
// Apple's Metal driver
static bool in_gpu_driver(uint64_t pc) {
    char m[512];
    if (!pc || !plat_module_name(pc, m, sizeof m)) return false;
    static const char *const drivers[] = {"nvoglv", "nvgpucomp", "nvwgf", "libnvidia", "amdvlk", "amdxc", "atiumd",
                                          "atig6", "igvk", "igc64", "igd", "libvulkan_radeon", "libvulkan_intel",
                                          "libvulkan_nouveau", "libvulkan_lvp", "libvulkan_virtio", "AGXMetal",
                                          "MTLCompiler", "libLLVM", "radeonsi",
                                          // (DirectX 12: our Dozen and the DXIL compiler under it - a compute shader's
                                          // build crashed deep in vulkan_dzn's recursion during the startup preparation)
                                          "vulkan_dzn", "dxil", "dxcompiler"};
    for (size_t i = 0; i < sizeof drivers / sizeof *drivers; i++)
        if (contains_nocase(m, drivers[i])) return true;
    return false;
}

// A crash in our DirectX 12 (Dozen: vulkan_dzn.dll), not while compiling a pipeline (that one is recovered, #93):
// the settings say Vulkan from the next start. #172: an RTX 4050 Laptop on DirectX 12 crashed in vulkan_dzn on the
// first frames of every start - Vulkan is the normal path there, DirectX 12 the way round AMD driver crashes, and a
// start that crashes the same way each time is a loop the player can only break in F1 if the game gets that far.
// LARECOMP_DX12_NO_FALLBACK=1: left as chosen.
static bool dozen_crash_to_vulkan(void) {
#ifdef _WIN32
    char m[512];
    if (!g_settings.dx12 || getenv("LARECOMP_DX12_NO_FALLBACK") || !g_pc || !plat_module_name(g_pc, m, sizeof m) ||
        !contains_nocase(m, "vulkan_dzn"))
        return false;
    g_settings.dx12 = false;
    settings_save();
    rt_launcher_log("[crash] in DirectX 12 (Dozen): the Graphics API is Vulkan from the next start\n");
    return true;
#else
    return false;
#endif
}

// (device.c vk_compile_crash_recover; LARECOMP_TEST_COMPILE_CRASH: the test's crash is in build_pipeline itself)
bool rt_compile_crash_at(uint64_t pc) {
    return in_gpu_driver(pc) || getenv("LARECOMP_TEST_COMPILE_CRASH") || getenv("LARECOMP_TEST_COMPILE_CRASH_URGENT");
}

// The start screen's check of the game files (runtime/ui/launcher.mm launcher_verify_kick, tools/za/verify_files.py):
// cache/verify.txt "damaged <version> <packs>" - a damaged download of the 2.0.2 update went around (Scraggy's model
// pack), and the game crashed wherever it first loaded it (#173 #223 #233 #294 #301)
static bool game_files_damaged(char *version, size_t n) {
    char line[128] = "", v[32] = "";
    FILE *f = fopen("cache/verify.txt", "rb");
    if (!f) return false;
    if (!fgets(line, sizeof line, f)) line[0] = 0;
    fclose(f);
    if (sscanf(line, "damaged %31s", v) != 1) return false;
    snprintf(version, n, "%s", v);
    return true;
}

void rt_crash_explain(char *out, size_t n, const char *log_path) {
    static const char *const report = "Please report it as a GitHub issue and attach the log file below. "
                                      "Your progress up to your last save or autosave is safe.";
    // (g_game_is_la is Link's Awakening's until the game's files are read: a crash on the start screen or while the
    // GPU starts said "LAS Recomp stopped", #159)
    const char *app = g_game_is_la && rt_romfs_files >= 0 ? "LAS Recomp" : "ZA Recomp";
    char head[320], what[600], dmg[32];
    const char *mod = codemods_at(g_stop ? g_stop : g_pc);
    extern void vk_compile_crash_note(void) __attribute__((weak));  // (Vulkan: was this thread compiling a pipeline?)
    if (vk_compile_crash_note && g_pc && rt_compile_crash_at(g_pc)) vk_compile_crash_note();
    // (the file count is Link's Awakening's: Pokémon Z-A's RomFS has its own, and every crash read as missing files)
    if (g_game_is_la && rt_romfs_files >= 0 && rt_romfs_files < ROMFS_FILES) {
        snprintf(head, sizeof head, "Your game files are incomplete");
        snprintf(what, sizeof what, "%s found %d of the game's %d files, and the game stopped when it needed "
                 "one that's missing. Copy your game files again so none are missing, then set them up again on the "
                 "start screen (Game Files).", app, rt_romfs_files, (int)ROMFS_FILES);
    } else if (has("the game files are incomplete")) {  // (runtime/services/fs.c: no arc/data.trpfs in the folder, #311)
        snprintf(head, sizeof head, "Your game files are incomplete");
        snprintf(what, sizeof what, "arc/data.trpfs, the file with the game's models, maps and texts (about 4.7 GB), "
                 "is missing from the game files' folder (extracted/romfs). On the start screen: Settings > Delete game "
                 "files, then choose your .xci / .nsp files again - the setup extracts everything itself.");
    } else if (rt_romfs_foreign && za_boot_data_null()) {  // (#392: data.trpfs there, none of its boot data reached the game)
        snprintf(head, sizeof head, "Your game files can't be used");
        snprintf(what, sizeof what, "The game found arc/data.trpfs in your game files' folder (extracted by another tool) "
                 "but got none of its data out of it, and stopped as it started. The pack is from another source or "
                 "damaged. On the start screen: Settings > Delete game files, then choose your .xci / .nsp files (base "
                 "game + update) - the setup extracts and checks everything itself.");
    } else if (has("doesn't fit its language")) {
        snprintf(head, sizeof head, "Your game files' text has been changed");
        snprintf(what, sizeof what, "The game's text for this language comes from another language (a translation "
                 "patch), and the game stopped at a question it can't show that way. Set up unmodified game files on "
                 "the start screen (Game Files). To play in another language, pick it in Settings (Language).");
    } else if (has("built for another version")) {
        snprintf(head, sizeof head, "The game code was built for other game files or another version of %s", app);
        snprintf(what, sizeof what, "Start %s again: the start screen rebuilds the game code for these game "
                 "files by itself.", app);
    } else if (has("unsupported version of the game")) {
        snprintf(head, sizeof head, "Wrong version of the game");
        snprintf(what, sizeof what, "%s needs version %s of the game. Set up those game files on the start screen "
                 "(Game Files).", app, g_game_is_la ? "1.0.0, 1.0.1 or 1.1.0" : "1.0.0, 2.0.0 or 2.0.2");
    } else if (has("no font for the game's text")) {
        snprintf(head, sizeof head, "No font for the game's text");
        snprintf(what, sizeof what, "Import the Switch fonts in Settings (Game font), or reinstall %s - it "
                 "comes with a font of its own.", app);
    } else if (has("get_terminate") || has("uncaught C++ exception")) {  // (the game threw: recompiled code can't
                                                                         // unwind; runtime/hle/warp.c rt_cxa_throw)
        snprintf(head, sizeof head, "The game ran into an error it couldn't recover from");
        snprintf(what, sizeof what, "This is a bug in %s, not a problem with your game files or PC. %s", app, report);
    } else if (g_no_mem) {  // (before what crashed: the driver, our own code, whichever thread asked for memory first)
        snprintf(head, sizeof head, "Out of memory");
        snprintf(what, sizeof what, "Your PC had no memory left for the game. Close other programs and try again. If it "
                 "keeps happening, make sure that the drive Windows is on has about 20 GB free and that Windows' virtual "
                 "memory (the page file) is on, with its size left to Windows.");
    } else if (rt_gpu_bad_code < 0) {
        snprintf(head, sizeof head, "The graphics driver's shader compiler crashed");
        snprintf(what, sizeof what, rt_gpu_bad_code == -2
                 ? "It crashed while the game's shaders were being prepared. %s now knows which one and won't prepare it again. "
                   "Start the game again: nothing is lost, up to your last save or autosave."
                 : "It crashed on one of the game's shaders. %s now knows which one and will skip it, so one "
                   "effect may be missing. Start the game again: nothing is lost, up to your last save or autosave.", app);
    } else if (rt_gpu_bad_code) {  // (before the Vulkan messages: the device loss that follows says nothing useful)
        snprintf(head, sizeof head, "The graphics driver produced bad code for the GPU");
        snprintf(what, sizeof what, rt_gpu_bad_code == 1
                 ? "%s has deleted the driver's shader cache, which may be why, and will skip the few effects that first "
                   "appeared just before it (one may be missing). Start the game again: it stutters for a while as shaders are "
                   "built again. If it comes back, updating your graphics driver can help."
                 : "%s will now build shaders without the driver's optimizer and skip the few effects that first appeared "
                   "just before it (one may be missing). Start the game again: it may run slower until you update your "
                   "graphics driver.", app);
    } else if (mod) {  // (its code crashed, or stopped by itself: often a check for the game's version, #555)
        snprintf(head, sizeof head, "\"%s\" crashed the game", mod);
        snprintf(what, sizeof what, "It might be made for a different game version. Turn the mod off on the Mods page and try again.");
    } else if (!g_game_is_la && game_files_damaged(dmg, sizeof dmg)) {  // (any crash in the game: the likeliest cause)
        snprintf(head, sizeof head, "Your game files are damaged");
        snprintf(what, sizeof what, "The start screen found parts of your game files that differ from a good copy of "
                 "version %s: the download they came from was damaged, and the game crashes when it loads them. Get the "
                 "update (and the base game) again, then Settings > Delete game files on the start screen and set them "
                 "up again: the setup checks every package now.", dmg);
    } else if (has("svcBreak") && rt_game_data_bad) {  // (the same spot every time: nothing another start would change, #89)
        snprintf(head, sizeof head, "Damaged game data");
        snprintf(what, sizeof what, "The game read data from its files that can't be unpacked, so it stopped. %s"
                 "Dump the game again from your Switch and set it up on the start screen (Game Files).",
                 rt_mods_on ? "Turn your mods off first: a mod made for another version of the game can do this. If it still happens: " : "");
    } else if (has("svcBreak") && rt_game_huge_alloc) {  // (#121 #138: a 6 GB list read from data at the first scene,
        // on 1.0.0 code, on any GPU and on DirectX 12 too: the data most likely isn't that code's version)
        snprintf(head, sizeof head, "The game files don't match each other");
        snprintf(what, sizeof what, "While reading its data the game asked for an impossible amount of memory (over 4 GB "
                 "at once) and stopped. This usually means the game data is from another version than the game code "
                 "- for example a romfs folder extracted with another tool, or a base game mixed with an update. %s"
                 "Set the game files up again on the start screen (Game Files), from your .xci or .nsp, together with "
                 "its update file if you have one. %s",
                 rt_mods_on ? "Turn your mods off first: a mod made for another version of the game can also do this. " : "",
                 report);
    } else if (has("svcBreak") && rt_fs_refused[0]) {  // (#402: the game stops when its save folder refuses a change)
        snprintf(head, sizeof head, "Your save folder refused a change");
        snprintf(what, sizeof what, "The game stopped because the computer refused it this: %.300s. Make sure the ZA Recomp "
                 "folder isn't read-only, isn't in a OneDrive or other synced folder, and that your antivirus (or Windows "
                 "Security's Controlled folder access) lets lasrecomp.exe write there - or move the whole ZA Recomp folder "
                 "to a plain folder such as C:\\Games. Your progress up to your last save is safe.", rt_fs_refused);
    } else if (has("svcBreak")) {  // (the game's own check failed: Pokémon Z-A, rarely, while it starts - a timing race)
        snprintf(head, sizeof head, "The game stopped at one of its own checks");
        snprintf(what, sizeof what, "Start it again: this happens now and then while the game starts, and the next "
                 "start is normally fine. If it keeps happening at the same place, it's a bug in %s. %s", app, report);
    } else if (in_gpu_driver(g_pc) && dozen_crash_to_vulkan()) {
        snprintf(head, sizeof head, "DirectX 12 crashed");
        snprintf(what, sizeof what, "The DirectX 12 mode (F1 > Display > Graphics API) crashed on this PC, so the next "
                 "start uses Vulkan, the normal mode. Start the game again: nothing is lost, up to your last save or "
                 "autosave. %s", report);
    } else if (in_gpu_driver(g_pc)) {
        snprintf(head, sizeof head, "Your graphics driver crashed");
        snprintf(what, sizeof what, "Update your graphics driver (NVIDIA, AMD or Intel) and try again. If it keeps "
                 "happening, please report it with the log file below.");
    } else if (has("VK_") || has("Vulkan")) {
        snprintf(head, sizeof head, "Graphics driver error");
        snprintf(what, sizeof what, "%s needs a graphics driver with Vulkan 1.3: install the latest driver for "
                 "your GPU (NVIDIA, AMD or Intel). If it keeps happening, please report it with the log file below.", app);
    } else if (has("out of memory") || has("cannot allocate") || has("alloc failed")) {
        snprintf(head, sizeof head, "Out of memory");
        snprintf(what, sizeof what, "Close other programs and try again.");
    } else if (g_pc && rt_host_fn_name(g_pc, NULL)) {
        snprintf(head, sizeof head, "The game crashed");
        snprintf(what, sizeof what, "This is a bug in %s, not a problem with your game files or PC. %s", app, report);
    } else {
        snprintf(head, sizeof head, "%s stopped because of an error", app);
        snprintf(what, sizeof what, "%s", report);
    }
    // (mods replace the game's files, and #85 / #98 stopped with them on and not without them)
    if (rt_mods_on && !mod && !rt_game_data_bad && (has("svcBreak") || (g_pc && rt_host_fn_name(g_pc, NULL)))) {
        size_t l = strlen(what);
        snprintf(what + l, sizeof what - l, " You have mods on: if this keeps happening, turn them off and see whether it stops.");
    }
    rt_launcher_log("[crash] %s (%s)\n", head, g_line);
    if (log_path && *log_path) snprintf(out, n, "%s\n\n%s\n\nLog file:\n%s", head, what, log_path);
    else snprintf(out, n, "%s\n\n%s", head, what);
}
