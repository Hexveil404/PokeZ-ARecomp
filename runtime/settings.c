#include "settings.h"
#include <SDL3/SDL.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <sys/stat.h>
#include <pthread.h>
#ifdef _WIN32
#include <windows.h>
#endif

#include "hle.h"
#include "input_bind.h"
#include "profiles.h"
#include "ui/frame_rates.h"

#define SETTINGS_FILE settings_file()

// The profile's larecomp.ini (runtime/profiles.c); LARECOMP_SETTINGS=<path>: another settings file (test runs never
// touch the player's)
static const char *settings_file(void) { return rt_settings_path(); }

const char *const g_enemy_colour_modes[N_ENEMY_COLOUR_MODES] = {"Off", "Random per seed", "Random every load"};
static const char *const k_enemy_colour_keys[N_ENEMY_COLOUR_MODES] = {"off", "seed", "load"};  // (larecomp.ini)
const char *const g_screen_filters[N_SCREEN_FILTERS] = {"Off", "Game Boy", "Game Boy Color", "Grayscale"};
static const char *const k_screen_filter_keys[N_SCREEN_FILTERS] = {"off", "gameboy", "gameboy_color", "grayscale"};  // (else: off)

unsigned g_gpu_vendor;
bool g_gpu_dozen;
bool g_gpu_radv;
static bool g_windowed;  // (the file says fullscreen = 0)
bool g_settings_fresh;  // (settings_load found no settings file: a first start)
signed char g_gpu_compat_auto[GPU_COMPAT_N] = {-1, -1, -1, -1, -1, -1, -1, -1};
void gpu_compat_note(int feature, bool on) {
    static const char *const names[GPU_COMPAT_N] = {"dynamic vertex input", "CPU / GPU overlap", "straight-line shaders",
        "skinning mirror", "robust GPU access", "early texture uploads", "prepare shaders at start", "page tracking outside the window"};
    if (feature < 0 || feature >= GPU_COMPAT_N) return;
    const bool chosen = g_settings.gpu_compat[feature] != GPU_AUTO;
    if (!chosen) g_gpu_compat_auto[feature] = on;
    LOG("[compat] %s: %s (%s)\n", names[feature], on ? "on" : "off", chosen ? "chosen" : "auto");
}
// What Auto stands for, for the features with no rule of their own (vulkan/device.c, exec.c)
bool gpu_feature_auto(int feature) {
    // On, but robust access 2 on AMD GPUs - with it the RX 9070 XT on driver 26.10.1 lost the device entering the
    // world ("read invalid 0xbeefdeadc000", #39: restored alone of the four, it crashed; the other three didn't) - and
    // the shaders prepared at the start on AMD GPUs: every battle fault with an AMD log (GPU page fault in the driver's
    // own memory, Focus Blast on an RX 9060 XT every time: #63; #92) came from a run that prepared them, and the same
    // player's runs without them, a long one too, never faulted. (The pipelines are then built as the game first uses
    // them: a short hitch the first time an effect shows.)
    // DirectX 12 through Dozen: prepared, on AMD too (the faults above are AMD's Vulkan driver, which Dozen doesn't use).
    // Its compiles are slow (SPIR-V -> DXIL -> the driver's: 10.2 s for 186 pipelines in one session's battles, up to
    // 732 ms a frame, and draws whose pipeline is still building are skipped - the scenery blinked out and back), so
    // built as the game used them they made every battle move hitch. Prepared: 0.46 s at the start with its pipeline
    // cache warm (2950 pipelines, RTX 4060 Ti; the first start after switching builds them all once). (The early failures
    // in its shader compiler were the 512 MB storage-buffer limit, since bound in windows: 2 of 2988 fail now.)
    // Mesa's RADV (Linux, the Steam Deck): prepared too. Those faults are all from AMD's Windows driver, and from before
    // 5234941: prepared programs read stencil / integer textures through a float sampler until then, which only happened
    // with them on. Without them a fight built 113 shaders as it went, on a Steam Deck with nothing built yet.
    if ((g_gpu_dozen || g_gpu_radv) && feature == GPU_SHADER_PREP) return true;
    return !(g_gpu_vendor == 0x1002 && (feature == GPU_ROBUST2 || feature == GPU_SHADER_PREP));
}
bool gpu_feature_on(int feature, const char *env) {
    const char *e = env ? getenv(env) : NULL;
    if (e && *e) return atoi(e) != 0;
    int cs = feature >= 0 && feature < GPU_COMPAT_N ? g_settings.gpu_compat[feature] : GPU_AUTO;
    if (cs != GPU_AUTO) return cs == GPU_ON;
    return gpu_feature_auto(feature);
}

static const char *const k_floors[FLOOR_N] = {"auto", "low", "high", "full"};
static const char *const k_aspects[] = {"auto", "original", "4:3", "16:10", "21:9"};  // (ASPECT_*)
Settings g_settings = {
    .aspect = ASPECT_AUTO,
    .hud_width = HUD_WIDTH_AUTO,
    .fullscreen = false,
    .volume = 1.0f,
    .reverb = true,
    .movie_audio = true,
    .rumble = true,
    .rumble_strength = 100,
    .controller_light = true,
    .menu_confirm = MENU_CONFIRM_CONTROLLER,
    .show_fps = 0,
    .mystery_gift = false,  // (F1 > Online > Mystery Gift: on, the game sees a connection and the gift list is fetched)
    .fps60_lock = true,  // ("Drop to 30 fps when needed" off unless the player turns it on)
    .background_fps = -1,
    .smooth_anim = true,  // (Pokémon Z-A 2.0.2: distant characters animate every frame)
    .draw_dist = 100,  // (the game's own draw distances: #190's option off)
    .appear_dist = 100, .load_dist = 100, .people_limit = 20,
    .dof = true, .bloom = true, .fov = FOV_GAME,
    .frame_dt = true,    // (Pokémon Z-A: the world step from a wall-clock accumulator - the same speed at any frame rate)
    .tex_hd = true,
    .tex_hd_cache_mb = 512,
    .taa_render = 100,
    .dlss_render = 67,
    .xess_render = 59,
    .dlss_model = 0,  // (auto: DLSS's own pick for the quality mode, as before this setting existed)
    .shadow_res = 1,
    .shadow_sharp = 1,
    .gtao_strength = 100,
    .ssgi_strength = 100,
    .inv_keys = true,
    .tracker = true,
    .tracker_filters = -1,
    .chaos_letters = CHAOS_LETTERS_MAP,
    .diff_damage = 1.0f,
    .mouse_camera = MOUSE_CAM_CAPTURED,
    .mouse_sens = 1.0f,
    .lstick_deadzone = 10,
    .lstick_outer = 90,
    .walk_speed = 1.0f,
    .walk_speed_dungeons = false,
    .upscaler = UPSCALE_SHARP,  // (MetalFX on macOS, AMD FSR 1 on Windows)
    .upscaler_auto = true,
    .res_auto = true,
    .hdr_peak = 600,
    .hdr_paper = 200,
    .livesplit_host = "localhost:16834",
#ifndef __APPLE__
    .bg_input = true,  // (as before the setting; on macOS it needs Input Monitoring permission, so Off there)
#endif
};

// The game's own text languages: its RomFS carries these per region (regionUS/USen|USes|USfr, regionEU/EUen|EUes|...,
// regionJP/JPja, regionKR/KRkr, regionTW/TWch, regionCN/CNch), and the game picks one from the system language it
// reads back (runtime/services/am.c), exactly as it does on the console. Codes as the Switch reports them, except for
// the Chinese ones: the game only recognizes zh-Hans / zh-Hant and falls back to Japanese when told zh-CN / zh-TW.
const char *const g_language_codes[N_LANGUAGES] = {"auto", "ja", "en-US", "es", "fr", "de", "it", "nl", "ru", "ko",
                                                   "zh-Hans", "zh-Hant"};
const char *const g_language_names[N_LANGUAGES] = {"Auto", "Japanese", "English", "Spanish", "French", "German",
                                                   "Italian", "Dutch", "Russian", "Korean", "Chinese (Simplified)",
                                                   "Chinese (Traditional)"};

// LANG_AUTO: the host's own language (LANG=es_ES.UTF-8 -> es), en-US when it is none of the game's. Linux only:
// macOS / Windows apps get no locale variables from the system, so Auto is English there (pick one in settings).
static const char *host_language(void) {
#ifndef __linux__
    return "en-US";
#endif
    const char *e = getenv("LC_ALL");
    if (!e || !*e) e = getenv("LC_MESSAGES");
    if (!e || !*e) e = getenv("LANG");
    if (!e || !*e || !strcmp(e, "C") || !strcmp(e, "POSIX")) return "en-US";
    if (!strncmp(e, "zh", 2) && (!e[2] || strchr("_-.@", e[2]))) {
        char locale[64];
        snprintf(locale, sizeof locale, "%s", e);
        locale[strcspn(locale, ".@")] = 0;
        for (char *p = locale; *p; ++p) *p = (char)tolower((unsigned char)*p);
        bool traditional = false;
        char *next;
        for (char *part = strtok_r(locale, "_-", &next); part; part = strtok_r(NULL, "_-", &next)) {
            // An explicit script takes precedence over the region, e.g. zh-Hans-HK.
            if (!strcmp(part, "hant")) return "zh-Hant";
            if (!strcmp(part, "hans")) return "zh-Hans";
            if (!strcmp(part, "tw") || !strcmp(part, "hk") || !strcmp(part, "mo")) traditional = true;
        }
        return traditional ? "zh-Hant" : "zh-Hans";
    }
    char l[8] = {0};
    size_t n = 0;
    for (const char *p = e; *p && *p != '.' && *p != '@' && *p != '_' && n < sizeof l - 1; p++) l[n++] = *p;
    static const struct { const char *loc, *code; } map[] = {{"ja", "ja"}, {"ko", "ko"}, {"ru", "ru"}, {"nl", "nl"},
                                                             {"de", "de"}, {"it", "it"}, {"fr", "fr"}, {"es", "es"}};
    for (size_t i = 0; i < sizeof map / sizeof *map; i++)
        if (!strcmp(l, map[i].loc)) return map[i].code;
    return "en-US";
}

const char *settings_language(void) {
    int i = g_settings.language;
    return i > LANG_AUTO && i < N_LANGUAGES ? g_language_codes[i] : host_language();
}

const char *settings_language_name(void) {
    const char *c = settings_language();
    for (int i = 0; i < N_LANGUAGES; i++)
        if (!strcmp(c, g_language_codes[i])) return g_language_names[i];
    return "English";
}

int g_default_upscaler = UPSCALE_SHARP;
static const char *const sharpen_names[SHARPEN_N] = {"auto", "off", "low", "medium", "high"};  // (the ini)
static const char *const taa_names[] = {"game", "fsr2", "dlaa", "fsr3", "fsr4", "xess"};  // (the ini, TAA_*)
#define TAA_N (int)(sizeof taa_names / sizeof *taa_names)
int g_default_res_mode = RES_MATCH;
bool g_gpu_integrated;

static const char *res_name(int m) {
    static char n[8];
    if (m >= 1 && m <= 8) { snprintf(n, sizeof n, "%dx", m); return n; }
    if (m == RES_PCT) { snprintf(n, sizeof n, "%d%%", g_settings.render_pct); return n; }
    return m == RES_X15 ? "1.5x" : m == RES_DYNAMIC ? "dynamic" : m == RES_Q75 ? "75%" : m == RES_Q50 ? "50%" : m == RES_Q25 ? "25%" : "match";
}

const char *settings_res_name(int m) { return res_name(m); }  // ("1.5x", "75%", "match"...: the ini's words)

// ---- Resolution and Render scale (settings.h)
static int g_display_w, g_display_h;  // (0: not known)
static int g_modes[MAX_DISPLAY_MODES][2], g_mode_n;
// (Aspect ratio other than Auto: the picture is a box of that shape in the display. Auto fills it, but an upright
// one has a 16:9 box: widescreen_allowed_for)
static void picture_fit(int aspect, double *w, double *h) {
    static const double shapes[] = {0, 16.0 / 9, 4.0 / 3, 1.6, 64.0 / 27};  // (ASPECT_*)
    const double shape = aspect > 0 && aspect < 5 ? shapes[aspect] : *h > *w ? 16.0 / 9 : 0;
    if (shape <= 0 || *w <= 0 || *h <= 0) return;
    if (*w > *h * shape * 1.02) *w = *h * shape;
    else if (*w * 1.02 < *h * shape) *h = *w / shape;
}
static void picture_box(int aspect, int *w, int *h) {
    double bw = *w, bh = *h;
    picture_fit(aspect, &bw, &bh);
    *w = (int)(bw + .5), *h = (int)(bh + .5);
}

void settings_display(int w, int h, const int (*modes)[2], int n) {
    g_display_w = w, g_display_h = h;
    n = n < 0 ? 0 : n > MAX_DISPLAY_MODES ? MAX_DISPLAY_MODES : n;
    if (n) memcpy(g_modes, modes, (size_t)n * sizeof *modes);  // (read by the render thread: the count last)
    g_mode_n = n;
}

static double g_window_w, g_window_h;
void settings_window(double w, double h) { g_window_w = w, g_window_h = h; }

// The usual sizes, for a display that doesn't report one (Wayland) or only bigger ones: of its shape, 2560x1440 at 16:9
static const int usual_lines[] = {2160, 1440, 1080, 900, 720};
enum { N_USUAL = sizeof usual_lines / sizeof *usual_lines };
static int usual_width(int lines, int w, int h) { return (int)((double)lines * w / h / 2 + .5) * 2; }
static bool usual_size(int mw, int mh) {
    int w, h;
    for (int i = 0; i < N_USUAL && settings_native(&w, &h); i++)
        if (mh == usual_lines[i]) return abs(mw - usual_width(mh, w, h)) <= 2;
    return false;
}

