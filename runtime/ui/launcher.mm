// Start screen, shown before the game boots (user 2026-10-08, styled after Dusklight's launcher): PLAY (with
// ‹ Vanilla / seed › picker), SETTINGS, QUIT, game-files status at the lower left. Nothing of the game ships with
// LAS Recomp: on first launch the user picks the folder with their own game files (v1.0.0), we check the main
// module's build id, copy the files and build the game's data image; PLAY stays disabled until that worked. The background is a frame of the game's own title movie (from the user's files) once extracted.
//
// Skipped with --play, LARECOMP_NO_LAUNCHER=1, or any scripted test run (LARECOMP_INPUT): tests boot straight in.
// The in-game menu's "Title screen" comes back here without leaving the process (runtime/main.c reboots the game).
#ifdef __APPLE__
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#endif
#include <SDL3/SDL.h>
#include <ctype.h>
#include <dirent.h>
#include <pthread.h>
#include <set>
#include <string>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <vector>
#include <algorithm>
#include <atomic>

#include "imgui.h"
#include "imgui_internal.h"  // (SetKeyOwner)
#include "option_rows.h"
#include "osk.h"
#include "pad_nav.h"
#include "video_recommend.h"
#ifdef __APPLE__
#include "imgui_impl_metal.h"
#else
#include "imgui_impl_vulkan.h"
#endif
#include "imgui_impl_sdl3.h"

extern "C" {
#include "bugrec.h"
#include "platform.h"
#include "paths.h"
#include "profiles.h"
#include "gamebuild.h"
#include "gamelib.h"
#include "update_marker.h"
#include "romfs_build.h"
#include "settings.h"
#include "input_bind.h"
#include "xbox_attack_layout.h"
#include "services/mod_layout.h"
bool controls_ui_took_back(void);  // ui/controls_ui.mm: B went back a step on Configure inputs
void input_mouse_release(SDL_Window *w);   // runtime/hle/input.c
void ui_window_init(void);
#ifndef __APPLE__
void vk_display_sizes(void);  // (vulkan/device.c)
#endif
SDL_Window *ui_window(void);
#ifdef __APPLE__
void *ui_metal_layer(void);
void *ui_metal_device(void);
#else
// runtime/nvn/vulkan: window frames and ImGui plumbing
bool vk_frame_begin(const float clear[4]);
void vk_frame_end(const char *shot_path);
void *vk_frame_cmd(void);
bool vk_imgui_backend_init(void);
void vk_imgui_backend_shutdown(void);
void vk_imgui_fonts_reload(void);  // (runtime/nvn/vulkan/imgui_glue.cpp: the font atlas changed)
void vk_ui_beat(const char *stage);
uint64_t vk_imgui_texture_rgba(const void *rgba, int w, int h);
#endif
}
#ifdef __APPLE__
#import <ImageIO/ImageIO.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>

// (test) BGRA texture -> PNG (the game renderer's saver isn't up yet before the game boots)
static void save_png(id<MTLTexture> tex, const char *path) {
    size_t w = tex.width, h = tex.height;
    std::vector<uint8_t> px(w * h * 4);
    [tex getBytes:px.data() bytesPerRow:w * 4 fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef ctx = CGBitmapContextCreate(px.data(), w, h, 8, w * 4, cs,
                                             kCGImageAlphaNoneSkipFirst | kCGBitmapByteOrder32Little);
    CGImageRef img = CGBitmapContextCreateImage(ctx);
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)path, strlen(path), false);
    CGImageDestinationRef dest = CGImageDestinationCreateWithURL(url, (__bridge CFStringRef)UTTypePNG.identifier, 1, NULL);
    if (dest) {  // (NULL when the file can't be created, e.g. its folder isn't there: CFRelease(NULL) traps)
        CGImageDestinationAddImage(dest, img, NULL);
        CGImageDestinationFinalize(dest);
        CFRelease(dest);
    } else rt_launcher_log("[launcher] can't write %s\n", path);
    CFRelease(url), CGImageRelease(img), CGContextRelease(ctx), CGColorSpaceRelease(cs);
}
#endif

static const uint8_t BUILD_ID[8] = {0xae, 0x16, 0xf7, 0x1e, 0x00, 0x2a, 0xf8, 0xcb};  // Link's Awakening v1.0.0 main
// Pokémon Legends Z-A's main builds (tools/patches.py ZA_BUILDS): set up from the player's .xci / .nsp and keys, or
// a .nup without keys, by the bundled tools/zaimport. A .xci/.nsp becomes romfs.bin, a .nup becomes a romfs/ folder
// (the game reads either), plus aoc/ for the DLC and the Switch 2 Edition add-on
static const struct { uint8_t id[8]; const char *version; } ZA_BUILDS[] = {
    {{0x72, 0x22, 0xe1, 0x3e, 0xcf, 0x6a, 0xdb, 0x32}, "1.0.0"},
    {{0x8a, 0x1c, 0x86, 0xc4, 0x37, 0x39, 0x4b, 0x69}, "2.0.0"},
    {{0xb1, 0xf1, 0x2f, 0xd9, 0x19, 0xea, 0xe8, 0x6a}, "2.0.2"},
};
// the version of a main module's build id: NULL = not one we know
static const char *build_version(const uint8_t id[8]) {
    if (!memcmp(id, BUILD_ID, 8)) return "1.0.0";
    for (auto &b : ZA_BUILDS)
        if (!memcmp(id, b.id, 8)) return b.version;
    return NULL;
}
static bool build_is_za(const uint8_t id[8]) { return build_version(id) && memcmp(id, BUILD_ID, 8); }
// The release tag this build is (also names the release files; Makefile / tools/bundle_macos.sh / make_dmg.sh read
// it): ZA Recomp's v<major>.<minor>.<patch> (Hexveil404/PokeZ-ARecomp releases).
#define LARECOMP_VERSION "v0.1.37"
extern "C" void rt_launcher_log(const char *fmt, ...);  // runtime/launcher_log.c: logs/launcher.log and stderr
extern "C" void launcher_log_open(void);
extern "C" const char *za_romfs_missing(const char *dir);  // runtime/services/fs.c: files a game folder lacks (#311 #377)
extern "C" const char *rt_version(void) { return LARECOMP_VERSION; }  // (runtime/main.c: the log's first line)
extern "C" const char *larecomp_version(void) { return LARECOMP_VERSION; }  // (the shader caches' tag)

// ------------------------------------------------------------------ language
// The start screen speaks English, Portuguese or Simplified Chinese: settings ui_lang (the PT | EN | 中文 switch in its
// top bar), auto = the system's language (Portuguese when it is, else English). TR("English", "Português") picks the
// line; Chinese looks the English up (runtime/ui_lang.h, runtime/ui/lang_zh.inc), and TRD does that for English that
// comes from elsewhere (a function that picks by language). Logs stay English. The F1 menu follows the same setting
// (UI_TR, runtime/settings.h).
static bool g_pt, g_zh;
#define TR(en, pt) (g_pt ? (pt) : g_zh ? ui_zh(en) : (en))
#define TRD(en) (g_zh ? ui_zh(en) : (en))
static void lang_update(void) { g_pt = settings_ui_portuguese(), g_zh = ui_zh_ready(); }  // (runtime/settings.c: the F1 menu speaks it too)

// ------------------------------------------------------------------ update check
// The start screen asks GitHub for the project's releases once per launch (a background curl, which macOS and
// Windows 10+ ship) and offers the best one if it outranks this build: any v<x.y.z> above every beta, betas by
// number; other tags are ignored. Offline / no curl / anything unexpected: nothing is shown.
#define RELEASES_URL "https://api.github.com/repos/Hexveil404/PokeZ-ARecomp/releases?per_page=100"
#define RELEASE_PAGE "https://github.com/Hexveil404/PokeZ-ARecomp/releases/tag/"

static long long tag_rank(const std::string &t) {
    int n, a, b, c;
    char end;
    if (sscanf(t.c_str(), "beta_%d%c", &n, &end) == 1 && n > 0) return n;
    if (sscanf(t.c_str(), "v%d.%d.%d%c", &a, &b, &c, &end) == 3 && a >= 0 && b >= 0 && c >= 0 && b < 4096 && c < 4096)
        return (1LL << 48) + ((long long)a << 24) + ((long long)b << 12) + c;
    return -1;
}

// "Beta 2" / "1.0.0" (with_word: "Version 1.0.0")
static std::string tag_label(const std::string &t, bool with_word) {
    int n;
    char end;
    if (sscanf(t.c_str(), "beta_%d%c", &n, &end) == 1) return "Beta " + std::to_string(n);
    std::string v = t.size() > 1 && t[0] == 'v' ? t.substr(1) : t;
    return with_word ? "Version " + v : v;
}

static std::string g_update_tag;  // a newer release's tag (g_update_lock)
static std::string g_update_url;  // its Windows zip (browser_download_url: the download counts on GitHub as a click)
static long long g_update_size;
// Whether that release rebuilds the game code: its notes carry "<!-- zarecomp-gamelib: <id> -->" (tools/za/dist.sh
// prints the line), compared with this build's GAMELIB_ID. 1: it rebuilds (10-30 min at the next start), 0: it
// doesn't, -1: the notes don't say (releases before the marker). The update's question and the link say so.
static int g_update_rebuild = -1;
extern "C" const char *gamelib_build_id(void);  // runtime/gamelib.c
static pthread_mutex_t g_update_lock = PTHREAD_MUTEX_INITIALIZER;
#define UPDATE_ASSET "ZA-Recomp-windows.zip"
// Every release (vX.Y.Z, with the Windows zip), newest first: About > Change version installs any of them the way an
// update is installed (g_update_lock)
struct RelInfo { std::string tag, url, date; long long size; int rebuild; };
static std::vector<RelInfo> g_releases;
static bool g_releases_fetched;  // (the list came: an empty one then means none to offer)

static void *update_thread(void *) {
    std::string body;
    if (const char *t = getenv("LARECOMP_UPDATE_TAGS")) {  // (test) "beta_2,v1.0.0": these releases, no network
        for (const char *p = t; *p;) {
            const char *c = strchr(p, ',');
            body += "\"tag_name\": \"" + std::string(p, c ? c - p : strlen(p)) + "\"\n";
            if (const char *g = getenv("LARECOMP_UPDATE_GAMELIB"))  // (test) each release's notes give this game-code id
                body += std::string("\"body\": \"notes <!-- zarecomp-gamelib: ") + g + " -->\"\n";
            p = c ? c + 1 : p + strlen(p);
        }
    } else {
#ifdef _WIN32
        const char *sr = getenv("SystemRoot");
        std::string curl = std::string(sr ? sr : "C:\\Windows") + "\\System32\\curl.exe";
#else
        std::string curl = "/usr/bin/curl";
#endif
        std::string out = std::string(rt_data_root()) + "/cache/releases.json";
        mkdir((std::string(rt_data_root()) + "/cache").c_str(), 0755);
        const char *av[] = {curl.c_str(), "-fsSL", "--max-time", "15", "-H", "Accept: application/vnd.github+json",
                            "-A", "LASRecomp/" LARECOMP_VERSION, RELEASES_URL, NULL};
        PlatProc p = plat_spawn(av, out.c_str(), false);
        if (!p || plat_proc_wait(p, true) != 0) { remove(out.c_str()); return NULL; }
        if (FILE *f = fopen(out.c_str(), "rb")) {
            char buf[8192];
            size_t n;
            while ((n = fread(buf, 1, sizeof buf, f)) > 0 && body.size() < (8u << 20)) body.append(buf, n);
            fclose(f);
        }
        remove(out.c_str());
    }
    std::string best, url;
    long long best_rank = tag_rank(LARECOMP_VERSION), size = 0;
    int rebuild = -1;
    std::vector<RelInfo> rels;
    for (size_t at = 0; (at = body.find("\"tag_name\"", at)) != std::string::npos;) {
        size_t q1 = body.find('"', body.find(':', at) + 1), q2 = q1 == std::string::npos ? q1 : body.find('"', q1 + 1);
        if (q2 == std::string::npos) break;
        std::string tag = body.substr(q1 + 1, q2 - q1 - 1);
        if (tag_rank(tag) > 0) {
            RelInfo r = {tag, "", "", 0, -1};
            // its assets follow the tag in GitHub's release object, up to the next release's tag
            size_t end = body.find("\"tag_name\"", q2), u = q2;
            if (end == std::string::npos) end = body.size();
            // (its notes, in the same object: the game-code id it was built with - runtime/update_marker.h)
            r.rebuild = update_notes_rebuild(body.c_str() + q2, end - q2, gamelib_build_id());
            size_t pd = body.find("\"published_at\"", q2);  // ("2026-11-26T23:06:10Z": the day)
            if (pd != std::string::npos && pd < end) {
                size_t a = body.find('"', body.find(':', pd) + 1);
                if (a != std::string::npos) r.date = body.substr(a + 1, 10);
            }
            while ((u = body.find("\"browser_download_url\"", u)) != std::string::npos && u < end) {
                size_t a = body.find('"', body.find(':', u) + 1), b = a == std::string::npos ? a : body.find('"', a + 1);
                if (b == std::string::npos) break;
                std::string link = body.substr(a + 1, b - a - 1);
                if (link.size() > strlen(UPDATE_ASSET) && link.compare(link.size() - strlen(UPDATE_ASSET), std::string::npos, UPDATE_ASSET) == 0) {
                    r.url = link;
                    size_t sz = body.rfind("\"size\"", u);  // (the asset's own size comes before its link)
                    if (sz != std::string::npos && sz > q2) r.size = atoll(body.c_str() + body.find(':', sz) + 1);
                    break;
                }
                u = b;
            }
            if (!r.url.empty()) rels.push_back(r);
            if (tag_rank(tag) > best_rank) best_rank = tag_rank(tag), best = tag, url = r.url, size = r.size, rebuild = r.rebuild;
        }
        at = q2;
    }
    std::sort(rels.begin(), rels.end(), [](const RelInfo &a, const RelInfo &b) { return tag_rank(a.tag) > tag_rank(b.tag); });
    pthread_mutex_lock(&g_update_lock);
    g_releases = rels;
    g_releases_fetched = true;
    pthread_mutex_unlock(&g_update_lock);
    if (const char *z = getenv("LARECOMP_UPDATE_ZIP"))  // (test) install this zip: a local file or a link
        url = strncmp(z, "http", 4) ? std::string("file:") + z : std::string(z), size = getenv("LARECOMP_UPDATE_SIZE") ? atoll(getenv("LARECOMP_UPDATE_SIZE")) : 0;
    if (!best.empty()) rt_launcher_log("[launcher] update available: %s (this build %s)%s; game code: %s\n", best.c_str(),
                               LARECOMP_VERSION, url.empty() ? "" : ", installable from the start screen",
                               rebuild == 1 ? "rebuilt after updating" : rebuild == 0 ? "kept" : "not said in its notes");
    pthread_mutex_lock(&g_update_lock);
    g_update_tag = best;
    g_update_url = url;
    g_update_size = size;
    g_update_rebuild = rebuild;
    pthread_mutex_unlock(&g_update_lock);
    return NULL;
}

// ------------------------------------------------------------------ updater (Windows, #75)
// "Update now" on the start screen: the release's zip from GitHub (its own download link - counted there like a click,
// no server of ours), unpacked by Windows' tar into <program folder>/_update, and its files moved over the program's.
// A file in use (this exe, its DLLs) can be renamed but not overwritten: the old one becomes <name>.old (deleted at
// the next start). The player's larecomp.ini is never replaced; the data folder (extracted game and its compiled code,
// saves, caches, mods) is elsewhere or not in the zip, untouched - only a release that changes the game code's id
// compiles it again. Then the program starts again. Any failure: a message, the files as they were, the download page.
enum { UPD_IDLE, UPD_DOWNLOAD, UPD_UNPACK, UPD_INSTALL, UPD_DONE, UPD_FAILED };
static std::atomic<int> g_upd_state{UPD_IDLE};
static std::string g_upd_error;  // (g_update_lock)
static std::string g_upd_zip;    // the download's path (progress: its size; g_update_lock)
static bool g_update_go;         // "Update now" clicked (the start screen's thread)
static std::string g_updated_tag;  // this run follows an update to it ("Updated to version ..." on the bar; g_update_lock)

#ifdef _WIN32
#include <filesystem>
namespace fs = std::filesystem;
static fs::path u8p(const std::string &s) { return fs::u8path(s); }

static void upd_fail(const char *what) {
    rt_launcher_log("[update] failed: %s\n", what);
    pthread_mutex_lock(&g_update_lock);
    g_upd_error = what;
    pthread_mutex_unlock(&g_update_lock);
    g_upd_state = UPD_FAILED;
}

static bool save_backup_copy(const char *why, std::string &backup);  // (below, with the Saves page)
static void *upd_thread(void *) {
    pthread_mutex_lock(&g_update_lock);
    std::string url = g_update_url, tag = g_update_tag;
    pthread_mutex_unlock(&g_update_lock);
    {   // (every install - an update or another version from About > Change version - copies the save first: it shows
        // on the Saves page's backups, restorable)
        std::string backup;
        char why[96];
        snprintf(why, sizeof why, "before installing %s over %s", tag.c_str(), LARECOMP_VERSION);
        if (!save_backup_copy(why, backup)) return upd_fail("your save couldn't be backed up, so nothing was installed"), (void *)NULL;
    }
    std::string dir = rt_exe_dir(), work = dir + "\\_update", zip = work + "\\" UPDATE_ASSET;
    std::error_code ec;
    fs::remove_all(u8p(work), ec);
    fs::create_directories(u8p(work), ec);
    if (ec) return upd_fail("can't create the _update folder next to the program"), (void *)NULL;
    const char *sr = getenv("SystemRoot");
    std::string sys = std::string(sr ? sr : "C:\\Windows") + "\\System32\\";
    rt_launcher_log("[update] %s: %s -> %s\n", tag.c_str(), url.c_str(), zip.c_str());
    if (url.compare(0, 5, "file:") == 0) {
        fs::copy_file(u8p(url.substr(5)), u8p(zip), fs::copy_options::overwrite_existing, ec);
        if (ec) return upd_fail("can't copy the test zip"), (void *)NULL;
    } else {
        pthread_mutex_lock(&g_update_lock);
        g_upd_zip = zip;
        pthread_mutex_unlock(&g_update_lock);
        std::string curl = sys + "curl.exe";
        const char *av[] = {curl.c_str(), "-fsSL", "--retry", "2", "--max-time", "1800", "-A", "LASRecomp/" LARECOMP_VERSION,
                            "-o", zip.c_str(), url.c_str(), NULL};
        PlatProc p = plat_spawn(av, NULL, false);
        if (!p || plat_proc_wait(p, true) != 0) return upd_fail("the download didn't finish"), (void *)NULL;
    }
    g_upd_state = UPD_UNPACK;
    {
        std::string tar = sys + "tar.exe";
        const char *av[] = {tar.c_str(), "-xf", zip.c_str(), "-C", work.c_str(), NULL};
        PlatProc p = plat_spawn(av, NULL, false);
        if (!p || plat_proc_wait(p, true) != 0) return upd_fail("the zip couldn't be unpacked"), (void *)NULL;
    }
    fs::path src = u8p(work) / u8p("ZA Recomp");
    if (!fs::exists(src / "lasrecomp.exe")) return upd_fail("the zip isn't a ZA Recomp release"), (void *)NULL;
    g_upd_state = UPD_INSTALL;
    // every file first: a half-moved update would mix two versions - moves only once the list is complete
    std::vector<fs::path> files;
    for (auto it = fs::recursive_directory_iterator(src, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec))
        if (it->is_regular_file(ec)) files.push_back(fs::relative(it->path(), src, ec));
    if (ec || files.empty()) return upd_fail("the unpacked files can't be listed"), (void *)NULL;
    int moved = 0, kept = 0;
    for (const fs::path &rel : files) {
        fs::path to = u8p(dir) / rel, from = src / rel;
        if (rel == u8p("larecomp.ini") && fs::exists(to)) { kept++; continue; }  // (the player's settings)
        fs::create_directories(to.parent_path(), ec);
        if (fs::exists(to)) {
            fs::path old = to;
            old += ".old";
            fs::remove(old, ec);
            if (fs::exists(old)) {  // (an .old still in use: another name)
                old = to;
                old += "." + std::to_string((long long)time(NULL)) + ".old";
            }
            fs::rename(to, old, ec);
            if (ec) { rt_launcher_log("[update] %s: %s\n", to.u8string().c_str(), ec.message().c_str()); return upd_fail("a program file couldn't be replaced (in use?)"), (void *)NULL; }
        }
        fs::rename(from, to, ec);
        if (ec) { rt_launcher_log("[update] %s: %s\n", to.u8string().c_str(), ec.message().c_str()); return upd_fail("a new file couldn't be put in place"), (void *)NULL; }
        moved++;
    }
    fs::remove_all(u8p(work), ec);
    rt_launcher_log("[update] %s installed: %d files (%d of the player's kept)\n", tag.c_str(), moved, kept);
    if (FILE *f = fopen((dir + "\\_updated.txt").c_str(), "wb")) { fputs(tag.c_str(), f); fclose(f); }  // (the next run says so)
    g_upd_state = UPD_DONE;
    return NULL;
}

