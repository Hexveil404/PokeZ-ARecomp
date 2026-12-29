// runtime/settings.c's Resolution and Render scale with runtime/nvn/output_scale.c, for tools/test_resolution.py. No game
// files or player settings are used.
//   table     reads the settings file (LARECOMP_SETTINGS), then cases, a line each: <display w> <h> <ASPECT_*> <share %>
//             <upscaling> <handheld> <integrated> [<window w> <window h>]; writes the finished picture's size (with
//             upscaling, the upscaler's output), the 3D world's and Dynamic (0 / 1)
//   run       reads the settings file, then commands: display <w> <h> [<w>x<h>...], aspect <ASPECT_*>, res <w> <h>,
//             scale <percent>, upscale <UPSCALE_*> <TAA_*> <quality %> <dynamic>, known, sizes, ratios, draw, state, deck,
//             recommend, save, window <w> <h> (else the display), fixed <RES_*>, handheld <0 / 1>, norun (DLSS), stop,
//             shown (what the recommended settings' window says is drawn now), same (the recommended picture is drawn)
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nvn/output_scale.h"
#include "settings.h"

bool bind_settings_load(const char *key, const char *val) { (void)key; (void)val; return false; }
void bind_settings_save(FILE *file) { (void)file; }
int SDL_GetNumLogicalCPUCores(void) { return 16; }
int SDL_GetSystemRAM(void) { return 32768; }
const char *rt_settings_path(void) { const char *e = getenv("LARECOMP_SETTINGS"); return e && *e ? e : "larecomp.ini"; }
bool g_za_frame_hook = true;
uint8_t g_main_build_id[8];
int g_present_crop[4] = {0, 0, 1920, 1080};
static bool s_handheld;
bool am_handheld(void) { return s_handheld; }
bool am_wants_handheld(void) { return s_handheld; }
void pace_hitch(const char *why) { (void)why; }
void pace_settings_changed(const char *what) { (void)what; }
volatile uint32_t g_display_mhz;
bool devtools_view(double dw, double dh, double *x, double *y, double *w, double *h) {
    (void)dw; (void)dh; (void)x; (void)y; (void)w; (void)h;
    return false;
}
static int s_share = 100;
bool vk_taa_upscaling(void) { return s_share < 100; }

// (exec.c: what the settings ask of an upscaler that runs; s_running false: one whose library or card is missing)
static bool s_running = true;
static int quality(void) {
    return g_settings.upscaler == UPSCALE_DLSS && s_running ? g_settings.dlss_render : g_settings.taa == TAA_XESS ? g_settings.xess_render : g_settings.taa_render;
}
bool vk_dlss_there(void) { return !getenv("TEST_NOFILE"); }  // (NVIDIA's library, as settings_load sees it)
// (FSR or XeSS behind a DLSS that isn't running runs in its place)
static bool upscales(void) { return (s_running && g_settings.upscaler == UPSCALE_DLSS) || settings_temporal_upscaling(); }
static bool s_stopped;  // (exec.c vk_taa_up_stopped: off after errors)
bool vk_taa_up_stopped(void) { return s_stopped; }

static void drawn(int w, int h) {
    OutScale o;
    output_scale(w, h, g_settings.aspect == ASPECT_AUTO ? w >= h : g_settings.aspect != ASPECT_ORIGINAL, 1, -1, -1, &o);  // (widescreen.c)
    double ow, oh;
    output_scale_size(&ow, &oh);
    printf("%.0f %.0f %.0f %.0f", ow, oh, ow * s_share / 100, oh * s_share / 100);
}