int settings_res_sizes(int w, int h, int (*out)[2], int most) {
    int n = 0;
    const int dh = g_display_h > 0 ? g_display_h : h;
    // (from -1: the size set too, if it is a usual one. It keeps its lines in another Aspect ratio, settings_aspect_set)
    for (int i = -1; i < g_mode_n; i++) {
        const int mw = i < 0 ? g_settings.res_w : g_modes[i][0], mh = i < 0 ? g_settings.res_h : g_modes[i][1];
        // (the same shape within 2%, as picture_box; smaller than Native; about half the display's height: 640x480 on 800)
        if (mw <= 0 || mh <= 0 || mw > w || mh > h || (mw >= w - 2 && mh >= h - 2) || (i < 0 ? !usual_size(mw, mh) : mh * 100 < dh * 47) ||
            (double)mw * h > (double)mh * w * 1.02 || (double)mw * h * 1.02 < (double)mh * w)
            continue;
        int at = 0;
        while (at < n && (out[at][1] > mh || (out[at][1] == mh && out[at][0] > mw))) at++;
        if ((at < n && out[at][0] == mw && out[at][1] == mh) || at >= most) continue;  // (once, whatever the refresh rate)
        if (n < most) n++;
        memmove(out + at + 1, out + at, (size_t)(n - at - 1) * sizeof *out);
        out[at][0] = mw, out[at][1] = mh;
    }
    return n;
}

static bool res_fits(double w, double h, int rw, int rh) {
    // (only a size of the picture's own shape inside it: in a window Native is the window)
    int list[64][2];
    if (!rw || !rh || g_display_w <= 0 || g_display_h <= 0) return false;
    const int n = settings_res_sizes((int)(w + .5), (int)(h + .5), list, 64);
    for (int i = 0; i < n; i++)
        if (list[i][0] == rw && list[i][1] == rh) return true;
    return false;
}
bool settings_res_box(double w, double h, int *bw, int *bh) {
    if (!res_fits(w, h, g_settings.res_w, g_settings.res_h)) return false;
    *bw = g_settings.res_w, *bh = g_settings.res_h;
    return true;
}

bool settings_native(int *w, int *h) {
    if (g_display_w <= 0 || g_display_h <= 0) return false;
    *w = g_display_w, *h = g_display_h;
    picture_box(g_settings.aspect, w, h);
    return true;
}
bool settings_aspect_offered(int aspect) {
    static const double shapes[] = {0, 16.0 / 9, 4.0 / 3, 1.6, 64.0 / 27};  // (ASPECT_*)
    const int dw = g_display_w, dh = g_display_h;
    if (aspect <= ASPECT_AUTO || aspect > ASPECT_21_9 || !g_mode_n || dw <= 0 || dh <= 0) return true;
    for (int i = -1; i < g_mode_n; i++) {  // (-1: the display's own)
        const int w = i < 0 ? dw : g_modes[i][0], h = i < 0 ? dh : g_modes[i][1];
        if (w <= dw && h <= dh && h * 100 >= dh * 47 && fabs((double)w / h / shapes[aspect] - 1) <= 0.02) return true;
    }
    return false;
}
int settings_aspect_rows(int out[5], int *cur) {
    static const int all[] = {ASPECT_AUTO, ASPECT_4_3, ASPECT_16_10, ASPECT_ORIGINAL, ASPECT_21_9};
    int n = 0;
    *cur = 0;
    for (int i = 0; i < 5; i++) {
        if (all[i] != g_settings.aspect && !settings_aspect_offered(all[i])) continue;
        if (all[i] == g_settings.aspect) *cur = n;
        out[n++] = all[i];
    }
    return n;
}
// FSR or XeSS draws smaller than the picture (at 100%, Native AA, it doesn't)
bool settings_temporal_upscaling(void) {
    if (g_settings.taa == TAA_GAME || g_settings.taa == TAA_DLAA) return false;
    return (g_settings.taa == TAA_XESS ? g_settings.xess_render : g_settings.taa_render) < 100;
}
static int native_lines(void) {
    int w, h;
    return settings_native(&w, &h) ? h : 0;
}
int settings_res_most_lines(void) { return 2 * native_lines(); }
// (output_scale.c: N times 720 lines in handheld mode, else 1080; without upscaling 1x is 720 on a GPU in the processor,
// and 3x, 4x are 200% of the display at most)
int settings_fixed_lines(int mode, bool up, bool handheld) {
    const int one = handheld || (mode == 1 && g_gpu_integrated && !up) ? 720 : 1080, most = settings_res_most_lines();
    const int lines = mode == RES_X15 ? one * 3 / 2 : mode * one;
    return !up && mode >= 3 && mode <= 8 && most > 0 && lines > most ? most : lines;
}

extern bool am_wants_handheld(void) __attribute__((weak));  // (services/am.c)
int settings_render_pct(int m) {
    return m == RES_Q75 ? 75 : m == RES_Q50 ? 50 : m == RES_Q25 ? 25 : m == RES_PCT ? g_settings.render_pct : 100;
}
static VideoSize size_in(double w, double h, int size, bool up, int rw, int rh, bool stopped) {
    int nw = 1920, nh = 1080;
    const bool display = settings_native(&nw, &nh);
    if (w <= 0 || h <= 0) w = nw, h = nh;
    picture_fit(g_settings.aspect, &w, &h);
    if (fabs(w / h / (16.0 / 9) - 1) <= 0.005) w = fmin(w, h * 16 / 9), h = w * 9 / 16;  // (output_scale: not reshaped)
    VideoSize s = {.pct = settings_render_pct(size), .out = OUT_NATIVE, .out_w = w, .out_h = h};
    const double shape = w / h;
    double full = h;
    if (res_fits(w, h, rw, rh) && rh < h) full = rh, s.out = OUT_SET;
    else if (display && res_fits(nw, nh, rw, rh)) s.out = OUT_FULLSCREEN;
    if (s.out != OUT_NATIVE) s.out_w = rw, s.out_h = rh;
    if (size == RES_X15 || (size >= 1 && size <= 8)) {  // (lines of its own, whatever the window and Output resolution)
        full = h;
        s.h = settings_fixed_lines(size, up, am_wants_handheld && am_wants_handheld());
        s.pct = (int)lround(s.h * 100 / h);
    } else s.h = full * s.pct / 100;
    if (stopped && s.h > full) s.h = full;
    s.w = s.h * shape;
    return s;
}
VideoSize settings_video_size(int size, bool up, bool stopped) {
    // (with Fullscreen on the display, also while the window isn't there yet: a first start's waits for PLAY)
    const bool full = g_settings.fullscreen && g_display_w > 0;
    return size_in(full ? 0 : g_window_w, full ? 0 : g_window_h, size, up, g_settings.res_w, g_settings.res_h, stopped);
}
static VideoChoice choice_of(const Settings *s, bool any_rate);
static bool own_upscaler(const Settings *s) { return choice_of(s, true).up != VUP_OFF; }
// The width of a picture with that many lines in the shape of w x h: of a size that the display reports, else a usual one
static int width_of(int lines, int w, int h) {
    int list[64][2], width = 0;
    const int n = settings_res_sizes(w, h, list, 64);
    for (int i = 0; i < n; i++)
        if (list[i][1] == lines) width = list[i][0];
    return width ? width : usual_width(lines, w, h);
}
// The player's upscaling stays. (Not with the Steam Deck's preset, measured without one)
bool settings_video_keeps(void) { return own_upscaler(&g_settings) && g_video_rec.profile != VPROF_DECK; }
VideoSize settings_video_rec_size(void) {
    int w = g_video_rec.w, h = g_video_rec.h;  // (Native with Aspect ratio Auto, whatever is in use)
    const char *e = getenv("LARECOMP_VIDEO_DISPLAY");
    if (g_display_w > 0 && g_display_h > 0 && !(e && *e)) w = g_display_w, h = g_display_h, picture_box(ASPECT_AUTO, &w, &h);  // (another one since)
    return (VideoSize){.pct = 100, .out = OUT_NATIVE, .w = w, .h = h, .out_w = w, .out_h = h};
}
void settings_render_set(int pct) {
    g_settings.res_mode = pct == 100 ? RES_MATCH : pct == 75 ? RES_Q75 : pct == 50 ? RES_Q50 : pct == 25 ? RES_Q25 : RES_PCT;
    g_settings.render_pct = pct;
    g_settings.res_auto = false;
}

// The resolution lines as read with a `render` line: written back while the display isn't known (what they say depends
// on it)
static struct { int res_mode, res_w, res_h, render_pct; bool up_dynamic; char word[16], render[72]; } g_file;

// An older file (no `render` line: v0.1.34 writes none, and drops one) had two sizes: `resolution`, and output_resolution
// in its place while upscaling rebuilt the picture. One is taken, once. With DLSS chosen that is known only with the
// device (settings_dlss_known); till then its lines are written back as read
static struct { bool pending, res_auto, game_drs; int res_mode, out_mode, dyn_key, shown[10]; char word[16], out_word[16]; } g_old;
extern bool vk_dlss_there(void) __attribute__((weak));  // (nvn/vulkan/dlaa.c)

// What the player can change on the start screen
static void old_shown(int *v) {
    const int now[10] = {g_settings.res_mode, g_settings.render_pct, g_settings.res_w, g_settings.res_h, g_settings.upscaler,
                         g_settings.taa, g_settings.taa_render, g_settings.dlss_render, g_settings.xess_render, g_settings.up_dynamic};
    memcpy(v, now, sizeof now);
}
static bool old_untouched(void) {
    int now[10];
    old_shown(now);
    return !memcmp(now, g_old.shown, sizeof now);
}
// (v0.1.34 has neither FSR nor XeSS on macOS: a copied file's doesn't run there)
static bool old_temporal(void) {
#if defined(__APPLE__) || defined(LARECOMP_NO_TEMPORAL)  // (the second: tools/test_resolution.py)
    return false;
#else
    return settings_temporal_upscaling();
#endif
}
// As v0.1.34: upscaling rebuilds at output_resolution (Dynamic there by its own key), else `resolution` and its dynamic
static void old_pick(bool up, bool dynamic) {
    g_settings.res_mode = up ? g_old.out_mode : g_old.res_mode;
    g_settings.res_auto = !up && g_old.res_auto;
    g_settings.up_dynamic = dynamic || g_old.game_drs || (up ? g_old.dyn_key > 0 : g_old.res_mode == RES_DYNAMIC);
    if (g_settings.res_mode == RES_DYNAMIC) g_settings.res_mode = RES_MATCH;
}
void settings_dlss_known(bool runs) {
    if (g_old.pending && old_untouched()) old_pick(runs || old_temporal(), false);  // (FSR behind DLSS runs in its place)
    g_old.pending = false;
}

int settings_water_floor(int lines, bool others) {
    static bool few;  // (with Dynamic the lines change while playing: not back and forth around 1200)
    few = lines <= (few ? 1300 : 1200);
    const int f = g_settings.water_floor;
    return f == FLOOR_FULL ? 1 : f == FLOOR_HIGH || (f == FLOOR_AUTO && few && others) ? 2 : 0;
}

// The `resolution` line: one of the words older versions know, for the nearest picture to what Output resolution and Render
// scale come to on this display (1080 lines where it isn't known). What they can't say goes in the `render` line
static const char *older_word(void) {
    const int m = g_settings.res_mode;
    if (g_settings.up_dynamic && !settings_temporal_upscaling()) return "dynamic";  // (with DLSS chosen too: it may not run)
    if (m != RES_PCT && !g_settings.res_w) return res_name(m);
    const int nh = native_lines() > 0 ? native_lines() : 1080;
    const double pct = (double)settings_render_pct(m) * (g_settings.res_h ? g_settings.res_h : nh) / nh;
    if (pct <= 100) return pct < 37.5 ? "25%" : pct < 62.5 ? "50%" : pct < 87.5 ? "75%" : "match";
    const double lines = pct * nh / 100;
    return lines < 1350 ? "1x" : lines < 1890 ? "1.5x" : lines < 2700 ? "2x" : lines < 3780 ? "3x" : "4x";
}
// The output_resolution line, which v0.1.34 draws at while upscaling: the nearest of its sizes
static const char *older_output(void) {
    const int m = g_settings.res_mode;
    if ((m >= 1 && m <= 8) || m == RES_X15) return res_name(m);
    const int nh = native_lines() > 0 ? native_lines() : 1080;
    const double lines = (double)settings_render_pct(m) * (g_settings.res_h ? g_settings.res_h : nh) / 100;
    const int size[] = {nh, 1080, 1620, 2160, 3240, 4320}, mode[] = {RES_MATCH, 1, RES_X15, 2, 3, 4};
    int best = 0;
    for (int i = 1; i < 6; i++)
        if (fabs(lines - size[i]) < fabs(lines - size[best])) best = i;
    return res_name(mode[best]);
}

void settings_resolve_defaults(bool integrated) {
    const char *e = getenv("LARECOMP_INTEGRATED");
    if (e && *e) integrated = atoi(e) != 0;
    g_gpu_integrated = integrated;
    g_default_upscaler = integrated ? UPSCALE_BILINEAR : UPSCALE_SHARP;
    g_default_res_mode = RES_MATCH;  // (Dynamic is not a default until it is reliable: user 2026-10-18)
    if (g_settings.upscaler_auto) g_settings.upscaler = g_default_upscaler;
    if (g_settings.res_auto) g_settings.res_mode = g_default_res_mode;
    LOG("[settings] %s GPU: upscaler %s (%s), resolution %s (%s), anti-aliasing %s\n", integrated ? "integrated" : "discrete / other",
        g_settings.upscaler == UPSCALE_BILINEAR ? "bilinear" : g_settings.upscaler == UPSCALE_FSR1 ? "fsr1"
        : g_settings.upscaler == UPSCALE_DLSS ? "dlss" : "metalfx",
        g_settings.upscaler_auto ? "default" : "chosen", res_name(g_settings.res_mode), g_settings.res_auto ? "default" : "chosen",
        g_settings.antialias == AA_SMAA ? "smaa" : "off");
}