// At start: the files an update renamed (<name>.old, <name>.<time>.old), no longer in use, and a left _update folder
static void *upd_cleanup(void *) {
    std::error_code ec;
    fs::path dir = u8p(rt_exe_dir());
    fs::remove_all(dir / "_update", ec);
    std::string note = (dir / "_updated.txt").u8string();
    if (FILE *f = fopen(note.c_str(), "rb")) {
        char tag[64] = {0};
        if (fgets(tag, sizeof tag, f)) {
            pthread_mutex_lock(&g_update_lock);
            g_updated_tag = tag;
            pthread_mutex_unlock(&g_update_lock);
            rt_launcher_log("[update] this run follows the update to %s\n", tag);
        }
        fclose(f);
        remove(note.c_str());
    }
    int n = 0;
    for (auto it = fs::recursive_directory_iterator(dir, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (it->is_directory(ec)) {
            std::string name = it->path().filename().u8string();
            if (name == "extracted" || name == "save" || name == "profiles" || name == "cache" || name == "mods" ||
                name == "textures" || name == "logs")
                it.disable_recursion_pending();
            continue;
        }
        if (it->path().extension() == ".old" && fs::remove(it->path(), ec)) n++;
    }
    if (n) rt_launcher_log("[update] %d replaced files deleted\n", n);
    return NULL;
}
#endif

// ------------------------------------------------------------------ game files
static std::string g_root;  // extracted game: <root>/exefs, <root>/romfs

static bool file_exists(const std::string &p) {
    struct stat st;
    return stat(p.c_str(), &st) == 0;
}

// The main module's build id (false: no such file)
static bool read_build_id(const std::string &main_path, uint8_t id[8]) {
    FILE *f = fopen(main_path.c_str(), "rb");
    if (!f) return false;
    memset(id, 0, 8);
    fseek(f, 0x40, SEEK_SET);
    size_t n = fread(id, 1, 8, f);
    fclose(f);
    return n == 8;
}

// The copied game files alone ("" = there), without the game code built from them
static std::string check_copied_files(const std::string &root) {
    uint8_t id[8];
    if (!read_build_id(root + "/exefs/main", id)) return "No game files";
    if (!build_version(id)) return "Wrong game version";
    // (the game data: romfs.bin - Pokémon Z-A's packages, read by zaimport - or the copied romfs/ folder, which
    // runtime/services/fs.c serves itself)
    if (!file_exists(root + "/romfs.bin") && !file_exists(root + (build_is_za(id) ? "/romfs" : "/romfs/region_common")))
        return "Game data missing";
    if (file_exists(root + "/.incomplete")) return "Game data missing";  // (a set-up cut short: extract_thread, zaimport)
    return "";
}

// "Nintendo Switch · v2.0.0" under the status line: the set-up files' version
static std::string game_version(const std::string &root) {
    uint8_t id[8];
    const char *v = read_build_id(root + "/exefs/main", id) ? build_version(id) : NULL;
    return v ? v : "?";
}

extern "C" bool launcher_game_la(void) {  // (menu.mm. Its main program reads as a "1.0.0" too)
    uint8_t id[8];
    return !g_root.empty() && read_build_id(g_root + "/exefs/main", id) && !memcmp(id, BUILD_ID, 8);
}

// (runtime/codemods.c: the code mods turned on whose libraries aren't built yet, and building them)
extern "C" int codemods_unbuilt(const char *game_dir);
extern "C" bool codemods_build(const char *game_dir, const GameBuildOpts *o, char *why, size_t why_size);
static const char *const MOD_CODE_UNBUILT = "Mod code not built yet";
// (runtime/gamelib.c: the game code loaded in this process isn't the one the on mods' .pchtxt patches need - turned on
// or off after playing. It can't be swapped here, a loaded library can't be replaced on Windows: a restart builds it)
extern "C" bool gamelib_stale(const char *game_dir);
static const char *const MOD_PATCH_RESTART = "Restart to apply the mods' patches";

// "" = ready to play, else what is wrong
static std::string check_game_files(const std::string &root) {
    std::string why = check_copied_files(root);
    if (why.empty() && gamelib_stale(root.c_str())) return MOD_PATCH_RESTART;
    if (why.empty() && !gamelib_present(root.c_str())) return "Game code not built yet";
    // (a code mod turned on: its code is compiled here, with the bar, not in the boot - a minute of a frozen window)
    if (why.empty() && codemods_unbuilt(root.c_str())) return MOD_CODE_UNBUILT;
    return why;
}

// ------------------------------------------------------------------ setup (background thread)
// The player brings their own game files: a folder holding exefs/ and romfs/ (or Pokémon Z-A's .xci / .nsp / .nup
// packages, read by zaimport into exefs/ and romfs.bin or romfs/). They're copied into the data root (APFS clones / hard links where the
// file system allows); the game reads romfs/ in place (runtime/services/fs.c).
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static std::string g_src;           // the picked folder
static std::string g_job;           // current setup step / result for the status line
static std::string g_job_hint;      // a failure: what to do about it (shown under it)
static bool g_busy, g_job_failed;
static bool g_headless;
static bool g_confirm_delete;       // game-files page: "Delete the game files?" shown

static void set_job(const std::string &s, bool failed = false, const std::string &hint = "") {
    if (g_headless) {
        fprintf(stdout, "%s\n", s.c_str());
        fflush(stdout);
    }
    pthread_mutex_lock(&g_lock);
    g_job = s;
    g_job_failed = failed;
    g_job_hint = hint;
    pthread_mutex_unlock(&g_lock);
}

// Setup failures: a short headline and what to do next (also LARECOMP_LAUNCHER_SHOT=<f>:fail<1-8>, screenshots). The
// job line keeps the English (the log, tests); the start screen shows fail_head / fail_hint in its language.
enum { FAIL_NOT_FOUND = 1, FAIL_UNUSABLE, FAIL_COPY, FAIL_VERSION, FAIL_MISSING, FAIL_BUILD, FAIL_KEYS, FAIL_IMPORT };
static int g_fail;                 // the last failure's kind (0: none)
static std::string g_fail_detail;  // (from zaimport or the check: technical, as it came)
static const char *fail_head(int k, bool pt) {
    static const char *const en[] = {"", N_("No game files found in that folder"), N_("Those files can't be used"),
                                     N_("Setup didn't finish"), N_("Wrong version of the game"), N_("Game files incomplete"),
                                     N_("The game code didn't build"), N_("prod.keys not found"),
                                     N_("The game couldn't be read from your files")};
    static const char *const ptb[] = {"", "Nenhum arquivo do jogo nessa pasta", "Esses arquivos não servem",
                                      "A preparação não terminou", "Versão errada do jogo", "Arquivos do jogo incompletos",
                                      "O código do jogo não compilou", "prod.keys não encontrado",
                                      "Não deu para ler o jogo dos seus arquivos"};
    return k >= 1 && k <= 8 ? (pt ? ptb : en)[k] : "";
}
static const char *fail_hint(int k, bool pt) {
    static const char *const en[] = {
        "",
        N_("Choose the folder with your Pok\xc3\xa9mon Legends Z-A game extracted (exefs and romfs folders), or with your "
        "dump (.xci / .nsp with your prod.keys, or .nup without keys)."),
        N_("Pok\xc3\xa9mon Legends Z-A's base game isn't among those files. Choose the folder with your own dump."),
        N_("Make sure there's about 12 GB free and try again."),
        N_("ZA Recomp runs versions 1.0.0, 2.0.0 and 2.0.2 of the game (base game, or base game + the 2.0.0 or 2.0.2 "
        "update)."),
        N_("Some files are missing. Choose the folder again; if it happens again, dump the game again."),
        N_("Make sure there's about 4 GB free and try again. If it keeps happening, report it on GitHub with logs/launcher.log."),
        N_("Put the prod.keys (and title.keys) dumped from your own Switch in the folder with the game files. Any file "
        "name works (prod.keys.txt, keys.txt...): it is recognized by what is inside it. Only .nsp / .xci packages "
        "need them; a .nup does not."),
        N_("The full reason is in logs/launcher.log, in the data folder.")};
    static const char *const ptb[] = {
        "",
        "Escolha a pasta com o seu Pokémon Legends Z-A extraído (pastas exefs e romfs), ou com o seu dump (.xci / .nsp) "
        "com o seu prod.keys, ou .nup sem keys.",
        "O jogo base de Pokémon Legends Z-A não está entre esses arquivos. Escolha a pasta com o seu próprio dump.",
        "Veja se há uns 12 GB livres e tente de novo.",
        "O ZA Recomp roda as versões 1.0.0, 2.0.0 e 2.0.2 do jogo (jogo base, ou jogo base + atualização 2.0.0 ou 2.0.2).",
        "Faltam arquivos. Escolha a pasta de novo; se acontecer outra vez, faça o dump do jogo de novo.",
        "Veja se há uns 4 GB livres e tente de novo. Se continuar, avise no GitHub com o arquivo logs/launcher.log.",
        "Coloque o prod.keys (e o title.keys) do seu próprio Switch na pasta dos arquivos do jogo. Qualquer nome serve "
        "(prod.keys.txt, keys.txt...): ele é reconhecido pelo conteúdo. Só pacotes .nsp / .xci precisam delas; um .nup "
        "não precisa.",
        "O motivo completo está em logs/launcher.log, na pasta de dados."};
    return k >= 1 && k <= 8 ? (pt ? ptb : en)[k] : "";
}
// Under Wine / Proton the game code can never build: zig, the compiler, locks its cache files with NtLockFile, which
// Wine doesn't implement the way zig calls it (WineHQ bug 59935, open; "checking cache failed: manifest_create
// Unexpected" on the first file, wherever the folder is: #165, #201, #40). Moving the cache (gamebuild.c
// zig_cache_elsewhere) doesn't help. The native Linux build (AppImage / zip / .deb on the releases page) runs there.
static const char *wine_build_hint(bool pt) {
    return pt ? "Você está usando a versão de Windows pelo Wine / Proton, e nele o compilador do jogo (zig) não funciona "
                "(falta uma função no Wine: WineHQ bug 59935). Baixe a versão de Linux do ZA Recomp (AppImage, .zip ou .deb) "
                "na página de releases: ela roda direto no Linux e no Steam Deck."
              : N_("You're running the Windows version through Wine / Proton, where the game's compiler (zig) can't work (a "
                "function Wine lacks: WineHQ bug 59935). Download the Linux version of ZA Recomp (AppImage, .zip or .deb) "
                "from the releases page: it runs natively on Linux and the Steam Deck.");
}
static bool build_under_wine(int k) {
#ifdef _WIN32
    return k == FAIL_BUILD && plat_wine_version();
#else
    (void)k;
    return false;
#endif
}
static void set_failure(int k, const std::string &detail = "") {
    if (k < 1 || k > 8) return;
    g_fail = k, g_fail_detail = detail;
    rt_launcher_log("[launcher] failure shown: %s%s%s\n", fail_head(k, false), detail.empty() ? "" : ": ", detail.c_str());
    if (build_under_wine(k)) rt_launcher_log("[launcher] under Wine %s: the native Linux build is the way (WineHQ bug 59935)\n",
#ifdef _WIN32
                                             plat_wine_version()
#else
                                             ""
#endif
                                             );
    const char *hint = build_under_wine(k) ? wine_build_hint(false) : fail_hint(k, false);
    set_job(fail_head(k, false), true, detail.empty() ? hint : detail + "\n" + hint);
}

static bool is_dir(const std::string &p) {
    struct stat st;
    return stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

// #341 #383: the Mega Dimension DLC (add-on 0100f43008c45002) the game files hold. The official package's data is a
// 604-byte RomFS with one empty keyfile.dat (FNV-1a below, the same check as the [aoc] line at boot, services/misc.c);
// anything else (another package of that id, a made-up one) leaves the title screen on "Downloadable content purchased"
// and the Mega Dimension mission never starts, while the Play page said "+ DLC". Read again when the file changes.
enum DlcState { DLC_NONE, DLC_OFFICIAL, DLC_NOT_OFFICIAL };
static DlcState mega_dimension_dlc(const std::string &root) {
    static std::string s_path;
    static time_t s_mtime = -1;
    static off_t s_size = -1;
    static DlcState s_state = DLC_NONE;
    std::string path = root + "/aoc/0100f43008c45002.bin";
    struct stat st;
    if (stat(path.c_str(), &st) != 0) return s_path = path, s_mtime = -1, s_size = -1, s_state = DLC_NONE;
    if (path == s_path && st.st_mtime == s_mtime && st.st_size == s_size) return s_state;
    s_path = path, s_mtime = st.st_mtime, s_size = st.st_size;
    uint64_t h = 0xCBF29CE484222645ull;
    bool read = false;
    if (st.st_size > 0 && st.st_size <= (1 << 20))
        if (FILE *f = fopen(path.c_str(), "rb")) {
            uint8_t b[4096];
            for (size_t n; (n = fread(b, 1, sizeof b, f)) > 0;)
                for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 0x100000001B3ull;
            read = !ferror(f);
            fclose(f);
        }
    s_state = read && h == 0xcc1b6f8f17bba8d6ull ? DLC_OFFICIAL : DLC_NOT_OFFICIAL;
    rt_launcher_log("[launcher] Mega Dimension DLC: %s (aoc/0100f43008c45002.bin, %lld bytes, FNV-1a %016llx)\n",
                    s_state == DLC_OFFICIAL ? "the official data"
                                            : "NOT the official data: its mission won't start, the title screen says "
                                              "\"purchased\" (#383)",
                    (long long)st.st_size, (unsigned long long)h);
    return s_state;
}

// The game data's RomFS: the image a package setup makes (romfs.bin), or the folder an extracted / .nup
// setup leaves (romfs/). zaprompts reads either.
static std::string romfs_source(void) {
    if (file_exists(g_root + "/romfs.bin")) return g_root + "/romfs.bin";
    if (is_dir(g_root + "/romfs") && file_exists(g_root + "/romfs/arc/data.trpfs")) return g_root + "/romfs";
    return "";
}

// exefs: the folder with main and main.npdm; romfs: the folder with region_common (Link's Awakening's data root) or
// arc/data.trpfs (Pokémon Z-A's: its packs). Found in the picked folder or a few levels below it (some folder layouts
// nest them).
static void find_game(const std::string &dir, int depth, std::string &exefs, std::string &romfs, bool &unusable) {
    if (depth > 4 || (!exefs.empty() && !romfs.empty())) return;
    if (exefs.empty() && file_exists(dir + "/main") && file_exists(dir + "/main.npdm")) exefs = dir;
    if (romfs.empty() && (is_dir(dir + "/region_common") || file_exists(dir + "/arc/data.trpfs"))) romfs = dir;
    DIR *d = opendir(dir.c_str());
    if (!d) return;
    std::vector<std::string> sub;
    while (struct dirent *e = readdir(d)) {
        std::string n = e->d_name;
        if (n[0] == '.') continue;
        std::string ext = n.size() > 4 ? n.substr(n.size() - 4) : "";
        for (auto &ch : ext) ch = (char)tolower((unsigned char)ch);
        if (ext == ".xci" || ext == ".nsp" || ext == ".nup" || ext == ".nca" || ext == ".nsz" || ext == ".xcz") unusable = true;
        if (n != "region_common" && n != "arc" && is_dir(dir + "/" + n)) sub.push_back(dir + "/" + n);
    }
    closedir(d);
    std::sort(sub.begin(), sub.end());
    for (auto &s : sub) find_game(s, depth + 1, exefs, romfs, unusable);
}

static bool build_id_ok(const std::string &main_path) {
    uint8_t id[8];
    return read_build_id(main_path, id) && build_version(id);
}

// ------------------------------------------------------------------ Z-A: the player's packages -> game files
// Game packages (.xci / .nsp / .nup) in the picked folder or a few levels below it
// (compressed: .nsz / .xcz seen - NSZ's compressed packages, not readable here)
static void find_packages(const std::string &dir, int depth, std::vector<std::string> &out, int &compressed,
                          bool &need_keys, bool *has_nsp = nullptr) {
    if (depth > 3) return;
    DIR *d = opendir(dir.c_str());
    if (!d) return;
    std::vector<std::string> sub;
    while (struct dirent *e = readdir(d)) {
        std::string n = e->d_name;
        if (n[0] == '.') continue;
        std::string ext = n.size() > 4 ? n.substr(n.size() - 4) : "";
        for (auto &ch : ext) ch = (char)tolower((unsigned char)ch);
        if (is_dir(dir + "/" + n)) sub.push_back(dir + "/" + n);
        else if (ext == ".nup") out.push_back(dir + "/" + n);
        else if (ext == ".xci" || ext == ".nsp") {
            out.push_back(dir + "/" + n);
            need_keys = true;
            if (has_nsp && ext == ".nsp") *has_nsp = true;
        }
        else if (ext == ".nsz" || ext == ".xcz") compressed++;
    }
    closedir(d);
    std::sort(sub.begin(), sub.end());
    for (auto &s : sub) find_packages(s, depth + 1, out, compressed, need_keys, has_nsp);
}

// The player's keys files, told apart by what is in them, whatever they are named (prod.keys, prod.keys.txt - Windows'
// hidden extensions -, "prod (1).keys", keys.txt...): a file named *.keys / *.key / *.txt (under 1 MB) is
// KEYS_PROD with a header_key line, KEYS_TITLE when its lines are "<rights id> = <title key>" (32 hex digits each).
enum { KEYS_NONE, KEYS_PROD, KEYS_TITLE };
static bool keys_file_name(std::string n) {
    for (auto &ch : n) ch = (char)tolower((unsigned char)ch);
    auto ends = [&](const char *x) { size_t k = strlen(x); return n.size() > k && !n.compare(n.size() - k, k, x); };
    return ends(".keys") || ends(".key") || ends(".txt");
}
static bool hex32(const std::string &s) {
    if (s.size() != 32) return false;
    for (char c : s)
        if (!isxdigit((unsigned char)c)) return false;
    return true;
}
static int keys_kind(const std::string &path) {
    struct stat st;
    if (stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 || st.st_size > (1 << 20)) return KEYS_NONE;
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) return KEYS_NONE;
    std::string s((size_t)st.st_size, 0);
    s.resize(fread(&s[0], 1, s.size(), f));
    fclose(f);
    for (auto &ch : s) ch = (char)tolower((unsigned char)ch);
    if (s.find("header_key") != std::string::npos) return KEYS_PROD;
    int title = 0;
    size_t at = 0;
    while (at < s.size()) {
        size_t end = s.find('\n', at);
        if (end == std::string::npos) end = s.size();
        std::string line;
        for (size_t i = at; i < end; i++)
            if (!isspace((unsigned char)s[i])) line += s[i];
        size_t eq = line.find('=');
        if (eq != std::string::npos && hex32(line.substr(0, eq)) && hex32(line.substr(eq + 1))) title++;
        at = end + 1;
    }
    return title ? KEYS_TITLE : KEYS_NONE;
}

// A name that says it is keys ("prod.keys", "keys.txt", "prod (1).keys"...): only those are named in the error, never
// a readme or licence .txt that happens to sit in the folder (#394: our own Baloo2-OFL.txt was shown as "not a prod.keys")
static bool keys_like_name(std::string n) {
    for (auto &ch : n) ch = (char)tolower((unsigned char)ch);
    return n.find("key") != std::string::npos || n.find("prod") != std::string::npos;
}

// A keys file of that kind in dir (prod.keys / title.keys first), "" if none. bad: a keys-named file that is neither
// (for the error: the player sees which file was looked at).
static std::string keys_in_dir(const std::string &dir, int kind, std::string *bad) {
    std::string named = dir + (kind == KEYS_PROD ? "/prod.keys" : "/title.keys");
    if (keys_kind(named) == kind) return named;
    DIR *d = opendir(dir.c_str());
    if (!d) return "";
    std::vector<std::string> names;
    while (struct dirent *e = readdir(d))
        if (e->d_name[0] != '.' && keys_file_name(e->d_name)) names.push_back(e->d_name);
    closedir(d);
    std::sort(names.begin(), names.end());
    for (auto &n : names) {
        int k = keys_kind(dir + "/" + n);
        if (k == kind) return dir + "/" + n;
        if (k == KEYS_NONE && bad && bad->empty() && keys_like_name(n)) *bad = n;
    }
    return "";
}

// The player's prod.keys: in the picked folder (or a few levels below it), next to the app (keys/), or where emulators
// keep them
static std::string find_keys(const std::string &src, std::string *bad) {
    std::vector<std::string> stack = {src, src + "/keys"};
    for (int depth = 0; depth < 3; depth++) {
        std::vector<std::string> next;
        for (auto &dir : stack) {
            std::string k = keys_in_dir(dir, KEYS_PROD, bad);
            if (!k.empty()) return k;
            DIR *d = opendir(dir.c_str());
            if (!d) continue;
            while (struct dirent *e = readdir(d)) {
                std::string n = e->d_name;
                if (n[0] != '.' && is_dir(dir + "/" + n)) next.push_back(dir + "/" + n);
            }
            closedir(d);
        }
        std::sort(next.begin(), next.end());
        stack.swap(next);
    }
    std::vector<std::string> dirs = {src + "/..", "keys", "."};
    if (const char *a = getenv("APPDATA")) {
        dirs.push_back(std::string(a) + "/Ryujinx/system");
        dirs.push_back(std::string(a) + "/yuzu/keys");
    }
    if (const char *h = getenv("USERPROFILE")) dirs.push_back(std::string(h) + "/.switch");
    if (const char *h = getenv("HOME")) dirs.push_back(std::string(h) + "/.switch");
    for (auto &d : dirs) {
        std::string k = keys_in_dir(d, KEYS_PROD, NULL);
        if (!k.empty()) return k;
    }
    return "";
}

// title.keys (only needed for packages without their tickets): next to prod.keys or in the picked folder
static std::string find_title_keys(const std::string &src, const std::string &prod) {
    std::string dir = prod.substr(0, prod.find_last_of("/\\"));
    std::string k = keys_in_dir(dir, KEYS_TITLE, NULL);
    return k.empty() ? keys_in_dir(src, KEYS_TITLE, NULL) : k;
}

static std::atomic<unsigned long long> g_done, g_total;  // (progress: below)
static bool g_import_mode;                               // Z-A packages: the bar is the import, then the build

// zaimport (tools/zaimport, shipped as zaimport/zaimport.exe) writes <root>/exefs and romfs.bin or romfs/, plus
// aoc/; its progress lines ("progress <done> <total>") go to the bar, its last line is the reason when it fails
static void stop_game_file_helpers(void);  // (below)
static bool import_packages(const std::vector<std::string> &pkgs, const std::string &keys, const std::string &title_keys,
                            std::string &err) {
    char tool[1100];
    if (!rt_resource("zaimport/zaimport" PLAT_EXE_SUFFIX, "build/zaimport/zaimport" PLAT_EXE_SUFFIX,
                     tool, sizeof tool)) {
        err = "the game file importer is missing from this copy of ZA Recomp";
        return false;
    }
    std::string log = g_root + "/import.log";
    std::vector<const char *> argv = {tool};
    if (check_copied_files(g_root).empty()) argv.push_back("--installed");  // (a folder with only the DLC: added to it)
    if (!title_keys.empty()) argv.push_back("--title-keys"), argv.push_back(title_keys.c_str());
    if (keys.empty()) argv.push_back("--no-keys");  // (.nup-only: no prod.keys needed)
    else argv.push_back(keys.c_str());
    argv.push_back(g_root.c_str());
    for (auto &p : pkgs) argv.push_back(p.c_str());
    argv.push_back(NULL);
    PlatProc p = plat_spawn(argv.data(), log.c_str(), false);
    if (!p) { err = "the game file importer didn't start"; return false; }
    int r;
    char last[512] = "";
    unsigned poll = 0;
    for (;;) {
        r = plat_proc_wait(p, false);
        FILE *f = fopen(log.c_str(), "rb");
        if (f) {  // the newest progress line
            char buf[4096];
            fseek(f, 0, SEEK_END);
            long size = ftell(f);
            fseek(f, size > (long)sizeof buf - 1 ? size - (long)sizeof buf + 1 : 0, SEEK_SET);
            size_t k = fread(buf, 1, sizeof buf - 1, f);
            fclose(f);
            buf[k] = 0;
            while (k && (buf[k - 1] == '\n' || buf[k - 1] == '\r')) buf[--k] = 0;
            char *nl = strrchr(buf, '\n');
            snprintf(last, sizeof last, "%s", nl ? nl + 1 : buf);
            unsigned long long d, t;
            const char *pl = NULL;
            for (const char *q = strstr(buf, "progress "); q; q = strstr(q + 1, "progress ")) pl = q;
            if (pl && sscanf(pl, "progress %llu %llu", &d, &t) == 2) g_total = t, g_done = d;
        }
        if (r >= 0) break;
        if (g_headless && ++poll % 10 == 0) {
            unsigned long long total = g_total, done = g_done;
            fprintf(stdout, "progress %.3f Reading game packages\n", total ? 0.25 * (double)done / total : 0.0);
            fflush(stdout);
        }
        SDL_Delay(100);
    }
    rt_launcher_log("[launcher] zaimport: exit %d, %s\n", r, last);
    if (FILE *f = fopen(log.c_str(), "rb")) {  // (#341: which packages it read and which one each add-on came from)
        char line[1024];
        while (fgets(line, sizeof line, f))
            if (strncmp(line, "progress ", 9) && (strstr(line, "add-on") || strstr(line, ": title ")))
                rt_launcher_log("[launcher] zaimport: %s", line);
        fclose(f);
    }
    if (r != 0) {
        err = !strncmp(last, "error: ", 7) ? last + 7 : last;
        return false;
    }
    remove(log.c_str());
    return true;
}

// Pokémon Z-A's button icons redrawn for the keyboard and the controllers (textures/prompts/<style>/, the one
// runtime/hle/pl.c picks at boot) from the player's own game files by zaprompts (tools/za/prompt_textures.py frozen,
// with ooz: GPLv3, a program of its own - third_party/ooz/README.ZARecomp.md). Each icon names the key or button bound
// to its input, so they are made for one set of bindings: textures/prompts/.made holds the stamp they were made for
// (PROMPTS_VERSION + a hash of the bindings), and they are made again when it differs - at the setup (waited for: the
// first boot has them), at a boot (runtime/main.c: a set-up copy skips this screen) and right after a rebind in the
// Controls tab (both in the background: from the next start). zaprompts --install draws them into textures/prompts.new
// and swaps that in whole itself (a game never sees half a set). Up to 3 tries per stamp (textures/prompts.tried):
// failing leaves the game's own icons. Log: textures/prompts.log.
#define PROMPTS_VERSION "5-fonts"  // (5: every set with its icon fonts on their own, fonts/*.ttf - #343)
static std::atomic<bool> g_prompts_busy{false};
static PlatProc g_prompts_proc;  // (the one left running: a newer rebind ends it and starts over)
static std::string prompts_stamp(void) {
    uint64_t h = 0xcbf29ce484222325ull;
    auto mix = [&](const void *p, size_t n) {
        for (size_t i = 0; i < n; i++) h = (h ^ ((const uint8_t *)p)[i]) * 0x100000001b3ull;
    };
    mix(g_bind_pad, sizeof g_bind_pad);
    mix(g_bind_key, sizeof g_bind_key);
    // An imported/replaced game must regenerate its private resources too, even
    // when bindings did not change. Runtime still verifies the actual source bytes.
    for (const char *name : {"/romfs.bin", "/romfs/arc/data.trpfs", "/exefs/main"}) {
        struct stat sb;
        uint64_t identity[2] = {0, 0};
        if (!stat((g_root + name).c_str(), &sb)) identity[0] = sb.st_size, identity[1] = sb.st_mtime;
        mix(identity, sizeof identity);
    }
    uint8_t build_id[32] = {0};  // NSO build ID: updates with preserved size/mtime must not reuse old assets
    if (FILE *f = fopen((g_root + "/exefs/main").c_str(), "rb")) {
        if (!fseek(f, 0x40, SEEK_SET)) fread(build_id, 1, sizeof build_id, f);
        fclose(f);
    }
    mix(build_id, sizeof build_id);
    char s[48];
    snprintf(s, sizeof s, "%s-%016llx", PROMPTS_VERSION, (unsigned long long)h);
    return s;
}
// a marker file holding this stamp, and (textures/prompts.tried: "<stamp> <tries>") its count
static bool prompts_marked(const char *path, int *tries = NULL) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    char v[48] = "";
    int n = 0;
    bool ok = fscanf(f, "%47s %d", v, &n) >= (tries ? 2 : 1) && prompts_stamp() == v;
    fclose(f);
    if (tries) *tries = ok ? n : 0;
    return ok;
}
// A negative preparation is remembered only for this game/helper stamp. An
// unsupported layout must not make every launch redraw all controller icons.
static bool xbox_layout_wanted(void) {
    int ready = 0;
    if (!prompts_marked(XBOX_ATTACK_STATUS, &ready)) return true;
    if (!ready) return false;
    if (ready != 1) return true;
    uint8_t bytes[XBOX_ATTACK_METADATA_SIZE];
    XboxAttackResource xr;
    FILE *f = fopen(XBOX_ATTACK_METADATA, "rb");
    if (!f) return true;
    bool ok = fread(bytes, 1, sizeof bytes, f) == sizeof bytes && fgetc(f) == EOF && !ferror(f) &&
              xbox_attack_resource(bytes, sizeof bytes, &xr);
    fclose(f);
    struct stat sb;
    return !ok || stat(XBOX_ATTACK_HOST, &sb) || (uint64_t)sb.st_size != xr.arc_size;
}
// (3 tries: a game closed before zaprompts is done may end it with the process)
static bool prompts_wanted(void) {
    char tool[1100];
    int tries = 0;
    prompts_marked("textures/prompts.tried", &tries);
    return rt_resource("zaprompts/zaprompts" PLAT_EXE_SUFFIX, "build/helper/zaprompts/zaprompts" PLAT_EXE_SUFFIX, tool, sizeof tool) &&
           !romfs_source().empty() && !prompts_marked("textures/prompts/.made") && tries < 3;
}
// wait: until made (the setup), else started and left running (a boot, a rebind)
static bool make_prompts(bool wait) {
    char tool[1100];
    if (g_prompts_busy.exchange(true)) return false;
    if (!rt_resource("zaprompts/zaprompts" PLAT_EXE_SUFFIX, "build/helper/zaprompts/zaprompts" PLAT_EXE_SUFFIX, tool, sizeof tool)) {
        g_prompts_busy = false;
        return false;
    }
    std::string romfs = romfs_source();
    if (romfs.empty()) { g_prompts_busy = false; return false; }
    if (g_prompts_proc && plat_proc_wait(g_prompts_proc, false) < 0) plat_proc_kill(g_prompts_proc);  // (made for old bindings)
    g_prompts_proc = 0;
    mkdir("textures", 0755);
    std::string stamp = prompts_stamp();
    int tries = 0;
    prompts_marked("textures/prompts.tried", &tries);
    if (FILE *f = fopen("textures/prompts.tried", "wb")) fprintf(f, "%s %d", stamp.c_str(), tries + 1), fclose(f);
    const char *ini = rt_settings_path();  // (as runtime/settings.c: the bindings the icons name - the profile's)
    const char *argv[] = {tool, "--romfs", romfs.c_str(), "--settings", ini, "--mods", "mods", "--out", "textures/prompts",
                          "--install", stamp.c_str(), NULL};
    PlatProc p = plat_spawn(argv, "textures/prompts.log", false);
    if (!wait || !p) {
        rt_launcher_log("[launcher] button icons: %s\n", p ? "being made (zaprompts, textures/prompts.log)" : "zaprompts didn't start");
        g_prompts_proc = p;
        g_prompts_busy = false;
        return p != 0;
    }
    int r = plat_proc_wait(p, true);
    rt_launcher_log("[launcher] button icons: %s (zaprompts exit %d; textures/prompts.log)\n", r == 0 ? "made" : "not made", r);
    g_prompts_busy = false;
    return r == 0;
}
// The Xbox battle layout (only with its option on): zaprompts takes the one battle archive out of the game into
// mods/_XboxAttackLayout before the game mounts the RomFS. Only that archive, not the icons: a second or two.
static void xbox_layout_before_play(void) {
    if (!g_settings.xbox_attack_layout || !xbox_layout_wanted()) return;
    char tool[1100];
    if (!rt_resource("zaprompts/zaprompts" PLAT_EXE_SUFFIX, "build/helper/zaprompts/zaprompts" PLAT_EXE_SUFFIX, tool, sizeof tool) ||
        romfs_source().empty())
        return;
    mkdir("textures", 0755);
    std::string stamp = prompts_stamp(), romfs = romfs_source();
    const char *argv[] = {tool, "--romfs", romfs.c_str(), "--mods", "mods", "--install", stamp.c_str(),
                          "--xbox-attack-layout-only", NULL};
    PlatProc p = plat_spawn(argv, "textures/xbox-layout.log", false);
    int r = p ? plat_proc_wait(p, true) : -1;
    rt_launcher_log("[launcher] Xbox battle layout: %s (zaprompts exit %d; textures/xbox-layout.log)\n",
            r == 0 ? "prepared" : "not prepared", r);
}
// Full-detail models, Draw, Appear and City detail distance: game version 2.0.2 has them at once, without files
// (runtime/hle/detail.c, distances.c)
static bool options_by_files(void) {
    // (the runtime's own file fallbacks forced: the files must be there for it, as on other versions)
    if (getenv("LARECOMP_DETAIL_FILES") || getenv("LARECOMP_DISTANCES_FILES")) return true;
    uint8_t id[8];
    const char *v = read_build_id(g_root + "/exefs/main", id) ? build_version(id) : NULL;
    return !v || strcmp(v, "2.0.2");
}
// F1 > Full-detail models (#190): cache/maxlod made from the player's own game files by zaprompts --maxlod
// (tools/za/lod_mod.py: ~1100 models in ~2 min, in the background, ~2 MB) when the setting is on and there is none for
// this game's data (cache/maxlod.src: the data's size and time; runtime/services/fs.c checks the version again before
// layering it). From the next start. Log: cache/maxlod.log.
static PlatProc g_maxlod_proc;
extern "C" int launcher_maxlod_state(void) {  // 0 off / nothing to do, 1 being made, 2 ready
    if (g_maxlod_proc) {
        if (plat_proc_wait(g_maxlod_proc, false) < 0) return 1;
        g_maxlod_proc = 0;
    }
    return file_exists("cache/maxlod.new/.made") || file_exists("cache/maxlod/.made") ? 2 : 0;  // (.new: taken in at the start)
}
// The set there is was made by this version's helper (tools/za/lod_mod.py REVISION): one from before is played with until
// a new one is ready, and an interrupted attempt is made again at the next start
static bool maxlod_current(void) {
    char rev[16] = "";
    FILE *f = fopen("cache/maxlod.new/.made", "rb");
    if (!f) f = fopen("cache/maxlod/.made", "rb");
    if (!f) return false;
    if (fscanf(f, "%*s %15s", rev) != 1) rev[0] = 0;
    fclose(f);
    return !strcmp(rev, "r2");
}
extern "C" void launcher_maxlod_kick(void) {
    char tool[1100];
    if (!g_settings.full_detail || g_root.empty() || g_maxlod_proc || !options_by_files()) return;
    std::string romfs = file_exists(g_root + "/romfs.bin") ? g_root + "/romfs.bin" : g_root + "/romfs";
    std::string data = romfs + (is_dir(romfs) ? "/arc/data.trpfs" : "");
    char src[64] = "", had[64] = "";
    struct stat sb;
    if (stat(data.c_str(), &sb)) return;
    snprintf(src, sizeof src, "%lld %lld", (long long)sb.st_size, (long long)sb.st_mtime);
    if (FILE *f = fopen("cache/maxlod.src", "rb")) { size_t n = fread(had, 1, sizeof had - 1, f); had[n] = 0; fclose(f); }
    if (!strcmp(src, had) && maxlod_current()) return;
    if (!rt_resource("zaprompts/zaprompts" PLAT_EXE_SUFFIX, "build/helper/zaprompts/zaprompts" PLAT_EXE_SUFFIX, tool, sizeof tool))
        return;
    mkdir("cache", 0755);
    if (FILE *f = fopen("cache/maxlod.src", "wb")) fputs(src, f), fclose(f);
    const char *argv[] = {tool, "--romfs", romfs.c_str(), "--maxlod", "cache/maxlod", NULL};
    g_maxlod_proc = plat_spawn(argv, "cache/maxlod.log", false);
    rt_launcher_log("[launcher] full-detail models: %s\n", g_maxlod_proc ? "being made (cache/maxlod.log)" : "zaprompts didn't start");
}

// The game files checked once, pack by pack, against the known good copies (zaprompts --verify,
// tools/za/verify_files.py: ~5 s on an SSD) for each data.trpfs (cache/verify.src: its size and time). A damaged
// download of the 2.0.2 update went around: Scraggy's model pack is broken, and the game crashes where it first loads
// Scraggy (#173 #223 #233 #294 #301 - zaimport has checked the packages since v0.1.24, files set up before never were).
// Result in cache/verify.txt ("ok <version>", "damaged <version> <n>" + the packs, "unknown"); log cache/verify.log.
static PlatProc g_verify_proc;
static std::string g_damaged;  // (the start screen's notice: the damaged packs, said once per visit)
static bool g_damaged_looked;
extern "C" int launcher_verify_state(void) {  // 0 nothing / not checked, 1 checking, 2 ok, 3 damaged, 4 incomplete
    if (g_verify_proc) {
        if (plat_proc_wait(g_verify_proc, false) < 0) return 1;
        g_verify_proc = 0;
    }
    char head[64] = "";
    FILE *f = fopen("cache/verify.txt", "rb");
    if (!f) return 0;
    if (!fgets(head, sizeof head, f)) head[0] = 0;
    fclose(f);
    return !strncmp(head, "damaged", 7) ? 3 : !strncmp(head, "missing", 7) ? 4 : !strncmp(head, "ok", 2) ? 2 : 0;
}
static void launcher_verify_kick(void) {
    char tool[1100];
    if (g_root.empty() || g_verify_proc || getenv("LARECOMP_NO_VERIFY")) return;
    std::string romfs = file_exists(g_root + "/romfs.bin") ? g_root + "/romfs.bin" : g_root + "/romfs";
    std::string data = romfs + (is_dir(romfs) ? "/arc/data.trpfs" : "");
    char src[64] = "", had[64] = "";
    struct stat sb;
    const char *miss = is_dir(romfs) && file_exists(romfs + "/arc/data.trpfd") ? za_romfs_missing(romfs.c_str()) : NULL;
    if (miss) {
        // (#311 #377: a folder extracted by another tool, with the index but not all the game reads as it starts: the
        // game crashes at once. runtime/services/fs.c stops there too, with the same names)
        mkdir("cache", 0755);
        remove("cache/verify.src");
        if (FILE *f = fopen("cache/verify.txt", "wb")) fprintf(f, "missing %s\n", miss), fclose(f);
        rt_launcher_log("[launcher] game files: missing from %s: %s (incomplete game files)\n", romfs.c_str(), miss);
        return;
    }
    if (stat(data.c_str(), &sb)) return;
    snprintf(src, sizeof src, "%lld %lld", (long long)sb.st_size, (long long)sb.st_mtime);
    if (FILE *f = fopen("cache/verify.src", "rb")) { size_t n = fread(had, 1, sizeof had - 1, f); had[n] = 0; fclose(f); }
    if (!strcmp(src, had) && file_exists("cache/verify.txt")) return;
    if (!rt_resource("zaprompts/zaprompts" PLAT_EXE_SUFFIX, "build/helper/zaprompts/zaprompts" PLAT_EXE_SUFFIX, tool, sizeof tool))
        return;
    mkdir("cache", 0755);
    remove("cache/verify.txt");
    if (FILE *f = fopen("cache/verify.src", "wb")) fputs(src, f), fclose(f);
    const char *argv[] = {tool, "--romfs", romfs.c_str(), "--verify", "cache/verify.txt", NULL};
    g_verify_proc = plat_spawn(argv, "cache/verify.log", false);
    rt_launcher_log("[launcher] game files: %s\n", g_verify_proc ? "being checked (cache/verify.log)" : "zaprompts didn't start");
}
static bool begin_question(const char *id, float s);  // (below)
static bool question_no(const char *label, float w, float s);
// (the Play page, each frame) a finished check that found damaged packs: said once per visit, with what to do
static void damaged_prompt(float s) {
    static bool missing;  // (state 4: files not in the folder, #311 #377)
    static std::string missing_names;
    if (!g_damaged_looked && launcher_verify_state() >= 3) {
        g_damaged_looked = true;
        missing = launcher_verify_state() == 4;
        g_damaged.clear();
        if (FILE *f = fopen("cache/verify.txt", "rb")) {
            char line[512];
            int n = 0;
            while (fgets(line, sizeof line, f)) {
                line[strcspn(line, "\r\n")] = 0;
                if (n++ == 0) {
                    rt_launcher_log("[launcher] game files: %s (cache/verify.txt)\n", line);
                    if (!strncmp(line, "missing ", 8)) missing_names = line + 8;
                    continue;
                }
                if (n <= 6) g_damaged += std::string(n > 2 ? "\n" : "") + line;
                else if (n == 7) g_damaged += "\n...";
            }
            fclose(f);
        }
        ImGui::OpenPopup("##damaged");
    }
    if (!begin_question("##damaged", s)) return;
    ImGui::PushTextWrapPos(0);
    if (missing) {
        ImGui::TextColored(ImVec4(1, 0.72f, 0.4f, 1), "%s", TR("Your game files are incomplete", "Seus arquivos do jogo estão incompletos"));
        ImGui::Spacing();
        ImGui::TextUnformatted(TR("Files the game reads as it starts are missing from the game files' folder "
                                  "(extracted/romfs). The game closes as soon as it starts without them:",
                                  "Faltam na pasta dos arquivos do jogo (extracted/romfs) arquivos que o jogo lê ao "
                                  "começar. Sem eles o jogo fecha assim que começa:"));
        ImGui::TextDisabled("%s", missing_names.c_str());
        ImGui::Spacing();
        ImGui::TextUnformatted(TR("To fix it: Settings > Delete game files, then choose your .xci / .nsp files again - "
                                  "the setup extracts everything itself.",
                                  "Para corrigir: Configurações > Apagar arquivos do jogo e escolha seus arquivos .xci / "
                                  ".nsp de novo - a preparação extrai tudo sozinha."));
    } else {
    ImGui::TextColored(ImVec4(1, 0.72f, 0.4f, 1), "%s", TR("Your game files are damaged", "Seus arquivos do jogo estão danificados"));
    ImGui::Spacing();
    ImGui::TextUnformatted(TR("Part of them differs from a good copy of this version: the download they came from was "
                              "damaged. The game crashes when it loads these parts (with Scraggy's model: leaving the lab, "
                              "the sewers, Acris's battle...).",
                              "Uma parte deles é diferente de uma cópia boa desta versão: o download de onde vieram estava "
                              "danificado. O jogo fecha quando carrega essas partes (com o modelo do Scraggy: saindo do "
                              "laboratório, nos esgotos, na batalha da Acris...)."));
    ImGui::Spacing();
    ImGui::TextUnformatted(TR("To fix it: get the update (and the base game) again from your own Switch or a new download, "
                              "then Settings > Delete game files and choose the folder again. The setup checks every package "
                              "now and names a damaged one.",
                              "Para corrigir: pegue a atualização (e o jogo base) de novo do seu próprio Switch ou de um "
                              "download novo, depois Configurações > Apagar arquivos do jogo e escolha a pasta de novo. A "
                              "preparação agora confere cada pacote e diz qual está danificado."));
    ImGui::Spacing();
    ImGui::TextDisabled("%s", g_damaged.c_str());
    }
    ImGui::PopTextWrapPos();
    ImGui::Dummy(ImVec2(0, 14 * s));
    ImGui::SetItemDefaultFocus();
    if (ImGui::Button("OK", ImVec2(300 * s, 44 * s)) || ImGui::IsKeyPressed(ImGuiKey_Escape, false) ||
        ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false))
        ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

// ZA Recomp's own program files (#332: its .exe / .dll files kept turning invalid - error 193 - on two PCs, other
// programs' too: something on the PC was changing them). program-files.txt (tools/za/dist.sh) lists each shipped .exe /
// .dll's SHA-256 and size; once per start a thread checks them: missing (removed or quarantined), another size (written
// into), same size but other bytes (damaged). A file whose size and time match the last full check isn't hashed again
// (cache/program-files.ok, per version). Nothing listed (a build of one's own): no check.
static void sha256_hex(FILE *f, char out[65]) {
    static const uint32_t K[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98,
        0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
        0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8,
        0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
        0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819,
        0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
        0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7,
        0xc67178f2};
    uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    auto rotr = [](uint32_t x, int n) { return (x >> n) | (x << (32 - n)); };
    auto block = [&](const uint8_t *p) {
        uint32_t w[64];
        for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[4 * i] << 24 | p[4 * i + 1] << 16 | p[4 * i + 2] << 8 | p[4 * i + 3];
        for (int i = 16; i < 64; i++) {
            uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f2 = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; i++) {
            uint32_t t1 = hh + (rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25)) + ((e & f2) ^ (~e & g)) + K[i] + w[i];
            uint32_t t2 = (rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
            hh = g, g = f2, f2 = e, e = d + t1, d = c, c = b, b = a, a = t1 + t2;
        }
        h[0] += a, h[1] += b, h[2] += c, h[3] += d, h[4] += e, h[5] += f2, h[6] += g, h[7] += hh;
    };
    static uint8_t buf[1 << 20];
    uint64_t total = 0;
    size_t n;
    uint8_t tail[128];
    size_t tn = 0;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) {
        total += n;
        size_t i = 0;
        if (tn) {  // (a partial block left from the previous read)
            while (tn < 64 && i < n) tail[tn++] = buf[i++];
            if (tn == 64) block(tail), tn = 0;
        }
        for (; i + 64 <= n; i += 64) block(buf + i);
        while (i < n) tail[tn++] = buf[i++];
    }
    tail[tn++] = 0x80;
    if (tn > 56) { while (tn < 64) tail[tn++] = 0; block(tail); tn = 0; }
    while (tn < 56) tail[tn++] = 0;
    uint64_t bits = total * 8;
    for (int i = 7; i >= 0; i--) tail[tn++] = (uint8_t)(bits >> (8 * i));
    block(tail);
    for (int i = 0; i < 8; i++) snprintf(out + 8 * i, 9, "%08x", h[i]);
}
static std::atomic<int> g_prog_state{0};  // 0 not checked, 1 checking, 2 all as shipped, 3 some changed
static std::vector<std::pair<std::string, int>> g_prog_bad;  // (the changed files and what changed: 0 missing, 1 size, 2 bytes)
static int g_prog_more;                    // (past the 12 shown: in launcher.log)
static bool g_prog_looked;
static void *program_check_thread(void *) {
    std::string dir = rt_exe_dir();
    FILE *m = fopen((dir + "/program-files.txt").c_str(), "rb");
    if (!m) { g_prog_state = 2; return NULL; }
    std::string had, now = std::string(LARECOMP_VERSION) + "\n";
    std::vector<std::pair<std::string, int>> bad;
    if (FILE *c = fopen("cache/program-files.ok", "rb")) {
        char b[4096];
        size_t n;
        while ((n = fread(b, 1, sizeof b, c)) > 0) had.append(b, n);
        fclose(c);
    }
    bool same_version = had.compare(0, now.size(), now) == 0;
    char line[1200];
    int nfiles = 0, nbad = 0;
    while (fgets(line, sizeof line, m)) {
        char sha[80], rel[1024];
        unsigned long long size;
        if (sscanf(line, "%64s %llu %1023[^\r\n]", sha, &size, rel) != 3) continue;
        nfiles++;
        std::string path = dir + "/" + rel;
        struct stat sb;
        static const char *const what_log[3] = {"missing: removed or moved away (an antivirus quarantines files like this)",
                                                "another size: something wrote into it", "same size, other bytes: damaged"};
        int what = -1;
        if (stat(path.c_str(), &sb)) what = 0;
        else if ((unsigned long long)sb.st_size != size) what = 1;
        else {
            char key[1200];
            snprintf(key, sizeof key, "%s %llu %lld\n", rel, size, (long long)sb.st_mtime);
            if (!(same_version && had.find(key) != std::string::npos)) {
                char got[65] = "";
                if (FILE *f = fopen(path.c_str(), "rb")) { sha256_hex(f, got); fclose(f); }
                if (strcmp(got, sha)) what = 2;
            }
            if (what < 0) now += key;
        }
        if (what >= 0) {
            nbad++;
            if (nbad <= 12) bad.push_back({rel, what});
            rt_launcher_log("[launcher] program files: %s - %s\n", rel, what_log[what]);
        }
    }
    fclose(m);
    mkdir("cache", 0755);
    if (FILE *c = fopen("cache/program-files.ok", "wb")) fputs(now.c_str(), c), fclose(c);
    rt_launcher_log("[launcher] program files: %d checked, %d not as shipped\n", nfiles, nbad);
    g_prog_bad = bad;
    g_prog_more = nbad > 12 ? nbad - 12 : 0;
    g_prog_state = nbad ? 3 : 2;
    return NULL;
}
static void program_check_kick(void) {
    static bool started;
    if (started) return;
    started = true;
    g_prog_state = 1;
    pthread_t t;
    if (pthread_create(&t, NULL, program_check_thread, NULL) == 0) pthread_detach(t);
    else g_prog_state = 2;
}
// (the Play page, each frame) program files not as shipped: said once per start, with what changed and what to do
static void program_prompt(float s) {
    if (!g_prog_looked && g_prog_state == 3) {
        g_prog_looked = true;
        ImGui::OpenPopup("##progfiles");
    }
    if (!begin_question("##progfiles", s)) return;
    ImGui::PushTextWrapPos(0);
    ImGui::TextColored(ImVec4(1, 0.72f, 0.4f, 1), "%s",
                       TR("Something changed ZA Recomp's own files", "Algo alterou os arquivos do próprio ZA Recomp"));
    ImGui::Spacing();
    ImGui::TextUnformatted(TR("These program files (.exe / .dll) are no longer the ones in the version you downloaded. "
                              "Something on this PC may be damaging them, and the game may fail to start or crash "
                              "because of it:",
                              "Estes arquivos do programa (.exe / .dll) não são mais os da versão que você baixou. Algo "
                              "neste PC pode estar danificando eles, e por isso o jogo pode não abrir ou fechar sozinho:"));
    ImGui::Spacing();
    for (auto &b : g_prog_bad)  // (in the start screen's language; launcher.log has them in English)
        ImGui::TextDisabled("%s - %s", b.first.c_str(),
                            b.second == 0 ? TR("missing: removed or moved away (an antivirus quarantines files like this)",
                                               "sumiu: foi removido ou movido (um antivírus põe arquivos assim em quarentena)")
                            : b.second == 1 ? TR("another size: something wrote into it",
                                                 "tamanho diferente: algo escreveu dentro dele")
                                            : TR("same size, other bytes: damaged",
                                                 "mesmo tamanho, conteúdo diferente: danificado"));
    if (g_prog_more)
        ImGui::TextDisabled(TR("... and %d more (launcher.log)", "... e mais %d (launcher.log)"), g_prog_more);
    ImGui::Spacing();
    ImGui::TextUnformatted(TR("What usually does this: an antivirus that removed or repaired them, a program or virus "
                              "that changes .exe / .dll files, or a damaged disk or download. To fix it: run a full scan "
                              "(Windows Security > Virus & threat protection > Microsoft Defender Offline), then download "
                              "ZA Recomp again into a new folder (your saves are in the save folder: keep it).",
                              "O que costuma causar isso: um antivírus que removeu ou consertou os arquivos, um programa "
                              "ou vírus que altera arquivos .exe / .dll, ou um disco ou download danificado. Para "
                              "corrigir: faça uma verificação completa (Segurança do Windows > Proteção contra vírus e "
                              "ameaças > Microsoft Defender Offline) e baixe o ZA Recomp de novo numa pasta nova (seus "
                              "saves ficam na pasta save: guarde ela)."));
    ImGui::PopTextWrapPos();
    ImGui::Dummy(ImVec2(0, 14 * s));
    ImGui::SetItemDefaultFocus();
    if (ImGui::Button("OK", ImVec2(300 * s, 44 * s)) || ImGui::IsKeyPressed(ImGuiKey_Escape, false) ||
        ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false))
        ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

