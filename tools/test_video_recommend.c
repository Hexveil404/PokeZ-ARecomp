// runtime/settings.c's recommended video settings with runtime/nvn/output_scale.c, for tools/test_video_recommend.py:
//   pick                             reads PCs, a line each, and writes what they get and how big the world is drawn
//   fps                              the frame limit on an older game version
//   steps <hz>                       F1 > Frame limit's list on a display of that rate
//   start <any rate> <w> <h> <hz>    a start of the program on an RTX 4070 with 16 threads
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "game_addresses.h"
#include "nvn/output_scale.h"
#include "settings.h"
#include "ui/frame_rates.h"

bool bind_settings_load(const char *key, const char *val) { (void)key; (void)val; return false; }
void bind_settings_save(FILE *file) { (void)file; }
int SDL_GetNumLogicalCPUCores(void) { return 16; }
int SDL_GetSystemRAM(void) { return 32768; }
const char *rt_settings_path(void) { return getenv("LARECOMP_SETTINGS"); }
bool g_za_frame_hook = true;
uint8_t g_main_build_id[8];
int g_present_crop[4] = {0, 0, 1920, 1080};
bool am_handheld(void) { return false; }
void pace_hitch(const char *why) { (void)why; }
void pace_settings_changed(const char *what) { (void)what; }
volatile uint32_t g_display_mhz;  // (hle/framepace.c)
bool devtools_view(double dw, double dh, double *x, double *y, double *w, double *h) {
    (void)dw; (void)dh; (void)x; (void)y; (void)w; (void)h;
    return false;
}
static double share(void) {  // (exec.c taa_share_wanted)
    if (g_settings.upscaler == UPSCALE_DLSS) return g_settings.dlss_render / 100.0;
    if (g_settings.taa == TAA_XESS) return g_settings.xess_render / 100.0;
    return g_settings.taa == TAA_GAME || g_settings.taa == TAA_DLAA ? 1 : g_settings.taa_render / 100.0;
}
bool vk_taa_upscaling(void) { return share() < 1; }

// The world's size as g_settings has it drawn in a window of w x h
static void drawn(int w, int h) {
    OutScale o;
    // (device.c widescreen_allowed_for)
    output_scale(w, h, g_settings.aspect != ASPECT_ORIGINAL && (w >= h || g_settings.aspect != ASPECT_AUTO), 1, -1, -1, &o);
    printf("|%.0f|%.0f", 1920 * o.sx * share(), 1080 * o.sy * share());
}

// Intel XeSS is chosen: that is what F1's row says of it, whatever is recommended
static void xess_named(void) {
    if (g_settings.taa != TAA_XESS || g_settings.upscaler == UPSCALE_DLSS) return;
    const bool any = settings_video_any_rate();
    const VideoChoice now = settings_video_now(any), drawn = settings_video_drawn(any, true, true), stopped = settings_video_drawn(any, true, false);
    assert(now.up == VUP_XESS && now.share == (g_settings.up_dynamic ? 0 : g_settings.xess_render));
    assert(drawn.up == VUP_XESS && drawn.share == g_settings.xess_render);
    assert(g_settings.xess_render == 100 || (stopped.up == VUP_OFF && stopped.share == 100));  // (off after errors: "Intel XeSS (not running)")
}

static int test_game(void) { const char *e = getenv("TEST_GAME"); return e ? atoi(e) : 1; }  // (VideoPc.game)