// ---- recommended video settings (settings.h VideoRec)
// The profile comes from the GPU first (integrated or dedicated, video memory, the model number in its name), then the
// CPU's threads (the game code's speed is what 60 FPS needs) and the RAM (the game takes 6-8 GB) can only lower it. It
// decides the frame limit:
//   Light   30 FPS, plain texture filtering
//   Medium  60 FPS
//   High    60 FPS, or on a faster display the highest of 72, 75, 90, 100 and 120 it shows
//   Ultra   the display's own rate, 60 at the least
// (above 60 only with 12 threads. Game versions 1.0.0 and 2.0.0 have 30 and 60: High and Ultra 60, all others 30)
// A Steam Deck has its own, "Steam Deck" (deck_values): 45 FPS (the LCD model 40) and the effects it has room for. By its GPU
// alone it was Light.
// The picture is the same for all: Fullscreen, Aspect ratio Auto, Output resolution Native, Render scale 100%. Upscaling and
// frame generation are the player's to turn on, and whoever uses an upscaler keeps it. The limit is a ceiling: below it the
// game keeps its pace down to 30 FPS, a PC that can't hold it only loses some evenness. High
// starts at the slowest cards that held 60 in the players' logs (README.md, Measured performance: 6 cores / 12 threads with
// a GTX 1660 Super, RTX 2060, RTX 3050, RTX 3050 Ti Laptop, RX 6600).
// LARECOMP_VIDEO_PROFILE=light/medium/high/ultra/"steam deck": that profile; LARECOMP_VIDEO_DISPLAY=<w>x<h>[@<hz>]: that display (tests).
VideoRec g_video_rec;

const char *video_profile_name(int profile, bool pt) {
    static const char *const en[VPROF_N] = {N_("Light"), N_("Medium"), N_("High"), N_("Ultra"), N_("Steam Deck")},
                      *const ptn[VPROF_N] = {"Leve", "Médio", "Alto", "Ultra", "Steam Deck"};
    return profile >= 0 && profile < VPROF_N ? (pt ? ptn : en)[profile] : "?";
}

// The model number after a family name in the GPU's name ("GeForce RTX 3060 Ti" + "RTX " -> 3060), 0 if none
static int model_after(const char *name, const char *family) {
    const char *p = strstr(name, family);
    if (!p) return 0;
    p += strlen(family);
    while (*p == ' ') p++;
    return isdigit((unsigned char)*p) ? atoi(p) : 0;
}

// older: v0.1.34's list of cards. The longer one was never checked on game versions before 2.0.2, which lack the
// patches that keep the game's pace between 30 and 60 FPS
static int gpu_profile(unsigned vendor, bool integrated, uint64_t vram, const char *name, bool older) {
    uint64_t gb = (vram + (512ull << 20)) >> 30;
    if (integrated || gb < 4) return VPROF_LIGHT;
    int m;
    if (vendor == 0x10DE) {  // NVIDIA
        if ((m = model_after(name, "RTX "))) {
            int gen = m / 100, tier = m % 100;  // 3060 -> 30, 60
            if (gen >= 30 && tier >= 70 && gb >= 10) return VPROF_ULTRA;  // (RTX 3080 / 4070 / 5070 and up)
            if (older) return gen >= 30 && tier >= 60 && gb >= 8 ? VPROF_HIGH : VPROF_MEDIUM;
            // (from the RTX 2060 and the 6 GB laptop RTX 3050 on; the 3050 Ti Laptop held 60 with 4 GB. The 4 GB 2050 and
            // 3050 are slower and in no log)
            if (gen >= 20 && (gb >= 6 || (m == 3050 && strstr(name, "3050 Ti")))) return VPROF_HIGH;
            return VPROF_MEDIUM;
        }
        if (older && model_after(name, "GTX ")) return VPROF_MEDIUM;
        if ((m = model_after(name, "GTX ")))  // (GTX 1660 and up; the 1070 and 1080 are no slower. Not the 1650 or 1060)
            return gb >= 6 && (m >= 1660 || (m >= 1070 && m < 1600)) ? VPROF_HIGH : VPROF_MEDIUM;
    } else if (vendor == 0x1002) {  // AMD
        if ((m = model_after(name, "RX "))) {
            if (older) return m < 6000 ? VPROF_MEDIUM : m % 1000 >= 700 && gb >= 10 ? VPROF_ULTRA
                              : m % 1000 >= 600 && gb >= 8 ? VPROF_HIGH : VPROF_MEDIUM;
            int tier = m >= 9000 ? m % 100 * 10 : m % 1000;  // 6700 -> 700, 9070 -> 700
            if (m >= 6000 && tier >= 700 && gb >= 10) return VPROF_ULTRA;  // (RX 6700+, 7700+, 9070)
            if (m >= 5000 && tier >= 600 && gb >= 6) return VPROF_HIGH;    // (RX 5600 XT, as fast as the RTX 2060; 6600, 7600, 9060)
            return VPROF_MEDIUM;  // (RX 400 / 500, 5500, 6500...)
        }
    }
    return gb >= 8 ? VPROF_HIGH : VPROF_MEDIUM;  // (other dedicated GPUs: Intel Arc, unknown names)
}

// Above 60 FPS only where there is room for it: the 12 threads the logs' 60 FPS had
static bool room_above_60(const VideoPc *pc) { return pc->threads >= 12; }

// Game versions 1.0.0 and 2.0.0 have 30 and 60 only: what each profile gets there
static int old_rate(int profile) { return profile == VPROF_HIGH || profile == VPROF_ULTRA ? 60 : 30; }

// The Steam Deck preset's frame limit (deck_values): 45, on the LCD model 40
static int deck_rate(int deck) { return deck == DECK_LCD ? 40 : 45; }

void settings_video_pick(const VideoPc *pc, VideoRec *r) {
    memset(r, 0, sizeof *r);
    int p = gpu_profile(pc->vendor, pc->integrated, pc->vram, pc->gpu ? pc->gpu : "", pc->game == -1);  // (not known yet: as 2.0.2)
    if (pc->threads < 8 && p > VPROF_MEDIUM) p = VPROF_MEDIUM;  // (60 FPS needs the game code's speed)
    if (pc->threads < 6 || pc->ram_gb < 12) p = VPROF_LIGHT;
    else if (pc->ram_gb < 16 && p > VPROF_HIGH) p = VPROF_HIGH;
    if (pc->deck != DECK_NO) p = VPROF_DECK;
    const char *e = getenv("LARECOMP_VIDEO_PROFILE");
    if (e && *e)
        for (int i = 0; i < VPROF_N; i++)
            if (!strcasecmp(e, video_profile_name(i, false))) p = i;
    r->profile = p;
    r->w = pc->w > 0 && pc->h > 0 ? pc->w : 1920, r->h = pc->w > 0 && pc->h > 0 ? pc->h : 1080;
    r->fps_any = p == VPROF_DECK ? deck_rate(pc->deck) : p == VPROF_LIGHT ? 30 : 60;
    r->hz = pc->hz;
    const int hz = frame_rate_own(pc->hz);
    if (room_above_60(pc) && hz > 60) {
        // Ultra: the display's own rate. High: F1's nearest rate below it, 120 at the most
        if (p == VPROF_ULTRA) r->fps_any = hz;
        static const int rates[] = {72, 75, 90, 100, 120};
        for (int i = 0; i < 5 && p == VPROF_HIGH; i++)
            if (rates[i] <= hz) r->fps_any = rates[i];
    }
    r->fps = pc->game == -1 ? old_rate(p) : r->fps_any;
    r->aniso16 = p != VPROF_LIGHT;
    snprintf(r->gpu, sizeof r->gpu, "%s", pc->gpu ? pc->gpu : "");
    r->known = true;
}

// The recommendation this PC took, by itself at a first start or with a yes, and the size of the display it was for (the ini's
// video_recommended_for). What of it is still set goes when another one takes its place: put_back
enum { OWN_FPS = 1, OWN_FILTER = 2 };
static struct { int w, h, own; VideoRec rec; } g_taken;  // (own: what the player changed of it, own_groups)
static int g_shown_w, g_shown_h;  // this start's display (g_pc has the picture's box in it)
static void taken(void) {
    const bool known = g_shown_w > 0 && g_shown_h > 0;  // (else as settings_video_pick takes it)
    g_taken.w = known ? g_shown_w : 1920, g_taken.h = known ? g_shown_h : 1080, g_taken.rec = g_video_rec, g_taken.own = 0;
}

static VideoPc g_pc;  // the PC of g_video_rec, to choose again once the game version is known
static char g_pc_gpu[sizeof g_video_rec.gpu], g_pc_chosen[sizeof g_settings.gpu_name];  // (its name; F1's Graphics card then)

static bool g_game_202 = true;  // the game is 2.0.2, or not known yet (settings_video_game): deck_values
static int deck_kind(void);

static void put_back(void);
// A first start's full screen comes with PLAY, also when that is some starts later: a file dialog of the start screen could end
// up behind it. Not for whoever has Fullscreen on already. (At a first start itself this is asked before it is known)
bool settings_fullscreen_start(bool start_screen) {
    return g_settings.fullscreen && !(start_screen && (g_settings.fullscreen_wait || g_settings.video_rec == VREC_AUTO));
}
bool settings_fullscreen_play(void) {
    if (!g_settings.fullscreen_wait) return false;
    g_settings.fullscreen_wait = false;
    settings_save();
    return true;
}
void settings_video_recommend(const VideoPc *gpu) {
    settings_load();
    VideoPc pc = *gpu;
    pc.threads = SDL_GetNumLogicalCPUCores(), pc.ram_gb = (SDL_GetSystemRAM() + 512) / 1024, pc.deck = deck_kind();
    const char *e = getenv("LARECOMP_VIDEO_DISPLAY");
    if (e && *e) pc.hz = 60, sscanf(e, "%dx%d@%d", &pc.w, &pc.h, &pc.hz);
    g_shown_w = pc.w, g_shown_h = pc.h;
    picture_box(ASPECT_AUTO, &pc.w, &pc.h);  // (the recommended Aspect ratio)
    VideoRec *r = &g_video_rec;
    settings_video_pick(&pc, r);
    if (pc.game) g_game_202 = pc.game == 1;
    g_pc = pc, g_pc.gpu = g_pc_gpu;
    snprintf(g_pc_gpu, sizeof g_pc_gpu, "%s", r->gpu);
    memcpy(g_pc_chosen, g_settings.gpu_name, sizeof g_pc_chosen);
    LOG("[settings] recommended video: %s (%s, %llu GB video memory, %d threads, %d GB RAM, display %dx%d %d Hz): %d fps"
        "%s\n",
        video_profile_name(r->profile, false), r->gpu, (unsigned long long)((pc.vram + (512ull << 20)) >> 30), pc.threads,
        pc.ram_gb, pc.w, pc.h, pc.hz, r->fps,
        g_settings.video_rec == VREC_AUTO ? " - applied (first start)" :
        g_settings.video_rec == VREC_ASK ? " - offered" : "");
    if (g_settings.video_rec == VREC_AUTO) {  // (the release's settings file: this PC's profile from the first start)
        // (a window stays one where the file has that line. The release's own says 1: it was chosen on a launcher's page. An
        // Aspect ratio other than Auto, the release's, was chosen as well)
        const bool window = g_windowed && !g_settings.fullscreen;
        const int aspect = g_settings.aspect;
        settings_video_apply_recommended();
        g_settings.aspect = aspect;
        if (window) g_settings.fullscreen = false;
        g_settings.fullscreen_wait = g_settings.fullscreen;
        g_settings.video_rec = VREC_DONE;
        g_settings.video_wait = !pc.game;
        settings_save();
    } else if (g_taken.rec.known && g_shown_w > 0 && g_shown_h > 0 && (g_taken.w != g_shown_w || g_taken.h != g_shown_h)) {
        // (another display since: its own rate. The first one's comes back with it)
        LOG("[settings] recommended video: taken for a display of %dx%d, this one's %dx%d in their place\n", g_taken.w, g_taken.h, g_shown_w, g_shown_h);
        put_back();
        settings_save();
    }
    if (g_settings.video_wait && pc.game) settings_video_game(pc.game == 1);  // (known since before this start's device)
}

static void apply_to(Settings *s, const VideoRec *r);

// What of g_taken the player has changed: the frame limit, the texture filtering. (The picture's size is the same on every
// display and game version.) Theirs from then on, until they take a recommendation again: their 60 FPS are no less theirs
// after a start on a TV that gets 60 anyway
static int own_groups(void) {
    const Settings *s = &g_settings;
    const VideoRec *r = &g_taken.rec;
    Settings had = *s;
    int own = g_taken.own;
    apply_to(&had, r);
    if (s->fps60 != had.fps60 || s->fps60_lock != had.fps60_lock || s->fps_target != had.fps_target) own |= OWN_FPS;
    if (s->aniso16 != had.aniso16) own |= OWN_FILTER;
    return own;
}

// The settings g_video_rec has now in the place of those taken earlier: an older game version's after a first start that
// didn't know the version and took 2.0.2's, another display's. Not those the player has changed (own_groups)
// Never the Steam Deck's preset, which sets more and is taken as a whole: a Deck that took another profile, before it had its
// own or with a file from another PC, gets what that way chooses, until its player says yes to the preset
static void put_back(void) {
    Settings *s = &g_settings, old = *s;
    VideoRec rec = g_video_rec;
    if (!g_taken.rec.known) return;
    if (rec.profile == VPROF_DECK) {
        VideoPc pc = g_pc;
        pc.deck = DECK_NO;
        settings_video_pick(&pc, &rec);
        if (rec.profile == VPROF_DECK) return;  // (LARECOMP_VIDEO_PROFILE)
    }
    const int own = own_groups();
    apply_to(&old, &rec);
    if (!(own & OWN_FPS)) s->fps60 = old.fps60, s->fps60_lock = old.fps60_lock, s->fps_target = old.fps_target;
    if (!(own & OWN_FILTER)) s->aniso16 = old.aniso16;
    g_settings.video_wait = !g_pc.game;
    taken(), g_taken.rec = rec, g_taken.own = own;
}