// About > Change version: every release (g_releases, from the update check), installed the way an update is
// (upd_thread: the save copied first, the files swapped, the program started again). Each says whether it keeps the
// compiled game code or builds it again (its notes' game-code id against this build's); an older one leaves "Update
// now" on the start screen to come back to the newest.
static void versions_prompt(float s) {
    if (!begin_question("##versions", s)) return;
    static int sel = -1;
    pthread_mutex_lock(&g_update_lock);
    std::vector<RelInfo> rels = g_releases;
    bool fetched = g_releases_fetched;
    pthread_mutex_unlock(&g_update_lock);
    long long cur = tag_rank(LARECOMP_VERSION);
    ImGui::PushTextWrapPos(0);
    ImGui::TextColored(ImVec4(1, 0.72f, 0.4f, 1), "%s", TR("Change version", "Mudar de versão"));
    ImGui::Spacing();
    ImGui::Text(TR("Installed: %s. Choose the version to install:", "Instalada: %s. Escolha a versão para instalar:"),
                tag_label(LARECOMP_VERSION, false).c_str());
    ImGui::Spacing();
    if (rels.empty()) {
        ImGui::TextDisabled("%s", fetched ? TR("No versions to offer.", "Nenhuma versão para oferecer.")
                                          : TR("The list of versions couldn't be fetched (no internet connection?).",
                                               "Não deu para buscar a lista de versões (sem conexão com a internet?)."));
        sel = -1;
    } else {
        if (sel < 0 || sel >= (int)rels.size()) {  // (the installed one, else the newest)
            sel = 0;
            for (int i = 0; i < (int)rels.size(); i++)
                if (tag_rank(rels[i].tag) == cur) { sel = i; break; }
        }
        ImGui::BeginChild("##verlist", ImVec2(0, fminf(260 * s, (float)rels.size() * 34 * s + 8 * s)), ImGuiChildFlags_Borders);
        for (int i = 0; i < (int)rels.size(); i++) {
            std::string row = tag_label(rels[i].tag, false) + "   " + rels[i].date;
            if (i == 0) row += TR("   (newest)", "   (mais nova)");
            if (tag_rank(rels[i].tag) == cur) row += TR("   (installed)", "   (instalada)");
            if (ImGui::Selectable((row + "##v" + std::to_string(i)).c_str(), sel == i, 0, ImVec2(0, 26 * s))) sel = i;
        }
        ImGui::EndChild();
        const RelInfo &r = rels[sel];
        long long rank = tag_rank(r.tag);
        ImGui::Spacing();
        if (rank == cur) ImGui::TextDisabled("%s", TR("This is the version you have.", "Esta é a versão que você tem."));
        else {
            if (r.rebuild == 0)
                ImGui::TextUnformatted(TR("Keeps your compiled game code: ready to play once it restarts.",
                                          "Mantém o código do jogo já compilado: pronto para jogar assim que reiniciar."));
            else
                ImGui::TextColored(ImVec4(1, 0.72f, 0.4f, 1), "%s",
                                   r.rebuild == 1
                                       ? TR("This version needs the game code compiled again before you can play (about "
                                            "10 to 30 minutes, once).",
                                            "Esta versão precisa compilar o código do jogo de novo antes de você poder "
                                            "jogar (de 10 a 30 minutos, uma vez).")
                                       : TR("Its notes don't say whether it needs the game code compiled again: it may "
                                            "take 10 to 30 minutes before you can play.",
                                            "As notas dela não dizem se precisa compilar o código do jogo de novo: pode "
                                            "levar de 10 a 30 minutos antes de você poder jogar."));
            ImGui::TextUnformatted(TR("Your save is copied first (Saves > Backups). Your settings, mods and game files stay.",
                                      "O seu save é copiado antes (Saves > Backups). Configurações, mods e arquivos do "
                                      "jogo ficam."));
            if (rank < cur)
                ImGui::TextUnformatted(TR("To come back later: choose the newest version here, or \"Update now\" on the "
                                          "start screen.",
                                          "Para voltar depois: escolha a versão mais nova aqui, ou \"Atualizar agora\" na "
                                          "tela inicial."));
        }
    }
    ImGui::PopTextWrapPos();
    ImGui::Dummy(ImVec2(0, 14 * s));
    bool can = sel >= 0 && sel < (int)rels.size() && tag_rank(rels[sel].tag) != cur && g_upd_state == UPD_IDLE;
    std::string go = can ? (rels[sel].rebuild != 0 ? std::string(TR("Install and compile ", "Instalar e compilar "))
                                                   : std::string(TR("Install ", "Instalar "))) + tag_label(rels[sel].tag, false)
                         : TR("Install", "Instalar");
    ImGui::BeginDisabled(!can);
    if (ImGui::Button(go.c_str(), ImVec2(320 * s, 44 * s))) {
        const RelInfo &r = rels[sel];
        rt_launcher_log("[launcher] version change asked: %s -> %s (game code %s)\n", LARECOMP_VERSION, r.tag.c_str(),
                        r.rebuild == 1 ? "built again" : r.rebuild == 0 ? "kept" : "not said in its notes");
        pthread_mutex_lock(&g_update_lock);
        g_update_tag = r.tag, g_update_url = r.url, g_update_size = r.size, g_update_rebuild = r.rebuild;
        pthread_mutex_unlock(&g_update_lock);
        g_update_go = true;  // (the bottom bar installs it, with its progress: upd_thread)
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button(TR("Cancel", "Cancelar"), ImVec2(200 * s, 44 * s)) || ImGui::IsKeyPressed(ImGuiKey_Escape, false) ||
        ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false))
        sel = -1, ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

// PLAY > Profile (#371): the profiles (runtime/profiles.h), a new one, and the one to use - the start screen starts
// again with it (its settings and save are read at the start, as the game's). Each profile: its own save and settings;
// game files, mods and caches are shared.
static bool g_profiles_test;  // (test: LARECOMP_LAUNCHER_SHOT=<n>:profiles - the window open)
// The start screen again with that profile (runtime/profiles.h rt_profile_choose): its settings and save are read at the
// start. Returns only if it couldn't start again.
static void profile_switch(const char *name) {
    rt_profile_choose(name);
    unsetenv("LARECOMP_LAUNCHER_PROFILE");  // (the test that asked for it: not again in the new process)
#ifdef _WIN32
    if (plat_relaunch()) exit(0);
#endif
    rt_paths_restart();
}
static bool glyphs_needed(ImFont *f, const char *t);  // (below)
static void profiles_prompt(float s) {
    if (!begin_question("##profiles", s)) return;
    static char names[RT_PROFILES_MAX][RT_PROFILE_NAME_MAX + 1];
    static int n = 0, sel = 0;
    static char typed[RT_PROFILE_NAME_MAX * 4 + 1];
    static std::string err;
    if (ImGui::IsWindowAppearing()) {
        n = rt_profile_list(names, RT_PROFILES_MAX);
        sel = 0;
        for (int i = 0; i < n; i++)
            if (!strcmp(names[i], rt_profile())) sel = i;
        typed[0] = 0, err.clear();
    }
    ImGui::PushTextWrapPos(0);
    ImGui::TextColored(ImVec4(1, 0.72f, 0.4f, 1), "%s", TR("Profiles", "Perfis"));
    ImGui::Spacing();
    ImGui::TextUnformatted(TR("Each profile has its own save and its own settings, for more than one person playing on this "
                              "PC. The game files and mods are shared.",
                              "Cada perfil tem o seu próprio save e as suas próprias configurações, para mais de uma "
                              "pessoa jogar neste PC. Os arquivos do jogo e os mods são compartilhados."));
    ImGui::Spacing();
    ImGui::BeginChild("##proflist", ImVec2(0, fminf(220 * s, (float)n * 34 * s + 8 * s)), ImGuiChildFlags_Borders);
    for (int i = 0; i < n; i++) {
        std::string row = TRD(rt_profile_label(names[i], g_pt));
        if (!strcmp(names[i], rt_profile())) row += TR("   (in use)", "   (em uso)");
        glyphs_needed(ImGui::GetFont(), row.c_str());
        if (ImGui::Selectable((row + "##p" + std::to_string(i)).c_str(), sel == i, 0, ImVec2(0, 26 * s))) sel = i;
    }
    ImGui::EndChild();
    ImGui::Spacing();
    ImGui::TextUnformatted(TR("New profile:", "Novo perfil:"));
    ImGui::SetNextItemWidth(320 * s);
    bool enter = ui_input_text("##newprofile", typed, sizeof typed, ImGuiInputTextFlags_EnterReturnsTrue,
                               TR("Name", "Nome"), TR("Profile name", "Nome do perfil"));
    glyphs_needed(ImGui::GetFont(), typed);
    ImGui::SameLine();
    if (ImGui::Button(TR("Create", "Criar"), ImVec2(140 * s, 0)) || (enter && typed[0])) {
        char why[200] = "";
        if (const char *bad = rt_profile_name_problem(typed, g_pt)) err = TRD(bad);
        else if (!rt_profile_create(typed, why, sizeof why))
            err = std::string(TR("It couldn't be created: ", "Não deu para criar: ")) + why;
        else {
            err.clear();
            std::string made = typed;  // (as rt_profile_create names it: without the spaces around)
            made.erase(0, made.find_first_not_of(' '));
            made.erase(made.find_last_not_of(' ') + 1);
            n = rt_profile_list(names, RT_PROFILES_MAX);
            for (int i = 0; i < n; i++)  // (the new one selected: "Use" is the next step)
                if (!strcasecmp(names[i], made.c_str())) sel = i;
            typed[0] = 0;
        }
    }
    if (!err.empty()) ImGui::TextColored(ImVec4(1, 0.54f, 0.44f, 1), "%s", err.c_str());
    ImGui::Spacing();
    bool other = sel >= 0 && sel < n && strcmp(names[sel], rt_profile()) != 0;
    if (other)
        ImGui::TextUnformatted(TR("The start screen opens again with this profile (a few seconds).",
                                  "A tela inicial abre de novo com este perfil (alguns segundos)."));
    ImGui::PopTextWrapPos();
    ImGui::Dummy(ImVec2(0, 14 * s));
    std::string go = std::string(TR("Use ", "Usar ")) + (sel >= 0 && sel < n ? TRD(rt_profile_label(names[sel], g_pt)) : "");
    ImGui::BeginDisabled(!other);
    if (ImGui::Button(go.c_str(), ImVec2(320 * s, 44 * s))) {
        ImGui::CloseCurrentPopup();
        ImGui::EndDisabled();
        ImGui::EndPopup();
        profile_switch(names[sel]);
        return;
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button(TR("Cancel", "Cancelar"), ImVec2(200 * s, 44 * s)) ||
        (!ui_text_busy() && (ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false))))
        ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

// A helper still making what an earlier choice asked for (the menu steps through 1.5x, 2x, 3x) is stopped for the new
// one: it used to be left to finish and the new choice was forgotten, so the next start had the wrong one and left the
// setting off. -> true: the one running is already making the current choice
static bool helper_busy(PlatProc *p, bool same) {
    if (!*p) return false;
    if (plat_proc_wait(*p, false) < 0) {
        if (same) return true;
        plat_proc_kill(*p);
    }
    *p = 0;
    return false;
}

// F1 > Draw distance (#190): cache/drawdist made by zaprompts --drawdist (tools/za/draw_dist.py: the world's LOD /
// culling tables, about a second) when the setting isn't the game's and none was made for this data and distance
// (cache/drawdist.src). Log: cache/drawdist.log.
static PlatProc g_drawdist_proc;
static int g_drawdist_making;  // (the distance g_drawdist_proc makes)
extern "C" int launcher_game_202(void) {  // (menu.mm: the chosen game is 2.0.2: 1, another: 0, none yet: -1)
    const std::string v = g_root.empty() ? "?" : game_version(g_root);
    return v == "?" ? -1 : v == "2.0.2";
}
extern "C" int launcher_drawdist_state(void) {  // 0 nothing to do, 1 being made, 2 ready for the setting
    if (g_drawdist_proc) {
        if (plat_proc_wait(g_drawdist_proc, false) < 0) return 1;
        g_drawdist_proc = 0;
    }
    unsigned long long made = 0;
    int pct = 0;
    FILE *f = fopen("cache/drawdist.new/.made", "rb");  // (made, not taken in yet: runtime/services/fs.c cache_take_new)
    if (!f) f = fopen("cache/drawdist/.made", "rb");
    if (f) { if (fscanf(f, "%llu %d", &made, &pct) != 2) pct = 0; fclose(f); }
    return pct && pct == g_settings.draw_dist ? 2 : 0;
}
extern "C" void launcher_drawdist_kick(void) {
    char tool[1100], fac[32];
    if (g_settings.draw_dist == 100 || g_root.empty() || !options_by_files() ||
        helper_busy(&g_drawdist_proc, g_drawdist_making == g_settings.draw_dist)) return;
    std::string romfs = file_exists(g_root + "/romfs.bin") ? g_root + "/romfs.bin" : g_root + "/romfs";
    std::string data = romfs + (is_dir(romfs) ? "/arc/data.trpfs" : "");
    char src[96] = "", had[96] = "";
    struct stat sb;
    if (stat(data.c_str(), &sb)) return;
    snprintf(src, sizeof src, "%lld %lld %d", (long long)sb.st_size, (long long)sb.st_mtime, g_settings.draw_dist);
    if (FILE *f = fopen("cache/drawdist.src", "rb")) { size_t n = fread(had, 1, sizeof had - 1, f); had[n] = 0; fclose(f); }
    if (!strcmp(src, had) && launcher_drawdist_state() == 2) return;
    if (!rt_resource("zaprompts/zaprompts" PLAT_EXE_SUFFIX, "build/helper/zaprompts/zaprompts" PLAT_EXE_SUFFIX, tool, sizeof tool))
        return;
    mkdir("cache", 0755);
    if (FILE *f = fopen("cache/drawdist.src", "wb")) fputs(src, f), fclose(f);
    snprintf(fac, sizeof fac, "%g", g_settings.draw_dist / 100.0);
    const char *argv[] = {tool, "--romfs", romfs.c_str(), "--drawdist", "cache/drawdist", "--factor", fac, NULL};
    g_drawdist_proc = plat_spawn(argv, "cache/drawdist.log", false);
    g_drawdist_making = g_settings.draw_dist;
    rt_launcher_log("[launcher] draw distance %d%%: %s\n", g_settings.draw_dist,
                    g_drawdist_proc ? "being made (cache/drawdist.log)" : "zaprompts didn't start");
}

// F1 > People & Pokémon distance, City detail distance: cache/popin made by zaprompts --popin (tools/za/pop_in.py: the world's scenes,
// about ten seconds) when one isn't the game's and none was made for this data and choice (cache/popin.src). Log:
// cache/popin.log.
static PlatProc g_popin_proc;
static int g_popin_making;  // (what g_popin_proc makes: appear * 1000 + load)
static int popin_choice(void) { return g_settings.appear_dist * 1000 + g_settings.load_dist; }
extern "C" int launcher_popin_state(void) {  // 0 nothing to do, 1 being made, 2 ready for the settings
    if (g_popin_proc) {
        if (plat_proc_wait(g_popin_proc, false) < 0) return 1;
        g_popin_proc = 0;
    }
    int a = 0, l = 0, rules = 0;
    FILE *f = fopen("cache/popin.new/.made", "rb");
    if (!f) f = fopen("cache/popin/.made", "rb");
    if (f) { if (fscanf(f, "%*s %d+%d+%d", &a, &l, &rules) != 3) a = 0; fclose(f); }
    return a && rules == POPIN_RULES && a == g_settings.appear_dist && l == g_settings.load_dist ? 2 : 0;
}
extern "C" void launcher_popin_kick(void) {
    char tool[1100], fa[32], fl[32];
    if ((g_settings.appear_dist == 100 && g_settings.load_dist == 100) || g_root.empty() || !options_by_files() ||
        helper_busy(&g_popin_proc, g_popin_making == popin_choice())) return;
    std::string romfs = file_exists(g_root + "/romfs.bin") ? g_root + "/romfs.bin" : g_root + "/romfs";
    std::string data = romfs + (is_dir(romfs) ? "/arc/data.trpfs" : "");
    char src[96] = "", had[96] = "";
    struct stat sb;
    if (stat(data.c_str(), &sb)) return;
    snprintf(src, sizeof src, "%lld %lld %d+%d+%d", (long long)sb.st_size, (long long)sb.st_mtime, g_settings.appear_dist,
             g_settings.load_dist, POPIN_RULES);
    if (FILE *f = fopen("cache/popin.src", "rb")) { size_t n = fread(had, 1, sizeof had - 1, f); had[n] = 0; fclose(f); }
    if (!strcmp(src, had) && launcher_popin_state() == 2) return;
    if (!rt_resource("zaprompts/zaprompts" PLAT_EXE_SUFFIX, "build/helper/zaprompts/zaprompts" PLAT_EXE_SUFFIX, tool, sizeof tool))
        return;
    mkdir("cache", 0755);
    if (FILE *f = fopen("cache/popin.src", "wb")) fputs(src, f), fclose(f);
    snprintf(fa, sizeof fa, "%g", g_settings.appear_dist / 100.0), snprintf(fl, sizeof fl, "%g", g_settings.load_dist / 100.0);
    const char *argv[] = {tool, "--romfs", romfs.c_str(), "--popin", "cache/popin", "--appear", fa, "--load", fl, NULL};
    g_popin_proc = plat_spawn(argv, "cache/popin.log", false);
    g_popin_making = popin_choice();
    rt_launcher_log("[launcher] appear + loading distance %d+%d%%: %s\n", g_settings.appear_dist, g_settings.load_dist,
                    g_popin_proc ? "being made (cache/popin.log)" : "zaprompts didn't start");
}

// F1 > Content: cache/content made by zaprompts --content (tools/za/content_mod.py: the item, shop and evolution
// tables, a second or two) when a choice is on and none was made for this data and choice (cache/content.src).
// Log: cache/content.log.
extern "C" const char *content_want(void);  // (runtime/services/fs.c: "stones+tradeevo", "stones", "tradeevo" or "")
static PlatProc g_content_proc;
static std::string g_content_making;  // (the choice g_content_proc makes)
extern "C" int launcher_content_state(void) {  // 0 nothing to do / not made, 1 being made, 2 ready for the choice
    if (g_content_proc) {
        if (plat_proc_wait(g_content_proc, false) < 0) return 1;
        g_content_proc = 0;
    }
    unsigned long long made = 0;
    char what[32] = "";
    FILE *f = fopen("cache/content.new/.made", "rb");  // (made, not taken in yet: runtime/services/fs.c cache_take_new)
    if (!f) f = fopen("cache/content/.made", "rb");
    if (f) { if (fscanf(f, "%llu %31s", &made, what) != 2) what[0] = 0; fclose(f); }
    return *content_want() && !strcmp(what, content_want()) ? 2 : 0;
}
extern "C" void launcher_content_kick(void) {
    char tool[1100], what[32];
    if (!*content_want() || g_root.empty() || helper_busy(&g_content_proc, g_content_making == content_want())) return;
    std::string romfs = file_exists(g_root + "/romfs.bin") ? g_root + "/romfs.bin" : g_root + "/romfs";
    std::string data = romfs + (is_dir(romfs) ? "/arc/data.trpfs" : "");
    char src[96] = "", had[96] = "";
    struct stat sb;
    if (stat(data.c_str(), &sb)) return;
    // (r2: the tables gained Inkay's evolution (#349) - copies made before are made again)
    snprintf(src, sizeof src, "%lld %lld %s r2", (long long)sb.st_size, (long long)sb.st_mtime, content_want());
    if (FILE *f = fopen("cache/content.src", "rb")) { size_t n = fread(had, 1, sizeof had - 1, f); had[n] = 0; fclose(f); }
    if (!strcmp(src, had) && launcher_content_state() == 2) return;
    if (!rt_resource("zaprompts/zaprompts" PLAT_EXE_SUFFIX, "build/helper/zaprompts/zaprompts" PLAT_EXE_SUFFIX, tool, sizeof tool))
        return;
    mkdir("cache", 0755);
    if (FILE *f = fopen("cache/content.src", "wb")) fputs(src, f), fclose(f);
    snprintf(what, sizeof what, "%s", content_want());
    for (char *p = what; *p; p++) if (*p == '+') *p = ',';
    const char *argv[] = {tool, "--romfs", romfs.c_str(), "--content", "cache/content", "--content-what", what, NULL};
    g_content_proc = plat_spawn(argv, "cache/content.log", false);
    g_content_making = content_want();
    rt_launcher_log("[launcher] content (%s): %s\n", content_want(),
                    g_content_proc ? "being made (cache/content.log)" : "zaprompts didn't start");
}

// runtime/main.c, a set-up copy booting straight into the game: the icons made in the background if they never were,
// or were made for other bindings
extern "C" void launcher_prompts_kick(const char *root) {
    g_root = root;
    settings_load();  // (the bindings: the boot loads them later, runtime/main.c boot)
    xbox_layout_before_play();
    if (prompts_wanted()) make_prompts(false);
    launcher_maxlod_kick();
    launcher_drawdist_kick();
    launcher_popin_kick();
    launcher_content_kick();
    launcher_verify_kick();
}
// runtime/ui/controls_ui.mm, a binding changed (larecomp.ini saved): the icons made again for it, from the next start
extern "C" void launcher_prompts_refresh(void) {
    if (!g_root.empty() && prompts_wanted()) make_prompts(false);
}

// progress (the overlay's bar): the romfs copy, then the image build - each about the size of romfs/ (g_done, g_total)
// The bar: copying and the data image are the first tenth, building the game code (runtime/gamebuild.c) the rest
static unsigned long long g_phase_base;
static std::atomic<float> g_build_frac{-1};  // -1: not building
static std::atomic<bool> g_cancel_build{false};  // (the Play page's Cancel while compiling)
static std::atomic<bool> g_mods_only{false};     // (the game code is built: only code mods' libraries to compile)
static bool build_cancelled(void) { return g_cancel_build.load(); }
static bool g_skipped_nsp;
static bool g_copy_skipped;                  // (only the game code to build: the bar is all of that)
static void setup_progress(uint64_t done, uint64_t total) {
    g_done = g_phase_base + done;
    static uint64_t last;
    uint64_t now = SDL_GetTicks();
    if (g_headless && now - last >= 1000) {
        last = now;
        fprintf(stdout, "progress %.3f Copying game files\n", total ? 0.25 * (double)done / total : 0.0);
        fflush(stdout);
    }
}
static void build_progress(double f, const char *step) {
    if (g_headless) {
        fprintf(stdout, "progress %.3f %s\n", 0.25 + 0.7 * f, step);
        fflush(stdout);
    }
    g_build_frac = (float)f;
    static const char *last;
    if (step != last) last = step, set_job(step);
}
static float extract_progress(void) {
    unsigned long long t = g_total, d = g_done;
    float pre = g_import_mode ? 0.25f : 0.1f;  // (Z-A: reading the packages is a quarter of it)
    float b = g_build_frac, f = b >= 0 ? (g_copy_skipped ? b : pre + (1 - pre) * b) : t ? pre * (float)((double)d / (double)t) : 0;
    return f < 0 ? 0 : f > 0.99f ? 0.99f : f;
}

// Builds the game code from the copied files (a few minutes); false = failed (the job line says so)
static bool build_game_code(void) {
    int cores = SDL_GetNumLogicalCPUCores(), ram_gb = SDL_GetSystemRAM() / 1024;
    GameBuildOpts o = {build_progress, cores < ram_gb - 2 ? cores : ram_gb - 2 > 1 ? ram_gb - 2 : 1, build_cancelled};
    char why[512] = "";
    g_build_frac = 0;
    const bool built = gamelib_present(g_root.c_str());
    // only a code mod's library to build: the page says so. (Not when the game files were just read: adding the DLC keeps
    // the game code, and the page said "Getting the mod ready")
    g_mods_only = built && g_copy_skipped;
    bool ok = built || gamebuild_run(g_root.c_str(), &o, why, sizeof why);
    if (!ok) {
        rt_launcher_log("[launcher] game code: %s\n", why);
        if (g_cancel_build) set_job("Compilation cancelled. Completed files are kept.");
        else if (gamebuild_cfg_stopped())
            set_job("The game code didn't build", true,
                    "The tool that builds the game code was stopped by Windows security settings (Control Flow Guard). "
                    "If you changed Control flow guard in Exploit protection, set it back to the default and try again. "
                    "If it keeps happening, report it on GitHub.");
        else set_failure(FAIL_BUILD, gamebuild_killed() ? why : "");
        return false;
    }
    if (codemods_unbuilt(g_root.c_str())) {
        g_build_frac = 0;
        if (!codemods_build(g_root.c_str(), &o, why, sizeof why)) {
            rt_launcher_log("[launcher] mod code: %s\n", why);
            if (g_cancel_build) set_job("Compilation cancelled.");
            else {
                std::string mod = why, rest;
                size_t c = mod.find(": ");
                if (c != std::string::npos) rest = mod.substr(c + 2), mod = mod.substr(0, c);
                set_failure(FAIL_BUILD, mod + TR(": this mod's code didn't compile (", ": o código deste mod não compilou (") +
                                            rest + TR("). Turn its Code switch off on the Mods page to play without it.",
                                                      "). Desligue o botão Código dele na página Mods para jogar sem ele."));
            }
            return false;
        }
    }
    return true;
}

static void *extract_thread(void *) {
    std::string src;
    pthread_mutex_lock(&g_lock);
    src = g_src;
    pthread_mutex_unlock(&g_lock);
    g_done = 0, g_total = 0, g_phase_base = 0, g_build_frac = -1, g_copy_skipped = false, g_import_mode = false;
    g_fail = 0, g_fail_detail.clear();
    g_cancel_build = false, g_mods_only = false;
    std::string exefs, romfs;
    std::vector<std::string> pkgs;
    bool unusable = false;  // (game packages rather than its files)
    if (src.empty() && check_copied_files(g_root).empty()) {  // copied already (an update needs new game code)
        g_copy_skipped = true;
        if (!build_game_code()) goto done;
        goto check;
    }
    set_job("Looking for the game files...");
    g_skipped_nsp = false;
    find_game(src, 0, exefs, romfs, unusable);
    if ((exefs.empty() || romfs.empty()) && unusable) {  // packages: Pokémon Legends Z-A's (zaimport reads them)
        int compressed = 0;
        bool need_keys = false;
        find_packages(src, 0, pkgs, compressed, need_keys);
        if (pkgs.empty() && compressed) {
            set_failure(FAIL_UNUSABLE, TR("Your dump is compressed (.nsz / .xcz): decompress it to .nsp / .xci with "
                                          "NSZ first.", "O seu dump está comprimido (.nsz / .xcz): descomprima para .nsp / "
                                          ".xci com o NSZ antes."));
            goto done;
        }
        std::string bad, keys, title_keys, err;
        if (need_keys) {
            keys = find_keys(src, &bad);
            if (keys.empty()) {
                set_failure(FAIL_KEYS, bad.empty() ? "" : "\"" + bad + TR("\" isn't a prod.keys: it has no header_key line.",
                                                                           "\" não é um prod.keys: não tem a linha header_key."));
                goto done;
            }
            title_keys = find_title_keys(src, keys);
        }
        rt_launcher_log("[launcher] %zu package(s), keys %s, title keys %s\n", pkgs.size(), keys.c_str(),
                title_keys.empty() ? "-" : title_keys.c_str());
        stop_game_file_helpers();
        // (nothing removed here: zaimport takes the old files away once it knows the packages are good. Before, a folder with
        // only the DLC deleted the game and then said the base game is missing; and the compiled game code stays, which
        // build_game_code uses again when the game's version is the same - adding the DLC compiled everything again, #570)
        mkdir(g_root.c_str(), 0755);
        g_import_mode = true;
        set_job("Reading your game files...");
        if (!import_packages(pkgs, keys, title_keys, err)) {
            set_failure(err.find("base game") != std::string::npos || err.find("no game packages") != std::string::npos
                            ? FAIL_UNUSABLE : FAIL_IMPORT, err);
            goto done;
        }
        if (!build_id_ok(g_root + "/exefs/main")) { set_failure(FAIL_VERSION); goto done; }
        // (the packages are read: a failed compilation tried again, or a mod's code turned on, uses what is here, as below)
        pthread_mutex_lock(&g_lock);
        g_src.clear();
        pthread_mutex_unlock(&g_lock);
        if (!build_game_code()) goto done;
        goto check;
    }
    if (exefs.empty() || romfs.empty()) { set_failure(unusable ? FAIL_UNUSABLE : FAIL_NOT_FOUND); goto done; }
    if (!build_id_ok(exefs + "/main")) { set_failure(FAIL_VERSION); goto done; }
    {
        // (the picked folder can't be LAS Recomp's own copy: setting up again deletes that first)
        mkdir(g_root.c_str(), 0755);
        if (rt_path_within(exefs.c_str(), g_root.c_str())) {
            set_failure(FAIL_NOT_FOUND);
            goto done;
        }
        stop_game_file_helpers();
        // (an earlier or interrupted setup's; the compiled game code stays, as above)
        if (FILE *f = fopen((g_root + "/.incomplete").c_str(), "wb")) fclose(f);
        for (const char *old : {"exefs", "romfs", "romfs.bin", ".extract"}) rt_remove_game_file(g_root.c_str(), old);
        mkdir(g_root.c_str(), 0755);
        int compressed = 0;
        bool need_keys = false;
        find_packages(src, 0, pkgs, compressed, need_keys, &g_skipped_nsp);
        if (g_skipped_nsp) rt_launcher_log("[launcher] setup: exefs and romfs found, the .nsp files beside them not used\n");
        unsigned long long rbytes = romfs_dir_bytes(romfs.c_str());
        g_total = rbytes;
        set_job("Copying the game files...");
        if (!romfs_copy_tree(exefs.c_str(), (g_root + "/exefs").c_str(), NULL) ||
            !romfs_copy_tree(romfs.c_str(), (g_root + "/romfs").c_str(), setup_progress)) {
            set_failure(FAIL_COPY);
            goto done;
        }
        remove((g_root + "/.incomplete").c_str());
        g_phase_base = rbytes, g_done = rbytes;
        // (no data image: runtime/services/fs.c serves the copied romfs/ folder itself.) Retrying a cancelled
        // compilation then uses the copied files and their build cache.
        pthread_mutex_lock(&g_lock);
        g_src.clear();
        pthread_mutex_unlock(&g_lock);
        if (!build_game_code()) goto done;
    }
check:
    {
        std::string why = check_game_files(g_root);
        if (why.empty() && prompts_wanted()) {
            set_job("Drawing the button icons for your controller...");
            make_prompts(true);
        }
        if (why.empty()) set_job("Game files ready.");
        else set_failure(why.find("version") != std::string::npos ? FAIL_VERSION : FAIL_MISSING);
    }
done:
    pthread_mutex_lock(&g_lock);
    g_busy = false;
    pthread_mutex_unlock(&g_lock);
    return NULL;
}

static void prepare_shader_code(void);  // (the setup step's: after shader_code_kick)
#include "launcher_prepare.h"

// ------------------------------------------------------------------ folder dialog (SDL calls back on any thread)
static void SDLCALL picked(void *, const char *const *files, int) {
    if (!files || !files[0]) return;
    pthread_mutex_lock(&g_lock);
    g_src = files[0];
    pthread_mutex_unlock(&g_lock);
}

// ------------------------------------------------------------------ a save from the player's Switch (or another copy)
// The game's save is its own files, as JKSV backs them up on a modded Switch (SD card: JKSV/<game>/<user - date>/,
// holding "main") and as save/save_0/ holds them here (runtime/services/fs.c): copied over as they are. The picked
// folder may be that backup, or one above it (the game's JKSV folder: its newest backup). The current save is moved
// to save/backup-<date>/ first.
static std::string g_save_pick, g_save_msg;
static bool g_save_failed;

static void SDLCALL picked_save(void *, const char *const *files, int) {
    if (!files || !files[0]) return;
    pthread_mutex_lock(&g_lock);
    g_save_pick = files[0];
    pthread_mutex_unlock(&g_lock);
}

// the folder holding "main" (the newest one, a few levels down)
static void find_save(const std::string &dir, int depth, std::string &best, time_t &best_t) {
    struct stat st;
    if (stat((dir + "/main").c_str(), &st) == 0 && S_ISREG(st.st_mode) && (best.empty() || st.st_mtime > best_t))
        best = dir, best_t = st.st_mtime;
    if (depth >= 3) return;
    DIR *d = opendir(dir.c_str());
    if (!d) return;
    std::vector<std::string> sub;
    while (struct dirent *e = readdir(d)) {
        std::string n = e->d_name;
        if (n[0] != '.' && is_dir(dir + "/" + n)) sub.push_back(dir + "/" + n);
    }
    closedir(d);
    for (auto &s : sub) find_save(s, depth + 1, best, best_t);
}

// An archive's links and special files, removed right after it is opened (save/.import, mods/.install): tar refuses
// to write through a link by default, but a link left in the tree - "romfs -> /home/<you>", "a -> ..", a junction to
// C:\Users\<you> - would be followed afterwards by the copy below (another folder's files copied in, or no end to a
// loop) and by the game's own reads of a mod. Only plain files and folders are kept (plat_is_link: symlinks, devices
// and FIFOs on Linux / macOS; junctions and symlinks on Windows, whose tar makes them only with the rights to).
static void strip_links(const std::string &dir, int depth = 0) {
    if (depth > 32) return;
    DIR *d = opendir(dir.c_str());
    if (!d) return;
    std::vector<std::string> sub, links;
    while (struct dirent *e = readdir(d)) {
        std::string n = e->d_name;
        if (n == "." || n == "..") continue;
        std::string p = dir + "/" + n;
        if (plat_is_link(p.c_str())) links.push_back(p);
        else if (is_dir(p)) sub.push_back(p);
    }
    closedir(d);
    for (auto &p : links) {
        rt_launcher_log("[launcher] %s: not a plain file or folder (a link), removed\n", p.c_str());
        plat_remove_tree(p.c_str());  // (the link itself)
    }
    for (auto &s : sub) strip_links(s, depth + 1);
}

// plain copies (never links: the game writes its save in place, the backup it came from stays as it was)
// The profile's save folder (runtime/profiles.h): save_0 and its backups. LARECOMP_SAVE_DIR (an absolute path) too:
// the Saves page used to show save/ while the game played that one (#371).
static std::string save_root(void) { return rt_save_root(); }
static std::string save0(void) { return save_root() + "/save_0"; }
static std::string save_in_data(const std::string &rel) {  // (a log path for a tool: absolute)
    std::string r = save_root();
    bool abs = !r.empty() && (r[0] == '/' || r[0] == '\\' || (r.size() > 1 && r[1] == ':'));
    return (abs ? r : std::string(rt_data_root()) + "/" + r) + "/" + rel;
}
#ifdef __linux__
// ... as text for the player, whole: the settings give it from the data folder (Linux: ~/.local/share/zarecomp)
static std::string save_place(void) {
    std::string r = save_root();
    if (r[0] != '/') r = std::string(rt_data_root()) + "/" + r;
    const char *home = getenv("HOME");
    const size_t n = home ? strlen(home) : 0;
    return n > 1 && !r.compare(0, n, home) && r[n] == '/' ? "~" + r.substr(n) : r;
}
#endif
static void save_root_make(void) {
    std::string r = save_root();
    for (size_t i = 1; i < r.size(); i++)
        if (r[i] == '/' || r[i] == '\\') mkdir(r.substr(0, i).c_str(), 0755);
    mkdir(r.c_str(), 0755);
}
static std::string backup_name(void) {  // <save root>/backup-<date> (another one that second: -2, -3...)
    char name[64];
    time_t now = time(NULL);
    strftime(name, sizeof name, "/backup-%Y%m%d-%H%M%S", localtime(&now));
    std::string b = save_root() + name;
    for (int i = 2; file_exists(b); i++) b = save_root() + name + "-" + std::to_string(i);
    return b;
}
static bool copy_save_tree(const std::string &src, const std::string &dst, int depth = 0) {
    if (depth > 32) return false;  // (a folder linked into itself: stop instead of copying forever)
    mkdir(dst.c_str(), 0755);
    DIR *d = opendir(src.c_str());
    if (!d) return false;
    bool ok = true;
    while (struct dirent *e = readdir(d)) {
        std::string n = e->d_name;
        if (n == "." || n == "..") continue;
        std::string a = src + "/" + n, b = dst + "/" + n;
        if (plat_is_link(a.c_str())) continue;  // (a link inside the picked folder is skipped, not followed: strip_links)
        if (is_dir(a)) { ok &= copy_save_tree(a, b, depth + 1); continue; }
        FILE *in = fopen(a.c_str(), "rb"), *out = in ? fopen(b.c_str(), "wb") : NULL;
        if (in && out) {
            char buf[65536];
            size_t k;
            while ((k = fread(buf, 1, sizeof buf, in)) > 0) ok &= fwrite(buf, 1, k, out) == k;
        } else {
            ok = false;
        }
        if (in) fclose(in);
        if (out && fclose(out) != 0) ok = false;
    }
    closedir(d);
    return ok;
}

static std::string system_tar(void);
static bool run_tool(const std::vector<const char *> &args, const char *log);
static void import_save() {
    pthread_mutex_lock(&g_lock);
    std::string pick;
    pick.swap(g_save_pick);
    pthread_mutex_unlock(&g_lock);
    if (pick.empty()) return;
    g_save_failed = true;
    save_root_make();
    std::string tmp;
    if (!is_dir(pick)) {  // a file: a .zip of the save (JKSV can zip its backups), opened into save/.import
        tmp = save_root() + "/.import";
        plat_remove_tree(tmp.c_str());
        mkdir(tmp.c_str(), 0755);
        std::string tar = system_tar(), log = save_in_data(".import.log");
        if (!run_tool({tar.c_str(), "-x", "-f", pick.c_str(), "-C", tmp.c_str()}, log.c_str())) {
            plat_remove_tree(tmp.c_str());
            g_save_msg = TR("That file couldn't be opened: choose the save's folder, or a .zip of it.",
                            "Não deu para abrir esse arquivo: escolha a pasta do save, ou um .zip dela.");
            return;
        }
        remove(log.c_str());
        strip_links(tmp);
    }
    std::string from;
    time_t t = 0;
    find_save(tmp.empty() ? pick : tmp, 0, from, t);
    if (from.empty()) {
        if (!tmp.empty()) plat_remove_tree(tmp.c_str());
        g_save_msg = TR("No save found there (a folder with the file \"main\").",
                        "Nenhum save aí (uma pasta com o arquivo \"main\").");
        return;
    }
    std::string backup;
    if (is_dir(save0())) {
        backup = backup_name();
        if (rename(save0().c_str(), backup.c_str()) != 0) {
            if (!tmp.empty()) plat_remove_tree(tmp.c_str());
            g_save_msg = TR("The current save couldn't be moved aside: nothing changed.",
                            "Não deu para guardar o save atual: nada mudou.");
            return;
        }
    }
    bool ok = copy_save_tree(from, save0());
    if (!tmp.empty()) plat_remove_tree(tmp.c_str());
    if (!ok) {
        g_save_msg = std::string(TR("The save couldn't be copied.", "Não deu para copiar o save.")) +
                     (backup.empty() ? "" : std::string(TR(" Your previous save is in ", " O seu save anterior está em ")) + backup + ".");
        return;
    }
    rt_launcher_log("[launcher] save imported from %s%s%s\n", pick.c_str(), backup.empty() ? "" : ", previous one in ", backup.c_str());
    g_save_failed = false;
    g_save_msg = std::string(TR("Save imported.", "Save importado.")) +
                 (backup.empty() ? "" : std::string(TR(" Your previous save was kept as a backup.", " O seu save anterior virou um backup.")));
}

// ------------------------------------------------------------------ the user's own Nintendo fonts (not shipped)
// runtime/hle/pl.c loads fonts/ first, else a close substitute (Hiragino Sans). Import copies recognized files only.
static const char *FONT_STD[] = {"nintendo_udsg-r_std_003.bfttf", "nintendo_udsg-r_std_003.ttf",
                                 "nintendo_udsgr_std_003.ttf", "nintendo_udsgr_std_003.bfttf"};