static void run(void) {
    settings_load();
    char line[4096], cmd[16];
    int dw = 0, dh = 0;
    while (fgets(line, sizeof line, stdin)) {
        int a = 0, b = 0, at = 0;
        if (sscanf(line, "%15s%n", cmd, &at) != 1) continue;
        const char *rest = line + at;
        sscanf(rest, "%d %d%n", &a, &b, &at);
        if (!strcmp(cmd, "display")) {
            int modes[MAX_DISPLAY_MODES][2], n = 0, used;
            for (rest += at, dw = a, dh = b; n < MAX_DISPLAY_MODES && sscanf(rest, " %dx%d%n", &modes[n][0], &modes[n][1], &used) == 2; n++)
                rest += used;
            settings_display(dw, dh, (const int (*)[2])modes, n);
            settings_window(dw, dh);
        } else if (!strcmp(cmd, "aspect")) g_settings.aspect = a;
        else if (!strcmp(cmd, "res")) g_settings.res_w = a, g_settings.res_h = b;
        else if (!strcmp(cmd, "scale")) settings_render_set(a);
        else if (!strcmp(cmd, "sizes")) {
            int w, h, list[64][2];
            assert(settings_native(&w, &h));
            printf("%dx%d", w, h);
            const int n = settings_res_sizes(w, h, list, 64);
            for (int i = 0; i < n; i++) printf(" %dx%d", list[i][0], list[i][1]);
            printf("\n");
        } else if (!strcmp(cmd, "norun")) s_running = false;
        else if (!strcmp(cmd, "known")) settings_dlss_known(s_running);
        else if (!strcmp(cmd, "stop")) s_stopped = true;
        else if (!strcmp(cmd, "lines")) {  // (a fixed size: <mode> <upscaling> <handheld>)
            int hand;
            assert(sscanf(line + 5, "%d %*d %d", &a, &hand) == 2);
            printf("%d\n", settings_fixed_lines(a, b != 0, hand != 0));
        }
        else if (!strcmp(cmd, "upscale")) {
            int upscaler, taa, share, dynamic;
            assert(sscanf(line + 7, "%d %d %d %d", &upscaler, &taa, &share, &dynamic) == 4);
            g_settings.upscaler = upscaler, g_settings.taa = taa, g_settings.up_dynamic = dynamic;
            g_settings.taa_render = g_settings.dlss_render = g_settings.xess_render = share;
        }
        else if (!strcmp(cmd, "window")) settings_window(dw = a, dh = b);
        else if (!strcmp(cmd, "fixed")) g_settings.res_mode = a;
        else if (!strcmp(cmd, "handheld")) s_handheld = a, g_present_crop[3] = a ? 720 : 1080;
        else if (!strcmp(cmd, "shown")) {  // (ui/video_recommend.mm)
            const VideoChoice c = settings_video_drawn(true, s_running, !s_stopped);
            const VideoSize z = settings_video_size(c.size, c.up != VUP_OFF && c.share != 100, s_stopped);
            printf("%.0f %.0f %.0f %.0f %d %d\n", z.w, z.h, z.w * c.share / 100, z.h * c.share / 100, z.pct, c.up);
        } else if (!strcmp(cmd, "same")) printf("%d\n", settings_video_matches_recommended(true));
        else if (!strcmp(cmd, "list")) {  // (F1 > Output resolution in a window: the sizes for the picture drawn)
            int list[64][2];
            const int n = settings_res_sizes(dw, dh, list, 64);
            for (int i = 0; i < n; i++) printf("%s%dx%d", i ? " " : "", list[i][0], list[i][1]);
            printf("\n");
        } else if (!strcmp(cmd, "draw")) s_share = upscales() ? (quality() < 100 ? quality() : 99) : 100, drawn(dw, dh), printf("\n");
        else if (!strcmp(cmd, "dyn"))  // (Dynamic resolution acts)
            printf("%d\n", g_settings.up_dynamic);
        else if (!strcmp(cmd, "ratios")) {
            static const char *const name[] = {"auto", "16:9", "4:3", "16:10", "21:9"};  // (ASPECT_*)
            int order[5], cur;
            const int n = settings_aspect_rows(order, &cur);
            for (int i = 0; i < n; i++) printf("%s%s%s", i ? " " : "", i == cur ? "*" : "", name[order[i]]);
            printf("\n");
        } else if (!strcmp(cmd, "state"))  // (Dynamic, the upscaling qualities, Render scale)
            printf("%d %d %d %d %s %dx%d\n", g_settings.up_dynamic, g_settings.taa_render, g_settings.dlss_render, g_settings.xess_render,
                   settings_res_name(g_settings.res_mode), g_settings.res_w, g_settings.res_h);
        else if (!strcmp(cmd, "save")) settings_save();
        else if (!strcmp(cmd, "recommend")) {
            const VideoPc pc = {.vendor = 0x10de, .gpu = "NVIDIA GeForce GTX 750 Ti", .vram = 2ull << 30, .w = dw, .h = dh, .hz = 60};
            settings_video_pick(&pc, &g_video_rec);
            settings_video_apply_recommended();
            assert(settings_video_matches_recommended(true));
        } else if (!strcmp(cmd, "deck")) {
            settings_deck_enter();
            assert(settings_deck_matches() && !g_settings.res_w);
            settings_deck_leave();
        } else assert(!"command");
    }
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "run")) { run(); return 0; }
    assert(argc == 2 && !strcmp(argv[1], "table"));
    settings_load();
    char line[256];
    while (fgets(line, sizeof line, stdin)) {
        int dw, dh, aspect, share, up, hand, igpu, ww = 0, wh = 0;
        assert(sscanf(line, "%d %d %d %d %d %d %d %d %d", &dw, &dh, &aspect, &share, &up, &hand, &igpu, &ww, &wh) >= 7);
        g_settings.aspect = aspect;
        s_running = up;
        settings_dlss_known(s_running);  // (once: the first case's)
        s_share = upscales() ? (share < 100 ? share : 99) : 100, s_handheld = hand, g_gpu_integrated = igpu, g_present_crop[3] = hand ? 720 : 1080;
        settings_display(dw, dh, NULL, 0);
        drawn(ww ? ww : dw, wh ? wh : dh);
        printf(" %d\n", g_settings.up_dynamic);
    }
    return 0;
}