void settings_video_game(bool any_rate) {
    const bool set = g_pc.gpu != NULL, wait = set && g_settings.video_wait;
    // (the Steam Deck's preset: its distances, models and frame limit go by the version. All of it is still set, or it
    // stays as it is)
    const bool deck = g_video_rec.profile == VPROF_DECK && !g_taken.rec.known;
    bool back = false;
    if (deck && wait && !any_rate) g_game_202 = true, back = settings_deck_matches();  // (as it was applied: compared with that)
    g_game_202 = any_rate;
    if (set && (g_pc.game != -1) != any_rate) g_pc.game = any_rate ? 1 : -1, settings_video_pick(&g_pc, &g_video_rec);
    const int fps = g_video_rec.fps_any;
    g_video_rec.fps = any_rate ? fps : old_rate(g_video_rec.profile);
    if (wait) {
        if (back) settings_deck_apply();
        else if (!any_rate && !deck) put_back();
        g_settings.video_wait = false;
        settings_save();
    }
}

bool settings_video_any_rate(void) { return g_pc.game != -1; }

// Another graphics card was chosen since the start: the question is the next start's, about that one
static bool other_card(void) { return strcmp(g_settings.gpu_name, g_pc_chosen) != 0; }
void settings_video_answered(bool used) {
    g_settings.video_rec = other_card() ? VREC_ASK : VREC_DONE;
    if (!used) memset(&g_taken, 0, sizeof g_taken);  // (their own, on whatever display)
}
bool settings_video_unanswered(void) {
    return g_settings.video_rec == VREC_ASK && !other_card() && g_video_rec.known && !settings_video_matches_recommended(settings_video_any_rate());
}

static void apply_to(Settings *s, const VideoRec *r) {
    if (!r->known) return;
    s->fullscreen = true;
    s->res_mode = RES_MATCH, s->res_auto = false, s->res_w = s->res_h = 0;
    if (!own_upscaler(s)) s->up_dynamic = false;  // (else the player's upscaling stays as it is)
    // (60 FPS on an older game version: "always", not the experimental fallback to 30. Those take fps60 and leave
    // fps_target alone, so both are set for whichever version is played: Medium's is 60 on 2.0.2 and 30 there)
    s->fps60 = s->fps60_lock = old_rate(r->profile) == 60;
    s->fps_target = r->fps_any == old_rate(r->profile) ? 0 : r->fps_any;
    s->aniso16 = r->aniso16;
}
void settings_video_apply_recommended(void) {
    g_settings.aspect = ASPECT_AUTO;
    if (g_video_rec.profile == VPROF_DECK) {
        settings_deck_apply();
        g_settings.fullscreen = true;  // (not the preset's own: F1's row Graphics preset goes past it on every PC)
        return;
    }
    apply_to(&g_settings, &g_video_rec);
    taken();
}

void settings_aspect_set(int aspect) {
    static int left_w, left_h;  // (a size that doesn't fit the shape since the last change here)
    int w, h, bw, bh;
    const int rw = g_settings.res_w, rh = g_settings.res_h;
    if (aspect == g_settings.aspect) return;
    const bool small = settings_native(&w, &h) && (settings_res_box(w, h, &bw, &bh) || (rh && rw == left_w && rh == left_h));
    g_settings.aspect = aspect;
    if (!small || !settings_native(&w, &h)) return;
    // Output resolution's sizes have the picture's shape: 1280x720 becomes 960x720 at 4:3, or Native would be drawn. None with
    // as many lines: kept for the next shape
    g_settings.res_w = width_of(rh, w, h);
    left_w = left_h = 0;
    if (!settings_res_box(w, h, &bw, &bh)) g_settings.res_w = left_w = rw, left_h = rh;
}

static int fsr_of(int taa) {  // (TAA_* -> VUP_*, XeSS too: it is chosen as they are)
    return taa == TAA_FSR4 ? VUP_FSR4 : taa == TAA_FSR3 ? VUP_FSR3 : taa == TAA_FSR2 ? VUP_FSR2 : taa == TAA_XESS ? VUP_XESS : VUP_OFF;
}
static int fsr_share(const Settings *s) { return s->taa == TAA_XESS ? s->xess_render : s->taa_render; }
static VideoChoice choice_of(const Settings *s, bool any_rate) {
    VideoChoice c = {.size = s->res_mode, .up = VUP_OFF, .share = 100};
    if (s->upscaler == UPSCALE_DLSS) c.up = VUP_DLSS, c.share = s->dlss_render;
    else if (s->taa == TAA_DLAA) c.up = VUP_DLSS;
    else if (s->taa != TAA_GAME) c.up = fsr_of(s->taa), c.share = fsr_share(s);
    if (s->up_dynamic && c.up != VUP_OFF && (c.up != VUP_DLSS || s->upscaler == UPSCALE_DLSS)) c.share = 0;
    if (s->up_dynamic && c.share == 100) c.size = RES_DYNAMIC;
    c.fps = s->fps_target && any_rate ? s->fps_target : s->fps60 ? 60 : 30;
    return c;
}
VideoChoice settings_video_now(bool any_rate) { return choice_of(&g_settings, any_rate); }

VideoChoice settings_video_drawn(bool any_rate, bool dlss, bool fsr) {
    VideoChoice c = settings_video_now(any_rate);
    c.size = g_settings.res_mode;
    if (c.up == VUP_DLSS && dlss) c.share = g_settings.upscaler == UPSCALE_DLSS ? g_settings.dlss_render : 100;
    else c.up = fsr_of(g_settings.taa), c.share = c.up == VUP_OFF ? 100 : fsr_share(&g_settings);  // (exec.c taa_kind)
    if (c.up != VUP_OFF && c.up != VUP_DLSS && c.share < 100 && !fsr) c.up = VUP_OFF, c.share = 100;
    return c;
}

bool settings_video_matches_recommended(bool any_rate) {
    const VideoRec *r = &g_video_rec;
    if (r->known && r->profile == VPROF_DECK) return settings_deck_matches();
    const VideoChoice c = settings_video_now(any_rate);
    // (by what is drawn in full screen, where they belong: an older file's 2x is Native there at 4K. Nobody is asked for
    // Fullscreen alone, nor again after leaving it: only F1's row has it, settings_video_in_use.
    // Nor for Aspect ratio: the size is compared in the shape in use)
    const int set = c.up != VUP_OFF ? g_settings.res_mode : c.size;
    bool size = set == RES_MATCH && !g_settings.res_h;
    if (!size && set != RES_DYNAMIC)
        size = lround(size_in(0, 0, set, c.share != 100, g_settings.res_w, g_settings.res_h, false).h) == lround(size_in(0, 0, RES_MATCH, false, 0, 0, false).h);
    return r->known && size && c.fps == r->fps;
}
bool settings_video_full(void) {
    int w, h;
    // (a Steam Deck in Game Mode: any window has the whole screen, whatever the row Fullscreen says)
    return g_settings.fullscreen || (g_video_rec.profile == VPROF_DECK && deck_kind() != DECK_NO && settings_native(&w, &h) &&
                                     g_window_w >= w - 1 && g_window_h >= h - 1);
}
bool settings_video_in_use(void) {
    const VideoRec *r = &g_video_rec;
    return settings_video_matches_recommended(settings_video_any_rate()) && settings_video_full() && g_settings.aspect == ASPECT_AUTO &&
           g_settings.aniso16 == r->aniso16;
}

// LARECOMP_FRAME_DT=0 / 1: a test override of the frame_dt setting. Applied to g_settings at load, so F1 shows (and can
// change) the value it set; not read again after that.
static void settings_env_overrides(void) {
    const char *mode = getenv("RECOMPLAUNCHER_MODE");
    if (mode && !strcmp(mode, "bigpicture")) g_settings.fullscreen = true;
    const char *e = getenv("LARECOMP_FRAME_DT");
    if (e && *e) g_settings.frame_dt = atoi(e) != 0;
    e = getenv("LARECOMP_SMOOTH_ANIM");  // (same: a test override of smooth_anim)
    if (e && *e) g_settings.smooth_anim = atoi(e) != 0;
}

// (Auto moves the HUD out on 2.0.2 only, its layouts were never checked on the older versions: an old 0 stays a 0 there)
void settings_hud_game(bool is_202) {
    if (is_202 && g_settings.hud_zero_old) g_settings.hud_width = HUD_WIDTH_AUTO, g_settings.hud_zero_old = false;
}

static bool g_alag_by_option;  // (settings_alag_by_option: Linux, the Mesa layer followed the option at this start)