static const char *FONT_EXT[] = {"nintendo_ext_003.bfttf", "nintendo_ext_003.ttf"};
// the console's other shared fonts, which pl.c also loads from fonts/: Chinese (Simplified, its Ext, Traditional) and
// Korean - a game played in those languages draws its text with them (#227)
static const char *FONT_CJK[] = {"nintendo_udsg-r_org_zh-cn_003.bfttf", "nintendo_udsg-r_org_zh-cn_003.ttf",
                                 "nintendo_udsg-r_ext_zh-cn_003.bfttf", "nintendo_udsg-r_ext_zh-cn_003.ttf",
                                 "nintendo_udjxh-db_zh-tw_003.bfttf",   "nintendo_udjxh-db_zh-tw_003.ttf",
                                 "nintendo_udsg-r_ko_003.bfttf",        "nintendo_udsg-r_ko_003.ttf"};
static bool font_known(const std::string &low) {
    for (auto n : FONT_STD) if (low == n) return true;
    for (auto n : FONT_EXT) if (low == n) return true;
    for (auto n : FONT_CJK) if (low == n) return true;
    return false;
}
static std::vector<std::string> g_font_picks;
static std::string g_font_msg;

static bool have_font(const char *const *names, int n) {
    for (int i = 0; i < n; i++)
        if (file_exists(std::string("fonts/") + names[i])) return true;
    return false;
}

static void SDLCALL picked_fonts(void *, const char *const *files, int) {
    if (!files) return;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; files[i]; i++) g_font_picks.push_back(files[i]);
    pthread_mutex_unlock(&g_lock);
}

static void import_fonts() {
    static bool test_once;  // LARECOMP_LAUNCHER_IMPORT_FONTS=<a file> (test): picked as the dialog would hand it
    if (!test_once && (test_once = true) && getenv("LARECOMP_LAUNCHER_IMPORT_FONTS")) {
        const char *one[] = {getenv("LARECOMP_LAUNCHER_IMPORT_FONTS"), NULL};
        picked_fonts(NULL, one, 0);
    }
    pthread_mutex_lock(&g_lock);
    std::vector<std::string> picks;
    picks.swap(g_font_picks);
    pthread_mutex_unlock(&g_lock);
    if (picks.empty()) return;
    mkdir("fonts", 0755);
    // Windows hands back paths with '\': the name is after the last of either (#227: every pick was "not recognized").
    // The other console fonts in a picked file's folder come along too - a firmware's Fonts folder is imported with
    // one pick, and a many-file pick the dialog cut short still gets them all.
    std::vector<std::string> todo;
    std::vector<std::string> names;  // (lower case, one copy each)
    int skipped = 0;
    auto take = [&](const std::string &src, bool picked) {
        size_t cut = src.find_last_of("/\\");
        std::string low = cut == std::string::npos ? src : src.substr(cut + 1);
        for (auto &c : low) c = (char)tolower((unsigned char)c);
        if (!font_known(low)) { skipped += picked; return; }
        if (std::find(names.begin(), names.end(), low) != names.end()) return;
        names.push_back(low), todo.push_back(src);
    };
    for (auto &src : picks) take(src, true);
    for (auto &src : picks) {
        size_t cut = src.find_last_of("/\\");
        if (cut == std::string::npos) continue;
        std::string dir = src.substr(0, cut);
        if (DIR *d = opendir(dir.c_str())) {
            while (struct dirent *e = readdir(d)) take(dir + "/" + e->d_name, false);
            closedir(d);
        }
    }
    int ok = 0;
    for (size_t k = 0; k < todo.size(); k++) {
        const std::string &src = todo[k], &low = names[k];
        FILE *in = fopen(src.c_str(), "rb"), *out = fopen(("fonts/" + low).c_str(), "wb");
        if (in && out) {
            char buf[65536];
            size_t n;
            bool whole = true;
            while ((n = fread(buf, 1, sizeof buf, in)) > 0) whole &= fwrite(buf, 1, n, out) == n;
            whole &= !ferror(in);
            whole &= fclose(out) == 0;
            out = NULL;
            if (whole) ok++;
            else remove(("fonts/" + low).c_str());  // (a full disk: half a font isn't one)
        }
        if (in) fclose(in);
        if (out) fclose(out);
    }
    g_font_msg = std::to_string(ok) + " font file(s) imported" + (skipped ? ", " + std::to_string(skipped) + " not recognized" : "") +
                 ". Used from the next game start.";
}

static void remove_fonts() {
    for (auto n : FONT_STD) unlink((std::string("fonts/") + n).c_str());
    for (auto n : FONT_EXT) unlink((std::string("fonts/") + n).c_str());
    for (auto n : FONT_CJK) unlink((std::string("fonts/") + n).c_str());
    g_font_msg = "Imported fonts removed: the substitute font is used.";
}

// ------------------------------------------------------------------ helpers for the Mods and Saves pages
// A system tool beside the OS: Windows 10+ ships bsdtar (libarchive: .zip, .rar, .7z) as System32\tar.exe; macOS's
// tar is bsdtar too; Linux: bsdtar when installed, else GNU tar (.tar archives only)
static std::string system_tar(void) {
#ifdef _WIN32
    const char *sr = getenv("SystemRoot");
    return std::string(sr ? sr : "C:\\Windows") + "\\System32\\tar.exe";
#else
    return file_exists("/usr/bin/bsdtar") ? "/usr/bin/bsdtar" : "/usr/bin/tar";
#endif
}
static bool run_tool(const std::vector<const char *> &args, const char *log) {
    std::vector<const char *> av = args;
    av.push_back(NULL);
    PlatProc p = plat_spawn(av.data(), log, false);
    return p && plat_proc_wait(p, true) == 0;
}
static std::string lower(std::string s) {
    for (auto &c : s) c = (char)tolower((unsigned char)c);
    return s;
}
static std::string base_name(const std::string &p) {
    std::string s = p;
    while (!s.empty() && (s.back() == '/' || s.back() == '\\')) s.pop_back();
    size_t k = s.find_last_of("/\\");
    return k == std::string::npos ? s : s.substr(k + 1);
}
static bool is_archive(const std::string &p) {
    std::string l = lower(p);
    for (const char *x : {".zip", ".rar", ".7z", ".tar", ".tar.gz", ".tgz"})
        if (l.size() > strlen(x) && !l.compare(l.size() - strlen(x), strlen(x), x)) return true;
    return false;
}
static std::string strip_archive_ext(std::string n) {
    std::string l = lower(n);
    for (const char *x : {".tar.gz", ".tgz", ".zip", ".rar", ".7z", ".tar"})
        if (l.size() > strlen(x) && !l.compare(l.size() - strlen(x), strlen(x), x)) return n.substr(0, n.size() - strlen(x));
    return n;
}
// a folder name that works on every OS: no separators or reserved characters, no trailing dots / spaces
static std::string safe_name(std::string n) {
    std::string o;
    for (char c : n) o += strchr("<>:\"/\\|?*", c) || (unsigned char)c < 32 ? '_' : c;
    while (!o.empty() && (o.back() == '.' || o.back() == ' ')) o.pop_back();
    while (!o.empty() && (o[0] == '.' || o[0] == '_' || o[0] == ' ')) o.erase(0, 1);  // (fs.c: those are off)
    return o.empty() ? "mod" : o;
}
static int count_files(const std::string &dir, int depth = 0) {
    if (depth > 12) return 0;
    DIR *d = opendir(dir.c_str());
    if (!d) return 0;
    int n = 0;
    while (struct dirent *e = readdir(d)) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        std::string p = dir + "/" + e->d_name;
        n += is_dir(p) ? count_files(p, depth + 1) : 1;
    }
    closedir(d);
    return n;
}
// newest file time and total size under dir
static void tree_stat(const std::string &dir, time_t &newest, unsigned long long &bytes, int depth = 0) {
    DIR *d = depth < 8 ? opendir(dir.c_str()) : NULL;
    if (!d) return;
    while (struct dirent *e = readdir(d)) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        std::string p = dir + "/" + e->d_name;
        struct stat st;
        if (stat(p.c_str(), &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) tree_stat(p, newest, bytes, depth + 1);
        else bytes += (unsigned long long)st.st_size, newest = st.st_mtime > newest ? st.st_mtime : newest;
    }
    closedir(d);
}
static std::string fmt_time(time_t t) {
    char b[64];
    strftime(b, sizeof b, g_pt ? "%d/%m/%Y, %H:%M" : "%Y-%m-%d, %H:%M", localtime(&t));
    return b;
}
static std::string fmt_size(unsigned long long n) {
    char b[32];
    if (n >= (1ull << 30)) snprintf(b, sizeof b, "%.1f GB", n / 1073741824.0);
    else if (n >= (1ull << 20)) snprintf(b, sizeof b, "%.1f MB", n / 1048576.0);
    else snprintf(b, sizeof b, "%llu KB", (n + 1023) / 1024);
    std::string s = b;
    if (g_pt) for (auto &c : s) if (c == '.') c = ',';
    return s;
}

// ------------------------------------------------------------------ mods (mods/<name>/romfs: runtime/services/fs.c)
// The list in the order fs.c layers them (settings mods_order, the rest by name: the first one wins where two replace
// the same file), each on unless it's in mods_off. Installed from a downloaded archive (.zip / .rar / .7z, by the
// system's tar) or a folder: the folder holding a romfs/ (or an arc/ - a romfs without its own folder) in it becomes
// mods/<name>/romfs. Mods of the game's code (exefs, IPS patches, cheats) are refused: this port has no such layer.
struct ModEntry { std::string name; bool on; int files; bool code, code_on; };  // (code: exefs - runtime/codemods.c)
static std::vector<ModEntry> g_mods;
static pthread_mutex_t g_mod_lock = PTHREAD_MUTEX_INITIALIZER;
static std::string g_mod_pick, g_mod_msg;  // a pick waiting to install; the last install's result
static std::string g_mod_installed;        // its folder name, for the UI thread to put first (g_mod_lock)
static bool g_mod_failed;
static std::atomic<bool> g_mod_busy{false}, g_mods_changed{true};

// mods/<name>'s romfs as fs.c finds it (mods/<name>/romfs, or the Switch / Ryujinx layout copied in by hand); "" if none
static std::string mod_romfs(const std::string &name) {
    char out[1100];
    return mod_romfs_dir(("mods/" + name).c_str(), out, sizeof out) ? out : "";
}

static void mods_reload(void) {
    std::vector<std::string> names;
    if (DIR *d = opendir("mods")) {
        while (struct dirent *e = readdir(d))
            if (e->d_name[0] != '.' && e->d_name[0] != '_' &&
                (!mod_romfs(e->d_name).empty() || mod_has_code((std::string("mods/") + e->d_name).c_str())))  // (any layout: fs.c)
                names.push_back(e->d_name);
        closedir(d);
    }
    std::sort(names.begin(), names.end());
    std::vector<std::string> ordered;
    for (const char *p = g_settings.mods_order; *p;) {  // (listed ones that still exist, in their order)
        const char *bar = strchr(p, '|');
        std::string n(p, bar ? (size_t)(bar - p) : strlen(p));
        if (std::find(names.begin(), names.end(), n) != names.end() &&
            std::find(ordered.begin(), ordered.end(), n) == ordered.end())
            ordered.push_back(n);
        if (!bar) break;
        p = bar + 1;
    }
    for (auto &n : names)
        if (std::find(ordered.begin(), ordered.end(), n) == ordered.end()) ordered.push_back(n);
    g_mods.clear();
    for (auto &n : ordered) {
        std::string romfs = mod_romfs(n);
        g_mods.push_back({n, !settings_list_has(g_settings.mods_off, n.c_str()), romfs.empty() ? 0 : count_files(romfs),
                          mod_has_code(("mods/" + n).c_str()), settings_list_has(g_settings.mods_code_on, n.c_str())});
    }
}
// (a code mod turned on or off: its .pchtxt patches are part of the game code's id - gamelib_full_id - so whether the
// game code is built is asked again, and the Play page offers the rebuild)
static std::atomic<bool> g_recheck_game{false};
static void mods_store(void) {
    g_recheck_game = true;
    std::string order, off, code;
    for (auto &m : g_mods) {
        order += (order.empty() ? "" : "|") + m.name;
        if (!m.on) off += (off.empty() ? "" : "|") + m.name;
        if (m.code && m.code_on) code += (code.empty() ? "" : "|") + m.name;
    }
    snprintf(g_settings.mods_order, sizeof g_settings.mods_order, "%s", order.c_str());
    snprintf(g_settings.mods_off, sizeof g_settings.mods_off, "%s", off.c_str());
    snprintf(g_settings.mods_code_on, sizeof g_settings.mods_code_on, "%s", code.c_str());
    settings_save();
}

// the mod's romfs inside dir (a few levels down): a folder named romfs, or one holding arc/ (Pokémon Z-A's packs).
// loose: one holding any of the game's folders (mods for the PC's mod managers come without a romfs folder), asked when
// there is no romfs. exefs: a folder named exefs was seen (a code mod).
static std::string find_mod_romfs(const std::string &dir, int depth, bool &exefs, bool loose = false) {
    if (depth > 5) return "";
    if (loose ? mod_holds_game_files(dir.c_str()) : is_dir(dir + "/arc")) return dir;
    DIR *d = opendir(dir.c_str());
    if (!d) return "";
    std::vector<std::string> sub;
    while (struct dirent *e = readdir(d)) {
        std::string n = e->d_name;
        if (n == "." || n == ".." || n == "__MACOSX" || (loose && mod_skip_folder(n.c_str())) || !is_dir(dir + "/" + n)) continue;
        if (lower(n) == "romfs") { closedir(d); return dir + "/" + n; }
        if (lower(n) == "exefs") exefs = true;
        sub.push_back(dir + "/" + n);
    }
    closedir(d);
    std::sort(sub.begin(), sub.end());
    for (auto &s : sub) {
        std::string r = find_mod_romfs(s, depth + 1, exefs, loose);
        if (!r.empty()) return r;
    }
    return "";
}

static void *mod_install_thread(void *) {
    pthread_mutex_lock(&g_mod_lock);
    std::string pick;
    pick.swap(g_mod_pick);
    pthread_mutex_unlock(&g_mod_lock);
    std::string msg;
    bool ok = false;
    mkdir("mods", 0755);
    const std::string tmp = "mods/.install";  // (fs.c skips '.' folders)
    plat_remove_tree(tmp.c_str());
    std::string base = pick, name = safe_name(strip_archive_ext(base_name(pick)));
    bool archive = !is_dir(pick);
    if (archive) {
        mkdir(tmp.c_str(), 0755);
        std::string tar = system_tar(), log = std::string(rt_data_root()) + "/mods/.install.log";
        if (!run_tool({tar.c_str(), "-x", "-f", pick.c_str(), "-C", tmp.c_str()}, log.c_str())) {
            msg = TR("That file couldn't be opened (a .zip, .rar or .7z is expected).",
                     "Não deu para abrir esse arquivo (precisa ser .zip, .rar ou .7z).");
            goto done;
        }
        remove(log.c_str());
        strip_links(tmp);
        plat_remove_tree((tmp + "/__MACOSX").c_str());  // (a zip made on a Mac: a second tree of "._" files)
        base = tmp;
    }
    {
        bool exefs_seen = false;
        std::string romfs = find_mod_romfs(base, 0, exefs_seen);
        const bool loose = romfs.empty();
        char ex[1100];
        if (loose && mod_has_code(base.c_str()) && mod_exefs_dir(base.c_str(), ex, sizeof ex)) {  // (a code mod: beside its exefs only)
            const std::string beside = std::string(ex).substr(0, std::string(ex).find_last_of('/'));
            if (mod_holds_game_files(beside.c_str())) romfs = beside;
        } else if (loose) romfs = find_mod_romfs(base, 0, exefs_seen, true);
        // its code (exefs: subsdk programs, .pchtxt patches - runtime/codemods.c): next to its romfs, else at the
        // places fs.c looks (a code-only mod); kept, off until turned on on this page
        std::string parent = romfs.empty() || (archive && romfs == base && !loose) ? "" : loose ? romfs : romfs.substr(0, romfs.find_last_of('/')), exefs;
        if (!parent.empty() && mod_has_code(parent.c_str()) && mod_exefs_dir(parent.c_str(), ex, sizeof ex)) exefs = ex;
        if (exefs.empty() && mod_has_code(base.c_str()) && mod_exefs_dir(base.c_str(), ex, sizeof ex)) exefs = ex;
        if (romfs.empty() && exefs.empty()) {
            msg = exefs_seen ? TR("Its exefs folder has no code ZA Recomp runs (a subsdk program or a .pchtxt patch).",
                                  "A pasta exefs dele não tem código que o ZA Recomp rode (um programa subsdk ou um patch .pchtxt).")
                             : TR("None of the game's folders in it: this doesn't look like a mod of the game's files.",
                                  "Não tem nenhuma pasta do jogo: não parece um mod dos arquivos do jogo.");
            goto done;
        }
        // the mod's name: the folder around its romfs or exefs (as mods come: "<Name>/romfs"; loose: "<Name>/world"), else
        // the file / folder name
        std::string around = romfs.empty() ? exefs : romfs, up = loose && !romfs.empty() ? romfs : around.substr(0, around.find_last_of('/'));
        if (base_name(around) != base_name(base) && up != base && up.size() > base.size() &&
            lower(base_name(up)) != "0100f43008c44000")  // (the Switch layout's title id folder: the archive's name instead)
            name = safe_name(base_name(up));
        std::string dst = "mods/" + name;
        for (int i = 2; file_exists(dst); i++) dst = "mods/" + name + " (" + std::to_string(i) + ")";
        name = dst.substr(5);
        mkdir(dst.c_str(), 0755);
        ok = true;
        const bool within = !exefs.empty() && !romfs.empty() && exefs.compare(0, romfs.size() + 1, romfs + "/") == 0;
        for (int i = 0; i < 2 && ok; i++) {  // (a loose mod's exefs lies in the folder that becomes its romfs: it goes first)
            const bool code = (i == 0) == within;
            const std::string &from = code ? exefs : romfs, to = dst + (code ? "/exefs" : "/romfs");
            if (!from.empty()) ok = archive ? plat_rename(from.c_str(), to.c_str()) == 0 : copy_save_tree(from, to);
        }
        if (within && !archive) plat_remove_tree((dst + "/romfs" + exefs.substr(romfs.size())).c_str());  // (copied with it)
        if (!ok) {
            plat_remove_tree(dst.c_str());
            msg = TR("The mod couldn't be copied into the mods folder (disk full?).",
                     "Não deu para copiar o mod para a pasta de mods (disco cheio?).");
            goto done;
        }
        msg = std::string(TR("Installed: ", "Instalado: ")) + name +
              (exefs.empty() ? "" : TR(" (its code is off: turn it on in the list)", " (o código dele está desligado: ligue na lista)"));
        rt_launcher_log("[launcher] mod installed: %s -> %s%s\n", pick.c_str(), dst.c_str(), exefs.empty() ? "" : " (with code)");
    }
done:
    if (archive) plat_remove_tree(tmp.c_str());
    if (!ok) rt_launcher_log("[launcher] mod install from %s: %s\n", pick.c_str(), msg.c_str());
    pthread_mutex_lock(&g_mod_lock);
    g_mod_msg = msg, g_mod_failed = !ok;
    if (ok) g_mod_installed = name;
    pthread_mutex_unlock(&g_mod_lock);
    g_mods_changed = true;
    g_mod_busy = false;
    return NULL;
}
static void mod_install(const std::string &path) {
    if (path.empty() || g_mod_busy.exchange(true)) return;
    pthread_mutex_lock(&g_mod_lock);
    g_mod_pick = path, g_mod_msg = TR("Installing...", "Instalando...");
    g_mod_failed = false;
    pthread_mutex_unlock(&g_mod_lock);
    pthread_t t;
    if (pthread_create(&t, NULL, mod_install_thread, NULL) == 0) pthread_detach(t);
    else g_mod_busy = false;
}
static void SDLCALL picked_mod(void *, const char *const *files, int) {
    if (files && files[0]) mod_install(files[0]);
}

// ------------------------------------------------------------------ saves (save/save_0, its backups beside it)
struct SaveBackup { std::string dir; time_t when; };
static std::vector<SaveBackup> g_backups;
static time_t g_save_time;
static unsigned long long g_save_bytes;
static bool g_save_scanned;
static std::string g_export_pick;

static void saves_scan(void) {
    g_save_time = 0, g_save_bytes = 0;
    // (the save the game plays: the profile's, or LARECOMP_SAVE_DIR - as runtime/services/fs.c and party_load)
    std::string s0 = save0();
    if (is_dir(s0)) tree_stat(s0, g_save_time, g_save_bytes);
    g_backups.clear();
    if (DIR *d = opendir(save_root().c_str())) {
        while (struct dirent *e = readdir(d)) {
            int Y, M, D, h, m, sec;
            if (sscanf(e->d_name, "backup-%4d%2d%2d-%2d%2d%2d", &Y, &M, &D, &h, &m, &sec) != 6) continue;
            struct tm tm = {};
            tm.tm_year = Y - 1900, tm.tm_mon = M - 1, tm.tm_mday = D, tm.tm_hour = h, tm.tm_min = m, tm.tm_sec = sec;
            tm.tm_isdst = -1;
            g_backups.push_back({save_root() + "/" + e->d_name, mktime(&tm)});
        }
        closedir(d);
    }
    std::sort(g_backups.begin(), g_backups.end(), [](const SaveBackup &a, const SaveBackup &b) { return a.when > b.when; });
    g_save_scanned = true;
}
// the current save moved aside as a dated backup ("" when there was none; false: it couldn't be)
static bool save_set_aside(std::string &backup) {
    backup.clear();
    if (!is_dir(save0())) return true;
    backup = backup_name();
    return rename(save0().c_str(), backup.c_str()) == 0;
}
// a copy of the current save as a dated backup, the save itself left in place ("" when there was none; false: it
// couldn't be copied) - before installing another version (upd_thread)
static bool save_backup_copy(const char *why, std::string &backup) {
    backup.clear();
    if (!is_dir(save0())) return true;
    backup = backup_name();
    bool ok = copy_save_tree(save0(), backup);
    rt_launcher_log("[launcher] save %s %s (%s)\n", ok ? "backed up to" : "NOT backed up to", backup.c_str(), why);
    g_save_scanned = false;  // (the Saves page lists it)
    return ok;
}
static void save_restore(const std::string &dir) {
    std::string backup;
    g_save_failed = true;
    if (!save_set_aside(backup)) { g_save_msg = TR("The current save couldn't be moved aside: nothing changed.",
                                                   "Não deu para guardar o save atual: nada mudou."); return; }
    if (!copy_save_tree(dir, save0())) {
        g_save_msg = TR("The backup couldn't be copied.", "Não deu para copiar o backup.");
        return;
    }
    rt_launcher_log("[launcher] save restored from %s%s%s\n", dir.c_str(), backup.empty() ? "" : ", previous one in ",
            backup.c_str());
    g_save_failed = false;
    g_save_msg = TR("Backup restored. The save it replaced is now a backup too.",
                    "Backup restaurado. O save que estava antes também virou backup.");
}
// For good: the current save (its backups stay), or one backup. Renamed first: a delete cut off halfway leaves no save that
// looks whole
static void save_delete(const std::string &dir, bool backup) {
    std::string gone;
    for (int i = 1; i < 10; i++) {  // (one still there: another program has a file in it open)
        gone = save_root() + "/.deleted" + (i > 1 ? "-" + std::to_string(i) : "");
        plat_remove_tree(gone.c_str());
        struct stat st;
        if (stat(gone.c_str(), &st) != 0) break;
    }
    const bool moved = rename(dir.c_str(), gone.c_str()) == 0, ok = moved && plat_remove_tree(gone.c_str());
    rt_launcher_log("[launcher] %s deleted: %s (%s)\n", backup ? "backup" : "save", dir.c_str(), ok ? "ok" : moved ? "files left in .deleted" : "failed");
    g_save_failed = !moved, g_save_scanned = false;
    g_save_msg = !moved ? TR("It couldn't be deleted: nothing changed.", "Não deu para apagar: nada mudou.")
               : backup ? TR("Backup deleted.", "Backup apagado.")
                        : TR("Save deleted. Its backups are still here.", "Save apagado. Os backups dele continuam aqui.");
}
// The question before it: No has the cursor. when: the backup's date (NULL: the current save)
static void delete_question(const char *id, const std::string &dir, const char *when, float s) {
    const bool backup = when != NULL;
    if (!begin_question(id, s)) return;
    ImGui::PushTextWrapPos(0);
    if (backup) ImGui::Text(TR("Delete the backup from %s?", "Apagar o backup de %s?"), when);
    else ImGui::TextUnformatted(TR("Delete the current save?", "Apagar o save atual?"));
    ImGui::TextDisabled("%s", backup ? TR("It is deleted for good. Your current save and the other backups stay.",
                                          "Ele é apagado para sempre. O save atual e os outros backups ficam.")
                                     : TR("It is deleted for good, and the game starts from the beginning. Your backups stay.",
                                          "Ele é apagado para sempre, e o jogo começa do início. Seus backups ficam."));
    ImGui::PopTextWrapPos();
    ImGui::Dummy(ImVec2(0, 10 * s));
    if (ImGui::Button(TR("Yes, delete", "Sim, apagar"), ImVec2(220 * s, 44 * s))) save_delete(dir, backup), ImGui::CloseCurrentPopup();
    ImGui::SameLine();
    if (question_no(TR("No", "Não"), 220, s)) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}
static void SDLCALL picked_export(void *, const char *const *files, int) {
    if (!files || !files[0]) return;
    pthread_mutex_lock(&g_lock);
    g_export_pick = files[0];
    pthread_mutex_unlock(&g_lock);
}
static void save_export(void) {
    pthread_mutex_lock(&g_lock);
    std::string out;
    out.swap(g_export_pick);
    pthread_mutex_unlock(&g_lock);
    if (out.empty()) return;
    if (lower(out).size() < 4 || lower(out).compare(lower(out).size() - 4, 4, ".zip")) out += ".zip";
    std::string tar = system_tar(), log = save_in_data(".export.log"), root = save_root();
    remove(out.c_str());
    // -a: the archive type from the name (.zip)
    bool ok = run_tool({tar.c_str(), "-a", "-c", "-f", out.c_str(), "-C", root.c_str(), "save_0"}, log.c_str());
    if (ok) remove(log.c_str());
    g_save_failed = !ok;
    g_save_msg = ok ? std::string(TR("Save exported to ", "Save exportado para ")) + out
                    : std::string(TR("The save couldn't be exported (", "Não deu para exportar o save (o motivo está em ")) +
                          root + TR("/.export.log says why).", "/.export.log).");
    rt_launcher_log("[launcher] save export to %s: %s\n", out.c_str(), ok ? "ok" : "failed");
}

// ------------------------------------------------------------------ screen
// ZA Recomp's start screen (2026-10-27, its own look - not LAS Recomp's): a top bar (logo, version, the pages Play,
// Mods, Saves, Settings and About, PT | EN), the page under it over a night city of our own (drawn here: nothing of
// the game's), a status bar at the bottom. Layout in 1280 x 720 units scaled to the window's height.
static ImFont *g_font_title, *g_font_menu, *g_font_small;  // (the in-game menu's tabs and the first-play questions)
static ImFont *F_BODY, *F_SMALL, *F_LABEL, *F_H2, *F_H1, *F_BTN;  // the start screen's own sizes
static float g_fb = 1;  // pixel size per unit of a font's nominal size (Baloo 2 runs small: 1.5)
static float g_s = 1;   // window pixels per layout unit
static ImVec2 g_o;      // the window's top left
static float W_ = 1280, H_ = 720;  // the window in layout units
extern "C" bool am_wants_handheld(void);  // runtime/services/am.c
extern "C" int g_start_screen;  // runtime/hle/warp.c: the start screen is up (no game loaded: don't read its memory)
void menu_tabs_draw(float scale, ImFont *font, ImFont *font_big, bool in_game, void (*prelaunch)(float));  // menu.mm
float menu_page_scale(float w, float h);
void menu_tabs_focus(bool first_tab);
bool menu_tabs_left_up(void);  // Up was pressed on the tab bar
extern bool g_in_launcher;
extern int g_tab_request_ext;
extern "C" void menu_apply_window_requests(void *sdl_window), menu_fullscreen_play(void);
// The Randomizer tab's Play / Play Now on the start screen (rando_tab.mm, Link's Awakening): start with that seed
static bool g_play_pending;
extern "C" void launcher_play_seed(const char *seed) {
    snprintf(g_settings.rando_seed, sizeof g_settings.rando_seed, "%s", seed ? seed : "");
    g_play_pending = true;
}

static const ImU32 C_TEXT = IM_COL32(238, 243, 246, 255), C_SOFT = IM_COL32(194, 209, 219, 255),
                   C_MUTED = IM_COL32(159, 179, 194, 255), C_GOLD = IM_COL32(242, 181, 68, 255),
                   C_GOLD_HI = IM_COL32(255, 215, 122, 255), C_TEAL = IM_COL32(63, 208, 201, 255),
                   C_GREEN = IM_COL32(74, 208, 138, 255), C_RED = IM_COL32(255, 138, 112, 255),
                   C_INK = IM_COL32(27, 20, 5, 255), C_PANEL = IM_COL32(8, 19, 31, 218),
                   C_LINE = IM_COL32(255, 255, 255, 28), C_GLASS = IM_COL32(255, 255, 255, 16);

static ImVec2 P(float x, float y) { return ImVec2(g_o.x + x * g_s, g_o.y + y * g_s); }
// the last item is hovered, or has the keyboard / controller cursor while that cursor shows (not the focus a mouse
// user never sees)
static bool item_hot(void) { return ImGui::IsItemHovered() || (ImGui::IsItemFocused() && GImGui->NavCursorVisible); }
static ImVec2 S(float w, float h) { return ImVec2(w * g_s, h * g_s); }
// text of `size` units (the design's px at 720p); wrap: units, 0 = one line. Returns its size in units.
static ImVec2 text_size(ImFont *f, float size, const char *t, float wrap = 0) {
    ImVec2 v = f->CalcTextSizeA(size * g_fb * g_s, FLT_MAX, wrap * g_s, t);
    return ImVec2(v.x / g_s, v.y / g_s);
}
// Text that isn't ours (a Pokémon's name, a mod's, a folder) can hold characters the fonts were built without: they
// showed as "?" (#595). They are kept here, and the fonts are built again with them before the next frame
// (launcher_run). True while the text waits for that.
static std::set<ImWchar> g_more_glyphs;
static bool g_more_new;  // (some the fonts weren't built with yet)
static bool glyphs_needed(ImFont *f, const char *t) {
    bool lacks = false;
    for (const char *end = t + strlen(t); t < end;) {
        if ((unsigned char)*t < 0xC4) { t++; continue; }  // (up to U+00FF: in every font)
        unsigned c = 0;
        t += ImTextCharFromUtf8(&c, t, end);
        if (c <= 0xFF || c == IM_UNICODE_CODEPOINT_INVALID || f->FindGlyphNoFallback((ImWchar)c)) continue;
        lacks = true;
        // (each one once: a character no font here has stays a "?". The limit keeps the fonts' picture small)
        if (g_more_glyphs.size() < 1000 && g_more_glyphs.insert((ImWchar)c).second) g_more_new = true;
    }
    return lacks && g_more_new;
}
static ImVec2 text(ImDrawList *dl, ImFont *f, float size, float x, float y, ImU32 col, const char *t, float wrap = 0) {
    if (!glyphs_needed(f, t)) dl->AddText(f, size * g_fb * g_s, P(x, y), col, t, NULL, wrap * g_s);
    return text_size(f, size, t, wrap);
}
static void panel(ImDrawList *dl, float x, float y, float w, float h, ImU32 fill = C_PANEL, ImU32 border = C_LINE,
                  float r = 18) {
    dl->AddRectFilled(P(x, y), P(x + w, y + h), fill, r * g_s);
    if (border) dl->AddRect(P(x, y), P(x + w, y + h), border, r * g_s, 0, 1.2f * g_s);
}

// line icons, drawn (the fonts have none): size = the box's side in units, centred on cx, cy
enum Icon { IC_NONE, IC_PLAY, IC_FOLDER, IC_UP_ARROW, IC_DOWN_ARROW, IC_CHECK, IC_CHEV_UP, IC_CHEV_DOWN, IC_TRASH,
            IC_LAYERS, IC_SAVE, IC_RESTORE, IC_GLOBE, IC_PERSON, IC_DISPLAY };
static void icon(ImDrawList *dl, int k, float cx, float cy, float size, ImU32 col) {
    float u = size / 24, t = 2.0f * u * g_s;
    auto Q = [&](float x, float y) { return P(cx + (x - 12) * u, cy + (y - 12) * u); };
    auto L = [&](float x0, float y0, float x1, float y1) { dl->AddLine(Q(x0, y0), Q(x1, y1), col, t); };
    switch (k) {
    case IC_PLAY: dl->AddTriangleFilled(Q(7, 4), Q(20, 12), Q(7, 20), col); break;
    case IC_FOLDER: {
        ImVec2 p[] = {Q(3, 6), Q(9, 6), Q(11, 8), Q(21, 8), Q(21, 19), Q(3, 19)};
        dl->AddPolyline(p, 6, col, ImDrawFlags_Closed, t);
        break;
    }
    case IC_UP_ARROW: L(12, 16, 12, 4), L(7, 9, 12, 4), L(17, 9, 12, 4), L(4, 20, 20, 20); break;
    case IC_DOWN_ARROW: L(12, 4, 12, 16), L(7, 11, 12, 16), L(17, 11, 12, 16), L(4, 20, 20, 20); break;
    case IC_CHECK: L(5, 12, 10, 17), L(10, 17, 19, 7); break;
    case IC_CHEV_UP: L(6, 15, 12, 9), L(12, 9, 18, 15); break;
    case IC_CHEV_DOWN: L(6, 9, 12, 15), L(12, 15, 18, 9); break;
    case IC_TRASH: L(4, 7, 20, 7), L(9, 7, 9, 4), L(9, 4, 15, 4), L(15, 4, 15, 7), L(6, 7, 7, 20), L(7, 20, 17, 20),
                   L(17, 20, 18, 7); break;
    case IC_LAYERS: {
        ImVec2 a[] = {Q(12, 3), Q(21, 8), Q(12, 13), Q(3, 8)};
        dl->AddPolyline(a, 4, col, ImDrawFlags_Closed, t);
        L(3, 13, 12, 18), L(12, 18, 21, 13);
        break;
    }
    case IC_SAVE: {
        ImVec2 a[] = {Q(5, 3), Q(16, 3), Q(19, 6), Q(19, 21), Q(5, 21)};
        dl->AddPolyline(a, 5, col, ImDrawFlags_Closed, t);
        L(8, 3, 8, 9), L(8, 9, 16, 9), L(16, 9, 16, 3);
        break;
    }
    case IC_RESTORE:
        dl->PathArcTo(Q(12, 12), 8 * u * g_s, 3.14159f * 1.15f, 3.14159f * 2.95f, 20);
        dl->PathStroke(col, 0, t);
        L(4, 4, 4, 8), L(4, 8, 8, 8);
        break;
    case IC_GLOBE:
        dl->AddCircle(Q(12, 12), 9 * u * g_s, col, 24, t);
        dl->AddEllipse(Q(12, 12), ImVec2(4 * u * g_s, 9 * u * g_s), col, 0, 24, t);
        L(3, 12, 21, 12);
        break;
    case IC_PERSON:  // (a head and shoulders: the profile)
        dl->AddCircle(Q(12, 8), 4 * u * g_s, col, 20, t);
        dl->PathArcTo(Q(12, 21), 8 * u * g_s, 3.14159f, 3.14159f * 2, 20);
        dl->PathStroke(col, 0, t);
        break;
    case IC_DISPLAY:  // (a screen on its foot: the picture settings)
        dl->AddRect(Q(3, 4), Q(21, 16), col, 2 * u * g_s, 0, t);
        L(12, 16, 12, 20), L(8, 20, 16, 20);
        break;
    }
}
// the project's mark: a hexagon with a Z (drawn: no image file)
static void logo(ImDrawList *dl, float x, float y, float size) {
    float u = size / 30;
    auto Q = [&](float a, float b) { return P(x + a * u, y + b * u); };
    ImVec2 hex[] = {Q(15, 2), Q(26, 8.5f), Q(26, 21.5f), Q(15, 28), Q(4, 21.5f), Q(4, 8.5f)};
    dl->AddPolyline(hex, 6, C_GOLD, ImDrawFlags_Closed, 2 * u * g_s);
    ImVec2 z[] = {Q(10.5f, 10.5f), Q(19.5f, 10.5f), Q(10.5f, 19.5f), Q(19.5f, 19.5f)};
    dl->AddPolyline(z, 4, C_TEXT, 0, 2.4f * u * g_s);
}