int main(int argc, char **argv) {
    if (argc == 3 && !strcmp(argv[1], "build")) {  // build <the main module's build id, 16 hex digits>
        unsigned long long id = strtoull(argv[2], NULL, 16);
        for (int i = 0; i < 8; i++) g_main_build_id[i] = (uint8_t)(id >> (56 - 8 * i));
        printf("%d\n", game_is_202());
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "pick")) {
        char line[1024], gpu[96];
        while (fgets(line, sizeof line, stdin)) {
            VideoPc pc = {.gpu = gpu};
            int igpu, mb, at, modes[MAX_DISPLAY_MODES][2], n = 0, used;
            assert(sscanf(line, "%x|%95[^|]|%d|%d|%d|%d|%d|%d|%d|%d%n", &pc.vendor, gpu, &igpu, &mb, &pc.threads, &pc.ram_gb,
                          &pc.w, &pc.h, &pc.hz, &pc.deck, &at) == 10);
            // (the last: the Steam Deck model, DECK_*. Then the sizes the display reports)
            for (const char *p = line + at; sscanf(p, " %dx%d%n", &modes[n][0], &modes[n][1], &used) == 2; n++) p += used;
            settings_display(pc.w, pc.h, (const int (*)[2])modes, n);
            memset(&g_settings, 0, sizeof g_settings);
            memset(&g_video_rec, 0, sizeof g_video_rec);
            pc.game = test_game();
            pc.integrated = igpu, pc.vram = (uint64_t)mb << 20;
            VideoRec *r = &g_video_rec;
            settings_video_pick(&pc, r);
            assert(r->known);
            printf("%s|%d|%d|", video_profile_name(r->profile, false), r->fps_any, r->aniso16);
            g_gpu_integrated = pc.integrated;
            settings_video_apply_recommended();
            assert(g_settings.res_mode == RES_MATCH && !g_settings.res_w && !g_settings.res_h && !g_settings.up_dynamic);  // (Native at 100%, always)
            // (neither upscaling nor frame generation)
            assert(g_settings.upscaler != UPSCALE_DLSS && g_settings.taa == TAA_GAME && !g_settings.frame_generation && g_settings.aspect == ASPECT_AUTO);
            settings_window(r->w, r->h);
            assert(settings_video_matches_recommended(test_game() != -1));
            // (what the window with the question says is what is drawn)
            OutScale o;
            output_scale(r->w, r->h, true, 1, -1, -1, &o);
            const VideoSize z = settings_video_rec_size();
            // (display not known: nothing to compare the drawn size with)
            assert(z.pct == 100 && z.out == OUT_NATIVE && z.w == r->w && z.h == r->h &&
                   (!pc.w || (fabs(1920 * o.sx - z.w) <= 1 + z.w * .02 && fabs(1080 * o.sy - z.h) <= 1)));
            printf("%d|%d|%d", r->fps, g_settings.fps60, g_settings.fps_target);
            drawn(1280, 720), drawn(r->w, r->h);
            printf("\n");
        }
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "fps")) {  // each profile: on 2.0.2, then on an older version
        static const int rates[VPROF_N] = {30, 60, 120, 170, 45};
        for (int i = 0; i < VPROF_N; i++) {
            g_video_rec.known = true, g_video_rec.profile = i, g_video_rec.fps_any = rates[i];
            settings_video_game(true);
            printf("%d ", g_video_rec.fps);
            settings_video_game(false);
            settings_video_apply_recommended();
            printf("%d %d\n", g_video_rec.fps, settings_video_now(false).fps);
        }
        return 0;
    }
    if (argc == 3 && !strcmp(argv[1], "steps")) {
        int steps[FRAME_RATE_STEPS];
        const int n = frame_rate_steps(atoi(argv[2]), steps);
        for (int i = 0; i < n; i++) printf("%d ", steps[i]);
        printf("\n");
        return 0;
    }
    assert(argc == 6 && !strcmp(argv[1], "start"));
    settings_load();
    const char *gpu = getenv("TEST_GPU");
    const bool amd = gpu && strstr(gpu, "AMD");
    const VideoPc pc = {.vendor = amd ? 0x1002 : 0x10de, .gpu = gpu ? gpu : "NVIDIA GeForce RTX 4070", .vram = (amd ? 8ull : 12ull) << 30,
                        .w = atoi(argv[3]), .h = atoi(argv[4]), .hz = atoi(argv[5])};
    // (the game's window: the display in full screen, else the one it starts with)
    static const int sizes[][2] = {{5120, 2880}, {3840, 2160}, {2560, 1440}, {1920, 1080}, {1600, 900}, {1280, 720}, {2560, 1600}, {1920, 1200}, {1280, 800}};
    int modes[9][2], n = 0;
    for (int i = 0; i < 9; i++)
        if (sizes[i][0] <= pc.w && sizes[i][1] <= pc.h) modes[n][0] = sizes[i][0], modes[n++][1] = sizes[i][1];
    settings_display(pc.w, pc.h, (const int (*)[2])modes, n);
    // (TEST_SCREEN: the start screen is up, and what is done there, a letter each; without it a start with --play)
    const char *screen = getenv("TEST_SCREEN");
    const bool at_once = settings_fullscreen_start(screen != NULL);  // (device.c, where the window is made)
    // (TEST_GAME_MODE: a Steam Deck's, where a window has the whole screen too)
    if (at_once || getenv("TEST_GAME_MODE")) settings_window(pc.w, pc.h); else settings_window(1280, 720);
    settings_dlss_known(!amd);  // (device.c: before the recommendation)
    settings_video_recommend(&pc);
    if (!screen) settings_fullscreen_play();
    printf("full %d %d", at_once, g_settings.fullscreen && !g_settings.fullscreen_wait);
    for (const char *a = screen; a && *a; a++) {
        const bool full = g_settings.fullscreen;
        if (*a == 'p') settings_fullscreen_play();
        if (*a == 'r') g_settings.fullscreen = !full;  // (the row Fullscreen, F11)
        if (*a >= '0' && *a <= '4') settings_aspect_set(*a - '0');
        if (*a == 'd') settings_deck_enter();  // (F1's row Graphics preset: on Steam Deck, and past it)
        if (*a == 'D') settings_deck_leave();
        if (*a == 'u') settings_video_apply_recommended(), settings_video_answered(true);  // (Recommended settings > Use)
        if (g_settings.fullscreen != full) g_settings.fullscreen_wait = false;  // (menu.mm menu_fullscreen_apply)
        settings_save();
    }
    printf(" %d\n", g_settings.fullscreen && !g_settings.fullscreen_wait);
    // (what the window says of both: the player's own as it is drawn now, the recommended in full screen with Aspect ratio Auto)
    int bw = pc.w, bh = pc.h;
    settings_native(&bw, &bh);
    const bool upright = pc.h > pc.w;
    if (!upright) assert(g_video_rec.w == pc.w && g_video_rec.h == pc.h);
    const VideoSize own = settings_video_size(RES_MATCH, false, false), best = settings_video_rec_size();
    assert(best.pct == 100 && best.out == OUT_NATIVE && best.w == pc.w && fabs(best.h - (upright ? pc.w * 9 / 16 : pc.h)) <= 1);
    if (!g_settings.res_h) assert(g_settings.fullscreen || getenv("TEST_GAME_MODE") ? fabs(own.h - bh) <= 1 : own.h <= 720);
    // (changed by the player before the version was known)
    const char *mine = getenv("TEST_MINE") ? getenv("TEST_MINE") : "";
    if (!strcmp(mine, "size")) g_settings.res_mode = RES_Q75, g_settings.res_auto = false;  // (as F1 sets it)
    if (!strcmp(mine, "filter")) g_settings.aniso16 = false;
    if (!strcmp(mine, "limit")) g_settings.fps60 = g_settings.fps60_lock = true, g_settings.fps_target = 40;
    if (atoi(argv[2]) >= 0) settings_video_game(atoi(argv[2]) != 0);  // (-1: no game yet)
    for (const char *a = getenv("TEST_ASPECT"); a && *a; a++) settings_aspect_set(*a - '0');  // (F1 > Aspect ratio, a digit each)
    xess_named();
    printf("drawn"), drawn(pc.w, pc.h), printf("\n");  // (in full screen)
    printf("%d %d %d %d\n", g_video_rec.w, g_video_rec.h, g_settings.video_rec,
           settings_video_in_use() ? 2 : settings_video_matches_recommended(atoi(argv[2]) != 0));  // (2: F1's row says In use)
    if (g_settings.video_rec == VREC_ASK) {  // ("Use the recommended")
        assert(settings_video_unanswered() == !settings_video_matches_recommended(settings_video_any_rate()));
        settings_video_apply_recommended();
        assert(settings_video_matches_recommended(atoi(argv[2]) != 0) && settings_video_in_use() && g_settings.fullscreen);
        assert(!g_settings.res_h && g_settings.res_mode == RES_MATCH && g_settings.aspect == ASPECT_AUTO);
        // (left with F11 or Alt+Enter: "Not in use", and no question)
        g_settings.fullscreen = false;
        assert(settings_video_matches_recommended(atoi(argv[2]) != 0) && !settings_video_in_use() && !settings_video_unanswered());
        g_settings.fullscreen = true;
        printf("applied\n");
        settings_video_answered(!getenv("TEST_NO"));
        assert(g_settings.video_rec == VREC_DONE);
        if (getenv("TEST_YES")) settings_save();
        // (another graphics card chosen for the next start: that one's are offered then)
        snprintf(g_settings.gpu_name, sizeof g_settings.gpu_name, "Another one");
        g_settings.res_w = 1280, g_settings.res_h = 720;
        settings_video_answered(true);
        assert(g_settings.video_rec == VREC_ASK && !settings_video_unanswered());
    }
    return 0;
}