void settings_load(void) {
    static bool loaded;
    if (loaded) return;
    loaded = true;
    FILE *f = fopen(SETTINGS_FILE, "r");
    if (!f) { g_settings_fresh = true; settings_env_overrides(); return; }
    char line[1200];
    bool opmode_key = false;  // (operation_mode_reset)
    // (the `render` line counts only beside the `resolution` it was written with: one changed by hand, by a script or by an
    // older version wins)
    char word[16] = "", with[16] = "", size[32] = "", scale[16] = "";
    int dyn_key = -1;      // (resolution_dynamic; -1: not there)
    bool game_drs = false; // (the game's own dynamic resolution, which F1 had up to v0.1.34: Dynamic resolution takes its place)
    bool dyn_old = false;  // (upscaling_dynamic, its name while it was the upscaling's Dynamic)
    int out = RES_MATCH;   // (output_resolution)
    char out_word[16] = "";
    bool people_key = false;  // (people_limit)
    bool tip_key = false, aspect_key = false, video_key = false, video_set = false, out_seen = false, play_key = false;
    bool hud_key = false;  // (hud_width_reset)
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        char key[64];
        char val[1024] = {0};  // (1024: mods_order / mods_off list several folder names)
        int fields = sscanf(line, " %63[^= ] = %1023[^\n]", key, val);
        if (fields < 1) continue;
        if (!strcmp(key, "rando_seed")) {
            strlcpy(g_settings.rando_seed, val, sizeof g_settings.rando_seed);
            continue;
        }
        // (the start screen's keys: an empty value is valid - no mods off, no order)
        if (!strcmp(key, "mods_order")) { strlcpy(g_settings.mods_order, val, sizeof g_settings.mods_order); continue; }
        if (!strcmp(key, "mods_off")) { strlcpy(g_settings.mods_off, val, sizeof g_settings.mods_off); continue; }
        if (!strcmp(key, "mods_code_on")) { strlcpy(g_settings.mods_code_on, val, sizeof g_settings.mods_code_on); continue; }
        if (!strcmp(key, "launcher_language")) {
            g_settings.ui_lang = !strcmp(val, "pt") ? UI_LANG_PT : !strcmp(val, "en") ? UI_LANG_EN : !strcmp(val, "zh") ? UI_LANG_ZH : UI_LANG_AUTO;
            continue;
        }
        if (fields != 2) continue;
        // (what the recommendation sets, settings_video_apply_recommended: with one of these lines somebody chose already)
        static const char *const video_keys[] = {"resolution", "output_resolution", "render", "resolution_dynamic", "upscaling_dynamic",
            "upscaler", "dlss_render", "temporal_aa", "temporal_aa_render", "xess_render", "antialias", "aniso16", "fps60", "fps60_lock", "fps_target"};
        for (size_t i = 0; i < sizeof video_keys / sizeof *video_keys; i++) if (!strcmp(key, video_keys[i])) video_set = true;
        // (a Steam Deck's sets these too: deck_values)
        static const char *const deck_keys[] = {"present_mode", "frame_generation", "anti_lag", "full_detail_models", "shadow_resolution",
            "shadow_sharpness", "soft_shadows", "contact_shadows", "ambient_occlusion", "ambient_occlusion_range", "indirect_light", "detailed_clouds",
            "water_reflections", "water_reflection_method", "water_depth", "water_caustics", "draw_distance", "appear_distance", "loading_distance",
            "people_limit"};
        for (size_t i = 0; i < sizeof deck_keys / sizeof *deck_keys; i++)
            if (!strcmp(key, deck_keys[i]) && settings_deck_model()) video_set = true;
        if (!strcmp(key, "aspect")) {  // ("unlocked": Auto's name before)
            g_settings.aspect = ASPECT_AUTO;
            for (int i = 0; i < 5; i++) if (!strcmp(val, k_aspects[i])) g_settings.aspect = i;
            if (!strcmp(val, "16:9")) g_settings.aspect = ASPECT_ORIGINAL;  // (as the menu names it)
        }
        else if (!strcmp(key, "hud_width")) {  // ("auto", or anything that isn't a number: Auto)
            char *end;
            long v = strtol(val, &end, 10);
            g_settings.hud_width = end == val ? HUD_WIDTH_AUTO : v < 0 ? 0 : v > 100 ? 100 : (int)v;
        }
        else if (!strcmp(key, "hud_width_reset")) hud_key = true;
        else if (!strcmp(key, "fullscreen")) g_settings.fullscreen = atoi(val) != 0, g_windowed = !g_settings.fullscreen;
        else if (!strcmp(key, "fullscreen_from_play")) play_key = atoi(val) != 0;
        else if (!strcmp(key, "volume")) g_settings.volume = (float)atof(val);
        else if (!strcmp(key, "reverb")) g_settings.reverb = atoi(val) != 0;
        else if (!strcmp(key, "movie_audio")) g_settings.movie_audio = atoi(val) != 0;
        else if (!strcmp(key, "show_fps")) { int v = atoi(val); g_settings.show_fps = v < 0 ? 0 : v > SHOW_FPS_MOST ? SHOW_FPS_MOST : v; }
        else if (!strcmp(key, "mystery_gift")) g_settings.mystery_gift = atoi(val) != 0;
        else if (!strcmp(key, "content_stones")) g_settings.content_stones = atoi(val) != 0;
        else if (!strcmp(key, "content_trade")) g_settings.content_trade = atoi(val) != 0;
        else if (!strcmp(key, "fps60")) g_settings.fps60 = atoi(val) != 0;
        else if (!strcmp(key, "fps60_lock")) g_settings.fps60_lock = atoi(val) != 0;
        else if (!strcmp(key, "fps_target")) { int n = atoi(val); g_settings.fps_target = n <= 0 ? 0 : n < 30 ? 30 : n > 1000 ? 1000 : n; }
        else if (!strcmp(key, "background_fps")) { int n = atoi(val); g_settings.background_fps = n < 0 ? -1 : !n ? 0 : n < 30 ? 5 : 30; }
        else if (!strcmp(key, "frame_dt")) g_settings.frame_dt = atoi(val) != 0;
        else if (!strcmp(key, "smooth_anim")) g_settings.smooth_anim = atoi(val) != 0;
        else if (!strcmp(key, "first_step")) g_settings.first_step = atoi(val) != 0;
        else if (!strcmp(key, "full_detail_models")) g_settings.full_detail = atoi(val) != 0;
        else if (!strcmp(key, "draw_distance")) g_settings.draw_dist = atoi(val);
        else if (!strcmp(key, "appear_distance")) g_settings.appear_dist = atoi(val);
        else if (!strcmp(key, "loading_distance")) g_settings.load_dist = atoi(val);
        else if (!strcmp(key, "people_limit")) g_settings.people_limit = atoi(val), people_key = true;
        else if (!strcmp(key, "hdr")) g_settings.hdr = atoi(val) != 0;
        else if (!strcmp(key, "hdr_peak_nits")) { int n = atoi(val); g_settings.hdr_peak = n < 200 ? 200 : n > 10000 ? 10000 : n; }
        else if (!strcmp(key, "hdr_paper_white_nits")) { int n = atoi(val); g_settings.hdr_paper = n < 80 ? 80 : n > 500 ? 500 : n; }
        else if (!strcmp(key, "present_mode")) g_settings.vsync = !strcmp(val, "fifo") ? VSYNC_ON : !strcmp(val, "immediate") ? VSYNC_OFF : VSYNC_FAST;
        else if (!strcmp(key, "frame_generation")) { int n = atoi(val); g_settings.frame_generation = n < 2 ? 0 : n > 4 ? 4 : n; }
        else if (!strcmp(key, "frame_generation_engine"))
            g_settings.fg_engine = !strcmp(val, "dlss") ? FG_ENGINE_DLSS : !strcmp(val, "builtin") ? FG_ENGINE_BUILTIN : FG_ENGINE_AUTO;
        else if (!strcmp(key, "reflex")) { int n = atoi(val); g_settings.reflex = n < 0 ? 0 : n > 2 ? 2 : n; }
        else if (!strcmp(key, "anti_lag")) g_settings.anti_lag = atoi(val) != 0;
        else if (!strcmp(key, "graphics_card")) strlcpy(g_settings.gpu_name, val, sizeof g_settings.gpu_name);
        else if (!strcmp(key, "graphics_api")) g_settings.dx12 = !strcmp(val, "dx12");
        else if (!strncmp(key, "gpu_", 4)) {  // Compatibility: gpu_dynamic_vertex / gpu_overlap / ... = auto|on|off
            static const char *const names[GPU_COMPAT_N] = {"gpu_dynamic_vertex", "gpu_overlap", "gpu_straight_shaders", "gpu_xfb_mirror",
            "gpu_robust_access", "gpu_texture_prefetch", "gpu_prepare_shaders", "gpu_pages_outside"};
            for (int i = 0; i < GPU_COMPAT_N; i++)
                if (!strcmp(key, names[i])) g_settings.gpu_compat[i] = !strcmp(val, "on") ? GPU_ON : !strcmp(val, "off") ? GPU_OFF : GPU_AUTO;
        }
        else if (!strcmp(key, "aniso16")) g_settings.aniso16 = atoi(val) != 0;
        else if (!strcmp(key, "depth_of_field")) g_settings.dof = atoi(val) != 0;
        else if (!strcmp(key, "bloom")) g_settings.bloom = atoi(val) != 0;
        else if (!strcmp(key, "motion_blur")) { int v = atoi(val); g_settings.motion_blur = v < 0 ? 0 : v > 3 ? 3 : v; }
        else if (!strcmp(key, "field_of_view")) g_settings.fov = atoi(val);
        else if (!strcmp(key, "operation_mode")) g_settings.opmode = !strcmp(val, "handheld") ? 2 : !strcmp(val, "docked") ? 1 : 0;
        else if (!strcmp(key, "operation_mode_reset")) opmode_key = true;
        else if (!strcmp(key, "dynamic_res")) game_drs = !strcmp(val, "game");
        else if (!strcmp(key, "tex_hd")) g_settings.tex_hd = atoi(val) != 0;
        else if (!strcmp(key, "tex_hd_cache_mb")) { int v = atoi(val); g_settings.tex_hd_cache_mb = v < 0 ? 0 : v > 8192 ? 8192 : v; }
        else if (!strcmp(key, "shadow_resolution")) { int v = atoi(val); g_settings.shadow_res = v < 1 ? 1 : v > 4 ? 4 : v; }
        else if (!strcmp(key, "shadow_sharpness")) { int v = atoi(val); g_settings.shadow_sharp = v < 1 ? 1 : v > 4 ? 4 : v; }
        else if (!strcmp(key, "ambient_occlusion")) { int v = atoi(val); g_settings.gtao = v < 0 ? 0 : v > 3 ? 3 : v; }
        else if (!strcmp(key, "ambient_occlusion_range")) g_settings.gtao_range = atoi(val) == 1;
        else if (!strcmp(key, "ambient_occlusion_strength")) { int v = atoi(val); g_settings.gtao_strength = v < 25 ? 25 : v > 100 ? 100 : v; }
        else if (!strcmp(key, "indirect_light")) { int v = atoi(val); g_settings.ssgi = v < 0 ? 0 : v > 3 ? 3 : v; }
        else if (!strcmp(key, "indirect_light_strength")) { int v = atoi(val); g_settings.ssgi_strength = v < 50 ? 50 : v > 300 ? 300 : v; }
        else if (!strcmp(key, "soft_shadows")) g_settings.soft_shadows = atoi(val) != 0;
        else if (!strcmp(key, "contact_shadows")) g_settings.contact_shadows = atoi(val) != 0;
        else if (!strcmp(key, "detailed_clouds")) g_settings.detailed_clouds = atoi(val) != 0;
        else if (!strcmp(key, "water_reflections")) g_settings.water_ssr = atoi(val) != 0;
        else if (!strcmp(key, "water_reflection_method")) { int v = atoi(val); g_settings.water_mode = v < 0 ? 0 : v > 2 ? 2 : v; }
        else if (!strcmp(key, "water_depth")) g_settings.water_depth = atoi(val) != 0;
        else if (!strcmp(key, "water_caustics")) g_settings.water_caustics = atoi(val) != 0;
        else if (!strcmp(key, "water_floor")) {
            for (int i = 0; i < FLOOR_N; i++) if (!strcmp(val, k_floors[i])) g_settings.water_floor = i;
        }
        else if (!strcmp(key, "water_vivid")) g_settings.water_vivid = atoi(val) != 0;
        else if (!strcmp(key, "tex_dump")) g_settings.tex_dump = atoi(val) != 0;
        else if (!strcmp(key, "render")) sscanf(val, "%31s %15s %15s", size, scale, with);
        else if (!strcmp(key, "resolution")) {  // (auto: never chosen, the GPU's default)
            int n = atoi(val);
            snprintf(word, sizeof word, "%.15s", val);
            g_settings.res_auto = !strcmp(val, "auto");
            if (g_settings.res_auto) { g_settings.res_mode = g_default_res_mode; continue; }
            g_settings.res_mode = !strcmp(val, "1.5x") ? RES_X15 :
                                  !strcmp(val, "dynamic") ? RES_DYNAMIC : (!strcmp(val, "75%") || !strcmp(val, "67%")) ? RES_Q75 :
                                  !strcmp(val, "50%") ? RES_Q50 : !strcmp(val, "25%") ? RES_Q25 :
                                  (n >= 1 && n <= 4) ? n : n > 4 ? 4 : RES_MATCH;  // (5x-8x were removed)
        }
        else if (!strcmp(key, "output_resolution")) {
            int n = atoi(val);
            out = !strcmp(val, "1.5x") ? RES_X15 : n >= 1 && n <= 4 ? n : RES_MATCH, out_seen = true;
            snprintf(out_word, sizeof out_word, "%.15s", val);
        }
        else if (!strcmp(key, "upscaler")) {  // (metalfx / fsr1: this OS's; auto: never chosen, the GPU's default)
            g_settings.upscaler_auto = !strcmp(val, "auto");
            if (!g_settings.upscaler_auto)
                g_settings.upscaler = !strcmp(val, "bilinear") ? UPSCALE_BILINEAR
#ifndef __APPLE__
                                      : !strcmp(val, "dlss") ? UPSCALE_DLSS
#endif
                                      : UPSCALE_SHARP;
            else g_settings.upscaler = g_default_upscaler;
        }
        else if (!strcmp(key, "antialias")) g_settings.antialias = !strcmp(val, "off") ? AA_OFF : AA_SMAA;  // ("fxaa": SMAA now)
        else if (!strcmp(key, "sharpening")) {
            for (int i = 0; i < SHARPEN_N; i++) if (!strcmp(val, sharpen_names[i])) g_settings.sharpen = i;
        }
        else if (!strcmp(key, "temporal_aa")) {
            g_settings.taa = TAA_GAME;
            for (int i = 0; i < TAA_N; i++) if (!strcmp(val, taa_names[i])) g_settings.taa = i;
        }
        else if (!strcmp(key, "temporal_aa_render")) { int v = atoi(val); g_settings.taa_render = v >= 50 && v <= 100 ? v : 100; }
        else if (!strcmp(key, "dlss_render")) { int v = atoi(val); g_settings.dlss_render = v >= 33 && v <= 100 ? v : 67; }  // (100: Dynamic's top end)
        else if (!strcmp(key, "xess_render")) { int v = atoi(val); g_settings.xess_render = v >= 33 && v <= 100 ? v : 59; }
        else if (!strcmp(key, "resolution_dynamic")) dyn_key = atoi(val) != 0;
        else if (!strcmp(key, "upscaling_dynamic")) dyn_old = atoi(val) != 0;
        else if (!strcmp(key, "dynamic_lowest")) { int v = atoi(val); g_settings.dyn_lowest = v >= 33 && v <= 100 ? v : 0; }  // ("auto": 0)
        else if (!strcmp(key, "dlss_model"))
            g_settings.dlss_model = !strcmp(val, "auto") ? 0 : val[0] && !val[1] && strchr("fklm", val[0]) ? val[0] - 'a' + 1 : 11;
        else if (!strcmp(key, "inv_keys")) g_settings.inv_keys = atoi(val) != 0;
        else if (!strcmp(key, "dpad_move")) g_settings.dpad_move = atoi(val) != 0;
        else if (!strcmp(key, "rumble")) g_settings.rumble = atoi(val) != 0;
        else if (!strcmp(key, "rumble_strength")) g_settings.rumble_strength = atoi(val);
        else if (!strcmp(key, "controller_light")) g_settings.controller_light = atoi(val) != 0;
        else if (!strcmp(key, "background_input")) g_settings.bg_input = atoi(val) != 0;
        else if (!strcmp(key, "move_360")) g_settings.move_360 = atoi(val) != 0;
        else if (!strcmp(key, "battle_abxy_position")) g_settings.battle_abxy_position = atoi(val) != 0;
        else if (!strcmp(key, "xbox_attack_layout")) g_settings.xbox_attack_layout = atoi(val) != 0;
        else if (!strcmp(key, "mouse_camera")) g_settings.mouse_camera = !strcmp(val, "off") ? MOUSE_CAM_OFF : !strcmp(val, "hold") ? MOUSE_CAM_HOLD : MOUSE_CAM_CAPTURED;
        else if (!strcmp(key, "mouse_sens")) g_settings.mouse_sens = (float)atof(val);
        else if (!strcmp(key, "mouse_direct")) g_settings.mouse_direct = atoi(val) != 0;
        else if (!strcmp(key, "rstick_snap")) { int d = atoi(val); g_settings.rstick_snap = d < 0 ? 0 : d > 30 ? 30 : d; }
        else if (!strcmp(key, "lstick_deadzone")) g_settings.lstick_deadzone = atoi(val);
        else if (!strcmp(key, "lstick_outer")) g_settings.lstick_outer = atoi(val);
        else if (!strcmp(key, "rstick_deadzone")) g_settings.rstick_deadzone = atoi(val);
        else if (!strcmp(key, "blur_removal")) g_settings.blur_removal = atoi(val) != 0;
        else if (!strcmp(key, "hide_hero_icon")) g_settings.hide_hero_icon = atoi(val) != 0;
        else if (!strcmp(key, "mirror_mode")) g_settings.mirror_mode = atoi(val) != 0;
        else if (!strcmp(key, "prompts")) g_settings.prompts = !strcmp(val, "nintendo") ? PROMPTS_NINTENDO : !strcmp(val, "xbox") ?
                                                              PROMPTS_XBOX : !strcmp(val, "playstation") ? PROMPTS_PLAYSTATION : !strcmp(val, "keyboard") ? PROMPTS_KEYBOARD : !strcmp(val, "steamdeck") ? PROMPTS_STEAMDECK : PROMPTS_AUTO;
        else if (!strcmp(key, "menu_confirm")) g_settings.menu_confirm = !strcmp(val, "game") ? MENU_CONFIRM_GAME
                                                                                                  : MENU_CONFIRM_CONTROLLER;
        else if (!strcmp(key, "language")) {  // ("auto" or one of the game's codes; anything else: auto)
            // (zh-CN / zh-TW: what a settings file from before this wrote; the game reads zh-Hans / zh-Hant)
            const char *v = !strcmp(val, "zh-CN") ? "zh-Hans" : !strcmp(val, "zh-TW") ? "zh-Hant" : val;
            g_settings.language = LANG_AUTO;
            for (int i = 1; i < N_LANGUAGES; i++)
                if (!strcmp(v, g_language_codes[i])) g_settings.language = i;
        }
        else if (!strcmp(key, "tracker")) g_settings.tracker = atoi(val) != 0;
        else if (!strcmp(key, "tracker_filters")) g_settings.tracker_filters = atoi(val);
        else if (!strcmp(key, "menu_tip_seen")) g_settings.menu_tip_seen = atoi(val) != 0, tip_key = true;
        else if (!strcmp(key, "aspect_asked")) g_settings.aspect_asked = atoi(val) != 0, aspect_key = true;
        else if (!strcmp(key, "video_recommended_wait")) g_settings.video_wait = atoi(val) != 0;
        else if (!strcmp(key, "video_recommended"))
            g_settings.video_rec = !strcmp(val, "auto") ? VREC_AUTO : !strcmp(val, "done") ? VREC_DONE : VREC_ASK, video_key = true;
        else if (!strcmp(key, "video_recommended_note")) g_settings.video_note = atoi(val) != 0;
        else if (!strcmp(key, "video_recommended_for")) {  // (display, FPS, profile, OWN_* if any)
            VideoRec r = {.known = true};
            int w, h, own = 0;
            char p[16];
            if (sscanf(val, "%dx%d %d %15s %d", &w, &h, &r.fps_any, p, &own) >= 4) {
                for (r.profile = 0; r.profile < VPROF_N && strcasecmp(p, video_profile_name(r.profile, false)); r.profile++) {}
                r.aniso16 = r.profile != VPROF_LIGHT;
                if (r.profile < VPROF_N) g_taken.w = w, g_taken.h = h, g_taken.own = own, g_taken.rec = r;
            }
        }
        else if (!strcmp(key, "onedrive_kept")) g_settings.onedrive_kept = atoi(val) != 0;
        else if (!strcmp(key, "chaos_letters"))
            g_settings.chaos_letters = !strcmp(val, "off") ? CHAOS_LETTERS_OFF : !strcmp(val, "explored") ? CHAOS_LETTERS_EXPLORED : CHAOS_LETTERS_MAP;
        else if (!strcmp(key, "cheat_hearts")) g_settings.cheat_hearts = atoi(val) != 0;
        else if (!strcmp(key, "cheat_ammo")) g_settings.cheat_ammo = atoi(val) != 0;
        else if (!strcmp(key, "cheat_rupees")) g_settings.cheat_rupees = atoi(val) != 0;
        else if (!strcmp(key, "cheat_hookshot")) g_settings.cheat_hookshot = atoi(val) != 0;
        else if (!strcmp(key, "no_buff_drops")) g_settings.no_buff_drops = atoi(val) != 0;
        else if (!strcmp(key, "diff_damage")) g_settings.diff_damage = (float)atof(val);
        else if (!strcmp(key, "walk_speed")) g_settings.walk_speed = (float)atof(val);
        else if (!strcmp(key, "walk_speed_dungeons")) g_settings.walk_speed_dungeons = atoi(val) != 0;
        else if (!strcmp(key, "diff_ohko")) g_settings.diff_ohko = atoi(val) != 0;
        else if (!strcmp(key, "diff_hero")) g_settings.diff_hero = atoi(val) != 0;
        else if (!strcmp(key, "timer")) g_settings.timer = atoi(val) != 0;
        else if (!strcmp(key, "timer_position")) g_settings.timer_pos = !strcmp(val, "right") ? TIMER_POS_RIGHT : TIMER_POS_LEFT;
        else if (!strcmp(key, "livesplit")) g_settings.livesplit = atoi(val) != 0;
        else if (!strcmp(key, "rando_options")) strlcpy(g_settings.rando_options, val, sizeof g_settings.rando_options);
        else if (!strcmp(key, "livesplit_host")) strlcpy(g_settings.livesplit_host, val, sizeof g_settings.livesplit_host);
        else if (!strcmp(key, "tunic")) col_parse(&g_settings.tunic, val);  // (colour rows: runtime/cosmetic_colour.c)
        else if (!strcmp(key, "hearts")) col_parse(&g_settings.hearts, val);
        else if (!strcmp(key, "hair")) col_parse(&g_settings.hair, val);
        else if (!strcmp(key, "shield")) col_parse(&g_settings.shield, val);
        else if (!strcmp(key, "skin")) col_parse(&g_settings.skin, val);
        else if (!strcmp(key, "leaves")) col_parse(&g_settings.leaves, val);
        else if (!strcmp(key, "grass")) col_parse(&g_settings.grass, val);
        else if (!strcmp(key, "sand")) col_parse(&g_settings.sand, val);
        else if (!strcmp(key, "screen_filter")) {
            for (int i = 0; i < N_SCREEN_FILTERS; i++) if (!strcmp(val, k_screen_filter_keys[i])) g_settings.screen_filter = i;
        }
        else if (!strcmp(key, "enemy_colours")) {
            for (int i = 0; i < N_ENEMY_COLOUR_MODES; i++) if (!strcmp(val, k_enemy_colour_keys[i])) g_settings.enemy_colours = i;
        }
        else bind_settings_load(key, val);  // bind_pad_* / bind_key_*: runtime/hle/bindings.c
    }
    fclose(f);
    // (0 was the default before Auto and was saved whether chosen or not: Auto once; a 0 written since then stays. The
    // version isn't known yet: settings_hud_game)
    g_settings.hud_zero_old = !hud_key && g_settings.hud_width == 0;
    if (!tip_key) g_settings.menu_tip_seen = true;  // (a settings file from before the note: not a first launch)
    // Handheld chosen in F1 (v0.1.8 to v0.1.33, no row for it since) goes back to auto, docked: once, so that one written into
    // the file later stays
    if (!opmode_key && g_settings.opmode == 2) g_settings.opmode = 0;
    if (!aspect_key) g_settings.aspect_asked = true;  // (likewise: the aspect ratio was chosen already)
    // (a file from before the recommendation: offered once, not imposed. One that says nothing about the picture - a
    // launcher's or a script's with only fullscreen = 0, say - is a first start like no file at all, in a window then)
    if (!video_key) g_settings.video_rec = video_set ? VREC_ASK : VREC_AUTO;
    g_settings.fullscreen_wait = play_key && g_settings.fullscreen;  // (fullscreen = 0: a window was chosen on a launcher's page since)
    if (g_settings.volume < 0) g_settings.volume = 0;
    if (g_settings.volume > 2) g_settings.volume = 2;
    if (!(g_settings.mouse_sens >= 0.1f && g_settings.mouse_sens <= 5)) g_settings.mouse_sens = 1.0f;
    if (g_settings.lstick_deadzone < 0 || g_settings.lstick_deadzone > 30) g_settings.lstick_deadzone = 10;
    if (g_settings.lstick_outer < 70 || g_settings.lstick_outer > 100) g_settings.lstick_outer = 90;
    if (g_settings.rstick_deadzone < 0 || g_settings.rstick_deadzone > 30) g_settings.rstick_deadzone = 0;
    if (g_settings.rumble_strength < 25 || g_settings.rumble_strength > 100) g_settings.rumble_strength = 100;
    if (g_settings.fov < 60 || g_settings.fov > 110) g_settings.fov = FOV_GAME;
    for (int *p = &g_settings.appear_dist; p; p = p == &g_settings.appear_dist ? &g_settings.load_dist : NULL)
        if (*p != 150 && *p != 200 && *p != 300) *p = 100;
    if (g_settings.draw_dist != 150 && g_settings.draw_dist != 200 && g_settings.draw_dist != 300) g_settings.draw_dist = 100;
    // (a file from before it had its own option: as many as its appear_distance showed)
    if (!people_key) g_settings.people_limit = g_settings.appear_dist == 300 ? 40 : g_settings.appear_dist == 200 ? 30 : g_settings.appear_dist == 150 ? 25 : 20;
    if (g_settings.people_limit < 20 || g_settings.people_limit > 40 || g_settings.people_limit % 5) g_settings.people_limit = 20;
    const bool dlss = g_settings.upscaler == UPSCALE_DLSS, temporal = g_settings.taa != TAA_GAME && g_settings.taa != TAA_DLAA;
    if (!dlss && g_settings.taa == TAA_DLAA) game_drs = false;  // (DLAA takes the whole picture)
    if (with[0] && !strcmp(with, word)) {  // this format: one size, one switch
        int w = 0, h = 0;
        if (sscanf(size, "%dx%d", &w, &h) == 2 && w >= 320 && h >= 200 && w <= 16384 && h <= 16384) g_settings.res_w = w, g_settings.res_h = h;
        const int pct = atoi(scale);
        if (strchr(scale, 'x')) g_settings.res_mode = !strcmp(scale, "1.5x") ? RES_X15 : pct >= 1 && pct <= 4 ? pct : RES_MATCH, g_settings.res_auto = false;
        else if (pct >= 10 && pct <= 800) settings_render_set(pct);
        g_settings.up_dynamic = dyn_key > 0 || game_drs;
        if (g_settings.res_mode == RES_DYNAMIC) g_settings.res_mode = RES_MATCH;
    } else {
        // (a file from before Output resolution: DLSS / FSR rebuilt the picture at the internal resolution. 1.5x-4x stay the
        // output, 1x and the shares were what kept a 4K display at 1080p)
        if (!out_seen && ((g_settings.res_mode >= 2 && g_settings.res_mode <= 4) || g_settings.res_mode == RES_X15) &&
            (dlss || g_settings.taa_render < 100))
            out = g_settings.res_mode;
        g_old.res_mode = g_settings.res_mode, g_old.res_auto = g_settings.res_auto, g_old.out_mode = out, g_old.dyn_key = dyn_key;
        g_old.game_drs = game_drs;
        snprintf(g_old.word, sizeof g_old.word, "%s", word);
        snprintf(g_old.out_word, sizeof g_old.out_word, "%s", out_word);
        // (upscaling_dynamic, before the one switch: up to the whole picture, whatever the quality said)
        const bool whole = dyn_key < 0 && dyn_old && (dlss || temporal);
        if (whole && dlss) g_settings.dlss_render = 100;
        else if (whole && g_settings.taa == TAA_XESS) g_settings.xess_render = 100;
        else if (whole) g_settings.taa_render = 100;
        if (whole) old_pick(true, true);
        else if (!dlss) old_pick(old_temporal(), false);
        else {
            old_pick((vk_dlss_there && vk_dlss_there()) || old_temporal(), false);  // (what is shown till the device says)
            old_shown(g_old.shown);
            g_old.pending = true;
        }
    }
    settings_env_overrides();
    g_file.render[0] = 0;
    if (with[0] && !strcmp(with, word)) {
        snprintf(g_file.render, sizeof g_file.render, "%s %s %s", size, scale, with);
        snprintf(g_file.word, sizeof g_file.word, "%s", word);
        g_file.res_mode = g_settings.res_mode, g_file.res_w = g_settings.res_w, g_file.res_h = g_settings.res_h;
        g_file.render_pct = g_settings.render_pct, g_file.up_dynamic = g_settings.up_dynamic;
    }
    LOG("[settings] loaded %s\n", SETTINGS_FILE);
    {   // F1 > Compatibility choices that aren't Auto, and a chosen graphics card: a report's log shows them (#288 had
        // robust access 2 on, which Auto keeps off on AMD GPUs, and nothing in its log said so)
        static const char *const names[GPU_COMPAT_N] = {"gpu_dynamic_vertex", "gpu_overlap", "gpu_straight_shaders", "gpu_xfb_mirror",
            "gpu_robust_access", "gpu_texture_prefetch", "gpu_prepare_shaders", "gpu_pages_outside"};
        char line[256] = "";
        size_t n = 0;
        for (int i = 0; i < GPU_COMPAT_N && n < sizeof line - 48; i++)
            if (g_settings.gpu_compat[i] != GPU_AUTO)
                n += (size_t)snprintf(line + n, sizeof line - n, " %s=%s", names[i], g_settings.gpu_compat[i] == GPU_ON ? "on" : "off");
        if (n) LOG("[settings] F1 > Compatibility, not Auto:%s\n", line);
        if (g_settings.gpu_name[0]) LOG("[settings] graphics card chosen in F1: %s\n", g_settings.gpu_name);
    }