// A button. kind: primary (gold), secondary (glass), ghost (text), tab. w <= 0: as wide as its text. True when pressed.
enum { BTN_PRIMARY, BTN_SECONDARY, BTN_GHOST, BTN_DANGER };
static bool button(const char *id, const char *label, float x, float y, float w, float h, int kind, bool enabled = true,
                   int ic = IC_NONE, ImFont *f = NULL, float fs = 15, bool default_focus = false) {
    if (!f) f = F_LABEL;
    float isz = fs * 1.15f, pad = h * 0.42f, tw = text_size(f, fs, label).x, gap = ic && *label ? isz * 0.55f : 0;
    if (w <= 0) w = tw + 2 * pad + (ic ? isz + gap : 0);
    ImGui::SetCursorScreenPos(P(x, y));
    ImGui::BeginDisabled(!enabled);
    bool pressed = ui_invisible_button(id, S(w, h), ImGuiButtonFlags_EnableNav);
    if (default_focus) ImGui::SetItemDefaultFocus();
    bool hot = enabled && item_hot();
    ImGui::EndDisabled();
    if (hot && ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    float r = fminf(14, h * 0.3f);
    ImU32 fg = C_TEXT;
    if (!enabled && kind == BTN_GHOST) {
        fg = IM_COL32(159, 179, 194, 70);  // (an arrow with nowhere to go: just faded)
    } else if (!enabled) {
        dl->AddRectFilled(P(x, y), P(x + w, y + h), IM_COL32(255, 255, 255, 14), r * g_s);
        dl->AddRect(P(x, y), P(x + w, y + h), IM_COL32(255, 255, 255, 30), r * g_s, 0, 1.2f * g_s);
        fg = C_MUTED;
    } else if (kind == BTN_PRIMARY) {
        dl->AddRectFilled(P(x, y + 4), P(x + w, y + h + 6), IM_COL32(242, 181, 68, hot ? 70 : 40), r * g_s);  // (glow)
        dl->AddRectFilled(P(x, y), P(x + w, y + h), hot ? IM_COL32(255, 206, 102, 255) : C_GOLD, r * g_s);
        dl->AddRectFilled(P(x + 2, y + 2), P(x + w - 2, y + h * 0.48f), IM_COL32(255, 255, 255, hot ? 46 : 30), r * g_s,
                          ImDrawFlags_RoundCornersTop);
        fg = C_INK;
    } else if (kind == BTN_SECONDARY || kind == BTN_DANGER) {
        dl->AddRectFilled(P(x, y), P(x + w, y + h), hot ? IM_COL32(255, 255, 255, 34) : C_GLASS, r * g_s);
        dl->AddRect(P(x, y), P(x + w, y + h), kind == BTN_DANGER ? IM_COL32(255, 138, 112, hot ? 200 : 120)
                                              : IM_COL32(255, 255, 255, hot ? 90 : 42), r * g_s, 0, 1.2f * g_s);
        if (kind == BTN_DANGER) fg = C_RED;
    } else {
        if (hot) dl->AddRectFilled(P(x, y), P(x + w, y + h), IM_COL32(255, 255, 255, 22), r * g_s);
        fg = hot ? C_TEXT : C_SOFT;
    }
    float cx = x + (w - tw - (ic ? isz + gap : 0)) / 2, th = text_size(f, fs, label).y;
    if (ic) icon(dl, ic, cx + isz / 2, y + h / 2, isz, fg), cx += isz + gap;
    text(dl, f, fs, cx, y + (h - th) / 2, fg, label);
    return pressed;
}
// an on / off switch (a button: A / click flips it)
static bool toggle(const char *id, bool *v, float x, float y) {
    float w = 54, h = 30;
    ImGui::SetCursorScreenPos(P(x, y));
    bool pressed = ui_invisible_button(id, S(w, h), ImGuiButtonFlags_EnableNav);
    bool hot = item_hot();
    if (pressed) *v = !*v;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(P(x, y), P(x + w, y + h), *v ? IM_COL32(63, 191, 127, 255) : IM_COL32(255, 255, 255, hot ? 70 : 46),
                      h / 2 * g_s);
    float kx = *v ? x + w - h / 2 : x + h / 2;
    dl->AddCircleFilled(P(kx, y + h / 2), (h / 2 - 3) * g_s, *v ? IM_COL32(255, 255, 255, 255) : C_SOFT);
    return pressed;
}

// ---- the background: a night city of our own (sky, aurora, crescent moon, a tower with golden rings, lit windows),
// drawn to cover the window (a 1280 x 720 picture, cropped to the window's shape)
static void draw_art(ImDrawList *dl, ImVec2 o, ImVec2 ds) {
    float k = fmaxf(ds.x / 1280, ds.y / 720);
    ImVec2 off(o.x + (ds.x - 1280 * k) / 2, o.y + (ds.y - 720 * k) / 2);
    auto A = [&](float x, float y) { return ImVec2(off.x + x * k, off.y + y * k); };
    auto band = [&](float y0, float y1, ImU32 a, ImU32 b) { dl->AddRectFilledMultiColor(A(0, y0), A(1280, y1), a, a, b, b); };
    band(0, 360, IM_COL32(5, 11, 23, 255), IM_COL32(11, 36, 54, 255));
    band(360, 590, IM_COL32(11, 36, 54, 255), IM_COL32(23, 68, 81, 255));
    band(590, 720, IM_COL32(23, 68, 81, 255), IM_COL32(42, 90, 92, 255));
    for (int i = 0; i < 18; i++)  // (a soft teal aurora up left: stacked translucent discs)
        dl->AddCircleFilled(A(320, 150), (640 - i * 34) * k, IM_COL32(63, 208, 201, 3), 64);
    static const float stars[][4] = {{64, 48, 1.2f, .8f}, {142, 110, .9f, .6f}, {230, 36, 1.4f, .9f}, {318, 88, .8f, .5f},
                                     {402, 22, 1.1f, .7f}, {470, 140, .9f, .5f}, {556, 64, 1.3f, .8f}, {640, 30, .8f, .6f},
                                     {712, 118, 1, .6f}, {790, 52, 1.4f, .9f}, {860, 96, .9f, .5f}, {934, 28, 1.1f, .7f},
                                     {1180, 60, 1.2f, .8f}, {1240, 132, .9f, .6f}, {1112, 210, .8f, .5f}, {96, 190, 1, .5f},
                                     {276, 226, .8f, .4f}, {602, 198, .9f, .4f}, {760, 250, .8f, .4f}, {1004, 170, 1, .5f}};
    float tw = (float)ImGui::GetTime();
    for (int i = 0; i < 20; i++) {  // (a slow twinkle)
        float a = stars[i][3] * (0.75f + 0.25f * sinf(tw * 1.3f + i * 1.7f));
        dl->AddCircleFilled(A(stars[i][0], stars[i][1]), stars[i][2] * k * 1.2f, IM_COL32(223, 234, 240, (int)(a * 255)));
    }
    dl->AddCircleFilled(A(1060, 132), 38 * k, IM_COL32(244, 230, 191, 235), 48);  // crescent moon
    dl->AddCircleFilled(A(1076, 120), 35 * k, IM_COL32(7, 19, 34, 255), 48);
    dl->AddRectFilledMultiColor(A(874, 150), A(886, 670), IM_COL32(242, 181, 68, 0), IM_COL32(242, 181, 68, 0),
                                IM_COL32(242, 181, 68, 60), IM_COL32(242, 181, 68, 60));  // the tower's light beam
    static const short far_[][3] = {{0, 40, 452}, {40, 80, 420}, {80, 150, 462}, {150, 175, 404}, {175, 190, 382},
                                    {190, 230, 404}, {230, 300, 470}, {300, 360, 432}, {360, 400, 410}, {400, 470, 482},
                                    {470, 520, 396}, {520, 600, 440}, {600, 650, 416}, {650, 720, 470}, {720, 790, 432},
                                    {790, 830, 406}, {830, 960, 462}, {960, 1000, 420}, {1000, 1070, 446},
                                    {1070, 1110, 402}, {1110, 1180, 432}, {1180, 1240, 456}, {1240, 1280, 426}};
    for (auto &b : far_) dl->AddRectFilled(A(b[0], b[2]), A(b[1], 720), IM_COL32(17, 48, 63, 255));
    for (int i = 0; i < 16; i++)  // a warm glow over the city, low right
        dl->AddCircleFilled(A(896, 640), (560 - i * 32) * k, IM_COL32(242, 181, 68, 5), 64);
    ImVec2 tower[] = {A(866, 660), A(866, 340), A(872, 312), A(876, 236), A(880, 150), A(884, 236), A(888, 312),
                      A(894, 340), A(894, 660)};
    dl->AddConcavePolyFilled(tower, 9, IM_COL32(10, 31, 45, 255));
    float ring_a = 0.75f + 0.25f * sinf(tw * 0.9f);
    dl->AddEllipse(A(880, 300), ImVec2(30 * k, 6 * k), IM_COL32(242, 181, 68, (int)(215 * ring_a)), 0, 40, 2 * k);
    dl->AddEllipse(A(880, 356), ImVec2(40 * k, 8 * k), IM_COL32(242, 181, 68, (int)(150 * ring_a)), 0, 40, 2 * k);
    dl->AddEllipse(A(880, 420), ImVec2(50 * k, 10 * k), IM_COL32(242, 181, 68, (int)(100 * ring_a)), 0, 48, 2 * k);
    dl->AddCircleFilled(A(880, 152), 4 * k, IM_COL32(255, 215, 122, 255));
    static const short mid[][3] = {{0, 90, 520}, {95, 60, 470}, {160, 110, 545}, {275, 70, 500}, {340, 120, 560},
                                   {465, 55, 455}, {525, 95, 530}, {625, 80, 495}, {710, 130, 560}, {935, 70, 480},
                                   {1010, 110, 540}, {1125, 60, 465}, {1190, 90, 515}};
    for (auto &b : mid) dl->AddRectFilled(A(b[0], b[2]), A(b[0] + b[1], 720), IM_COL32(10, 29, 43, 255));
    static const short win[][3] = {{16, 540, 8}, {40, 540, 4}, {64, 560, 7}, {108, 490, 9}, {130, 510, 5}, {108, 530, 6},
                                   {180, 565, 7}, {214, 565, 4}, {246, 585, 8}, {290, 520, 6}, {320, 540, 9},
                                   {360, 580, 5}, {400, 580, 8}, {436, 600, 6}, {478, 475, 9}, {500, 500, 6},
                                   {478, 525, 4}, {545, 550, 7}, {580, 570, 9}, {640, 515, 5}, {672, 535, 8},
                                   {640, 555, 7}, {730, 580, 6}, {770, 580, 9}, {810, 600, 5}, {950, 500, 8},
                                   {980, 520, 6}, {1030, 560, 9}, {1066, 580, 5}, {1096, 560, 7}, {1140, 485, 6},
                                   {1164, 505, 9}, {1206, 535, 7}, {1244, 555, 5}};
    for (auto &w : win) dl->AddRectFilled(A(w[0], w[1]), A(w[0] + 5, w[1] + 7), IM_COL32(242, 199, 102, w[2] * 26));
    static const short near_[][3] = {{0, 120, 640}, {120, 210, 615}, {210, 330, 650}, {330, 470, 625}, {470, 600, 660},
                                     {600, 760, 630}, {760, 900, 655}, {900, 1050, 620}, {1050, 1160, 645},
                                     {1160, 1280, 610}};
    for (auto &b : near_) dl->AddRectFilled(A(b[0], b[2]), A(b[1], 720), IM_COL32(4, 13, 22, 255));
    for (int i = 0; i < 11; i++)
        dl->AddCircleFilled(A(60 + i * 120.0f, i & 1 ? 696 : 690), 2 * k, IM_COL32(242, 181, 68, i & 1 ? 150 : 180));
}

// ---- first PLAY ever: the aspect ratio question, then how to open the in-game menu
static bool g_tip_test;  // (LARECOMP_LAUNCHER_SHOT=<frame>:tip / :aspect)
static bool g_video_test;  // (LARECOMP_LAUNCHER_SHOT=<frame>:video - the recommended video settings question)
static bool begin_question(const char *id, float s) {
    ImVec2 ds = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowPos(ImVec2(ds.x * 0.5f, ds.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(fminf(ds.x * 0.8f, 760 * s), 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(36 * s, 28 * s));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 16 * s);
    ImGui::PushStyleColor(ImGuiCol_PopupBg, ImVec4(0.03f, 0.07f, 0.12f, 0.97f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.95f, 0.71f, 0.27f, 0.5f));
    bool open = ImGui::BeginPopupModal(id, NULL, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                       ImGuiWindowFlags_NoMove | ImGuiWindowFlags_AlwaysAutoResize);
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(2);
    if (open) ImGui::SetWindowFontScale(1.25f);
    return open;
}
// A question's No / Cancel, also for B and Esc: the cursor starts on it (ImGui's own choice was the first button, the one
// that deletes; it makes that choice in the window's first frames)
static bool question_no(const char *label, float w, float s) {
    const bool pressed = ImGui::Button(label, ImVec2(w * s, 44 * s));
    static int frames;
    if (ImGui::IsWindowAppearing()) frames = 0;
    if (frames < 3) {
        frames++;
        ImGui::SetFocusID(ImGui::GetItemID(), ImGui::GetCurrentWindow());
        ImGui::SetNavCursorVisible(true);
    }
    return pressed || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false);
}
#include "launcher_hdpack.h"  // (Video > the HD texture pack: hdpack_rows, hdp_frame)
static bool aspect_prompt(float s) {
    bool done = false;
    if (begin_question("##aspect", s)) {
        ImGui::PushTextWrapPos(0);
        ImGui::TextUnformatted(TR("How would you like to play?", "Como você quer jogar?"));
        ImGui::Spacing();
        ImGui::TextDisabled("%s", TR("You can change this any time in Settings.", "Dá para mudar isso quando quiser em Configurações."));
        ImGui::PopTextWrapPos();
        ImGui::Dummy(ImVec2(0, 14 * s));
        float bw = 300 * s, gap = 20 * s;
        ImGui::SetCursorPosX((ImGui::GetWindowWidth() - 2 * bw - gap) * 0.5f);
        int pick = -1;
        ImGui::SetItemDefaultFocus();
        if (ImGui::Button(TR("Authentic 16:9", "16:9 original"), ImVec2(bw, 44 * s))) pick = ASPECT_ORIGINAL;
        ImGui::SameLine(0, gap);
        if (ImGui::Button(TR("Auto (fill the screen)", "Automática (tela toda)"), ImVec2(bw, 44 * s))) pick = ASPECT_AUTO;
        if (pick >= 0) {
            settings_aspect_set(pick);
            g_settings.aspect_asked = true;
            settings_save();
            ImGui::CloseCurrentPopup();
            done = true;
        }
        ImGui::EndPopup();
    }
    return done;
}
// ---- first PLAY with a settings file from before the recommendation: offer this PC's video settings (video_recommend.mm).
// Either answer is kept (video_recommended = done): asked once.
static bool game_any_rate(void) { return game_version(g_root) == "2.0.2"; }  // (older ones have 30 and 60 FPS)
static bool menu_tip(float s) {
    bool go = false;
    if (begin_question("##menutip", s)) {
        // the controller's home button first (what players reach for: the PS button on a DualSense), the combo second
        static const char *const home_en[] = {N_("Home button"), N_("Xbox button"), N_("PlayStation button")};  // (bind_label_family)
        static const char *const home_pt[] = {"botão Home", "botão Xbox", "botão PlayStation"};
        static const char *const pad[] = {"Minus + Plus", "View + Menu", "Create + Options"};
        int fam = bind_label_family() % 3;
        ImGui::PushTextWrapPos(0);
        ImGui::TextUnformatted(TR("ZA Recomp has its own menu for settings: F1 (or Minus+Plus on a controller).",
                                  "O ZA Recomp tem um menu próprio de configurações: F1 (ou Menos+Mais no controle)."));
        ImGui::Spacing();
        if (g_pt) ImGui::Text("Abra no jogo com F1 ou Esc, ou no controle com o %s (ou %s juntos).", home_pt[fam], pad[fam]);
        else ImGui::Text(TRD(N_("Open it in game with F1 or Esc, or on a controller with the %s (or %s together).")), TRD(home_en[fam]), pad[fam]);
        ImGui::PopTextWrapPos();
        ImGui::Dummy(ImVec2(0, 14 * s));
        ImGui::SetCursorPosX((ImGui::GetWindowWidth() - 180 * s) * 0.5f);
        ImGui::SetItemDefaultFocus();
        // (not the press that opened it, on PLAY or in the question before: it closed the note unseen)
        const bool key = !ImGui::IsWindowAppearing() &&
                         (ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceDown, false));
        if (ImGui::Button("OK", ImVec2(180 * s, 44 * s)) || key) {
            g_settings.menu_tip_seen = true;
            settings_save();
            ImGui::CloseCurrentPopup();
            go = true;
        }
        ImGui::EndPopup();
    }
    return go;
}

// Controllers, as in the in-game menu (runtime/ui/menu.mm): read straight from SDL, confirm / back as the Controls
// tab's Confirm button says (pad_nav.h: the game's layout, or the controller's convention); d-pad / left stick move;
// L / R change pages. (ImGui's own SDL gamepad handling is switched off.)
static void launcher_pad_open_all(void) {
    int n = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&n);
    for (int i = 0; ids && i < n; i++) SDL_OpenGamepad(ids[i]);
    SDL_free(ids);
    bind_pad_first_start();  // (a pad already there at a first start: #241)
}
// true when the event was a controller event (handled here)
static bool launcher_pad_event(const SDL_Event &e) {
    ImGuiIO &io = ImGui::GetIO();
    switch (e.type) {
    case SDL_EVENT_GAMEPAD_ADDED:
        SDL_OpenGamepad(e.gdevice.which);
        io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
        bind_pad_first_start();  // (#241)
        return true;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN: case SDL_EVENT_GAMEPAD_BUTTON_UP: {
        const bool click = e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN, active = ui_pad_pointer_active();
        static bool clicked;  // (the right stick pressed: the pointer's click)
        ui_pad_pointer_event(&e);
        if (e.gbutton.button == SDL_GAMEPAD_BUTTON_RIGHT_STICK && (click ? active : clicked)) {
            io.AddMouseButtonEvent(0, clicked = click);
            return true;
        }
        ImGuiKey k = ui_pad_key(e.gbutton.which, e.gbutton.button, e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN);
        if (k != ImGuiKey_None) io.AddKeyEvent(k, e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN);
        return true;
    }
    case SDL_EVENT_GAMEPAD_AXIS_MOTION: {
        if (ui_pad_pointer_event(&e)) return true;
        float v = e.gaxis.value / 32767.0f;
        // the left stick also works as the d-pad (ImGui moves between items with the d-pad only): pressed past half
        // way, released under 0.3
        if (e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTX || e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTY) {
            static bool held[4];  // left, right, up, down
            bool x = e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTX;
            int neg = x ? 0 : 2, pos = neg + 1;
            const ImGuiKey keys[4] = {ImGuiKey_GamepadDpadLeft, ImGuiKey_GamepadDpadRight, ImGuiKey_GamepadDpadUp,
                                      ImGuiKey_GamepadDpadDown};
            for (int i : {neg, pos}) {
                float m = i == neg ? -v : v;
                bool now = held[i] ? m > 0.3f : m > 0.5f;
                if (now != held[i]) { held[i] = now; io.AddKeyEvent(keys[i], now); }
            }
        }
        if (e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTX) {
            io.AddKeyAnalogEvent(ImGuiKey_GamepadLStickLeft, v < -0.3f, v < -0.3f ? -v : 0);
            io.AddKeyAnalogEvent(ImGuiKey_GamepadLStickRight, v > 0.3f, v > 0.3f ? v : 0);
        } else if (e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTY) {
            io.AddKeyAnalogEvent(ImGuiKey_GamepadLStickUp, v < -0.3f, v < -0.3f ? -v : 0);
            io.AddKeyAnalogEvent(ImGuiKey_GamepadLStickDown, v > 0.3f, v > 0.3f ? v : 0);
        }
        return true;
    }
    default: return false;
    }
}

// Open a folder in Finder / Explorer (relative paths are in the data root, the working directory)
static void reveal_folder(const std::string &dir) {
    std::string path = dir;
    bool abs = !path.empty() && (path[0] == '/' || path[0] == '\\' || (path.size() > 1 && path[1] == ':'));
    if (!abs) path = std::string(rt_data_root()) + "/" + path;
    std::string url = "file://";
    if (path[0] != '/') url += "/";  // (Windows: file:///C:/...)
    for (char ch : path) {
        if (ch == '\\') ch = '/';
        if (ch == ' ') url += "%20";
        else if (ch == '%') url += "%25";
        else if (ch == '#') url += "%23";
        else url += ch;
    }
    SDL_OpenURL(url.c_str());
}

// Settings' first tab, on the start screen only: the set-up game files (size, delete) and the player's own Switch
// fonts (import / back to the substitute)
static SDL_Window *g_launcher_win;
static bool g_files_deleted;  // set here: the start screen goes back to setting the game files up
// ---- a bug recording was packed (runtime/bugrec.c writes bug-reports/new.txt at the window's close or, after a crash,
// at this start): where its zip is, once
static std::string g_bug_zip;
static bool g_bug_looked;  // (bug-reports/new.txt read on this visit to the start screen)
static void bugreport_prompt(float s) {
    if (!begin_question("##bugreport", s)) return;
    ImGui::PushTextWrapPos(0);
    ImGui::Text(TR("Bug report saved: %s", "Relatório salvo: %s"), g_bug_zip.c_str());
    ImGui::Spacing();
    ImGui::TextDisabled("%s", TR("Attach it to your GitHub issue.", "Anexe na sua issue do GitHub."));
    ImGui::PopTextWrapPos();
    ImGui::Dummy(ImVec2(0, 14 * s));
    if (ImGui::Button(TR("Open the folder", "Abrir a pasta"), ImVec2(300 * s, 44 * s)))
        reveal_folder(std::string(rt_data_root()) + "/bug-reports");
    ImGui::SameLine(0, 20 * s);
    ImGui::SetItemDefaultFocus();
    if (ImGui::Button("OK", ImVec2(300 * s, 44 * s)) || ImGui::IsKeyPressed(ImGuiKey_Escape, false) ||
        ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false))
        ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

static void prelaunch_tab(float sc) {
    const ImVec4 gold(0.95f, 0.71f, 0.27f, 1);
    auto heading = [&](const char *t) {
        ImGui::PushFont(g_font_menu);
        ImGui::TextColored(gold, "%s", t);
        ImGui::PopFont();
        ImGui::Separator();
        ImGui::Spacing();
    };
    // "Record for a bug report" (runtime/bugrec.c): this Play only - the save copied, what is pressed and the pacing
    // recorded, packed into bug-reports/<time>.zip at the window's close. Only the first Play of a run of ZA Recomp
    // (bugrec_can_start): the recorder and the clock read their settings once, so a later Play couldn't be replayed.
    heading(TR("Bug report", "Relatar um bug"));
    bool can = bugrec_can_start();
    if (!can) ImGui::BeginDisabled();
    ImGui::Checkbox(TR("Record for a bug report", "Gravar para relatar um bug"), &g_bugrec_want);
    if (!can) ImGui::EndDisabled();
    ImGui::PushTextWrapPos(0);
    ImGui::TextDisabled("%s", !can ? TR("The game already ran once: restart ZA Recomp to record.", "O jogo já rodou uma vez: reinicie o ZA Recomp para gravar.")
        : TR("Records this session so the developers can replay it: a copy of your save (with your trainer name), your "
             "settings and what you press. Keep it short: start, show the bug (press F8), close the game. The zip goes "
             "in the bug-reports folder.",
             "Grava esta sessão para os desenvolvedores reproduzirem: uma cópia do seu save (com seu nome de treinador), "
             "suas configurações e o que você aperta. Seja breve: comece, mostre o bug (aperte F8), feche o jogo. O zip "
             "vai para a pasta bug-reports."));
    ImGui::PopTextWrapPos();
    ImGui::Spacing();
    ImGui::Spacing();
    heading(TR("Game files", "Arquivos do jogo"));
    static double gb = -1;
    if (gb < 0) gb = rt_game_files_size(g_root.c_str()) / 1e9;
    if (ImGui::Button(TR("Open the folder", "Abrir a pasta"))) reveal_folder(g_root);
    ImGui::SameLine();
    static bool shot_del = getenv("LARECOMP_LAUNCHER_SHOT") && strstr(getenv("LARECOMP_LAUNCHER_SHOT"), ":askdelete");
    if (ImGui::Button(TR("Delete game files", "Apagar arquivos do jogo")) || shot_del)
        ImGui::OpenPopup("##delfiles"), shot_del = false;  // (test: :askdelete)
    if (ImGui::BeginPopupModal("##delfiles", NULL, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar)) {
        ImGui::PushFont(g_font_menu);
        ImGui::TextColored(ImVec4(1, 0.72f, 0.4f, 1), "%s", TR("Are you sure?", "Tem certeza?"));
        ImGui::PopFont();
        ImGui::Text(TR("This deletes ZA Recomp's copy of the game files (%.1f GB).",
                       "Isso apaga a cópia dos arquivos do jogo do ZA Recomp (%.1f GB)."), gb);
        ImGui::TextDisabled("%s", TR("Saves, mods and settings are kept. Your own game files aren't touched.",
                                     "Saves, mods e configurações ficam. Os seus próprios arquivos do jogo não são tocados."));
        if (rt_dev_mode()) {  // (a source checkout: the files are the project's own extracted/)
            bool abs = !g_root.empty() && (g_root[0] == '/' || (g_root.size() > 1 && g_root[1] == ':'));
            std::string where = abs ? g_root : std::string(rt_data_root()) + "/" + g_root;
            ImGui::TextColored(ImVec4(1, 0.5f, 0.4f, 1), "Dev checkout: this is %s", where.c_str());
        }
        ImGui::Spacing();
        if (ImGui::Button(TR("Delete", "Apagar"), ImVec2(220 * sc, 0))) {
            stop_game_file_helpers();
            bool ok = rt_remove_game_files(g_root.c_str());  // (runtime/paths.c: only what the extraction made)
            set_job(ok ? "Game files deleted." : "Could not delete the game files (not in ZA Recomp's data folder?).", !ok);
            g_files_deleted = true, gb = -1;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        ImGui::SetItemDefaultFocus();
        if (ImGui::Button(TR("Cancel", "Cancelar"), ImVec2(220 * sc, 0)) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) ||
            ImGui::IsKeyPressed(ImGuiKey_Escape, false))
            ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
    ImGui::Spacing();
    ImGui::Spacing();
    heading(TR("Game font", "Fonte do jogo"));
    import_fonts();
    bool fs = have_font(FONT_STD, 4), fe = have_font(FONT_EXT, 2);
    ImGui::Text(TR("Text: %s    Button icons: %s", "Texto: %s    Ícones dos botões: %s"),
                fs ? TR("Nintendo font (imported)", "fonte da Nintendo (importada)") : TR("substitute", "substituta"),
                fe ? TR("imported", "importados") : TR("substitute", "substitutos"));
    ImGui::PushTextWrapPos(0);
    ImGui::TextDisabled("%s", TR("Fonts aren't included. For the original look, import your own copies of: "
                                 "nintendo_udsg-r_std_003.bfttf (text) and nintendo_ext_003.bfttf (button icons). "
                                 ".ttf versions with the same names work too.",
                                 "As fontes não vêm junto. Para o visual original, importe as suas próprias cópias de: "
                                 "nintendo_udsg-r_std_003.bfttf (texto) e nintendo_ext_003.bfttf (ícones dos botões). "
                                 "Versões .ttf com os mesmos nomes também servem."));
    ImGui::PopTextWrapPos();
    if (!g_font_msg.empty()) ImGui::Text("%s", g_font_msg.c_str());
    static const SDL_DialogFileFilter font_f[] = {{"Switch fonts", "bfttf;ttf"}};
    if (ImGui::Button(TR("Import fonts", "Importar fontes"))) SDL_ShowOpenFileDialog(picked_fonts, NULL, g_launcher_win, font_f, 1, NULL, true);
    if (fs || fe) {
        ImGui::SameLine();
        if (ImGui::Button(TR("Use substitute font", "Usar fonte substituta"))) remove_fonts();
    }
}

// ---- the pages
enum Tab { TAB_PLAY, TAB_MODS, TAB_SAVES, TAB_SETTINGS, TAB_ABOUT, N_TABS };
static int g_tab = TAB_PLAY;
static bool g_changing_folder;  // Play page: "Change game folder" pressed on a set-up copy
static bool g_focus_play;       // put the controller's cursor on PLAY (opening, back from a page)

// a status line's kind for the bottom bar
struct Status { ImU32 dot; std::string text; };

static void page_title(ImDrawList *dl, float x, float y, const char *kicker, const char *title) {
    if (kicker && *kicker) text(dl, F_SMALL, 13, x, y, C_TEAL, kicker), y += 24;
    text(dl, F_H1, 46, x, y, C_TEXT, title);
}

// chips under the Play page's title: version, mods on, the save's date
static float chip(ImDrawList *dl, float x, float y, int ic, const std::string &t, ImU32 accent = 0) {
    float tw = text_size(F_BODY, 14, t.c_str()).x, w = tw + 30 + 22, h = 34;
    dl->AddRectFilled(P(x, y), P(x + w, y + h), IM_COL32(255, 255, 255, 18), h / 2 * g_s);
    dl->AddRect(P(x, y), P(x + w, y + h), accent ? accent : IM_COL32(255, 255, 255, 32), h / 2 * g_s, 0, 1.2f * g_s);
    if (ic == IC_NONE && accent) {  // (a warning: "!" in a ring)
        dl->AddCircle(P(x + 22, y + h / 2), 7.5f * g_s, accent, 0, 1.6f * g_s);
        dl->AddLine(P(x + 22, y + h / 2 - 4), P(x + 22, y + h / 2 + 1), accent, 1.8f * g_s);
        dl->AddCircleFilled(P(x + 22, y + h / 2 + 4), 1.1f * g_s, accent);
    } else
        icon(dl, ic, x + 22, y + h / 2, 16, accent ? accent : C_TEAL);
    text(dl, F_BODY, 14, x + 36, y + (h - text_size(F_BODY, 14, t.c_str()).y) / 2, C_TEXT, t.c_str());
    return w;
}

// The same as a button, for the picture settings. 0: it doesn't fit before `right`, so it isn't there
static bool chip_button(const char *id, float x, float y, float right, int ic, const std::string &t) {
    const float w = text_size(F_BODY, 14, t.c_str()).x + 30 + 22, h = 34;
    if (x + w > right) return false;
    ImGui::SetCursorScreenPos(P(x, y));
    const bool pressed = ui_invisible_button(id, S(w, h), ImGuiButtonFlags_EnableNav), hot = item_hot();
    if (hot && ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    chip(dl, x, y, ic, t, 0);
    if (hot) dl->AddRectFilled(P(x, y), P(x + w, y + h), IM_COL32(255, 255, 255, 26), h / 2 * g_s);
    return pressed;
}
// The picture settings in short: "4K, DLSS Performance, 165 FPS". Native has a size only in full screen: in a window it is
// the window's
static std::string video_summary(bool any_rate) {
    const VideoChoice c = settings_video_now(any_rate);
    const int mode = g_settings.res_mode;  // (c.size says Dynamic in its place)
    int lines = video_size_lines(mode, video_drawn_whole(c.up, c.share));
    // (Output resolution x Render scale, in lines where the size is known: in a window Native is the window's)
    int w = g_video_rec.w, h = g_video_rec.h, bw, bh;
    const bool known = settings_native(&w, &h) || g_video_rec.known;
    const bool small = known && settings_res_box(w, h, &bw, &bh);
    if (!lines && known && (small || g_settings.fullscreen)) lines = (small ? bh : h) * settings_render_pct(mode) / 100;
    std::string size = lines ? lines == 2160 ? "4K" : lines == 4320 ? "8K" : std::to_string(lines) + "p"
                     : mode == RES_MATCH ? TR("Native", "Nativa") : settings_res_name(mode);
    if (g_settings.up_dynamic && c.share) size += TR(", Dynamic", ", Dinâmica");
    return size + (c.up ? ", " + video_up_text(c.up, c.share) : "") + ", " +
           (c.fps >= 1000 ? TR("no FPS limit", "sem limite de FPS") : video_fps_text(c.fps));
}

// The Settings page opened on one of its tabs (menu.mm tabs_body's ids; -1: Files), the cursor on that tab. The tab is
// chosen from the page's second frame on, so the cursor waits for it
static int g_focus_page;
static void open_settings(int id) {
    g_tab = TAB_SETTINGS, g_focus_page = 3;
    if (id >= 0) g_tab_request_ext = id;
}

static int mods_on_count(void) {
    int n = 0;
    for (auto &m : g_mods) n += m.on;
    return n;
}

// ------------------------------------------------------------------ "Your team" (the Play page, from the player's save)
// The party read straight out of save/save_0/main (read only), re-implemented from the format as PKHeX documents it:
// the file XORed with a 0x7F-byte pad (its last 32 bytes a SHA-256, not checked), then blocks of u32 key + type
// (+ size) + data, each XORed by a xorshift32 stream seeded by its key. The party is block 0x3AA1A9AD: 6 slots of
// 0x1E0, each a Gen 8 Pokémon (0x148 bytes LCG-encrypted from the encryption constant and shuffled in 4 blocks of
// 0x50, then the party stats, level at 0x148).
struct PartyMon { int species, form, level; bool egg, shiny; std::string name; };
static std::vector<PartyMon> g_party;
static time_t g_party_time = -1;  // (the save's time it was read for: read again when saves_scan sees a new one)

struct SaveXs {  // the blocks' xorshift32 stream: bytes LSB first, the state advanced popcount(key) times first
    uint32_t s;
    int c = 0;
    static uint32_t adv(uint32_t s) { s ^= s << 2; s ^= s >> 15; s ^= s << 13; return s; }
    explicit SaveXs(uint32_t key) : s(key) { for (int i = __builtin_popcount(key); i > 0; i--) s = adv(s); }
    uint8_t next(void) {
        uint8_t r = (uint8_t)(s >> (c * 8));
        if (c == 3) s = adv(s), c = 0;
        else c++;
        return r;
    }
    uint32_t next32(void) { uint32_t v = next(); v |= next() << 8; v |= next() << 16; return v | (uint32_t)next() << 24; }
};

static uint32_t rd32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

static bool party_block(std::vector<uint8_t> &p, std::vector<uint8_t> &out) {
    static const uint8_t pad[0x7F] = {
        0xA0, 0x92, 0xD1, 0x06, 0x07, 0xDB, 0x32, 0xA1, 0xAE, 0x01, 0xF5, 0xC5, 0x1E, 0x84, 0x4F, 0xE3, 0x53, 0xCA, 0x37,
        0xF4, 0xA7, 0xB0, 0x4D, 0xA0, 0x18, 0xB7, 0xC2, 0x97, 0xDA, 0x5F, 0x53, 0x2B, 0x75, 0xFA, 0x48, 0x16, 0xF8, 0xD4,
        0x8A, 0x6F, 0x61, 0x05, 0xF4, 0xE2, 0xFD, 0x04, 0xB5, 0xA3, 0x0F, 0xFC, 0x44, 0x92, 0xCB, 0x32, 0xE6, 0x1B, 0xB9,
        0xB1, 0x2E, 0x01, 0xB0, 0x56, 0x53, 0x36, 0xD2, 0xD1, 0x50, 0x3D, 0xDE, 0x5B, 0x2E, 0x0E, 0x52, 0xFD, 0xDF, 0x2F,
        0x7B, 0xCA, 0x63, 0x50, 0xA4, 0x67, 0x5D, 0x23, 0x17, 0xC0, 0x52, 0xE1, 0xA6, 0x30, 0x7C, 0x2B, 0xB6, 0x70, 0x36,
        0x5B, 0x2A, 0x27, 0x69, 0x33, 0xF5, 0x63, 0x7B, 0x36, 0x3F, 0x26, 0x9B, 0xA3, 0xED, 0x7A, 0x53, 0x00, 0xA4, 0x48,
        0xB3, 0x50, 0x9E, 0x14, 0xA0, 0x52, 0xDE, 0x7E, 0x10, 0x2B, 0x1B, 0x77, 0x6E};
    static const int width[18] = {0, 0, 0, 1, 0, 0, 0, 0, 1, 2, 4, 8, 1, 2, 4, 8, 4, 8};  // (types 8..17: numbers)
    if (p.size() < 64) return false;
    size_t n = p.size() - 32;
    for (size_t i = 0; i < n; i++) p[i] ^= pad[i % 0x7F];
    for (size_t o = 0; o + 5 <= n;) {
        uint32_t key = rd32(&p[o]);
        o += 4;
        SaveXs x(key);
        uint8_t t = p[o++] ^ x.next();
        uint64_t size;
        if (t == 1 || t == 2) continue;  // (a bool: no data)
        if (t == 4) {  // an object
            if (o + 4 > n) return false;
            size = rd32(&p[o]) ^ x.next32(), o += 4;
        } else if (t == 5) {  // an array of numbers
            if (o + 5 > n) return false;
            uint32_t cnt = rd32(&p[o]) ^ x.next32();
            uint8_t sub = p[o + 4] ^ x.next();
            o += 5;
            if (sub >= 18 || !width[sub]) return false;
            size = (uint64_t)cnt * width[sub];
        } else if (t < 18 && width[t]) size = width[t];
        else return false;  // (a type this doesn't know: the rest can't be walked)
        if (o + size > n) return false;
        if (key == 0x3AA1A9AD) {
            out.resize(size);
            for (uint64_t i = 0; i < size; i++) out[i] = p[o + i] ^ x.next();
            return true;
        }
        o += size;
    }
    return false;
}

static void party_decrypt(uint8_t *d) {  // one slot's first 0x158 bytes, in place
    static const uint8_t pos[96] = {0, 1, 2, 3, 0, 1, 3, 2, 0, 2, 1, 3, 0, 3, 1, 2, 0, 2, 3, 1, 0, 3, 2, 1, 1, 0, 2, 3, 1, 0,
                                    3, 2, 2, 0, 1, 3, 3, 0, 1, 2, 2, 0, 3, 1, 3, 0, 2, 1, 1, 2, 0, 3, 1, 3, 0, 2, 2, 1, 0, 3,
                                    3, 1, 0, 2, 2, 3, 0, 1, 3, 2, 0, 1, 1, 2, 3, 0, 1, 3, 2, 0, 2, 1, 3, 0, 3, 1, 2, 0, 2, 3,
                                    1, 0, 3, 2, 1, 0};
    uint32_t ec = rd32(d), seed = ec;
    for (int i = 8; i < 0x158; i += 2) {
        if (i == 0x148) seed = ec;  // (the party stats: their own run from the same seed)
        seed = 0x41C64E6D * seed + 0x6073;
        uint16_t v = (uint16_t)(d[i] | d[i + 1] << 8) ^ (uint16_t)(seed >> 16);
        d[i] = (uint8_t)v, d[i + 1] = (uint8_t)(v >> 8);
    }
    uint8_t src[0x140];
    memcpy(src, d + 8, sizeof src);
    int sv = (int)((ec >> 13) & 31) % 24;
    for (int b = 0; b < 4; b++) memcpy(d + 8 + 0x50 * b, src + 0x50 * pos[sv * 4 + b], 0x50);
}

static int party_model(int species);
static void party_load(void) {
    g_party.clear();
    g_party_time = g_save_time;
    // (the save the game plays: the profile's or LARECOMP_SAVE_DIR, as runtime/services/fs.c - the panel showed
    // another team than the one played when a run pointed the game at a copy)
    std::string main_path = save0() + "/main";
    FILE *f = fopen(main_path.c_str(), "rb");
    if (!f) return;
    std::vector<uint8_t> p, blk;
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size > 0 && size < (64 << 20)) {
        p.resize(size);
        if (fread(p.data(), 1, size, f) != (size_t)size) p.clear();
    }
    fclose(f);
    if (!party_block(p, blk)) {
        if (!p.empty()) rt_launcher_log("[launcher] team: no party in %s\n", main_path.c_str());
        return;
    }
    for (size_t i = 0; i + 0x158 <= blk.size() && i < 6 * 0x1E0; i += 0x1E0) {
        uint8_t d[0x158];
        memcpy(d, &blk[i], sizeof d);
        if (!rd32(d)) continue;  // (an empty slot)
        party_decrypt(d);
        PartyMon m;
        m.species = d[8] | d[9] << 8, m.form = d[0x24], m.level = d[0x148];
        m.egg = rd32(d + 0x8C) >> 30 & 1;
        uint32_t pid = rd32(d + 0x1C), id = rd32(d + 0x0C);
        m.shiny = ((pid >> 16) ^ (pid & 0xFFFF) ^ (id >> 16) ^ (id & 0xFFFF)) < 16;
        for (int k = 0; k < 13; k++) {  // the nickname (the species' name when not nicknamed), UTF-16 -> UTF-8
            unsigned c = d[0x58 + 2 * k] | d[0x59 + 2 * k] << 8;
            if (!c) break;
            if (c < 0x80) m.name += (char)c;
            else if (c < 0x800) m.name += (char)(0xC0 | c >> 6), m.name += (char)(0x80 | (c & 63));
            else m.name += (char)(0xE0 | c >> 12), m.name += (char)(0x80 | (c >> 6 & 63)), m.name += (char)(0x80 | (c & 63));
        }
        if (m.species <= 0 || m.species > 1025 || m.level > 100) continue;  // (not a Pokémon: a format this misreads)
        g_party.push_back(m);
    }
    rt_launcher_log("[launcher] team: %d in the party\n", (int)g_party.size());
    for (auto &m : g_party)  // (what each card's icon is looked up by: party_icon)
        rt_launcher_log("[launcher]   %s: species %d form %d model %d%s, level %d\n", m.egg ? "egg" : m.name.c_str(), m.species,
                m.form, party_model(m.species), m.shiny ? " shiny" : "", m.level);
}

// The icons: the game's own (pm<model>_<form>_00_00_<0|1>, 0 normal / 1 shiny), drawn from the player's romfs.bin into
// cache/party_icons/ by zaprompts --party-icons (tools/za/prompt_textures.py: ~10 s, in the background, once; never
// shipped). The model numbers are the National Dex ones up to Gen 5 and the game's own after that: Kalos in X / Y's
// development order, the later ones in theirs (matched by eye to the game's icons).
#define PARTY_ICONS "cache/party_icons"
// (by the save's own species numbers, the National Dex ones but for 917 and up: Glimmora, 970, is 967 there - as if they
// were the National Dex ones its card showed 967's icon, Cyclizar, and many of the DLC's a ball)
static int party_model(int species) {
    static const short kalos[72] = {  // 650 Chespin ... 721 Volcanion
        720, 721, 722, 717, 718, 719, 723, 724, 725, 711, 712, 753, 754, 755, 706, 707, 708, 704, 705, 713, 714, 715, 728, 729,
        752, 730, 701, 733, 734, 744, 745, 746, 758, 759, 742, 743, 726, 727, 747, 748, 709, 710, 756, 757, 731, 732, 737, 738,
        739, 740, 767, 761, 741, 766, 763, 764, 765, 760, 702, 703, 735, 736, 749, 751, 716, 762, 768, 769, 770, 772, 774, 773};
    static const short later[][2] = {
        {739, 859}, {740, 860}, {767, 866}, {768, 867}, {769, 822}, {770, 823}, {778, 819}, {780, 856}, {801, 882},
        {802, 883}, {807, 888}, {808, 891}, {809, 892}, {821, 918}, {822, 919}, {823, 920}, {827, 901}, {828, 902},
        {848, 921}, {849, 922}, {852, 964}, {853, 965}, {870, 923}, {876, 942}, {877, 941}, {900, 1002}, {924, 1028},
        {925, 1029}, {931, 1035}, {938, 1042}, {939, 1043}, {949, 1053}, {950, 1054}, {951, 1055}, {952, 1056},
        {953, 1057}, {960, 1064}, {961, 1065}, {963, 1067}, {964, 1068}, {965, 1069}, {966, 1070}, {967, 1071},
        {968, 1072}, {969, 1073}, {970, 1074}, {971, 1075}, {972, 1076}, {973, 1077}, {976, 1080}, {977, 1081},
        {1000, 1104}, {1001, 1105}, {1002, 1106}, {1003, 1107}, {1004, 1108}, {1005, 1109}, {1010, 1114}};
    if (species < 650) return species;
    if (species <= 721) return kalos[species - 650];
    for (auto &l : later)
        if (l[0] == species) return l[1];
    return -1;
}

static PlatProc g_party_icons_proc;
static void party_icons_kick(void) {  // made when missing (3 tries: cache/party_icons.tried)
    static bool asked;  // (once a start)
    char tool[1100];
    if (asked) return;
    asked = true;
    // (the game's data: the RomFS image the setup makes, else a romfs/ folder extracted by the player)
    std::string romfs = file_exists(g_root + "/romfs.bin") ? g_root + "/romfs.bin" : g_root + "/romfs";
    std::string data = romfs + (is_dir(romfs) ? "/arc/data.trpfs" : "");
    // The game data the icons were drawn from (cache/party_icons.src: its size and time): icons made once from 1.0.0
    // were kept after the update to 2.0.x, which has none for the DLC's Pokémon (Tinkaton, Ceruledge... a ball on
    // their cards, #213). Other data: made again (the tries count again too).
    char src[64] = "";
    struct stat sb;
    if (!stat(data.c_str(), &sb)) snprintf(src, sizeof src, "%lld %lld", (long long)sb.st_size, (long long)sb.st_mtime);
    char had[64] = "";
    if (FILE *f = fopen(PARTY_ICONS ".src", "rb")) { size_t n = fread(had, 1, sizeof had - 1, f); had[n] = 0; fclose(f); }
    bool same_data = !strcmp(src, had);
    if (!same_data) remove(PARTY_ICONS ".tried");
    if ((same_data && file_exists(PARTY_ICONS "/.made")) || !file_exists(data) ||
        !rt_resource("zaprompts/zaprompts" PLAT_EXE_SUFFIX, "build/helper/zaprompts/zaprompts" PLAT_EXE_SUFFIX, tool, sizeof tool))
        return;
    int tries = 0;
    if (FILE *f = fopen(PARTY_ICONS ".tried", "rb")) tries = fscanf(f, "%d", &tries) == 1 ? tries : 0, fclose(f);
    if (tries >= 3) return;
    mkdir("cache", 0755);
    remove(PARTY_ICONS "/.made");  // (made again: the card shows the new one once it is there)
    if (FILE *f = fopen(PARTY_ICONS ".src", "wb")) fputs(src, f), fclose(f);
    if (FILE *f = fopen(PARTY_ICONS ".tried", "wb")) fprintf(f, "%d", tries + 1), fclose(f);
    const char *argv[] = {tool, "--romfs", romfs.c_str(), "--party-icons", PARTY_ICONS, NULL};
    g_party_icons_proc = plat_spawn(argv, PARTY_ICONS ".log", false);
    rt_launcher_log("[launcher] team icons: %s%s\n", g_party_icons_proc ? "being made (" PARTY_ICONS ".log)" : "zaprompts didn't start",
                    !same_data ? " (for this game data: none yet, or it changed since they were made)" : "");
}

// The code of the shipped list's Pokémon Z-A shaders (runtime/nvn/shader_variants_za.txt), taken out of the player's
// romfs.bin by zaprompts --shader-code into SHADER_GAME_CODE (runtime/nvn/shader_prep.h: the game's packs are
// Oodle-compressed, which only that GPLv3 helper reads): the next start's shader preparation (shader_prep_boot) then
// has them before they're ever drawn - a fresh install's first play without the compile hitches of everything new.
// ~30 s - 1.5 min, in the background, once per game files and list: SHADER_GAME_CODE ".need" is what was asked for
// (the game files' size and date, then each code hash), copied to ".made" when done; 3 tries for each request.
#define SHADER_GAME_CODE "cache/shader_code_game.bin"
static PlatProc g_shader_code_proc;  // (stop_game_file_helpers)
extern "C" const char *shader_prep_shipped_list_za(void), *shader_prep_files_list_za(void);  // runtime/nvn/shader_prep.c
static void shader_code_kick(void) {
    static bool asked;  // (once a start)
    char tool[1100];
    if (asked) return;
    asked = true;
    std::string romfs = file_exists(g_root + "/romfs.bin") ? g_root + "/romfs.bin" : g_root + "/romfs";
    struct stat sb;
    if (stat(romfs.c_str(), &sb) || !file_exists(romfs + (is_dir(romfs) ? "/arc/data.trpfs" : "")) ||
        !rt_resource("zaprompts/zaprompts" PLAT_EXE_SUFFIX, "build/helper/zaprompts/zaprompts" PLAT_EXE_SUFFIX, tool, sizeof tool))
        return;
    char line[64];
    snprintf(line, sizeof line, "# %llx %llx\n", (unsigned long long)sb.st_size, (unsigned long long)sb.st_mtime);
    std::string need = line;
    for (const char *p = shader_prep_shipped_list_za(); (p = strstr(p, "s=")); p += 2) {  // (vs= fs= cs=)
        unsigned long long h;
        if ((p[-1] == 'v' || p[-1] == 'f' || p[-1] == 'c') && p[-2] == ' ' && sscanf(p + 2, "%16llx", &h) == 1 && h)
            snprintf(line, sizeof line, "%016llx\n", h), need += line;
    }
    for (const char *p = shader_prep_files_list_za(); p && *p; p = strchr(p, '\n'), p += p != nullptr) {  // (a pair of hashes a line)
        if (*p != '#' && *p != '=')
            snprintf(line, sizeof line, "%016llx\n%016llx\n", strtoull(p, nullptr, 16), strtoull(p + 17, nullptr, 16)), need += line;
    }
    auto read = [](const char *path) {
        std::string s;
        if (FILE *f = fopen(path, "rb")) {
            char b[65536];
            for (size_t n; (n = fread(b, 1, sizeof b, f)) > 0;) s.append(b, n);
            fclose(f);
        }
        return s;
    };
    if (read(SHADER_GAME_CODE ".made") == need) return;
    uint64_t id = 0xcbf29ce484222325ull;  // (the request's tries: counted again for another one)
    for (unsigned char ch : need) id = (id ^ ch) * 0x100000001b3ull;
    unsigned long long had = 0;
    int tries = 0;
    if (FILE *f = fopen(SHADER_GAME_CODE ".tried", "rb")) {
        if (fscanf(f, "%d %llx", &tries, &had) != 2 || had != id) tries = 0;
        fclose(f);
    }
    if (tries >= 3) return;
    mkdir("cache", 0755);
    if (FILE *f = fopen(SHADER_GAME_CODE ".tried", "wb")) fprintf(f, "%d %llx", tries + 1, (unsigned long long)id), fclose(f);
    if (FILE *f = fopen(SHADER_GAME_CODE ".need", "wb")) fwrite(need.data(), 1, need.size(), f), fclose(f);
    const char *argv[] = {tool, "--romfs", romfs.c_str(), "--shader-code", SHADER_GAME_CODE, "--shader-need", SHADER_GAME_CODE ".need", NULL};
    PlatProc p = plat_spawn(argv, SHADER_GAME_CODE ".log", false);
    g_shader_code_proc = p;
    rt_launcher_log("[launcher] shader code: %s\n", p ? "being taken from the game files (" SHADER_GAME_CODE ".log)" : "zaprompts didn't start");
}

// #341: reading the game files again (another DLC or update) while a helper still had romfs.bin or an add-on open
// failed on Windows ("being used by another process"): the old files couldn't be deleted nor written, and the
// player's new package never took. Every helper that reads the game files is stopped before they're removed.
static void stop_game_file_helpers(void) {
    PlatProc *ps[] = {&g_verify_proc, &g_maxlod_proc, &g_drawdist_proc, &g_popin_proc, &g_content_proc, &g_party_icons_proc,
                      &g_prompts_proc, &g_shader_code_proc};
    int n = 0;
    for (PlatProc *p : ps)
        if (*p) plat_proc_kill(*p), *p = 0, n++;
    hdp_stop_wait();  // (the HD texture pack's, on its own thread)
    if (n) {
        rt_launcher_log("[launcher] %d helper(s) reading the game files stopped before they're removed\n", n);
        SDL_Delay(500);  // (their handles closed before the files are deleted)
    }
}

// RecompLauncher's setup step (--prepare, launcher_prepare.h): the shader code taken out there too, and waited for. The
// start screen kicks it when it draws PLAY, but a player of the launcher never sees that screen (--play skips it), so
// their first play prepared none of the shipped list and compiled everything new as it was drawn. Waited for, not left
// running: the first play's shader_prep_boot reads SHADER_GAME_CODE once, at its start, and a helper left behind would
// hold romfs.bin open while the step swaps the game folders. Already made (the same .need): back at once, so the step
// stays fast after every release. A cancel: on Windows zaprompts ends with the step (its job); on Linux the launcher
// ends the step's process group, which plat_spawn's helpers aren't in, so it finishes or fails by itself (its file is
// written whole, os.replace). The next run asks again (3 tries). Not the team icons: only the start screen shows them.
// Waited for 10 min at most (prepare_wait_helper): a zaprompts that hangs is ended there, and the step carries on as on
// a failure (done and marked ready without it; the next run tries again).
static void prepare_shader_code(void) {
    shader_code_kick();
    if (!g_shader_code_proc) return;
    bool late;
    int r = prepare_wait_helper(g_shader_code_proc, "Preparing shaders from your game files", &late);
    g_shader_code_proc = 0;
    if (late)
        rt_launcher_log("[launcher] shader code: timed out after %d min, zaprompts ended (" SHADER_GAME_CODE ".log)\n",
                        PREPARE_HELPER_LIMIT_MS / 60000);
    else
        rt_launcher_log("[launcher] shader code: %s (zaprompts exit %d; " SHADER_GAME_CODE ".log)\n", r == 0 ? "taken" : "not taken", r);
}

#ifdef __APPLE__
static uint64_t party_texture(const void *rgba, int w, int h) {
    id<MTLDevice> dev = (__bridge id<MTLDevice>)ui_metal_device();
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                  width:w height:h mipmapped:NO];
    id<MTLTexture> t = [dev newTextureWithDescriptor:td];
    [t replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:rgba bytesPerRow:w * 4];
    return (uint64_t)(__bridge_retained void *)t;
}
#else
static uint64_t party_texture(const void *rgba, int w, int h) { return vk_imgui_texture_rgba(rgba, w, h); }
#endif