#ifdef __linux__
    // AMD Anti-Lag 2 on Mesa 25.3 to 26.2 is a layer the Vulkan loader looks for with this set (antilag.c; from 26.3 on the
    // driver has it). Only with the option on (new options off: with it off nothing extra is loaded); switched on in F1 with
    // that layer, it needs a restart (settings_alag_by_option). LARECOMP_ANTI_LAG=1 / 0 decides instead. Here and not there:
    // this runs before the start screen has threads that read the environment. Once: the loader has read it by a later load
    static bool layer_decided;
    if (!layer_decided) {
        layer_decided = true;
        const char *al = getenv("LARECOMP_ANTI_LAG");
        g_alag_by_option = !al && !getenv("ENABLE_LAYER_MESA_ANTI_LAG");
        if (al ? atoi(al) != 0 : g_settings.anti_lag != 0) setenv("ENABLE_LAYER_MESA_ANTI_LAG", "1", 0);
    }
#endif
}

bool settings_alag_by_option(void) { return g_alag_by_option; }

// Written beside the file, then put in its place: a full disk or a crash halfway used to leave a cut-off file, and every
// setting after the cut at its default from then on. Where no file can be made beside it (or it is a link, which would
// be replaced by a file), it is written in place.
static void settings_write(void) {
    char tmp[1100];
    struct stat st;
    bool aside = (size_t)snprintf(tmp, sizeof tmp, "%s.new", SETTINGS_FILE) < sizeof tmp;
#ifndef _WIN32
    if (!lstat(SETTINGS_FILE, &st) && !S_ISREG(st.st_mode)) aside = false;
#else
    (void)st;
#endif
    FILE *f = aside ? fopen(tmp, "w") : NULL;
    if (!f) aside = false, f = fopen(SETTINGS_FILE, "w");
    if (!f) { LOG("[settings] cannot write %s\n", SETTINGS_FILE); return; }
    fprintf(f, "# ZA Recomp settings (edited from the in-game menu: F1, Esc, or Minus+Plus on a controller)\n");
    fprintf(f, "aspect = %s\n", k_aspects[g_settings.aspect >= 0 && g_settings.aspect < 5 ? g_settings.aspect : 0]);
    if (g_settings.hud_width == HUD_WIDTH_AUTO) fprintf(f, "hud_width = auto\n");
    else fprintf(f, "hud_width = %d\n", g_settings.hud_width);
    if (!g_settings.hud_zero_old) fprintf(f, "hud_width_reset = 1\n");  // (settings_load: an older version's 0 was looked at)
    fprintf(f, "fullscreen = %d\n", g_settings.fullscreen);
    if (g_settings.fullscreen && g_settings.fullscreen_wait) fprintf(f, "fullscreen_from_play = 1\n");  // (older versions: full screen at once)
    fprintf(f, "volume = %.2f\n", g_settings.volume);
    fprintf(f, "reverb = %d\n", g_settings.reverb);
    fprintf(f, "movie_audio = %d\n", g_settings.movie_audio);
    fprintf(f, "show_fps = %d\n", g_settings.show_fps);
    fprintf(f, "mystery_gift = %d\n", g_settings.mystery_gift);
    fprintf(f, "content_stones = %d\ncontent_trade = %d\n", g_settings.content_stones, g_settings.content_trade);
    fprintf(f, "fps60 = %d\n", g_settings.fps60);
    fprintf(f, "fps60_lock = %d\n", g_settings.fps60_lock);
    fprintf(f, "fps_target = %d\n", g_settings.fps_target);
    fprintf(f, "background_fps = %d\n", g_settings.background_fps);
    fprintf(f, "frame_dt = %d\n", g_settings.frame_dt);
    fprintf(f, "smooth_anim = %d\n", g_settings.smooth_anim);
    fprintf(f, "first_step = %d\n", g_settings.first_step);
    fprintf(f, "full_detail_models = %d\n", g_settings.full_detail);
    fprintf(f, "draw_distance = %d\n", g_settings.draw_dist);
    fprintf(f, "appear_distance = %d\nloading_distance = %d\n", g_settings.appear_dist, g_settings.load_dist);
    fprintf(f, "people_limit = %d\n", g_settings.people_limit);
    fprintf(f, "aniso16 = %d\n", g_settings.aniso16);
    fprintf(f, "depth_of_field = %d\nbloom = %d\nfield_of_view = %d\n", g_settings.dof, g_settings.bloom, g_settings.fov);
    fprintf(f, "motion_blur = %d\n", g_settings.motion_blur);
    fprintf(f, "hdr = %d\n", g_settings.hdr);
    fprintf(f, "hdr_peak_nits = %d\n", g_settings.hdr_peak);
    fprintf(f, "hdr_paper_white_nits = %d\n", g_settings.hdr_paper);
    fprintf(f, "present_mode = %s\n", g_settings.vsync == VSYNC_ON ? "fifo" : g_settings.vsync == VSYNC_OFF ? "immediate" : "mailbox");
    fprintf(f, "frame_generation = %d\n", g_settings.frame_generation);
    fprintf(f, "frame_generation_engine = %s\n", g_settings.fg_engine == FG_ENGINE_DLSS ? "dlss" : g_settings.fg_engine == FG_ENGINE_BUILTIN ? "builtin" : "auto");
    fprintf(f, "reflex = %d\n", g_settings.reflex);
    fprintf(f, "anti_lag = %d\n", g_settings.anti_lag);
    fprintf(f, "graphics_card = %s\n", g_settings.gpu_name);  // (empty: Auto)
    fprintf(f, "graphics_api = %s\n", g_settings.dx12 ? "dx12" : "vulkan");
    {
        static const char *const names[GPU_COMPAT_N] = {"gpu_dynamic_vertex", "gpu_overlap", "gpu_straight_shaders", "gpu_xfb_mirror",
            "gpu_robust_access", "gpu_texture_prefetch", "gpu_prepare_shaders", "gpu_pages_outside"};
        for (int i = 0; i < GPU_COMPAT_N; i++)
            fprintf(f, "%s = %s\n", names[i], g_settings.gpu_compat[i] == GPU_ON ? "on" : g_settings.gpu_compat[i] == GPU_OFF ? "off" : "auto");
    }
    fprintf(f, "operation_mode = %s\n", g_settings.opmode == 2 ? "handheld" : g_settings.opmode == 1 ? "docked" : "auto");
    fprintf(f, "operation_mode_reset = 1\n");  // (settings_load: an older version's handheld was looked at)
    if (g_old.pending && !old_untouched()) g_old.pending = false;  // (changed: what is on the screen counts)
    if (g_old.pending && g_old.game_drs) fprintf(f, "dynamic_res = game\n");
    fprintf(f, "tex_hd = %d\n", g_settings.tex_hd);
    fprintf(f, "tex_hd_cache_mb = %d\n", g_settings.tex_hd_cache_mb);
    fprintf(f, "shadow_resolution = %d\n", g_settings.shadow_res);
    fprintf(f, "shadow_sharpness = %d\n", g_settings.shadow_sharp);
    fprintf(f, "ambient_occlusion = %d\n", g_settings.gtao);
    fprintf(f, "ambient_occlusion_range = %d\n", g_settings.gtao_range);
    fprintf(f, "ambient_occlusion_strength = %d\n", g_settings.gtao_strength);
    fprintf(f, "indirect_light = %d\n", g_settings.ssgi);
    fprintf(f, "indirect_light_strength = %d\n", g_settings.ssgi_strength);
    fprintf(f, "soft_shadows = %d\n", g_settings.soft_shadows);
    fprintf(f, "contact_shadows = %d\n", g_settings.contact_shadows);
    fprintf(f, "detailed_clouds = %d\n", g_settings.detailed_clouds);
    fprintf(f, "water_reflections = %d\n", g_settings.water_ssr);
    fprintf(f, "water_reflection_method = %d\n", g_settings.water_mode);
    fprintf(f, "water_depth = %d\n", g_settings.water_depth);
    fprintf(f, "water_caustics = %d\n", g_settings.water_caustics);
    fprintf(f, "water_floor = %s\n", k_floors[g_settings.water_floor]);
    fprintf(f, "water_vivid = %d\n", g_settings.water_vivid);
    fprintf(f, "tex_dump = %d\n", g_settings.tex_dump);
    fprintf(f, "upscaler = %s\n", g_settings.upscaler_auto ? "auto" : g_settings.upscaler == UPSCALE_METALFX ? "metalfx" :
                                   g_settings.upscaler == UPSCALE_FSR1 ? "fsr1" : g_settings.upscaler == UPSCALE_DLSS ? "dlss" : "bilinear");
    fprintf(f, "antialias = %s\n", g_settings.antialias == AA_SMAA ? "smaa" : "off");
    fprintf(f, "sharpening = %s\n", sharpen_names[g_settings.sharpen >= 0 && g_settings.sharpen < SHARPEN_N ? g_settings.sharpen : 0]);
    fprintf(f, "temporal_aa = %s\n", taa_names[g_settings.taa >= 0 && g_settings.taa < TAA_N ? g_settings.taa : TAA_GAME]);
    fprintf(f, "temporal_aa_render = %d\n", g_settings.taa_render);
    fprintf(f, "dlss_render = %d\n", g_settings.dlss_render);
    fprintf(f, "xess_render = %d\n", g_settings.xess_render);
    fprintf(f, "resolution_dynamic = %d\n", g_old.pending ? g_old.dyn_key > 0 : g_settings.up_dynamic);
    if (g_settings.dyn_lowest) fprintf(f, "dynamic_lowest = %d\n", g_settings.dyn_lowest);
    else fprintf(f, "dynamic_lowest = auto\n");
    if (g_settings.dlss_model) fprintf(f, "dlss_model = %c\n", 'a' + g_settings.dlss_model - 1);
    else fprintf(f, "dlss_model = auto\n");
    const bool dyn_word = g_settings.up_dynamic && !settings_temporal_upscaling();  // (never "auto" then)
    const char *word = g_settings.res_auto && !dyn_word ? "auto" : older_word();
    const bool keep = native_lines() <= 0 && g_file.render[0] && g_settings.res_mode == g_file.res_mode &&
                      g_settings.res_w == g_file.res_w && g_settings.res_h == g_file.res_h &&
                      g_settings.render_pct == g_file.render_pct && g_settings.up_dynamic == g_file.up_dynamic;
    const int m = g_settings.res_mode;
    if (g_old.pending) {  // (still the older file)
        if (g_old.word[0]) fprintf(f, "resolution = %s\n", g_old.word);
        if (g_old.out_word[0]) fprintf(f, "output_resolution = %s\n", g_old.out_word);
    } else {
        fprintf(f, "resolution = %s\n", keep ? g_file.word : word);
        // the one size as it is, which the older lines can't always say
        if (keep) fprintf(f, "render = %s\n", g_file.render);
        else {
            char size[32] = "native", scale[16] = "auto";
            if (g_settings.res_w) snprintf(size, sizeof size, "%dx%d", g_settings.res_w, g_settings.res_h);
            if (g_settings.res_auto && !dyn_word) {}
            else if ((m >= 1 && m <= 8) || m == RES_X15) snprintf(scale, sizeof scale, "%s", res_name(m));
            else snprintf(scale, sizeof scale, "%d", settings_render_pct(m));
            fprintf(f, "render = %s %s %s\n", size, scale, word);
        }
        fprintf(f, "output_resolution = %s\n", older_output());
    }
    fprintf(f, "inv_keys = %d\n", g_settings.inv_keys);
    fprintf(f, "dpad_move = %d\n", g_settings.dpad_move);
    fprintf(f, "battle_abxy_position = %d\n", g_settings.battle_abxy_position);
    fprintf(f, "xbox_attack_layout = %d\n", g_settings.xbox_attack_layout);
    static const char *const mouse_cam[] = {"off", "hold", "captured"};
    fprintf(f, "mouse_camera = %s\nmouse_sens = %.2f\n", mouse_cam[g_settings.mouse_camera <= 2 ? g_settings.mouse_camera : 2],
            g_settings.mouse_sens);
    fprintf(f, "mouse_direct = %d\n", g_settings.mouse_direct);
    fprintf(f, "rumble = %d\n", g_settings.rumble);
    fprintf(f, "rumble_strength = %d\n", g_settings.rumble_strength);
    fprintf(f, "controller_light = %d\n", g_settings.controller_light);
    fprintf(f, "background_input = %d\n", g_settings.bg_input);
    fprintf(f, "rstick_snap = %d\n", g_settings.rstick_snap);
    fprintf(f, "rstick_deadzone = %d\n", g_settings.rstick_deadzone);
    fprintf(f, "lstick_deadzone = %d\nlstick_outer = %d\n", g_settings.lstick_deadzone, g_settings.lstick_outer);
    fprintf(f, "move_360 = %d\nblur_removal = %d\nhide_hero_icon = %d\n", g_settings.move_360, g_settings.blur_removal,
            g_settings.hide_hero_icon);
    static const char *const prompts[] = {"auto", "nintendo", "xbox", "playstation", "keyboard", "steamdeck"};
    fprintf(f, "prompts = %s\n", prompts[g_settings.prompts <= 5 ? g_settings.prompts : 0]);
    fprintf(f, "menu_confirm = %s\n", g_settings.menu_confirm == MENU_CONFIRM_CONTROLLER ? "controller" : "game");
    fprintf(f, "mirror_mode = %d\n", g_settings.mirror_mode);
    fprintf(f, "language = %s\n", g_language_codes[g_settings.language > LANG_AUTO && g_settings.language < N_LANGUAGES
                                                     ? g_settings.language : LANG_AUTO]);
    fprintf(f, "tracker = %d\n", g_settings.tracker);
    if (g_settings.tracker_filters >= 0) fprintf(f, "tracker_filters = %d\n", g_settings.tracker_filters);
    fprintf(f, "aspect_asked = %d\n", g_settings.aspect_asked);
    if (g_settings.video_wait) fprintf(f, "video_recommended_wait = 1\n");
    if (g_settings.video_note) fprintf(f, "video_recommended_note = 1\n");
    if (g_taken.rec.known) {
        const VideoRec *r = &g_taken.rec;
        fprintf(f, "video_recommended_for = %dx%d %d %s", g_taken.w, g_taken.h, r->fps_any, video_profile_name(r->profile, false));
        if (g_taken.own) fprintf(f, " %d", g_taken.own);
        fprintf(f, "\n");
    }
    fprintf(f, "video_recommended = %s\n",
            g_settings.video_rec == VREC_AUTO ? "auto" : g_settings.video_rec == VREC_DONE ? "done" : "none");
    fprintf(f, "menu_tip_seen = %d\n", g_settings.menu_tip_seen);
    fprintf(f, "onedrive_kept = %d\n", g_settings.onedrive_kept);
    static const char *const letters[] = {"off", "explored", "map"};
    fprintf(f, "chaos_letters = %s\n", letters[g_settings.chaos_letters]);
    fprintf(f, "cheat_hearts = %d\ncheat_ammo = %d\ncheat_rupees = %d\n", g_settings.cheat_hearts, g_settings.cheat_ammo,
            g_settings.cheat_rupees);
    fprintf(f, "cheat_hookshot = %d\n", g_settings.cheat_hookshot);
    fprintf(f, "no_buff_drops = %d\n", g_settings.no_buff_drops);
    fprintf(f, "diff_damage = %.2f\ndiff_ohko = %d\ndiff_hero = %d\n", g_settings.diff_damage, g_settings.diff_ohko,
            g_settings.diff_hero);
    fprintf(f, "walk_speed = %.2f\n", g_settings.walk_speed);
    fprintf(f, "walk_speed_dungeons = %d\n", g_settings.walk_speed_dungeons);
    fprintf(f, "timer_position = %s\n", g_settings.timer_pos == TIMER_POS_RIGHT ? "right" : "left");
    fprintf(f, "timer = %d\nlivesplit = %d\nlivesplit_host = %s\n", g_settings.timer, g_settings.livesplit,
            g_settings.livesplit_host);
    static const struct { const char *key; const CosColour *c; } cols[] = {
        {"tunic", &g_settings.tunic}, {"hearts", &g_settings.hearts}, {"hair", &g_settings.hair},
        {"shield", &g_settings.shield}, {"skin", &g_settings.skin},
        {"leaves", &g_settings.leaves}, {"grass", &g_settings.grass}, {"sand", &g_settings.sand}};
    for (size_t i = 0; i < sizeof cols / sizeof *cols; i++) {
        char v[16];
        col_format(cols[i].c, v, sizeof v);
        fprintf(f, "%s = %s\n", cols[i].key, v);
    }
    fprintf(f, "enemy_colours = %s\n", k_enemy_colour_keys[g_settings.enemy_colours]);
    fprintf(f, "screen_filter = %s\n", k_screen_filter_keys[g_settings.screen_filter]);
    bind_settings_save(f);
    fprintf(f, "rando_seed = %s\n", g_settings.rando_seed);
    if (g_settings.rando_options[0]) fprintf(f, "rando_options = %s\n", g_settings.rando_options);
    static const char *const ui_lang[] = {"auto", "en", "pt", "zh"};
    fprintf(f, "launcher_language = %s\n", ui_lang[g_settings.ui_lang >= 0 && g_settings.ui_lang <= UI_LANG_ZH ? g_settings.ui_lang : 0]);
    fprintf(f, "mods_order = %s\nmods_off = %s\nmods_code_on = %s\n", g_settings.mods_order, g_settings.mods_off,
            g_settings.mods_code_on);
    bool bad = ferror(f) != 0;
    if (fclose(f)) bad = true;
    if (!aside) {
        if (bad) LOG("[settings] %s could not be written whole (disk full?)\n", SETTINGS_FILE);
        return;
    }
#ifdef _WIN32
    // (no file another program has open can be replaced, whatever it shares: a few tries, then written over in place)
    bool moved = false;
    for (int i = 0; !bad && !moved && i < 5; i++) {
        if (i) Sleep(10);
        moved = MoveFileExA(tmp, SETTINGS_FILE, MOVEFILE_REPLACE_EXISTING);
    }
    if (!bad && !moved && CopyFileA(tmp, SETTINGS_FILE, FALSE)) moved = true, remove(tmp);
#else
    bool moved = !bad && !rename(tmp, SETTINGS_FILE);
#endif
    if (!moved) {
        LOG("[settings] cannot write %s%s: the one from before is kept\n", SETTINGS_FILE, bad ? " (disk full?)" : "");
        remove(tmp);
    }
}
// What a save changed, one line per key: "[settings] changed: <key> <old> -> <new>" (#592: a log showed frame generation's
// stall but not when F1 turned it on, nor what else changed with it). The file as it was (loaded, or last saved) against the
// file as written now; nothing on the very first save, which has no "before"
static char *settings_slurp(void) {
    FILE *f = fopen(SETTINGS_FILE, "rb");
    if (!f) return NULL;
    size_t cap = 8192, n = 0;
    char *b = malloc(cap);
    for (size_t k; b && (k = fread(b + n, 1, cap - 1 - n, f)) > 0;) {
        n += k;
        if (n + 1 >= cap) { char *nb = realloc(b, cap *= 2); if (!nb) { free(b); b = NULL; } else b = nb; }
    }
    fclose(f);
    if (b) b[n] = 0;
    return b;
}
// the value of key in text (a "key = value" line), its length in *vn; NULL: no such line
static const char *settings_value_of(const char *text, const char *key, size_t kn, size_t *vn) {
    for (const char *p = text; p && *p;) {
        const char *e = strchr(p, '\n');
        size_t ln = e ? (size_t)(e - p) : strlen(p);
        if (ln >= kn + 3 && !strncmp(p, key, kn) && !strncmp(p + kn, " = ", 3)) {  // (an empty value counts: "rando_seed = ")
            size_t v = ln - kn - 3;
            while (v && (p[kn + 3 + v - 1] == '\r')) v--;
            *vn = v;
            return p + kn + 3;
        }
        p = e ? e + 1 : NULL;
    }
    return NULL;
}
static void settings_diff_one(const char *key, size_t kn, const char *was, size_t wn, const char *now, size_t nn, int *said) {
    if (!was && !now) return;
    if (was && now && wn == nn && !memcmp(was, now, wn)) return;
    if ((*said)++ >= 40) return;  // (a whole new file: enough to see that)
    if (wn > 80) wn = 80;
    if (nn > 80) nn = 80;
    LOG("[settings] changed: %.*s %.*s -> %.*s\n", (int)kn, key, was ? (int)wn : 6, was ? was : "(none)", now ? (int)nn : 6,
        now ? now : "(none)");
}
static void settings_diff_log(const char *before, const char *after) {
    int said = 0;
    for (int pass = 0; pass < 2; pass++)  // (keys written now; then keys no longer written)
        for (const char *p = pass ? before : after; p && *p;) {
            const char *e = strchr(p, '\n'), *eq = strstr(p, " = ");
            if (*p != '#' && eq && (!e || eq < e)) {
                size_t kn = (size_t)(eq - p), wn = 0, nn = 0;
                char key[96];
                if (kn < sizeof key) {
                    memcpy(key, p, kn), key[kn] = 0;
                    const char *was = settings_value_of(before, key, kn, &wn), *now = settings_value_of(after, key, kn, &nn);
                    if (!pass || !now) settings_diff_one(key, kn, was, wn, now, nn, &said);
                }
            }
            p = e ? e + 1 : NULL;
        }
    if (said > 40) LOG("[settings] changed: %d more keys\n", said - 40);
}
// One at a time: the window's thread saves (F11, the menu closed) and so does the thread that draws the menu
void settings_save(void) {
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    static char *before;  // (the file as it was: read at the first save, then the last one written)
    static bool read_before;
    pthread_mutex_lock(&lock);
    if (!read_before) read_before = true, before = settings_slurp();
    settings_write();
    char *after = settings_slurp();
    if (before && after) settings_diff_log(before, after);
    free(before);
    before = after;
    pthread_mutex_unlock(&lock);
}