static std::vector<std::pair<std::string, uint64_t>> g_party_icons;  // (mon -> texture, 0 = none: emptied when made)
static uint64_t party_icon(const PartyMon &m) {  // 0: none (yet)
    int model = m.egg ? 0 : party_model(m.species);
    if (model < 0) return 0;
    char name[64];
    snprintf(name, sizeof name, "%d/%d/%d", model, m.form, m.shiny);
    std::string key = name;
    for (auto &l : g_party_icons)
        if (l.first == key) return l.second;
    // the form's own icon (a form number, or 11 + it for species whose base form is 11: Vivillon, Furfrou...), else
    // the base form's; the shiny one, else the normal one. An all-grey icon is the game's own placeholder ball (no art
    // for that shiny form: only Zygarde's 14 / 15, which no form asks for any more): the next one is used instead
    // Zygarde's icons aren't in its forms' order: 50 %, 10 %, 10 % and 50 % with Power Construct, Complete, Mega (its icons
    // 14 / 15 are the Core and the Cell). 11 + the form comes first: Vivillon's form 11 is icon 22, its icon 11 is form 0
    static const uint8_t zygarde[6] = {12, 11, 11, 12, 13, 51};
    const int own = m.egg ? 0 : m.species == 718 && m.form < 6 ? zygarde[m.form] : m.form;
    uint64_t tex = 0;
    for (int sh = m.shiny && !m.egg ? 1 : 0; sh >= 0 && !tex; sh--)
        for (int form : {m.egg ? 0 : 11 + own, own, 0, 11}) {
            snprintf(name, sizeof name, PARTY_ICONS "/pm%04d_%02d_00_00_%d.png", model, form, sh);
            SDL_Surface *s0 = file_exists(name) ? SDL_LoadPNG(name) : NULL;
            if (!s0) continue;
            if (SDL_Surface *s = SDL_ConvertSurface(s0, SDL_PIXELFORMAT_ABGR8888)) {  // (R, G, B, A bytes)
                std::vector<uint8_t> px((size_t)s->w * s->h * 4);
                for (int y = 0; y < s->h; y++) memcpy(&px[(size_t)y * s->w * 4], (uint8_t *)s->pixels + (size_t)y * s->pitch, (size_t)s->w * 4);
                bool grey = true;
                for (size_t i = 0; i < px.size() && grey; i += 4)
                    grey = px[i + 3] < 16 || (px[i] == px[i + 1] && px[i + 1] == px[i + 2]);
                if (!grey) tex = party_texture(px.data(), s->w, s->h);
                SDL_DestroySurface(s);
            }
            SDL_DestroySurface(s0);
            if (tex) break;
        }
    g_party_icons.push_back({key, tex});
    return tex;
}

// the panel: up to six cards (icon, name, level) - drawn only with a save that has a party
static float party_panel(ImDrawList *dl, float x, float y, float w) {
    if (g_party_time != g_save_time) party_load();
    if (g_party.empty()) return 0;
    if (g_party_icons_proc && plat_proc_wait(g_party_icons_proc, false) >= 0)
        g_party_icons_proc = 0, g_party_icons.clear();  // (made: looked for again)
    text(dl, F_LABEL, 13, x, y, C_GOLD_HI, TR("YOUR TEAM", "SEU TIME"));
    y += 26;
    float gap = 10, cw = (w - gap * 5) / 6, ch = cw + 44;
    for (size_t i = 0; i < g_party.size(); i++) {
        const PartyMon &m = g_party[i];
        float cx = x + i * (cw + gap);
        panel(dl, cx, y, cw, ch, IM_COL32(8, 19, 31, 200), m.shiny ? IM_COL32(255, 215, 122, 110) : C_LINE, 14);
        float is = cw - 30;  // (inset: the art touched the card's border)
        if (uint64_t tex = party_icon(m))
            dl->AddImage((ImTextureID)tex, P(cx + 15, y + 12), P(cx + 15 + is, y + 12 + is));
        else {  // (no icon: a ball drawn in its place)
            ImVec2 c = P(cx + cw / 2, y + 12 + is / 2);
            float r = is * 0.3f * g_s;
            dl->AddCircleFilled(c, r, IM_COL32(255, 255, 255, 30), 32);
            dl->AddLine(ImVec2(c.x - r, c.y), ImVec2(c.x + r, c.y), IM_COL32(255, 255, 255, 60), 2 * g_s);
            dl->AddCircle(c, r * 0.3f, IM_COL32(255, 255, 255, 60), 16, 2 * g_s);
        }
        if (m.shiny) {  // a five-pointed star, drawn (the start screen's font has no U+2605: it showed "?")
            ImVec2 c = P(cx + cw - 13, y + 13), pts[10];
            for (int k = 0; k < 10; k++) {
                float a = -1.5707963f + k * 0.6283185f, r = (k & 1 ? 2.6f : 6.5f) * g_s;
                pts[k] = ImVec2(c.x + cosf(a) * r, c.y + sinf(a) * r);
            }
            dl->AddConcavePolyFilled(pts, 10, C_GOLD_HI);
        }
        const char *nm = m.egg ? TR("Egg", "Ovo") : m.name.c_str();
        float nw = fminf(text_size(F_BODY, 13, nm).x, cw - 8);
        dl->PushClipRect(P(cx + 4, y), P(cx + cw - 4, y + ch), true);
        text(dl, F_BODY, 13, cx + (cw - nw) / 2, y + cw - 8, C_TEXT, nm);
        dl->PopClipRect();
        if (!m.egg) {
            char lv[24];
            snprintf(lv, sizeof lv, TR("Lv. %d", "Nv. %d"), m.level);
            text(dl, F_LABEL, 13, cx + (cw - text_size(F_LABEL, 13, lv).x) / 2, y + cw + 12, C_TEAL, lv);
        }
    }
    return 26 + ch;
}

#include "launcher_script.h"  // (test: script_frame)
// before + path in w pixels (body text, 13): a path too long loses its start (its end says which save it is)
static std::string path_fit(const std::string &before, const std::string &path, float w) {
    std::string out = before + path;
    for (size_t at = 0; at < path.size() && text_size(F_BODY, 13, out.c_str()).x > w;) {
        for (at++; at < path.size() && ((unsigned char)path[at] & 0xC0) == 0x80;) at++;  // (whole UTF-8 characters)
        out = before + "..." + path.substr(at);
    }
    return out;
}

// The start screen's fonts (built again when Chinese is picked or left: g_fonts_zh)
static bool g_fonts_zh;  // (the fonts carry the Chinese glyphs)
#define LANG_SW 138.0f    // the top bar's language switch, three buttons wide
static void launcher_fonts(void) {
    g_font_small = g_font_menu = g_font_title = NULL;
    F_BODY = F_SMALL = F_LABEL = F_H2 = F_H1 = F_BTN = NULL;
    // Baloo 2 SemiBold (OFL, shipped: third_party/fonts/Baloo2) - rounded, game-like; it runs small, hence the sizes
    ImGuiIO &io = ImGui::GetIO();
    char baloo[1024];
    std::string own = rt_resource("Baloo2-SemiBold.ttf", "third_party/fonts/Baloo2/Baloo2-SemiBold.ttf", baloo, sizeof baloo) ? baloo : "";
    const char *fonts[] = {getenv("LARECOMP_LAUNCHER_FONT") ? getenv("LARECOMP_LAUNCHER_FONT") : "",  // (test)
                           own.c_str(), "fonts/nintendo_udsgr_std_003.ttf", "/System/Library/Fonts/Avenir Next.ttc",
                           "/System/Library/Fonts/Helvetica.ttc", "C:/Windows/Fonts/segoeui.ttf"};
    // Latin-1 (Portuguese's accents) + ‹ › → ✓ ▸ — …
    static const ImWchar own_ranges[] = {0x20, 0xFF, 0x2014, 0x2014, 0x2026, 0x2026, 0x2039, 0x203A, 0x2192, 0x2192,
                                         0x2713, 0x2713, 0x25B8, 0x25B8, 0};
    // ... + the characters of names (glyphs_needed), looked for in this font, then the CJK one, then the Korean one
    // (ImGui keeps the pointers until the fonts are built)
    static std::vector<ImWchar> latin, chinese, korean;
    g_more_new = false;
    auto with_more = [](std::vector<ImWchar> &to, const ImWchar *from) {
        to.clear();
        while (*from) to.push_back(*from++);
        for (ImWchar c : g_more_glyphs) to.push_back(c), to.push_back(c);
        to.push_back(0);
    };
    with_more(latin, own_ranges);
    const ImWchar *ranges = latin.data();
    // Chinese (only when it is picked: the few hundred characters its lines use, from the system's CJK font, merged
    // into every size; else just the language switch's 中文, when there is such a font). Big sizes are drawn at most
    // ~64 px high and scaled, so the atlas stays small (the headlines are built far larger than they are shown).
    int cjk_face = 0;
    const char *cjk_file = ui_zh_font(&cjk_face);
    static const ImWchar zh_label[] = {0x4E2D, 0x4E2D, 0x6587, 0x6587, 0};  // 中文
    g_fonts_zh = g_zh;
    io.Fonts->Flags = g_zh ? io.Fonts->Flags | ImFontAtlasFlags_NoPowerOfTwoHeight : io.Fonts->Flags & ~ImFontAtlasFlags_NoPowerOfTwoHeight;
    with_more(chinese, g_zh ? (const ImWchar *)ui_zh_glyph_ranges() : zh_label);
    korean.clear();
    for (ImWchar c : g_more_glyphs)
        if ((c >= 0x1100 && c < 0x1200) || (c >= 0x3130 && c < 0x3190) || (c >= 0xAC00 && c < 0xD7B0)) korean.push_back(c), korean.push_back(c);
    std::string korean_file;  // (Windows: YaHei has no Korean. The CJK fonts of Linux mostly do)
    if (!korean.empty()) {
        korean.push_back(0);
        if (file_exists(plat_font("C:/Windows/Fonts/malgun.ttf"))) korean_file = plat_font("C:/Windows/Fonts/malgun.ttf");
    }
    auto add_cjk = [&](const char *file, int face, const ImWchar *glyphs, float px) {
        ImFontConfig c;
        c.MergeMode = true;
        c.FontNo = face;
        c.OversampleH = c.OversampleV = 1;
        c.RasterizerDensity = px > 64 ? 64 / px : 1;
        io.Fonts->AddFontFromFileTTF(file, px, &c, glyphs);
    };
    auto cjk = [&](float px) {
        if (cjk_file) add_cjk(cjk_file, cjk_face, chinese.data(), px);
        if (!korean_file.empty()) add_cjk(korean_file.c_str(), 0, korean.data(), px);
    };
    for (const char *name : fonts) {
        std::string at = plat_font(name);
        const char *p = at.c_str();
        if (g_font_menu || !*p || !file_exists(p)) continue;
        bool b2 = name == own.c_str() || getenv("LARECOMP_LAUNCHER_FONT");
        g_font_small = io.Fonts->AddFontFromFileTTF(p, 30 * (b2 ? 1.75f : 1), NULL, ranges);
        cjk(30 * (b2 ? 1.75f : 1));
        g_font_menu = io.Fonts->AddFontFromFileTTF(p, 52 * (b2 ? 1.85f : 1), NULL, ranges);
        cjk(52 * (b2 ? 1.85f : 1));
        // the start screen's own sizes, built at 1.5x the 720p layout (sharp up to about 1080p)
        g_fb = b2 ? 1.5f : 1;
        auto japanese = [&](float px) {
#ifdef _WIN32
            // Keep the launcher typeface; supply missing Japanese glyphs from Windows.
            if (!file_exists(plat_font("C:/Windows/Fonts/meiryo.ttc"))) return;
            ImFontConfig jp;
            jp.MergeMode = true;
            jp.OversampleH = jp.OversampleV = 1;
            io.Fonts->AddFontFromFileTTF(plat_font("C:/Windows/Fonts/meiryo.ttc"), px, &jp, io.Fonts->GetGlyphRangesJapanese());
#endif
        };
        auto add = [&](float units, bool body = false) {
            float px = units * g_fb * 1.5f;
            ImFont *f = io.Fonts->AddFontFromFileTTF(p, px, NULL, ranges);
            // (the first font with a character is the one it shows in)
            if (f && body && !g_zh) japanese(px);
            cjk(px);
            if (f && body && g_zh) japanese(px);
            return f;
        };
        F_SMALL = add(13);
        F_BODY = add(15, true);
        F_LABEL = add(17), F_H2 = add(26), F_BTN = add(28), F_H1 = add(56);
    }
    if (!g_font_menu) {
        g_font_small = g_font_menu = io.Fonts->AddFontDefault();
        F_BODY = F_SMALL = F_LABEL = F_H2 = F_H1 = F_BTN = g_font_small;
    }
    g_font_title = g_font_menu;
}


extern "C" void launcher_run(const char *root) {
    g_root = root;
    g_start_screen = 1;
    g_bug_looked = false;  // (each visit: a recording packed on the way back to the title is said here)
    settings_load();
    lang_update();
    launcher_maxlod_kick();  // (F1 > Full-detail models on and none made for this game yet: made now, in the background)
    launcher_drawdist_kick();  // (F1 > Draw distance: the same)
    launcher_popin_kick();
    launcher_content_kick();   // (F1 > Content: the same)
    launcher_verify_kick();    // (the game files checked once for each copy: damaged_prompt)
    g_damaged_looked = false;
    program_check_kick();      // (ZA Recomp's own .exe / .dll files, once per start: program_prompt)
    static bool update_checked;  // (once per launch, not again after a "Title screen" reboot)
    if (!update_checked && !getenv("LARECOMP_NO_UPDATE_CHECK") && !getenv("RECOMPLAUNCHER")) {
        update_checked = true;
        pthread_t t;
        if (pthread_create(&t, NULL, update_thread, NULL) == 0) pthread_detach(t);
#ifdef _WIN32
        if (pthread_create(&t, NULL, upd_cleanup, NULL) == 0) pthread_detach(t);
#endif
    }
    ui_window_init();
    SDL_Window *win = ui_window();
    g_launcher_win = win;
    input_mouse_release(win);  // (back from the game: its mouse camera held the cursor)
#ifdef __APPLE__
    CAMetalLayer *layer = (__bridge CAMetalLayer *)ui_metal_layer();
    id<MTLDevice> dev = (__bridge id<MTLDevice>)ui_metal_device();
    id<MTLCommandQueue> queue = [dev newCommandQueue];
#endif

    IMGUI_CHECKVERSION();
    ImGuiContext *prev_ctx = ImGui::GetCurrentContext();  // the in-game menu's, when back here after a reboot
    ImGuiContext *ctx = ImGui::CreateContext();
    ImGui::SetCurrentContext(ctx);
    ImGuiIO &io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    io.IniFilename = NULL;
    // fonts belong to this context: back here via "Title screen" (in-place reboot) the previous run's are gone with
    // its context, so load them again (a stale pointer here aborted in PushFont - user, 0.1 RC)
    launcher_fonts();
    ImGuiStyle &st = ImGui::GetStyle();
    st.Colors[ImGuiCol_Header] = ImVec4(0, 0, 0, 0);
    st.Colors[ImGuiCol_HeaderHovered] = ImVec4(1, 1, 1, 0.08f);
    st.Colors[ImGuiCol_HeaderActive] = ImVec4(1, 1, 1, 0.14f);
    st.Colors[ImGuiCol_NavCursor] = ImVec4(0.95f, 0.71f, 0.27f, 1);
    st.Colors[ImGuiCol_Button] = ImVec4(1, 1, 1, 0.07f);
    st.Colors[ImGuiCol_ButtonHovered] = ImVec4(0.95f, 0.71f, 0.27f, 0.35f);
    st.Colors[ImGuiCol_ButtonActive] = ImVec4(0.95f, 0.71f, 0.27f, 0.55f);
    st.FrameRounding = st.WindowRounding = 10;
#ifdef __APPLE__
    ImGui_ImplSDL3_InitForMetal(win);
    ImGui_ImplMetal_Init(dev);
#else
    ImGui_ImplSDL3_InitForVulkan(win);
    vk_imgui_backend_init();
#endif
    ImGui_ImplSDL3_SetGamepadMode(ImGui_ImplSDL3_GamepadMode_Manual, NULL, 0);  // (controllers: launcher_pad_event)
    launcher_pad_open_all();
    io.BackendFlags |= ImGuiBackendFlags_HasGamepad;

    std::string status = check_game_files(g_root);
    if (status.empty() && prompts_wanted()) make_prompts(false);  // (set up before the icons existed: made now, aside)
    g_tab = TAB_PLAY, g_focus_play = true, g_changing_folder = false;
    g_mods_changed = true, g_save_scanned = false;
    bool play = false;
    // LARECOMP_LAUNCHER_SHOT=<frame>[:<page>] (test): save build/launcher.png at that frame and exit; page: mods /
    // saves / about / settings[:<n>] (its tabs from the left: 0 Files, 1 Controls, 2 Display, 3 Graphics, 4 Advanced, 5 Audio,
    // 6 Game, 7 Content) / askdelete / setup / extracting / fail<1-8> / ready / video / aspect / tip (the ready page and its
    // questions, also without a built game library); :pt or :en after it picks the language
    long shot_at = getenv("LARECOMP_LAUNCHER_SHOT") ? atol(getenv("LARECOMP_LAUNCHER_SHOT")) : 0, frame = 0;
    bool test_busy = false;
    if (shot_at) {
#ifdef __APPLE__
        layer.framebufferOnly = NO;
#endif
        const char *spec = getenv("LARECOMP_LAUNCHER_SHOT"), *pg = strchr(spec, ':');
        if (strstr(spec, ":pt")) g_settings.ui_lang = UI_LANG_PT, lang_update();
        if (strstr(spec, ":en")) g_settings.ui_lang = UI_LANG_EN, lang_update();
        if (strstr(spec, ":zh")) g_settings.ui_lang = UI_LANG_ZH, lang_update();
        if (pg && !strncmp(pg + 1, "mods", 4)) g_tab = TAB_MODS;
        if (pg && !strncmp(pg + 1, "saves", 5)) g_tab = TAB_SAVES;
        if (pg && !strncmp(pg + 1, "about", 5)) g_tab = TAB_ABOUT;
        if (pg && !strcmp(pg + 1, "askdelete")) open_settings(-1);
        if (pg && !strncmp(pg + 1, "settings", 8)) {
            static const int ids[] = {-1, 8, 0, 13, 14, 1, 10, 12};  // (menu.mm tabs_body)
            const int n = pg[9] == ':' && isdigit((unsigned char)pg[10]) ? atoi(pg + 10) : 0;
            open_settings(n < 8 ? ids[n] : -1);
        }
        if (pg && !strncmp(pg + 1, "setup", 5)) g_changing_folder = true;
        if (pg && !strncmp(pg + 1, "extracting", 10)) test_busy = true;
        for (const char *k : {"ready", "video", "aspect", "tip"})
            if (pg && !strncmp(pg + 1, k, strlen(k))) status.clear();  // (the ready page without a built game library)
        if (pg && !strncmp(pg + 1, "fail", 4)) g_changing_folder = true, set_failure(atoi(pg + 5));  // (the failure messages)
        if (pg && !strncmp(pg + 1, "tip", 3)) g_settings.menu_tip_seen = false, g_tip_test = true;
        if (pg && !strncmp(pg + 1, "aspect", 6)) g_settings.aspect_asked = g_settings.menu_tip_seen = false, g_tip_test = true;
        if (pg && !strncmp(pg + 1, "video", 5)) g_settings.video_rec = VREC_ASK, g_video_test = true;
        if (strstr(spec, ":profiles")) g_profiles_test = true;  // (with :ready before it: the ready page)
    }
    if (const char *t = getenv("LARECOMP_LAUNCHER_PROFILE")) {  // (test) <name>: create it if new, then "Use" it
        char why[200] = "";
        char names[RT_PROFILES_MAX][RT_PROFILE_NAME_MAX + 1];
        int n = rt_profile_list(names, RT_PROFILES_MAX);
        bool have = !strcmp(t, "<main>");
        for (int i = 0; i < n; i++) have = have || !strcasecmp(names[i], t);
        if (!have && !rt_profile_create(t, why, sizeof why)) rt_launcher_log("[launcher] profile test: %s\n", why);
        else profile_switch(strcmp(t, "<main>") ? t : "");
    }

    static int runs;  // (test: =once - only the first time, so a "Title screen" reboot lands on the start screen)
    const char *ap = getenv("LARECOMP_LAUNCHER_AUTOPLAY");
    // (=<n>: PLAY after n drawn frames instead - the start screen and its team icons drawn first, #142's test)
    long ap_frames = ap && atol(ap) > 0 && status.empty() ? atol(ap) : 0;
    if (ap && !ap_frames && status.empty() && !(runs && !strcmp(ap, "once"))) play = true;  // (test: PLAY at once)
    runs++;
    if (const char *t = getenv("LARECOMP_LAUNCHER_EXTRACT")) {  // (test) <folder>: set the game files up, log, exit
        g_src = t;
        g_busy = true;
        extract_thread(NULL);
        rt_launcher_log("[launcher] setup: %s -> %s\n%s\n", g_job.c_str(),
                check_game_files(g_root).empty() ? "READY" : "NOT READY", g_job_hint.c_str());
        exit(0);
    }
    if (const char *t = getenv("LARECOMP_LAUNCHER_SETUP")) {  // (test) <folder>: setup started on the start screen
        g_src = t;
        g_busy = true;
        pthread_t th;
        pthread_create(&th, NULL, extract_thread, NULL);
        pthread_detach(th);
    }
    if (const char *t = getenv("LARECOMP_LAUNCHER_IMPORT_SAVE")) {  // (test) <folder>: Import save, logged
        g_save_pick = t;
        import_save();
        rt_launcher_log("[launcher] import save: %s\n", g_save_msg.c_str());
    }
    if (const char *t = getenv("LARECOMP_MOD_INSTALL")) {  // (test) <archive or folder>: install it, log, exit
        mod_install(t);
        while (g_mod_busy) SDL_Delay(50);
        rt_launcher_log("[launcher] mod install: %s (%s)\n", g_mod_msg.c_str(), g_mod_failed ? "failed" : "ok");
        exit(g_mod_failed);
    }
    if (getenv("LARECOMP_LAUNCHER_DELETE")) {  // (test) what DELETE GAME FILES does, logged; then the start screen
        double gb = rt_game_files_size(g_root.c_str()) / 1e9;
        stop_game_file_helpers();
        bool ok = rt_remove_game_files(g_root.c_str());
        status = check_game_files(g_root);
        rt_launcher_log("[launcher] delete %.1f GB: %s -> %s\n", gb, ok ? "ok" : "refused", status.c_str());
    }
    static bool typed_before;
    struct Here { Here() { g_in_launcher = true; } ~Here() { g_in_launcher = false; } } here;
    while (!play) {
        menu_apply_window_requests(win);  // (the Video tab's Fullscreen)
        ui_pad_pointer_tick(win, true);
        if (g_files_deleted) {  // (Settings > Prelaunch deleted them)
            g_files_deleted = false;
            status = check_game_files(g_root);
            if (!status.empty()) { bind_capture_cancel(); settings_save(); g_tab = TAB_PLAY; }
        }
        if (g_mods_changed.exchange(false)) {  // (an install finished, or a mod was deleted)
            pthread_mutex_lock(&g_mod_lock);
            std::string fresh;
            fresh.swap(g_mod_installed);
            pthread_mutex_unlock(&g_mod_lock);
            if (!fresh.empty()) {  // on and first: a mod just installed wins over the older ones
                std::string order = fresh + (g_settings.mods_order[0] ? "|" : "") + g_settings.mods_order;
                snprintf(g_settings.mods_order, sizeof g_settings.mods_order, "%s", order.c_str());
            }
            mods_reload();
            if (!fresh.empty()) mods_store();
        }
        if (g_recheck_game.exchange(false)) status = check_game_files(g_root);
        pthread_mutex_lock(&g_lock);
        bool busy = g_busy;
        pthread_mutex_unlock(&g_lock);
#ifndef __APPLE__
        vk_ui_beat("the start screen");  // (device.c ui_watch: the window's events handled here now)
#endif
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (g_tab == TAB_SETTINGS && bind_capture_event(&e)) continue;  // (waiting for a new binding: controls_ui.mm)
            if (e.type == SDL_EVENT_DROP_FILE && e.drop.data) {
                // a file or folder dropped on the window: a mod on the Mods page, a save on the Saves page, the game's
                // folder on the Play page while it isn't set up
                std::string path = e.drop.data;
                if (g_tab == TAB_MODS) mod_install(path);
                else if (g_tab == TAB_SAVES) { pthread_mutex_lock(&g_lock); g_save_pick = path; pthread_mutex_unlock(&g_lock); }
                else if (g_tab == TAB_PLAY && !busy && (!status.empty() || g_changing_folder)) {
                    pthread_mutex_lock(&g_lock);
                    g_src = is_dir(path) ? path : path.substr(0, path.find_last_of("/\\"));
                    pthread_mutex_unlock(&g_lock);
                }
                continue;
            }
            if (!launcher_pad_event(e)) ImGui_ImplSDL3_ProcessEvent(&e);
            if (e.type == SDL_EVENT_QUIT) { hdp_stop_wait(); exit(0); }
        }
        hdp_frame();
        // setup finished: check again
        static bool was_busy;
        if (was_busy && !busy) {
            status = check_game_files(g_root);
            if (status.empty()) g_changing_folder = false, g_focus_play = true;
        }
        was_busy = busy;
        busy |= test_busy;
        // minimised, the window has no size: DisplaySize 0 made g_s 0 and every button zero-sized, and ImGui's assert
        // in InvisibleButton then stopped the start screen in the middle of a game code build (#39, #53). The build
        // and setup go on in their threads; nothing to draw until the window is back
        if (SDL_GetWindowFlags(win) & SDL_WINDOW_MINIMIZED) { SDL_Delay(50); continue; }

        int w, h;
        if (SDL_GetWindowSizeInPixels(win, &w, &h)) settings_window(w, h);  // (the game goes on in it)
        // Chinese picked or left: the fonts again, with or without its glyphs; or names with characters they lack
        if (g_fonts_zh != g_zh || g_more_new) {
            io.Fonts->Clear();
            launcher_fonts();
#ifdef __APPLE__
            ImGui_ImplMetal_DestroyFontsTexture();
            ImGui_ImplMetal_CreateFontsTexture(dev);
#else
            vk_imgui_fonts_reload();
#endif
        }
#ifdef __APPLE__
        layer.drawableSize = CGSizeMake(w, h);
        @autoreleasepool {
            id<CAMetalDrawable> drawable = [layer nextDrawable];
            if (!drawable) { SDL_Delay(16); continue; }
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = drawable.texture;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].clearColor = MTLClearColorMake(0.02, 0.04, 0.09, 1);
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            ImGui_ImplMetal_NewFrame(rp);
#else
        {
            // one frame per refresh of the window's display: the swapchain presents without waiting (mailbox, for the
            // game's own pacing: device.c), so the start screen alone would draw as fast as the GPU goes
            static uint64_t looked;  // (the display's sizes, once a second: Output resolution and what is saved)
            if (!looked || plat_now_ns() - looked > 1000000000ull) looked = plat_now_ns(), vk_display_sizes();
            static uint64_t next_frame;
            const SDL_DisplayMode *dm = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(win));
            uint64_t period = (uint64_t)(1e9 / (dm && dm->refresh_rate > 1 ? dm->refresh_rate : 60.0f)), now = plat_now_ns();
            bool on_time = next_frame > now && next_frame - now <= period;  // (else late, or the rate changed: start over)
            if (on_time) plat_sleep_until_ns(next_frame);
            next_frame = (on_time ? next_frame : now) + period;
            static const float clear_col[4] = {0.02f, 0.04f, 0.09f, 1};
            if (!vk_frame_begin(clear_col)) { SDL_Delay(16); continue; }
            ImGui_ImplVulkan_NewFrame();
#endif
            ImGui_ImplSDL3_NewFrame();
            // the backend (manual mode, no gamepads of its own) clears HasGamepad every frame, and ImGui then drops the
            // controller presses launcher_pad_event fed in and turns gamepad navigation off: set it again while a
            // controller is connected
            if (SDL_HasGamepad()) io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
            script_frame();
            ImGui::NewFrame();

            ImVec2 ds = io.DisplaySize;
            float s = ds.y / 720.0f;
            g_s = s, g_o = ImVec2(0, 0), W_ = ds.x / s, H_ = 720;
            io.FontGlobalScale = s * 0.5f;  // (the in-game menu's tabs and the questions: fonts built for ~2x)
            bool typing = typed_before || ui_text_busy();
            bool popup = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId);

            ImDrawList *bg = ImGui::GetBackgroundDrawList();
            draw_art(bg, ImVec2(0, 0), ds);
            if (g_tab == TAB_PLAY) {  // the left side darkened under the text, the city open on the right
                float a = W_ * 0.42f, b = W_ * 0.72f;
                bg->AddRectFilledMultiColor(P(0, 0), P(a, H_), IM_COL32(4, 10, 19, 235), IM_COL32(4, 10, 19, 150),
                                            IM_COL32(4, 10, 19, 150), IM_COL32(4, 10, 19, 235));
                bg->AddRectFilledMultiColor(P(a, 0), P(b, H_), IM_COL32(4, 10, 19, 150), IM_COL32(4, 10, 19, 0),
                                            IM_COL32(4, 10, 19, 0), IM_COL32(4, 10, 19, 150));
            } else {
                bg->AddRectFilled(P(0, 0), P(W_, H_), IM_COL32(4, 10, 19, 150));
            }

            ImGui::SetNextWindowPos(ImVec2(0, 0));
            ImGui::SetNextWindowSize(ds);
            ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0, 0, 0, 0));
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
            ImGui::Begin("##launcher", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                                                 ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus |
                                                 ImGuiWindowFlags_NoScrollWithMouse);
            ImGui::PopStyleVar();
            ImGui::SetScrollX(0), ImGui::SetScrollY(0);
            ImDrawList *dl = ImGui::GetWindowDrawList();

            // ---- top bar: logo, version, the pages, PT | EN
            dl->AddRectFilled(P(0, 0), P(W_, 64), IM_COL32(4, 10, 19, 150));
            dl->AddLine(P(0, 64), P(W_, 64), IM_COL32(255, 255, 255, 18), 1.2f * g_s);
            logo(dl, 26, 17, 30);
            float lx = 64 + text(dl, F_H2, 20, 64, 32 - text_size(F_H2, 20, "ZA RECOMP").y / 2, C_TEXT, "ZA RECOMP").x;
            text(dl, F_SMALL, 13, lx + 8, 32 - text_size(F_SMALL, 13, "v").y / 2 + 1, C_MUTED, LARECOMP_VERSION);
            const char *tab_names[N_TABS] = {TR("Play", "Jogar"), TR("Mods", "Mods"), TR("Saves", "Saves"),
                                             TR("Settings", "Configurações"), TR("About", "Sobre")};
            float tx = lx + 70;
            int prev_tab = g_tab;
            static bool g_focus_top;
            bool into_tabs = false;
            for (int i = 0; i < N_TABS; i++) {
                float tw = text_size(F_LABEL, 15, tab_names[i]).x + 32;
                bool cur = g_tab == i;
                ImGui::SetCursorScreenPos(P(tx, 12));
                ImGui::PushID(i);
                bool en = !busy || i != TAB_SETTINGS;  // (settings stay put while the game is being set up)
                ImGui::BeginDisabled(!en);
                if (ui_invisible_button("##tab", S(tw, 40), ImGuiButtonFlags_EnableNav)) g_tab = i;
                if (g_focus_top && i == g_tab) {  // (Up from the Settings' tabs)
                    g_focus_top = false;
                    ImGui::SetFocusID(ImGui::GetItemID(), ImGui::GetCurrentWindow());
                    ImGui::SetNavCursorVisible(true);
                }
                if (g_tab == TAB_SETTINGS && ImGui::IsItemFocused() && ImGui::GetCurrentContext()->NavCursorVisible && !popup &&
                    (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadDown, false) || ImGui::IsKeyPressed(ImGuiKey_DownArrow, false)))
                    ImGui::NavMoveRequestCancel(), into_tabs = true;  // (to the tab whose page is shown, not the nearest one)
                ImGui::EndDisabled();
                bool hot = item_hot();
                ImGui::PopID();
                if (cur) {
                    dl->AddRectFilled(P(tx, 12), P(tx + tw, 52), IM_COL32(242, 181, 68, 40), 10 * g_s);
                    dl->AddRectFilled(P(tx + 10, 49), P(tx + tw - 10, 52), C_GOLD, 2 * g_s);
                } else if (hot) dl->AddRectFilled(P(tx, 12), P(tx + tw, 52), IM_COL32(255, 255, 255, 18), 10 * g_s);
                float th = text_size(F_LABEL, 15, tab_names[i]).y;
                text(dl, F_LABEL, 15, tx + 16, 32 - th / 2, cur ? C_GOLD_HI : !en ? IM_COL32(159, 179, 194, 110) : C_SOFT,
                     tab_names[i]);
                tx += tw + 4;
            }
            {  // close (#258: in fullscreen, with a controller, there was no way out but F11 or Alt+F4). Like closing the
               // window: the same quit event. Not while the game is being set up (busy), as the window's own close.
                float cs = 30, cx = W_ - 24 - LANG_SW - 12 - cs, cy = 17;
                ImGui::SetCursorScreenPos(P(cx, cy));
                ImGui::BeginDisabled(busy);
                if (ui_invisible_button("##close", S(cs, cs), ImGuiButtonFlags_EnableNav)) {
                    settings_save();
                    SDL_Event q = {};
                    q.type = SDL_EVENT_QUIT;
                    SDL_PushEvent(&q);
                }
                ImGui::EndDisabled();
                bool hot = item_hot() && !busy;
                if (hot) {
                    dl->AddCircleFilled(P(cx + cs / 2, cy + cs / 2), cs / 2 * g_s, IM_COL32(220, 70, 60, 200));
                    ImGui::SetTooltip("%s", TR("Close ZA Recomp", "Fechar o ZA Recomp"));
                } else dl->AddCircleFilled(P(cx + cs / 2, cy + cs / 2), cs / 2 * g_s, IM_COL32(255, 255, 255, 18));
                float a = 6, mx = cx + cs / 2, my = cy + cs / 2;
                ImU32 xc = busy ? IM_COL32(159, 179, 194, 110) : hot ? C_TEXT : C_SOFT;
                dl->AddLine(P(mx - a, my - a), P(mx + a, my + a), xc, 2 * g_s);
                dl->AddLine(P(mx - a, my + a), P(mx + a, my - a), xc, 2 * g_s);
            }
            {  // PT | EN | 中文 (中文 needs a CJK font: without one it reads ZH, and the screen stays in English)
                float sw = LANG_SW, sx = W_ - 24 - sw, sy = 17, sh = 30;
                dl->AddRectFilled(P(sx, sy), P(sx + sw, sy + sh), IM_COL32(255, 255, 255, 18), sh / 2 * g_s);
                for (int i = 0; i < 3; i++) {
                    bool on = i == 0 ? g_pt : i == 1 ? !g_pt && !settings_ui_chinese() : settings_ui_chinese();
                    float bx = sx + 3 + i * (sw - 6) / 3, bw = (sw - 6) / 3;
                    ImGui::SetCursorScreenPos(P(bx, sy + 3));
                    ImGui::PushID(100 + i);
                    if (ui_invisible_button("##lang", S(bw, sh - 6), ImGuiButtonFlags_EnableNav)) {
                        g_settings.ui_lang = i == 0 ? UI_LANG_PT : i == 1 ? UI_LANG_EN : UI_LANG_ZH;
                        settings_save();
                        lang_update();
                    }
                    bool hot = item_hot();
                    ImGui::PopID();
                    if (on) dl->AddRectFilled(P(bx, sy + 3), P(bx + bw, sy + sh - 3), C_TEXT, (sh - 6) / 2 * g_s);
                    else if (hot) dl->AddRectFilled(P(bx, sy + 3), P(bx + bw, sy + sh - 3), IM_COL32(255, 255, 255, 30), (sh - 6) / 2 * g_s);
                    const char *l = i == 0 ? "PT" : i == 1 ? "EN" : ui_zh_font(NULL) ? "\xe4\xb8\xad\xe6\x96\x87" : "ZH";  // (中文)
                    ImVec2 ts = text_size(F_LABEL, 13, l);
                    text(dl, F_LABEL, 13, bx + (bw - ts.x) / 2, sy + (sh - ts.y) / 2, on ? IM_COL32(8, 19, 31, 255) : C_SOFT, l);
                }
            }
            // L / R (Q / E) change pages (not while typing, in a question, or setting a binding)
            int cap_dev;
            bind_capture_active(&cap_dev, NULL, NULL);
            if (!typing && !popup && cap_dev < 0 && !(busy && g_tab == TAB_PLAY)) {
                int step = ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false) || (g_tab != TAB_SETTINGS && ImGui::IsKeyPressed(ImGuiKey_E, false)) ? 1
                         : ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false) || (g_tab != TAB_SETTINGS && ImGui::IsKeyPressed(ImGuiKey_Q, false)) ? -1 : 0;
                if (g_tab == TAB_SETTINGS) step = 0;  // (L / R are the settings tabs' own there)
                if (step) g_tab = (g_tab + step + N_TABS) % N_TABS;
            }
            if (g_tab != prev_tab) {
                bind_capture_cancel();
                settings_save();
                if (g_tab == TAB_SETTINGS) { static bool opened; menu_tabs_focus(!opened); opened = true; }
                if (g_tab == TAB_SAVES) g_save_scanned = false;
                if (g_tab == TAB_MODS) g_mods_changed = true;
                if (g_tab == TAB_PLAY) g_focus_play = true;
            }
            // B / Esc on a page goes back to Play
            bool back_key = !typing && !popup && cap_dev < 0 &&
                            (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false));

            pthread_mutex_lock(&g_lock);
            std::string src = g_src, job = g_job;
            bool failed = g_job_failed;
            pthread_mutex_unlock(&g_lock);
            bool ready = status.empty();
            Status bar = {C_GREEN, TR("All set · game files checked · game code built",
                                      "Tudo pronto · arquivos verificados · código do jogo compilado")};
            const std::string hd_doing = hdp_doing(false);  // (launcher_hdpack.h: said where PLAY is too)
            const std::string hd_bar = TR("HD texture pack · ", "Pacote de texturas HD · ") + hd_doing + TR(" PLAY stops it for now", " JOGAR interrompe por enquanto");
            if (!hd_doing.empty()) bar = {C_GOLD, hd_bar.c_str()};

            // ================= Play
            if (g_tab == TAB_PLAY) {
                float x = 72, w = fminf(640, W_ - 144);
                if (busy) {
                    // ---- setting up: the steps, the bar, PLAY greyed out until it's done
                    float f = test_busy ? 0.62f : extract_progress();
                    bool building = g_build_frac >= 0, icons = job.find("button icons") != std::string::npos;
                    int step = icons ? 2 : building ? 1 : 0;
                    bool mods = g_mods_only;  // (only a code mod's library: its own words, same steps)
                    page_title(dl, x, 104, mods ? TR("A CODE MOD · ONLY ONCE", "UM MOD DE CÓDIGO · SÓ UMA VEZ")
                                                : TR("FIRST TIME · ONLY ONCE", "PRIMEIRA VEZ · SÓ ACONTECE UMA VEZ"),
                               mods ? TR("Getting the mod ready", "Preparando o mod") : TR("Getting the game ready", "Preparando o jogo"));
                    text(dl, F_BODY, 16, x, 196, C_SOFT,
                         mods ? TR("The code mod you turned on is compiled for your processor, once (about a minute "
                                   "per mod). Turning it off and on again later doesn't compile it again.",
                                   "O mod de código que você ativou é compilado para o seu processador, uma vez (cerca de "
                                   "um minuto por mod). Desligar e ligar de novo depois não compila de novo.")
                              : TR("Your game files are read and the game's code is compiled for "
                                   "your processor. You can leave this window open and do "
                                   "something else.", "Os seus arquivos do jogo são lidos e o "
                                   "código do jogo é compilado para o seu processador. Pode "
                                   "deixar esta janela aberta e fazer outra coisa."), w);
                    float cy = 262, ch = 230;
                    panel(dl, x, cy, w, ch);
                    char pct[16];
                    snprintf(pct, sizeof pct, "%d%%", (int)(f * 100));
                    ImVec2 ps = text(dl, F_H2, 30, x + 24, cy + 16, C_GOLD_HI, pct);
                    const char *now_t = step == 0 ? TR("Reading your game files", "Lendo os seus arquivos do jogo")
                                      : step == 1 && mods ? TR("Compiling the mod's code", "Compilando o código do mod")
                                      : step == 1 ? TR("Compiling the game's code", "Compilando o código do jogo")
                                                  : TR("Drawing the button icons", "Desenhando os ícones dos botões");
                    text(dl, F_BODY, 15, x + 34 + ps.x, cy + 16 + ps.y - text_size(F_BODY, 15, now_t).y - 4, C_SOFT, now_t);
                    float by = cy + 24 + ps.y;
                    dl->AddRectFilled(P(x + 24, by), P(x + w - 24, by + 12), IM_COL32(255, 255, 255, 22), 6 * g_s);
                    if (f > 0) dl->AddRectFilledMultiColor(P(x + 24, by), P(x + 24 + (w - 48) * f, by + 12), C_TEAL, C_GOLD,
                                                           C_GOLD, C_TEAL);
                    const char *steps[3] = {TR("Read your game files", "Ler os seus arquivos do jogo"),
                                            mods ? TR("Compile the mod's code", "Compilar o código do mod")
                                                 : TR("Compile the game's code (the longest part)", "Compilar o código do jogo (a parte mais demorada)"),
                                            TR("Draw the button icons", "Desenhar os ícones dos botões")};
                    for (int i = 0; i < 3; i++) {
                        float ly = by + 30 + i * 34;
                        ImU32 c = i < step ? C_TEXT : i == step ? C_GOLD_HI : C_MUTED;
                        if (i < step) icon(dl, IC_CHECK, x + 36, ly + 10, 20, C_GREEN);
                        else if (i == step) {
                            float t = (float)ImGui::GetTime() * 5;
                            dl->AddCircle(P(x + 36, ly + 10), 8 * g_s, IM_COL32(255, 215, 122, 70), 24, 2 * g_s);
                            dl->PathArcTo(P(x + 36, ly + 10), 8 * g_s, t, t + 1.8f, 12);
                            dl->PathStroke(C_GOLD_HI, 0, 2.2f * g_s);
                        } else dl->AddCircle(P(x + 36, ly + 10), 8 * g_s, C_MUTED, 24, 1.6f * g_s);
                        text(dl, F_BODY, 15, x + 56, ly, c, steps[i]);
                    }
                    button("##play_wait", TR("PLAY", "JOGAR"), x, cy + ch + 26, 200, 60, BTN_PRIMARY, false, IC_PLAY, F_BTN, 24);
                    if (!mods)
                        text(dl, F_BODY, 14, x + 220, cy + ch + 46, C_MUTED,
                             TR("After an update only what changed is compiled again.",
                                "Depois de atualizações, só o que mudou é compilado de novo."));
                    bar = {C_GOLD, TR("Setting up the game...", "Preparando o jogo...")};
                } else if (!ready || g_changing_folder) {
                    // ---- not set up (or choosing another dump): the folder with the dump + keys, then set up
                    bool rebuild = !ready && src.empty() && check_copied_files(g_root).empty();  // (an update: new code)
                    bool mod_code = rebuild && status == MOD_CODE_UNBUILT;  // (a code mod turned on: its code only)
                    bool mod_restart = rebuild && status == MOD_PATCH_RESTART;  // (a patch set changed after playing)
                    page_title(dl, x, 104, mod_code || mod_restart ? TR("A CODE MOD", "UM MOD DE CÓDIGO")
                                           : rebuild ? TR("AFTER AN UPDATE", "DEPOIS DE UMA ATUALIZAÇÃO") : TR("SET UP", "CONFIGURAÇÃO"),
                               mod_restart ? TR("ZA Recomp needs a restart", "O ZA Recomp precisa reiniciar")
                               : mod_code ? TR("A mod's code needs compiling", "O código de um mod precisa ser compilado")
                               : rebuild ? TR("The game code needs a rebuild", "O código do jogo precisa ser recompilado")
                                         : TR("Let's set the game up", "Vamos preparar o jogo"));
                    const char *what = mod_restart
                        ? TR("You turned a mod's code patches on or off after playing. The game code is compiled again "
                             "with them, and that needs a fresh start of ZA Recomp: restart, then compile.",
                             "Você ativou ou desativou os patches de código de um mod depois de jogar. O código do jogo é "
                             "compilado de novo com eles, e isso precisa que o ZA Recomp comece de novo: reinicie, e então "
                             "compile.")
                        : mod_code
                        ? TR("You turned on a code mod on the Mods page. Its code is compiled for your processor once "
                             "(about a minute per mod), then the game starts with it. To play without it, turn its Code "
                             "switch off.",
                             "Você ativou um mod de código na página Mods. O código dele é compilado para o seu processador "
                             "uma vez (cerca de um minuto por mod), e o jogo começa com ele. Para jogar sem ele, desligue "
                             "o botão Código dele.")
                        : rebuild
                        ? TR("This version of ZA Recomp builds the game's code a little differently. Your game files "
                             "are already here: only the code is compiled again (10 to 30 minutes, depending on your CPU).",
                             "Esta versão do ZA Recomp compila o código do jogo de um jeito um pouco diferente. Os seus "
                             "arquivos do jogo já estão aqui: só o código é compilado de novo (de 10 a 30 minutos, dependendo da sua CPU).")
                        : TR("Choose the folder with your own copy of Pokémon Legends Z-A, either way:\n"
                             "· the game extracted (exefs and romfs folders, as an emulator or your Switch extracts them): "
                             "no keys needed;\n"
                             "· or your dump: the base game (.xci / .nsp with your prod.keys, or .nup without keys), optionally the update "
                             "and the DLC (.nsp).\n"
                             "You can also drop the folder on this window. The game isn't included with ZA Recomp.",
                             "Escolha a pasta com a sua própria cópia de Pokémon Legends Z-A, de um destes jeitos:\n"
                             "· o jogo extraído (pastas exefs e romfs, como um emulador ou o seu Switch extraem): sem "
                             "precisar de keys;\n"
                             "· ou o seu dump: o jogo base (.xci / .nsp com o seu prod.keys, ou .nup sem keys), se quiser a atualização e a "
                             "DLC (.nsp).\n"
                             "Também dá para arrastar a pasta para esta janela. O jogo não vem com o ZA Recomp.");
                    float ty = 196 + text(dl, F_BODY, 16, x, 196, C_SOFT, what, w).y + 22;
                    if (!rebuild) {
                        panel(dl, x, ty, w, 64, C_PANEL);
                        icon(dl, IC_FOLDER, x + 30, ty + 32, 22, src.empty() ? C_MUTED : C_TEAL);
                        std::string shown = src.empty() ? TR("No folder chosen yet", "Nenhuma pasta escolhida ainda") : src;
                        dl->PushClipRect(P(x + 50, ty), P(x + w - 150, ty + 64), true);
                        text(dl, F_BODY, 15, x + 52, ty + 32 - text_size(F_BODY, 15, "A").y / 2, src.empty() ? C_MUTED : C_TEXT,
                             shown.c_str());
                        dl->PopClipRect();
                        if (button("##pick", TR("Choose...", "Escolher..."), x + w - 138, ty + 12, 124, 40, BTN_SECONDARY))
                            SDL_ShowOpenFolderDialog(picked, NULL, win, NULL, false);
                        ty += 84;
                    }
                    bool can = rebuild || !src.empty();
                    if (mod_restart) {
                        if (button("##restart", TR("Restart now", "Reiniciar agora"), x, ty, 0, 54, BTN_PRIMARY, true, IC_PLAY,
                                   F_LABEL, 17, true)) {
#ifdef _WIN32
                            if (plat_relaunch()) exit(0);
#endif
                            rt_paths_restart();
                        }
                    } else if (button("##setup", rebuild ? TR("Compile now", "Compilar agora") : TR("Set up the game", "Preparar o jogo"),
                               x, ty, 0, 54, BTN_PRIMARY, can, IC_PLAY, F_LABEL, 17, true)) {
                        pthread_mutex_lock(&g_lock);
                        g_busy = true;
                        pthread_mutex_unlock(&g_lock);
                        pthread_t t;
                        pthread_create(&t, NULL, extract_thread, NULL);
                        pthread_detach(t);
                    }
                    if (g_changing_folder && ready) {
                        if (button("##cancel_folder", TR("Cancel", "Cancelar"), x + 260, ty + 7, 0, 40, BTN_GHOST) || back_key)
                            g_changing_folder = false, g_focus_play = true;
                    }
                    ty += 74;
                    if (failed && g_fail) {  // what went wrong, and what to do
                        const char *fh = TRD(build_under_wine(g_fail) ? wine_build_hint(g_pt) : fail_hint(g_fail, g_pt));
                        std::string hint = g_fail_detail.empty() ? fh : g_fail_detail + "\n" + fh;
                        float hh = text_size(F_BODY, 14, hint.c_str(), w - 48).y;
                        panel(dl, x, ty, w, hh + 64, IM_COL32(40, 12, 10, 220), IM_COL32(255, 138, 112, 90));
                        text(dl, F_LABEL, 16, x + 24, ty + 14, C_RED, TRD(fail_head(g_fail, g_pt)));
                        text(dl, F_BODY, 14, x + 24, ty + 42, C_SOFT, hint.c_str(), w - 48);
                    }
                    bar = failed && g_fail ? Status{C_RED, TRD(fail_head(g_fail, g_pt))}
                        : Status{C_GOLD, mod_code ? TR("A mod's code needs compiling", "O código de um mod precisa ser compilado")
                                         : rebuild ? TR("The game code needs a rebuild", "O código do jogo precisa ser recompilado")
                                                   : TR("Set up the game files to play", "Prepare os arquivos do jogo para jogar")};
                } else {
                    // ---- ready
                    page_title(dl, x, 104, "POKÉMON LEGENDS: Z-A", TR("Ready to play", "Pronto para jogar"));
                    float ty = 196 + text(dl, F_BODY, 17, x, 196, C_SOFT, TR("Your game files are set up and the game's code "
                                                                              "is compiled for this PC.", "Os seus arquivos do "
                                                                              "jogo estão configurados e o código já foi "
                                                                              "compilado para este PC."), w).y + 18;
                    if (g_skipped_nsp)
                        ty += text(dl, F_BODY, 14, x, ty, C_GOLD,
                                   TR("The folder you chose has extracted game files (exefs and romfs), so its .nsp files weren't used. To add an update or DLC, choose a folder with only the game's .nsp or .xci files and prod.keys.",
                                      "A pasta escolhida tem arquivos extraídos do jogo (exefs e romfs), por isso os arquivos .nsp dela não foram usados. Para incluir uma atualização ou DLC, escolha uma pasta só com os arquivos .nsp ou .xci do jogo e o prod.keys."), w).y + 12;
                    if (!g_save_scanned) saves_scan();
                    float cx = x;
                    DlcState dlc = mega_dimension_dlc(g_root);
                    std::string ver = std::string(TR("Version ", "Versão ")) + game_version(g_root);
                    if (dlc == DLC_NOT_OFFICIAL) {  // (#383: "+ DLC" while the game gets data that isn't the DLC's)
                        cx += chip(dl, cx, ty, IC_NONE, ver + TR(" + DLC not official", " + DLC não oficial"), C_GOLD) + 8;
                        bar = {C_GOLD, TR("The Mega Dimension DLC file isn't the official one: its mission won't start · "
                                          "Change game folder and pick the official DLC .nsp",
                                          "O arquivo do DLC Mega Dimension não é o oficial: a missão dele não começa · "
                                          "Trocar pasta do jogo e escolha o .nsp oficial do DLC")};
                    } else
                        // (not for any aoc/ folder: a .nup's holds its Switch 2 Edition upgrade, and players without the DLC
                        // looked for its mission, #570)
                        cx += chip(dl, cx, ty, IC_CHECK, ver + (dlc == DLC_OFFICIAL ? " + DLC" : "")) + 8;
                    if (dlc == DLC_NONE && hd_doing.empty() && file_exists(g_root + "/aoc/0100f43008c45001.bin"))  // (#570)
                        bar = {C_TEAL, TR("Switch 2 Edition upgrade found · the Mega Dimension DLC is separate and isn't installed",
                                          "Upgrade do Switch 2 Edition encontrado · o DLC Mega Dimension é separado e não está instalado")};
                    int on = mods_on_count();
                    char mods_t[64];
                    snprintf(mods_t, sizeof mods_t, on == 1 ? TR("1 mod on", "1 mod ativo") : TR("%d mods on", "%d mods ativos"), on);
                    cx += chip(dl, cx, ty, IC_LAYERS, mods_t) + 8;
                    if (g_save_time) cx += chip(dl, cx, ty, IC_SAVE, std::string(TR("Save from ", "Save de ")) + fmt_time(g_save_time)) + 8;
                    const bool any_rate = game_any_rate();
                    settings_video_game(any_rate);
                    if (chip_button("##video", cx, ty, W_ - x, IC_DISPLAY, video_summary(any_rate))) open_settings(0);  // (Display)
                    ty += 34 + 34;
                    bool pressed = button("##play", TR("PLAY", "JOGAR"), x, ty, 0, 68, BTN_PRIMARY, true, IC_PLAY, F_BTN, 26);
                    if (g_focus_play) ImGui::SetKeyboardFocusHere(-1), g_focus_play = false;
                    float pw = ImGui::GetItemRectSize().x / g_s;
                    if (button("##chg", TR("Change game folder", "Trocar pasta do jogo"), x + pw + 14, ty + 8, 0, 52, BTN_SECONDARY,
                               true, IC_FOLDER)) {
                        g_changing_folder = true;
                        pthread_mutex_lock(&g_lock);
                        g_src.clear();
                        pthread_mutex_unlock(&g_lock);
                    }
                    party_icons_kick();
                    shader_code_kick();
                    // (a Steam Deck's first start chose distances and models as the window was made, and the game files
                    // may have come after that)
                    static bool dists;
                    if (!dists) dists = true, launcher_drawdist_kick(), launcher_popin_kick(), launcher_maxlod_kick();
                    float party_y = ty + 68 + 34;
                    {   // under PLAY: the profile in use (profiles_prompt, #371); on Windows the installed version,
                        // and any released one installed like an update (versions_prompt)
                        std::string pl = std::string(TR("Profile: ", "Perfil: ")) + TRD(rt_profile_label(rt_profile(), g_pt)) +
                                         "  ·  " + TR("Change", "Trocar");
                        if (button("##profiles", pl.c_str(), x, ty + 68 + 12, 0, 34, BTN_SECONDARY, true, IC_PERSON) ||
                            g_profiles_test)
                            ImGui::OpenPopup("##profiles"), g_profiles_test = false;
                        float bx = x + ImGui::GetItemRectSize().x / g_s + 10;
                        profiles_prompt(g_s);
#ifdef _WIN32
                        std::string vl = std::string("ZA Recomp ") + tag_label(LARECOMP_VERSION, false) + "  ·  " +
                                         TR("Change version", "Mudar de versão");
                        if (button("##versions", vl.c_str(), bx, ty + 68 + 12, 0, 34, BTN_SECONDARY))
                            ImGui::OpenPopup("##versions");
                        versions_prompt(g_s);
#else
                        (void)bx;
#endif
                        party_y += 34 + 4;
                    }
                    party_panel(dl, x, party_y, w);
                    if (g_play_pending) pressed = true, g_play_pending = false;
                    // (the files checked again at PLAY: the status is from when the screen opened, and #332's library
                    // was deleted - or damaged - meanwhile: "the game code hasn't been built" at boot. Not ready now:
                    // back to the setup button, "Compile now")
                    if (pressed && !(status = check_game_files(g_root)).empty()) {
                        rt_launcher_log("[launcher] PLAY: the game files aren't ready any more (%s)\n", status.c_str());
                        pressed = false;
                    }
                    // (a settings file from before the recommendation that already holds it: nothing to offer)
                    if (g_settings.video_rec == VREC_ASK && g_video_rec.known && settings_video_matches_recommended(any_rate))
                        g_settings.video_rec = VREC_DONE, settings_save();
                    bool offer_video = g_settings.video_rec == VREC_ASK && g_video_rec.known;
                    // (no aspect ratio question: "Auto", the default, fills an ultrawide screen and F1 > Aspect ratio
                    // changes it; LARECOMP_TIP_TEST=aspect still shows it)
                    if (pressed) {  // first PLAY ever: this PC's video settings, how to reach our menu
                        if (offer_video) ImGui::OpenPopup(VIDEO_WINDOW);
                        else if (!g_settings.menu_tip_seen) ImGui::OpenPopup("##menutip");
                        else play = true;
                    }
                    {   // a bug report packed since the last look (runtime/bugrec.c): said once
                        if (!g_bug_looked) {
                            g_bug_looked = true;
                            char z[300] = "";
                            if (FILE *f = fopen("bug-reports/new.txt", "rb")) {
                                if (!fgets(z, sizeof z, f)) z[0] = 0;
                                fclose(f);
                                remove("bug-reports/new.txt");
                            }
                            z[strcspn(z, "\r\n")] = 0;
                            if (z[0]) g_bug_zip = z, ImGui::OpenPopup("##bugreport");
                        }
                        bugreport_prompt(s);
                    }
                    damaged_prompt(s);  // (the game files' check found damaged packs: launcher_verify_kick)
                    program_prompt(s);  // (ZA Recomp's own files changed since the download: program_check_kick)
                    if (g_tip_test) ImGui::OpenPopup(g_settings.aspect_asked ? "##menutip" : "##aspect"), g_tip_test = false;
                    if (g_video_test && g_video_rec.known) ImGui::OpenPopup(VIDEO_WINDOW), g_video_test = false;
                    if (video_window(s, 1.25f, true, false) != VIDEO_OPEN) {
                        if (!g_settings.menu_tip_seen) ImGui::OpenPopup("##menutip");
                        else play = true;
                    }
                    if (aspect_prompt(s)) {
                        if (g_settings.menu_tip_seen) play = true;
                        else ImGui::OpenPopup("##menutip");
                    }
                    if (menu_tip(s)) play = true;
                }
            }

            // ================= Mods
            if (g_tab == TAB_MODS) {
                float x = 56, w = W_ - 112, y = 88;
                ImVec2 ts = text(dl, F_H1, 36, x, y, C_TEXT, TR("Mods", "Mods"));
                char cnt[64];
                snprintf(cnt, sizeof cnt, TR("%d of %d on", "%d de %d ativos"), mods_on_count(), (int)g_mods.size());
                float cw = text_size(F_LABEL, 13, cnt).x + 24;
                dl->AddRectFilled(P(x + ts.x + 14, y + ts.y / 2 - 13), P(x + ts.x + 14 + cw, y + ts.y / 2 + 13),
                                  IM_COL32(63, 208, 201, 40), 13 * g_s);
                text(dl, F_LABEL, 13, x + ts.x + 26, y + ts.y / 2 - text_size(F_LABEL, 13, cnt).y / 2, IM_COL32(127, 230, 224, 255), cnt);
                if (button("##openmods", TR("Open mods folder", "Abrir pasta de mods"), x + w - 220, y + 6, 220, 44, BTN_SECONDARY,
                           true, IC_FOLDER)) {
                    mkdir("mods", 0755);
                    reveal_folder("mods");
                }
                y += ts.y + 10;
                y += text(dl, F_BODY, 15, x, y, C_SOFT, TR("Mods replace the game's files (a romfs folder): translations, "
                                                          "textures, models. Code mods (exefs: subsdk programs, .pchtxt "
                                                          "patches) run only once their Code switch is on. Where two mods "
                                                          "replace the same file, the one higher up wins.",
                                                          "Mods trocam arquivos do jogo (uma pasta romfs): tradução, texturas, "
                                                          "modelos. Mods de código (exefs: programas subsdk, patches .pchtxt) "
                                                          "só rodam com a chave Código ligada. Se dois mods trocam o mesmo "
                                                          "arquivo, vale o que está mais acima."), w).y + 16;
                float list_h = H_ - 48 - 24 - 112 - 16 - y;
                ImGui::SetCursorScreenPos(P(x, y));
                ImGui::BeginChild("##modlist", S(w, list_h), 0, ImGuiWindowFlags_NavFlattened);
                ImDrawList *cl = ImGui::GetWindowDrawList();
                int move_from = -1, move_to = -1, remove_at = -1, code_ask = -1;
                bool changed = false;
                if (g_mods.empty()) {
                    ImVec2 o = ImGui::GetCursorScreenPos();
                    cl->AddText(F_BODY, 15 * g_fb * g_s, ImVec2(o.x, o.y + 10 * g_s), C_MUTED,
                                TR("No mods yet. Install one below, or drop a .zip / folder on this window.",
                                   "Nenhum mod ainda. Instale um aqui embaixo, ou arraste um .zip / pasta para esta janela."));
                }
                for (int i = 0; i < (int)g_mods.size(); i++) {
                    ModEntry &m = g_mods[i];
                    ImVec2 o = ImGui::GetCursorScreenPos();
                    float rw = w - 16, rh = 64;
                    ImVec2 save_o = g_o;
                    g_o = ImVec2(o.x - 0, o.y);  // (row-local coordinates for the helpers)
                    cl->AddRectFilled(P(0, 0), P(rw, rh), m.on ? C_PANEL : IM_COL32(8, 19, 31, 170), 14 * g_s);
                    cl->AddRect(P(0, 0), P(rw, rh), C_LINE, 14 * g_s, 0, 1.2f * g_s);
                    cl->AddRectFilled(P(12, 10), P(56, 54), m.on ? IM_COL32(63, 208, 201, 36) : IM_COL32(255, 255, 255, 16), 10 * g_s);
                    std::string ini;  // (two letters, or one Chinese character: whole ones, they can be 2 or 3 bytes long)
                    for (const char *c = m.name.c_str(), *end = c + m.name.size(); c < end && ini.size() < 2;) {
                        unsigned cp;
                        int len = ImTextCharFromUtf8(&cp, c, end);
                        if (!ini.empty() && len > 2) break;
                        ini += len > 1 ? std::string(c, len) : std::string(1, (char)toupper((unsigned char)*c));
                        c += len;
                    }
                    ImVec2 is = text_size(F_H2, 16, ini.c_str());
                    text(cl, F_H2, 16, 34 - is.x / 2, 32 - is.y / 2, m.on ? IM_COL32(127, 230, 224, 255) : C_MUTED, ini.c_str());
                    text(cl, F_LABEL, 17, 70, 10, m.on ? C_TEXT : C_SOFT, m.name.c_str());
                    char sub[160];
                    snprintf(sub, sizeof sub, TR("%d files · mods/%s%s%s", "%d arquivos · mods/%s%s%s"), m.files, m.name.c_str(),
                             !m.code ? "" : m.code_on ? TR(" · its code runs", " · o código dele roda") : TR(" · code off", " · código desligado"),
                             m.on ? "" : TR(" · off", " · desligado"));
                    text(cl, F_BODY, 13, 70, 36, C_MUTED, sub);
                    ImGui::PushID(i);
                    float bx = rw - 16 - 54 - 3 * 44;
                    if (m.code) {  // (its code: off until turned on here, after the warning below)
                        text(cl, F_BODY, 13, bx - 128, 26, m.code_on ? C_TEXT : C_MUTED, TR("Code", "Código"));
                        bool want = m.code_on;
                        if (toggle("##code", &want, bx - 76, 17)) {
                            if (want) code_ask = i;
                            else m.code_on = false, changed = true;
                        }
                    }
                    if (toggle("##on", &m.on, bx, 17)) changed = true;
                    if (button("##up", "", bx + 66, 14, 36, 36, BTN_GHOST, i > 0, IC_CHEV_UP)) move_from = i, move_to = i - 1;
                    if (button("##dn", "", bx + 106, 14, 36, 36, BTN_GHOST, i + 1 < (int)g_mods.size(), IC_CHEV_DOWN))
                        move_from = i, move_to = i + 1;
                    if (button("##rm", "", bx + 146, 14, 36, 36, BTN_GHOST, true, IC_TRASH)) remove_at = i;
                    ImGui::PopID();
                    g_o = save_o;
                    ImGui::SetCursorScreenPos(ImVec2(o.x, o.y + (rh + 10) * g_s));
                    ImGui::Dummy(ImVec2(1, 0));
                }
                ImGui::EndChild();
                if (move_from >= 0) std::swap(g_mods[move_from], g_mods[move_to]), changed = true;
                static std::string confirm_name, code_name;
                if (remove_at >= 0) confirm_name = g_mods[remove_at].name, ImGui::OpenPopup("##rmmod");
                if (code_ask >= 0) code_name = g_mods[code_ask].name, ImGui::OpenPopup("##codemod");
                if (begin_question("##codemod", s)) {
                    ImGui::PushTextWrapPos(0);
                    ImGui::Text(TR("Run the code of \"%s\"?", "Rodar o código de \"%s\"?"), code_name.c_str());
                    ImGui::TextDisabled("%s", TR("This mod changes the game's code. Its code runs on your PC with the same rights as the "
                                                 "game, like any program you download: only turn it on for mods from people you trust. "
                                                 "A code mod is made for some versions of the game; on another it can crash the game.",
                                                 "Esse mod muda o código do jogo. O código dele roda no seu PC com os mesmos direitos do "
                                                 "jogo, como qualquer programa que você baixa: só ligue para mods de quem você confia. "
                                                 "Um mod de código é feito para algumas versões do jogo; em outra ele pode travar o jogo."));
                    ImGui::PopTextWrapPos();
                    ImGui::Dummy(ImVec2(0, 10 * s));
                    if (ImGui::Button(TR("Turn its code on", "Ligar o código"), ImVec2(220 * s, 44 * s))) {
                        for (auto &m : g_mods)
                            if (m.name == code_name) m.code_on = true;
                        rt_launcher_log("[launcher] mod code on: %s\n", code_name.c_str());
                        changed = true;
                        ImGui::CloseCurrentPopup();
                    }
                    ImGui::SameLine();
                    if (question_no(TR("Cancel", "Cancelar"), 220, s))
                        ImGui::CloseCurrentPopup();
                    ImGui::EndPopup();
                }
                if (begin_question("##rmmod", s)) {
                    ImGui::PushTextWrapPos(0);
                    ImGui::Text(TR("Delete the mod \"%s\"?", "Apagar o mod \"%s\"?"), confirm_name.c_str());
                    ImGui::TextDisabled("%s", TR("Its folder in mods/ is deleted. To keep it, just switch it off.",
                                                 "A pasta dele em mods/ é apagada. Para guardar, é só desligar."));
                    ImGui::PopTextWrapPos();
                    ImGui::Dummy(ImVec2(0, 10 * s));
                    if (ImGui::Button(TR("Delete", "Apagar"), ImVec2(220 * s, 44 * s))) {
                        plat_remove_tree(("mods/" + confirm_name).c_str());
                        rt_launcher_log("[launcher] mod deleted: %s\n", confirm_name.c_str());
                        g_mods_changed = true;
                        ImGui::CloseCurrentPopup();
                    }
                    ImGui::SameLine();
                    if (question_no(TR("Cancel", "Cancelar"), 220, s))
                        ImGui::CloseCurrentPopup();
                    ImGui::EndPopup();
                }
                if (changed) mods_store();
                // install: a big drop zone (also a button: the file picker)
                float zy = H_ - 48 - 24 - 112;
                bool mbusy = g_mod_busy;
                static const SDL_DialogFileFilter mod_f[] = {{"Mods (.zip, .rar, .7z)", "zip;rar;7z"}};
                if (button("##install", "", x, zy, w - 236, 112, BTN_GHOST, !mbusy))
                    SDL_ShowOpenFileDialog(picked_mod, NULL, win, mod_f, 1, NULL, false);
                ImVec2 a = P(x, zy), b = P(x + w - 236, zy + 112);
                {  // the dashed border
                    float seg = 14 * g_s, gap = 8 * g_s;
                    for (float px = a.x; px < b.x; px += seg + gap) {
                        dl->AddLine(ImVec2(px, a.y), ImVec2(fminf(px + seg, b.x), a.y), IM_COL32(242, 181, 68, 130), 2 * g_s);
                        dl->AddLine(ImVec2(px, b.y), ImVec2(fminf(px + seg, b.x), b.y), IM_COL32(242, 181, 68, 130), 2 * g_s);
                    }
                    for (float py = a.y; py < b.y; py += seg + gap) {
                        dl->AddLine(ImVec2(a.x, py), ImVec2(a.x, fminf(py + seg, b.y)), IM_COL32(242, 181, 68, 130), 2 * g_s);
                        dl->AddLine(ImVec2(b.x, py), ImVec2(b.x, fminf(py + seg, b.y)), IM_COL32(242, 181, 68, 130), 2 * g_s);
                    }
                }
                icon(dl, IC_UP_ARROW, x + 46, zy + 56, 30, C_GOLD);
                text(dl, F_LABEL, 18, x + 78, zy + 26, C_TEXT, mbusy ? TR("Installing...", "Instalando...") : TR("Install a mod", "Instalar um mod"));
                text(dl, F_BODY, 14, x + 78, zy + 56, C_SOFT, TR("Drop a .zip, .rar, .7z or a folder here, or click to choose a file",
                                                                 "Arraste um .zip, .rar, .7z ou uma pasta para cá, ou clique para escolher"),
                     w - 236 - 100);
                if (button("##installdir", TR("Install a folder...", "Instalar pasta..."), x + w - 220, zy + 34, 220, 44,
                           BTN_SECONDARY, !mbusy, IC_FOLDER))
                    SDL_ShowOpenFolderDialog(picked_mod, NULL, win, NULL, false);
                pthread_mutex_lock(&g_mod_lock);
                std::string mm = g_mod_msg;
                bool mf = g_mod_failed;
                pthread_mutex_unlock(&g_mod_lock);
                bar = mbusy ? Status{C_GOLD, TR("Installing a mod...", "Instalando um mod...")}
                    : !mm.empty() ? Status{mf ? C_RED : C_GREEN, mm}
                    : Status{C_TEAL, TR("Changes apply from the next game start", "As mudanças valem a partir do próximo início do jogo")};
                if (back_key) g_tab = TAB_PLAY, g_focus_play = true;
            }

            // ================= Saves
            if (g_tab == TAB_SAVES) {
                // (not under a question: it asks about the save or backup that was there when it opened)
                if (!ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel)) import_save();  // (a folder picked or dropped: runs here, on the UI thread)
                save_export();
                static std::string last_msg;
                if (g_save_msg != last_msg) last_msg = g_save_msg, g_save_scanned = false;
                if (!g_save_scanned) saves_scan();
                float x = 56, gap = 20, cw = (W_ - 112 - gap) / 2, y = 88, h = H_ - 48 - 24 - y;
                panel(dl, x, y, cw, h);
                float ly = y + 22;
                ly += text(dl, F_H1, 32, x + 26, ly, C_TEXT, TR("Saves", "Saves")).y + 10;
                panel(dl, x + 26, ly, cw - 52, 96, IM_COL32(63, 208, 201, 26), IM_COL32(63, 208, 201, 90), 14);
                text(dl, F_SMALL, 12, x + 44, ly + 14, C_TEAL,
                     (std::string(TR("CURRENT SAVE  ·  PROFILE ", "SAVE ATUAL  ·  PERFIL ")) +
                      TRD(rt_profile_label(rt_profile(), g_pt))).c_str());
                std::string cur = g_save_time ? std::string(TR("Saved ", "Salvo em ")) + fmt_time(g_save_time)
                                              : TR("No save yet", "Nenhum save ainda");
                text(dl, F_H2, 20, x + 44, ly + 32, C_TEXT, cur.c_str());
                if (g_save_time) text(dl, F_BODY, 13, x + 44, ly + 66, C_SOFT,
                                      path_fit(fmt_size(g_save_bytes) + " · ", save0(), cw - 26 - 52 - 44 - 12).c_str());
                if (g_save_time && button("##delsave", "", x + cw - 26 - 52, ly + 30, 36, 36, BTN_GHOST, true, IC_TRASH)) ImGui::OpenPopup("##delsave_q");
                delete_question("##delsave_q", save0(), NULL, s);
                ly += 112;
                float bx = x + 26;
                if (button("##import", TR("Import save...", "Importar save..."), bx, ly, 0, 46, BTN_PRIMARY, true, IC_UP_ARROW,
                           F_LABEL, 15, false))
                    SDL_ShowOpenFolderDialog(picked_save, NULL, win, NULL, false);
                bx += ImGui::GetItemRectSize().x / g_s + 10;
                static const SDL_DialogFileFilter zip_f[] = {{"Zip", "zip"}};
                if (button("##export", TR("Export (.zip)", "Exportar (.zip)"), bx, ly, 0, 46, BTN_SECONDARY, g_save_time != 0,
                           IC_DOWN_ARROW)) {
                    static std::string zip_name;  // (the dialog keeps the pointer: the profile's name in it)
                    zip_name = rt_profile()[0] ? std::string("ZA Recomp save - ") + rt_profile() + ".zip" : "ZA Recomp save.zip";
                    SDL_ShowSaveFileDialog(picked_export, NULL, win, zip_f, 1, zip_name.c_str());
                }
                bx += ImGui::GetItemRectSize().x / g_s + 10;
                if (button("##opensave", TR("Open folder", "Abrir pasta"), bx, ly, 0, 46, BTN_SECONDARY, true, IC_FOLDER)) {
                    save_root_make();
                    reveal_folder(save_root());
                }
                ly += 64;
                const char *from = TR("Where from: a JKSV backup (modded Switch: JKSV/Pokémon Legends Z-A/...), a save from "
                                      "an emulator or from another copy of ZA Recomp. Choose the folder holding the file "
                                      "\"main\", or drop it (or a .zip) on this window. Your current save becomes a backup "
                                      "first, so nothing is lost. The save must be from the same game version or older.",
                                      "De onde: um backup do JKSV (Switch desbloqueado: JKSV/Pokémon Legends Z-A/...), um "
                                      "save de emulador ou de outra cópia do ZA Recomp. Escolha a pasta com o arquivo "
                                      "\"main\", ou arraste ela (ou um .zip) para esta janela. O save atual vira um backup "
                                      "antes, então nada se perde. O save precisa ser da mesma versão do jogo ou mais antiga.");
                float fh = text_size(F_BODY, 14, from, cw - 92).y;
                panel(dl, x + 26, ly, cw - 52, fh + 32, IM_COL32(255, 255, 255, 10), IM_COL32(255, 255, 255, 40), 14);
                text(dl, F_BODY, 14, x + 46, ly + 16, C_SOFT, from, cw - 92);
                ly += fh + 48;
                if (!g_save_msg.empty())
                    text(dl, F_BODY, 14, x + 26, ly, g_save_failed ? C_RED : C_GREEN, g_save_msg.c_str(), cw - 52);

                float rx = x + cw + gap;
                panel(dl, rx, y, cw, h);
                ImVec2 bt = text(dl, F_H2, 24, rx + 26, y + 22, C_TEXT, TR("Backups", "Backups"));
                text(dl, F_BODY, 13, rx + 36 + bt.x, y + 22 + bt.y - text_size(F_BODY, 13, "A").y - 4, C_MUTED,
                     TR("made on their own before an import or a restore", "feitos sozinhos antes de importar ou restaurar"));
                ImGui::SetCursorScreenPos(P(rx + 20, y + 30 + bt.y));
                ImGui::BeginChild("##backups", S(cw - 40, h - 46 - bt.y - 34), 0, ImGuiWindowFlags_NavFlattened);
                ImDrawList *cl = ImGui::GetWindowDrawList();
                static std::string confirm_dir, confirm_when;  // (the list can change under a question)
                if (g_backups.empty()) {
                    ImVec2 o = ImGui::GetCursorScreenPos();
                    cl->AddText(F_BODY, 14 * g_fb * g_s, ImVec2(o.x + 6 * g_s, o.y + 8 * g_s), C_MUTED,
                                TR("No backups yet.", "Nenhum backup ainda."));
                }
                for (size_t i = 0; i < g_backups.size(); i++) {
                    ImVec2 o = ImGui::GetCursorScreenPos();
                    ImVec2 save_o = g_o;
                    g_o = o;
                    float rw = cw - 56, rh = 58;
                    cl->AddRectFilled(P(0, 0), P(rw, rh), IM_COL32(255, 255, 255, 13), 12 * g_s);
                    icon(cl, IC_RESTORE, 26, 29, 20, C_MUTED);
                    text(cl, F_LABEL, 15, 50, 9, C_TEXT, fmt_time(g_backups[i].when).c_str());
                    text(cl, F_BODY, 12, 50, 32, C_MUTED, g_backups[i].dir.substr(g_backups[i].dir.find_last_of('/') + 1).c_str());  // (the bar below says where)
                    ImGui::PushID((int)i);
                    if (button("##restore", TR("Restore", "Restaurar"), rw - 172, 11, 116, 36, BTN_SECONDARY))
                        confirm_dir = g_backups[i].dir, ImGui::OpenPopup("##restore_q");
                    if (button("##delbackup", "", rw - 48, 11, 36, 36, BTN_GHOST, true, IC_TRASH))
                        confirm_dir = g_backups[i].dir, confirm_when = fmt_time(g_backups[i].when), ImGui::OpenPopup("##delbackup_q");
                    delete_question("##delbackup_q", confirm_dir, confirm_when.c_str(), s);
                    if (begin_question("##restore_q", s)) {
                        ImGui::PushTextWrapPos(0);
                        ImGui::TextUnformatted(TR("Restore this backup?", "Restaurar este backup?"));
                        ImGui::TextDisabled("%s", TR("The save you have now becomes a backup too.",
                                                     "O save que você tem agora também vira um backup."));
                        ImGui::PopTextWrapPos();
                        ImGui::Dummy(ImVec2(0, 10 * s));
                        if (ImGui::Button(TR("Restore", "Restaurar"), ImVec2(220 * s, 44 * s))) {
                            save_restore(confirm_dir);
                            ImGui::CloseCurrentPopup();
                        }
                        ImGui::SameLine();
                        if (question_no(TR("Cancel", "Cancelar"), 220, s))
                            ImGui::CloseCurrentPopup();
                        ImGui::EndPopup();
                    }
                    ImGui::PopID();
                    g_o = save_o;
                    ImGui::SetCursorScreenPos(ImVec2(o.x, o.y + (rh + 8) * g_s));
                    ImGui::Dummy(ImVec2(1, 0));
                }
                ImGui::EndChild();