#ifdef _WIN32
__declspec(dllimport) unsigned short __stdcall GetUserDefaultUILanguage(void);
#elif defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#endif
// the system's display language is Portuguese (asked once)
static bool system_is_portuguese(void) {
    static int pt = -1;
    if (pt >= 0) return pt;
#ifdef _WIN32
    pt = (GetUserDefaultUILanguage() & 0x3ff) == 0x16;  // (LANG_PORTUGUESE, any region)
#elif defined(__APPLE__)
    pt = 0;
    CFArrayRef langs = CFLocaleCopyPreferredLanguages();
    if (langs && CFArrayGetCount(langs) > 0) {
        char b[16] = "";
        CFStringGetCString((CFStringRef)CFArrayGetValueAtIndex(langs, 0), b, sizeof b, kCFStringEncodingUTF8);
        pt = !strncmp(b, "pt", 2);
    }
    if (langs) CFRelease(langs);
#else
    pt = 0;
    const char *const vars[] = {"LANGUAGE", "LC_ALL", "LC_MESSAGES", "LANG"};
    for (int i = 0; i < 4; i++) {
        const char *e = getenv(vars[i]);
        if (e && *e) { pt = !strncmp(e, "pt", 2); break; }
    }
#endif
    return pt;
}

bool settings_ui_portuguese(void) {
    return g_settings.ui_lang == UI_LANG_PT || (g_settings.ui_lang == UI_LANG_AUTO && system_is_portuguese());
}

bool settings_ui_chinese(void) { return g_settings.ui_lang == UI_LANG_ZH; }

bool settings_list_has(const char *list, const char *name) {
    size_t n = strlen(name);
    for (const char *p = list; p && *p;) {
        const char *bar = strchr(p, '|');
        size_t k = bar ? (size_t)(bar - p) : strlen(p);
        if (k == n && !strncmp(p, name, n)) return true;
        p = bar ? bar + 1 : NULL;
    }
    return false;
}

// mods/<name>'s code runs: the mod is on and its code was turned on (the Mods page), or LARECOMP_CODE_MODS=1 (all)
bool settings_mod_code_on(const char *name) {
    if (settings_list_has(g_settings.mods_off, name)) return false;
    const char *e = getenv("LARECOMP_CODE_MODS");
    return (e && !strcmp(e, "1")) || settings_list_has(g_settings.mods_code_on, name);
}

/// True on a Steam Deck (DMI vendor "Valve"): "Auto" button icons then use the Deck's own names (L1 R1 L2 R2 L3 R3).
int settings_on_steam_deck(void) {
    static int deck = -1;
    if (deck < 0) {
        char v[32] = "";
        FILE *f = fopen("/sys/class/dmi/id/sys_vendor", "r");
        if (f) { if (!fgets(v, sizeof v, f)) v[0] = 0; fclose(f); }
        deck = !strncmp(v, "Valve", 5);
    }
    return deck;
}

// The Deck itself, by its model: other PCs of Valve's say "Valve" too, and these settings are measured on this one.
static int deck_kind(void) {
    static int kind = -1;
    if (kind < 0) {
        const char *e = getenv("LARECOMP_STEAM_DECK");  // (test: 0 none, 1 OLED, 2 LCD)
        char v[32] = "";
        FILE *f = e && *e ? NULL : fopen("/sys/class/dmi/id/product_name", "r");
        if (f) { if (!fgets(v, sizeof v, f)) v[0] = 0; fclose(f); }
        kind = e && *e ? (atoi(e) == 2 ? DECK_LCD : atoi(e) ? DECK_OLED : DECK_NO) : !settings_on_steam_deck() ? DECK_NO
             : !strncmp(v, "Galileo", 7) ? DECK_OLED : !strncmp(v, "Jupiter", 7) ? DECK_LCD : DECK_NO;
    }
    return kind;
}
bool settings_deck_model(void) { return deck_kind() != DECK_NO; }

// Measured on a Steam Deck OLED with an HD texture pack: native resolution at 45 fps, in the wild zone, the hardest place
// found. Without the limit it averages 53 there. At the limit single seconds still come out a little under 45, as they do
// with cheaper settings.
// High indirect light, the detailed clouds, draw distance 200% and SMAA cost next to nothing there. Left out, more than
// there is room for: Medium ambient occlusion (0.3 ms a frame of the GPU, High 0.6), City detail distance 150% (1.2 ms of
// the render thread), shadows at 3x (0.65 ms), 25 people instead of the game's own 20 (0.45, and more while they move:
// hle/characters.c). FSR's softer picture gains nothing where the CPU is the limit. People and Pokémon appear from
// twice as far. The LCD model: 40 (deck_rate).
// fps60 off: the game versions with only 30 and 60 (1.0.0, 2.0.0) get 30.
static void deck_values(Settings *s) {
    s->res_mode = RES_MATCH, s->res_w = s->res_h = 0;
    s->up_dynamic = false;
    s->taa = TAA_GAME, s->antialias = AA_SMAA;
    if (s->upscaler == UPSCALE_DLSS) s->upscaler = UPSCALE_SHARP;  // (it would draw the scene smaller; else only a filter)
    s->fps60 = s->fps60_lock = false, s->fps_target = deck_rate(deck_kind());
    // (Fast, the default everywhere: On slows the game with the desktop)
    s->vsync = VSYNC_FAST, s->frame_generation = 0;
    // (controller to picture 53 -> 39 ms at the limit, the frames as even as without it; other cards than AMD's ignore it)
    s->anti_lag = 1;
    s->aniso16 = true, s->full_detail = g_game_202;  // (before 2.0.2 it goes through changed game files as well)
    s->shadow_res = 2, s->shadow_sharp = 1, s->soft_shadows = true, s->contact_shadows = true;
    s->gtao = 1, s->gtao_range = 1, s->ssgi = 3, s->detailed_clouds = true;
    s->water_ssr = true, s->water_mode = 0, s->water_depth = s->water_caustics = true;
    // (longer distances were never checked before 2.0.2, where they go through changed game files)
    s->draw_dist = g_game_202 ? 200 : 100, s->appear_dist = g_game_202 ? 200 : 100, s->load_dist = 100;
    s->people_limit = 20;  // (its CPU's limit in a crowd: characters.c)
}
static bool g_deck_have;  // (settings_deck_enter's; applied any other way they are the player's, nothing to put back)
void settings_deck_apply(void) {
    deck_values(&g_settings);
    g_settings.res_auto = false;
    // (what this PC took before is gone: else put_back would take the preset's values for that one's, on another display)
    memset(&g_taken, 0, sizeof g_taken);
    g_deck_have = false;
}
// The frame limit those fields come to (as settings_video_now has it)
static int frame_limit(const Settings *s) { return s->fps_target && g_game_202 ? s->fps_target : s->fps60 ? 60 : 30; }
bool settings_deck_matches(void) {
    static Settings s;  // (the menu's thread only; static: large, and its padding is copied with it)
    memcpy(&s, &g_settings, sizeof s);
    deck_values(&s);
    // (the same limit chosen in Frame limit is stored another way)
    if (frame_limit(&s) == frame_limit(&g_settings))
        s.fps60 = g_settings.fps60, s.fps60_lock = g_settings.fps60_lock, s.fps_target = g_settings.fps_target;
    return !memcmp(&s, &g_settings, sizeof s);
}

// F1's Graphics preset steps from one to the next, Steam Deck among them, and it alone sets things that aren't the other
// presets' to put right: 45 fps on a desktop that only went past it. What it replaced comes back when the row moves on.
// (Not after its first start, or in another session: then they are the player's settings, and stay)
static Settings g_deck_before;
static __typeof__(g_taken) g_deck_taken;
void settings_deck_enter(void) {
    memcpy(&g_deck_before, &g_settings, sizeof g_deck_before);
    g_deck_taken = g_taken;
    settings_deck_apply();
    g_deck_have = true;
}
void settings_deck_leave(void) {
    if (g_deck_have && settings_deck_matches()) {
        const Settings *b = &g_deck_before;
        Settings *s = &g_settings;
        s->res_mode = b->res_mode, s->res_auto = b->res_auto;
        s->res_w = b->res_w, s->res_h = b->res_h, s->render_pct = b->render_pct, s->up_dynamic = b->up_dynamic;
        s->taa = b->taa, s->antialias = b->antialias;
        if (b->upscaler == UPSCALE_DLSS) s->upscaler = b->upscaler;  // (else it wasn't replaced: a filter chosen since stays)
        s->fps60 = b->fps60, s->fps60_lock = b->fps60_lock, s->fps_target = b->fps_target;
        s->vsync = b->vsync, s->frame_generation = b->frame_generation;
        s->aniso16 = b->aniso16, s->shadow_sharp = b->shadow_sharp, s->water_mode = b->water_mode, s->gtao_range = b->gtao_range, s->anti_lag = b->anti_lag;
        s->detailed_clouds = b->detailed_clouds;
        g_taken = g_deck_taken;
        if (s->aspect != b->aspect) {  // (Aspect ratio changed meanwhile: that size takes the new shape as well)
            const int aspect = s->aspect;
            s->aspect = b->aspect;
            settings_aspect_set(aspect);
        }
    }
    g_deck_have = false;
}