#ifdef __linux__
                {   // (in the data folder, not next to ZA Recomp: an AppImage is read-only)
                    static std::string where;
                    where = std::string(rt_profile()[0] ? TR("This profile's saves live in ", "Os saves deste perfil ficam em ")
                                                        : TR("Saves live in ", "Os saves ficam em ")) + save_place();
                    bar = {C_TEAL, where.c_str()};
                }
#else
                if (rt_profile()[0]) {  // (another profile's: under profiles/, #371)
                    static std::string where;
                    where = std::string(TR("This profile's saves live in ", "Os saves deste perfil ficam em ")) + save_root();
                    bar = {C_TEAL, where.c_str()};
                } else
                    bar = {C_TEAL, TR("Saves live in the save folder next to ZA Recomp", "Os saves ficam na pasta save, ao lado do ZA Recomp")};
#endif
                if (back_key) g_tab = TAB_PLAY, g_focus_play = true;
            }

            // ================= Settings: the in-game menu's tabs (runtime/ui/menu.mm), in a panel
            if (g_tab == TAB_SETTINGS) {
                const float sc = menu_page_scale(ds.x, ds.y), fonts = io.FontGlobalScale;
                io.FontGlobalScale = sc * 0.75f;  // (as above, for the page's own scale)
                ImGui::SetCursorScreenPos(P(40, 80));
                ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.03f, 0.07f, 0.12f, 0.94f));
                ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 18 * g_s);
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(28 * sc, 22 * sc));
                ImGui::BeginChild("##settings", S(W_ - 80, H_ - 80 - 64), ImGuiChildFlags_AlwaysUseWindowPadding,
                                  ImGuiWindowFlags_NavFlattened);
                ImGui::PopStyleVar(2);
                ImGui::PopStyleColor();
                ImGui::PushFont(g_font_small);
                if (g_focus_page && !--g_focus_page) menu_tabs_focus(false);  // (open_settings)
                menu_tabs_draw(sc, g_font_small, g_font_menu, false, prelaunch_tab);
                if (menu_tabs_left_up()) g_focus_top = true;
                if (into_tabs) menu_tabs_focus(false);
                io.FontGlobalScale = fonts;
                ImGui::PopFont();
                ImGui::EndChild();
                bar = {C_TEAL, TR("Settings are saved as you change them · in game: F1", "As configurações são salvas na hora · no jogo: F1")};
                if (back_key && !controls_ui_took_back() && ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows)) {
                    bind_capture_cancel();
                    settings_save();
                    g_tab = TAB_PLAY, g_focus_play = true;
                }
            }

            // ================= About
            if (g_tab == TAB_ABOUT) {
                float x = 72, w = fminf(760, W_ - 144), y = 100;
                y += text(dl, F_H1, 40, x, y, C_TEXT, "ZA Recomp").y + 4;
                y += text(dl, F_LABEL, 16, x, y, C_GOLD_HI,
                          (std::string(TR("Version ", "Versão ")) + tag_label(LARECOMP_VERSION, false)).c_str()).y + 18;
                const char *about = TR("A native PC version of Pokémon Legends: Z-A made by static recompilation: the game's code is "
                                       "turned into native code for your PC, and the Switch's system and graphics are "
                                       "rebuilt around it. Built on LAS Recomp by Peiikai and its contributors, with "
                                       "Ryujinx as a reference.\n\nNo part of the game is included: you bring your own "
                                       "dump and keys. Pokémon and Nintendo Switch are trademarks of their owners; this "
                                       "project isn't affiliated with them.",
                                       "Uma versão nativa para PC de Pokémon Legends: Z-A feita por recompilação estática: o código "
                                       "do jogo vira código nativo para o seu PC, e o sistema e os gráficos do Switch são "
                                       "refeitos em volta dele. Feito sobre o LAS Recomp, do Peiikai e colaboradores, com "
                                       "o Ryujinx como referência.\n\nNenhuma parte do jogo vem junto: você usa o seu "
                                       "próprio dump e as suas chaves. Pokémon e Nintendo Switch são marcas dos seus donos; "
                                       "este projeto não tem ligação com eles.");
                y += text(dl, F_BODY, 16, x, y, C_SOFT, about, w).y + 26;
                if (button("##gh", TR("Project page (GitHub)", "Página do projeto (GitHub)"), x, y, 0, 48, BTN_SECONDARY))
                    SDL_OpenURL("https://github.com/Hexveil404/PokeZ-ARecomp");
                float bx2 = x + ImGui::GetItemRectSize().x / g_s + 12;
                if (button("##issues", TR("Report a problem", "Relatar um problema"), bx2, y, 0, 48, BTN_SECONDARY))
                    SDL_OpenURL("https://github.com/Hexveil404/PokeZ-ARecomp/issues");
                bx2 += ImGui::GetItemRectSize().x / g_s + 12;
                if (button("##logs", TR("Open the logs folder", "Abrir a pasta de logs"), bx2, y, 0, 48, BTN_SECONDARY, true, IC_FOLDER))
                    reveal_folder("logs");
                bar = {C_TEAL, TR("Thank you for playing!", "Obrigado por jogar!")};
                if (back_key) g_tab = TAB_PLAY, g_focus_play = true;
            }

            // ---- bottom bar: status, and a newer release when the update check found one
            dl = ImGui::GetWindowDrawList();
            dl->AddRectFilled(P(0, H_ - 48), P(W_, H_), IM_COL32(4, 10, 19, 185));
            dl->AddLine(P(0, H_ - 48), P(W_, H_ - 48), IM_COL32(255, 255, 255, 18), 1.2f * g_s);
            dl->AddCircleFilled(P(32, H_ - 24), 4.5f * g_s, bar.dot);
            text(dl, F_BODY, 14, 46, H_ - 24 - text_size(F_BODY, 14, "A").y / 2, C_SOFT, bar.text.c_str());
            {
                pthread_mutex_lock(&g_update_lock);
                std::string upd = g_update_tag, upd_url = g_update_url, upd_err = g_upd_error;
                long long upd_size = g_update_size;
                pthread_mutex_unlock(&g_update_lock);
                int ust = g_upd_state.load();
#ifdef _WIN32
                if (ust == UPD_DONE) {  // the new program, same command line; this one ends
                    rt_launcher_log("[update] starting the new version\n");
                    if (plat_relaunch()) exit(0);
                    rt_paths_restart();  // (could not start it detached: the old way, waited for)
                }
                static bool auto_upd = getenv("LARECOMP_UPDATE_AUTO") != NULL;  // (test) no click
                if (!upd.empty() && !upd_url.empty() && ust == UPD_IDLE && (auto_upd || g_update_go)) {
                    g_update_go = false;
                    g_upd_state = UPD_DOWNLOAD;
                    pthread_t t;
                    if (pthread_create(&t, NULL, upd_thread, NULL) == 0) pthread_detach(t);
                    else g_upd_state = UPD_IDLE;
                    ust = g_upd_state.load();
                }
#else
                (void)upd_url, (void)upd_size;
#endif
                if (ust != UPD_IDLE && ust != UPD_DONE) {  // (updating: its progress instead of the link)
                    std::string msg;
                    float frac = -1;  // the bar: done part, or -1 (unknown: a moving segment)
                    if (ust == UPD_DOWNLOAD) {
                        long long got = 0;
                        pthread_mutex_lock(&g_update_lock);
                        std::string zip = g_upd_zip;
                        pthread_mutex_unlock(&g_update_lock);
                        if (FILE *f = fopen(zip.c_str(), "rb")) { fseek(f, 0, SEEK_END); got = ftell(f); fclose(f); }
                        int pc = upd_size > 0 ? (int)(got * 100 / upd_size) : -1;
                        if (pc >= 0) frac = (pc > 100 ? 100 : pc) / 100.0f;
                        msg = std::string(TR("Downloading ", "Baixando a versão ")) + tag_label(upd, false) +
                              (pc >= 0 ? " — " + std::to_string(pc > 100 ? 100 : pc) + "%" : std::string("…"));
                    } else if (ust == UPD_UNPACK) msg = TR("Unpacking the update…", "Descompactando a atualização…");
                    else if (ust == UPD_INSTALL) msg = TR("Installing the update…", "Instalando a atualização…");
                    else msg = std::string(TR("Update failed (", "A atualização falhou (")) + upd_err +
                               TR(") — download it from the releases page", ") — baixe pela página de versões");
                    ImVec2 ms = text_size(F_LABEL, 14, msg.c_str());
                    float mx = W_ - 28 - ms.x, my = H_ - 24 - ms.y / 2;
                    if (ust != UPD_FAILED) {
                        float bw = 180, bx0 = mx - 16 - bw, by0 = H_ - 24 - 3;
                        dl->AddRectFilled(P(bx0, by0), P(bx0 + bw, by0 + 6), IM_COL32(255, 255, 255, 30), 3 * g_s);
                        if (frac >= 0) dl->AddRectFilled(P(bx0, by0), P(bx0 + bw * frac, by0 + 6), C_TEAL, 3 * g_s);
                        else {
                            float t = (float)fmod(SDL_GetTicks() / 1000.0, 1.4) / 1.4f, seg = bw * 0.3f, a = bx0 + (bw + seg) * t - seg;
                            float lo = a < bx0 ? bx0 : a, hi = a + seg > bx0 + bw ? bx0 + bw : a + seg;
                            if (hi > lo) dl->AddRectFilled(P(lo, by0), P(hi, by0 + 6), C_TEAL, 3 * g_s);
                        }
                    }
                    if (ust == UPD_FAILED) {
                        ImGui::SetCursorScreenPos(P(mx, my));
                        if (ui_invisible_button("##updfail", S(ms.x, ms.y), ImGuiButtonFlags_EnableNav)) SDL_OpenURL((RELEASE_PAGE + upd).c_str());
                        if (item_hot()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                    }
                    text(dl, F_LABEL, 14, mx, my, ust == UPD_FAILED ? C_GOLD : C_SOFT, msg.c_str());
                    upd.clear();  // (no link meanwhile)
                }
                pthread_mutex_lock(&g_update_lock);
                std::string updated = g_updated_tag;
                pthread_mutex_unlock(&g_update_lock);
                if (!updated.empty() && upd.empty() && ust == UPD_IDLE) {  // (just updated: said for this run)
                    std::string m = std::string(TR("Updated to version ", "Atualizado para a versão ")) + tag_label(updated, false);
                    ImVec2 ms = text_size(F_LABEL, 14, m.c_str());
                    float mx = W_ - 28 - ms.x, my = H_ - 24 - ms.y / 2;
                    dl->AddCircleFilled(P(mx - 12, H_ - 24), 4.5f * g_s, C_TEAL);
                    text(dl, F_LABEL, 14, mx, my, C_TEAL, m.c_str());
                }
                if (!upd.empty()) {
                    std::string link = std::string(TR("New version ", "Nova versão ")) + tag_label(upd, false) +
                                       (g_update_rebuild == 1 ? TR(" available (the game is compiled again) — see what's new",
                                                                   " disponível (o jogo é compilado de novo) — ver novidades")
                                                              : TR(" available — see what's new", " disponível — ver novidades"));
                    ImVec2 ls = text_size(F_LABEL, 14, link.c_str());
                    float lx2 = W_ - 28 - ls.x, ly2 = H_ - 24 - ls.y / 2;
                    ImGui::SetCursorScreenPos(P(lx2, ly2));
                    bool click = ui_invisible_button("##update", S(ls.x, ls.y), ImGuiButtonFlags_EnableNav);
                    bool hover = item_hot();
                    text(dl, F_LABEL, 14, lx2, ly2, hover ? C_GOLD_HI : C_GOLD, link.c_str());
                    if (hover) {
                        dl->AddLine(P(lx2, ly2 + ls.y), P(lx2 + ls.x, ly2 + ls.y), C_GOLD_HI, 1.2f * g_s);
                        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                    }
                    if (click) SDL_OpenURL((RELEASE_PAGE + upd).c_str());
#ifdef _WIN32
                    if (!upd_url.empty() && !busy) {  // "Update now" before it (not while the game code builds)
                        const char *bl = TR("Update now", "Atualizar agora");
                        ImVec2 bs = text_size(F_LABEL, 14, bl);
                        float bx = lx2 - 24 - bs.x - 20, by = H_ - 24 - (bs.y + 10) / 2;
                        ImGui::SetCursorScreenPos(P(bx, by));
                        bool go = ui_invisible_button("##updnow", S(bs.x + 20, bs.y + 10), ImGuiButtonFlags_EnableNav);
                        bool hot = item_hot();
                        dl->AddRectFilled(P(bx, by), P(bx + bs.x + 20, by + bs.y + 10), hot ? C_GOLD_HI : C_GOLD, 6 * g_s);
                        text(dl, F_LABEL, 14, bx + 10, by + 5, IM_COL32(8, 14, 24, 255), bl);
                        if (hot) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                        // asked first: what happens, and that the player's things stay (LARECOMP_LAUNCHER_SHOT=<f>:askupdate)
                        static bool shot_upd = getenv("LARECOMP_LAUNCHER_SHOT") && strstr(getenv("LARECOMP_LAUNCHER_SHOT"), ":askupdate");
                        if (go || shot_upd) ImGui::OpenPopup("##updask"), shot_upd = false;
                        ImGui::SetNextWindowPos(P(W_ / 2, H_ / 2), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
                        if (ImGui::BeginPopupModal("##updask", NULL, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar)) {
                            ImGui::PushFont(g_font_menu);
                            ImGui::TextColored(ImVec4(1, 0.72f, 0.4f, 1), "%s", (std::string(TR("Update to version ", "Atualizar para a versão ")) +
                                                                                 tag_label(upd, false) + "?").c_str());
                            ImGui::PopFont();
                            if (upd_size > 0)
                                ImGui::Text(TR("ZA Recomp downloads it (%.0f MB) from GitHub, replaces its program files and opens again.",
                                               "O ZA Recomp baixa a versão nova (%.0f MB) do GitHub, troca os arquivos do programa e abre de novo."),
                                            upd_size / 1e6);
                            else
                                ImGui::Text("%s", TR("ZA Recomp downloads it from GitHub, replaces its program files and opens again.",
                                                     "O ZA Recomp baixa a versão nova do GitHub, troca os arquivos do programa e abre de novo."));
                            if (g_update_rebuild == 1) {  // (the release's notes: another game-code id)
                                ImGui::Spacing();
                                ImGui::TextColored(ImVec4(1, 0.72f, 0.4f, 1), "%s",
                                                   TR("This version changes the game code: after updating, the game is compiled again\n"
                                                      "before you can play (about 10 to 30 minutes, once). Update now, or later?",
                                                      "Esta versão muda o código do jogo: depois de atualizar, o jogo é compilado de novo\n"
                                                      "antes de você poder jogar (de 10 a 30 minutos, uma vez). Atualizar agora ou depois?"));
                                ImGui::TextDisabled("%s", TR("Saves, mods and settings are kept as they are.",
                                                             "Saves, mods e configurações ficam como estão."));
                            } else if (g_update_rebuild == 0) {
                                ImGui::TextDisabled("%s", TR("No new compile of the game: saves, mods, settings and the compiled game are kept as they are.",
                                                             "Sem compilar o jogo de novo: saves, mods, configurações e o jogo já compilado ficam como estão."));
                            } else {
                                ImGui::TextDisabled("%s", TR("Saves, mods and settings are kept as they are. If this version changes the game code,\n"
                                                             "the game is compiled again when it opens (10 to 30 minutes, once).",
                                                             "Saves, mods e configurações ficam como estão. Se esta versão mudar o código do jogo,\n"
                                                             "o jogo é compilado de novo ao abrir (de 10 a 30 minutos, uma vez)."));
                            }
                            ImGui::Spacing();
                            if (ImGui::Button(g_update_rebuild == 1 ? TR("Update now", "Atualizar agora") : TR("Update", "Atualizar"),
                                              ImVec2(220 * g_s, 0)))
                                g_update_go = true, ImGui::CloseCurrentPopup();
                            ImGui::SameLine();
                            ImGui::SetItemDefaultFocus();
                            if (ImGui::Button(g_update_rebuild == 1 ? TR("Later", "Depois") : TR("Cancel", "Cancelar"), ImVec2(220 * g_s, 0)) ||
                                ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false))
                                ImGui::CloseCurrentPopup();
                            ImGui::EndPopup();
                        }
                    }
#endif
                }
            }
            if (const char *f = getenv("LARECOMP_LAUNCHER_FONT")) {  // (test) which typeface this window shows
                const char *b = strrchr(f, '/');
                dl->AddText(P(8, 70), IM_COL32(255, 255, 255, 255), b ? b + 1 : f);
            }
            ImGui::End();
            ImGui::PopStyleColor();
            osk_draw(g_font_menu, s * 0.7f);  // (a text field activated with the controller)
            typed_before = ui_text_busy();

            ImGui::Render();
            if (g_script_play) play = true, g_script_play = false;
            if (g_script_exit) { SDL_Delay(1000); hdp_stop_wait(); exit(0); }  // (its last picture is written on a thread)
            if (ap_frames && --ap_frames == 0) play = true;  // (test: LARECOMP_LAUNCHER_AUTOPLAY=<n>)
            import_fonts();  // (a pick lands whichever page is shown: the dialog answers on its own thread)
#ifdef __APPLE__
            ImGui_ImplMetal_RenderDrawData(ImGui::GetDrawData(), cb, enc);
            [enc endEncoding];
            id<MTLTexture> shot = nil;
            if (shot_at && ++frame == shot_at) {
                MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:drawable.texture.pixelFormat
                                             width:drawable.texture.width height:drawable.texture.height mipmapped:NO];
                td.storageMode = MTLStorageModeShared;
                shot = [dev newTextureWithDescriptor:td];
                id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
                [bl copyFromTexture:drawable.texture toTexture:shot];
                [bl endEncoding];
            }
            [cb presentDrawable:drawable];
            [cb commit];
            if (shot) {
                [cb waitUntilCompleted];
                save_png(shot, getenv("LARECOMP_SHOT_PATH") ? getenv("LARECOMP_SHOT_PATH") : "build/launcher.png");
                exit(0);
            }
#else
            ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), (VkCommandBuffer)vk_frame_cmd());
            bool shot = shot_at && ++frame == shot_at;
            const char *shot_path = getenv("LARECOMP_SHOT_PATH") ? getenv("LARECOMP_SHOT_PATH") : "build/launcher.png";
            if (shot) remove(shot_path);  // (an old one mustn't pass for this one below)
            vk_frame_end(shot ? shot_path : g_script_shot.empty() ? NULL : g_script_shot.c_str());
            g_script_shot.clear();
            if (shot) {  // (the PNG is written on a thread of its own: wait for it, or exit could cut it off)
                for (long last = -1, i = 0; i < 100; i++) {
                    SDL_Delay(50);
                    struct stat st;
                    long size = stat(shot_path, &st) == 0 ? (long)st.st_size : -1;
                    if (size > 0 && size == last) break;
                    last = size;
                }
                exit(0);
            }
#endif
        }
    }
    // play: hand the window to the game
    menu_fullscreen_play();
    hdp_stop_wait();  // (the HD texture pack being made: the game needs the graphics card; it goes on next time)
    hdp_frame();
    settings_save();
    xbox_layout_before_play();
#ifdef __APPLE__
    ImGui_ImplMetal_Shutdown();
#else
    // (the team icons' ImTextureIDs are descriptor sets from the backend's pool, gone with it: after "return to the
    // start screen" the next start screen drew them through freed sets and NVIDIA's driver crashed at 0x104, #142.
    // Made again from the PNGs next time; their few small images stay allocated - a handful per return)
    g_party_icons.clear();
    vk_imgui_backend_shutdown();
#endif
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext(ctx);
    ImGui::SetCurrentContext(prev_ctx);
    g_start_screen = 0;
}
