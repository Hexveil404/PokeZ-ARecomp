// Exercise the actual parser/resolver/save path with isolated configuration files.
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "settings.h"

bool bind_settings_load(const char *key, const char *val) { (void)key; (void)val; return false; }
void bind_settings_save(FILE *file) { (void)file; }

static const VideoPc k_deck = {.game = 1,  // (2.0.2: the longer distances)
                               .vendor = 0x1002, .gpu = "AMD Custom GPU 0932 (RADV VANGOGH)", .integrated = true, .vram = 6ull << 30,
                               .w = 1280, .h = 800, .hz = 90};

// The Deck's display changes while the game runs (device.c, in that order)
static void dock(int w, int h) { settings_display(w, h, NULL, 0), settings_video_display(w, h); }

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "upscaler-auto")) {  // "upscaler = auto" / no upscaler line: the GPU's default
        settings_load();
        assert(g_settings.upscaler_auto);
        settings_resolve_defaults(true);
        assert(g_settings.upscaler == UPSCALE_BILINEAR && g_default_upscaler == UPSCALE_BILINEAR);
        settings_resolve_defaults(false);
        assert(g_settings.upscaler == UPSCALE_SHARP);
        settings_save();  // (still "auto")
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "res-auto")) {  // "resolution = auto" / none: Match display on every GPU (Dynamic is no default yet)
        settings_load();
        assert(g_settings.res_auto);
        settings_resolve_defaults(true);
        assert(g_settings.res_mode == RES_MATCH && g_default_res_mode == RES_MATCH && g_gpu_integrated);
        settings_resolve_defaults(false);
        assert(g_settings.res_mode == RES_MATCH && !g_gpu_integrated);
        settings_save();  // (still "auto")
        return 0;
    }
    // A Steam Deck's recommended settings, as the GPU's setup asks for them (<case>: what the file says before)
    if (argc == 3 && !strcmp(argv[1], "deck")) {
        const bool lcd = !strcmp(argv[2], "lcd");
        settings_load();
        const Settings was = g_settings;
        settings_video_recommend(&k_deck);
        assert(g_video_rec.profile == VPROF_DECK && g_video_rec.fps == (lcd ? 40 : 45));
        if (!strcmp(argv[2], "first") || lcd) {  // the first start: its own settings, saved
            assert(g_settings.video_rec == VREC_DONE && settings_deck_matches() && settings_video_matches_recommended(true));
            assert(g_settings.res_mode == RES_MATCH && !g_settings.res_w && g_settings.res_auto && g_settings.vsync == VSYNC_FAST && !g_settings.fps60);
            assert(g_settings.fullscreen && g_settings.fullscreen_wait);  // (from the first PLAY on)
            assert(g_settings.fps_target == (lcd ? 40 : 45));
            assert(g_settings.appear_dist == 200 && g_settings.draw_dist == 150 && g_settings.load_dist == 100);
            settings_deck_leave();  // (nothing was replaced by the menu: moving on keeps them)
            assert(settings_deck_matches());
        } else if (!strcmp(argv[2], "next")) {  // the next one: they are kept, and the player changes one
            assert(settings_deck_matches());
            g_settings.fps_target = 40;
            assert(!settings_deck_matches());
            settings_save();
        } else if (!strcmp(argv[2], "changed")) {  // the one after: the player's change is
            assert(g_settings.fps_target == 40 && g_settings.video_rec == VREC_DONE);
        } else {  // a file from before: offered, nothing changed until the player says so
            assert(!strcmp(argv[2], "ask") && g_settings.video_rec == VREC_ASK);
            assert(!memcmp(&was, &g_settings, sizeof was) && !settings_video_matches_recommended(true));
            settings_video_apply_recommended();
            assert(settings_video_matches_recommended(true));
        }
        settings_video_game(false);  // (a game version with 30 and 60 only)
        assert(g_video_rec.fps == 30 && settings_video_now(false).fps == 30);
        return 0;
    }
    // The Steam Deck preset from one start to the next, on its own screen or on a TV (LARECOMP_VIDEO_DISPLAY): deck-screen
    // <Output resolution it must have, or an older file's fixed size> <1: all of the preset is set> [the Output resolution the
    // player then picks in F1 | "preset": F1's row]
    if ((argc == 4 || argc == 5) && !strcmp(argv[1], "deck-screen")) {
        settings_load();
        settings_resolve_defaults(true);
        settings_video_recommend(&k_deck);
        char size[32] = "native";
        if (g_settings.res_w) snprintf(size, sizeof size, "%dx%d", g_settings.res_w, g_settings.res_h);
        assert(!strcmp(g_settings.res_mode == RES_MATCH ? size : settings_res_name(g_settings.res_mode), argv[2]));
        assert(settings_deck_matches() == (atoi(argv[3]) == 1) && settings_video_matches_recommended(true) == (atoi(argv[3]) == 1));
        if (argc == 5 && !strcmp(argv[4], "preset")) {
            settings_deck_enter();
            assert(settings_deck_matches() && g_settings.res_mode == RES_MATCH && g_settings.res_w == g_video_rec.out_w);
        } else if (argc == 5) {
            settings_render_set(100);  // (menu_video.h row_resolution)
            g_settings.res_w = g_settings.res_h = 0;
            if (strcmp(argv[4], "native")) assert(sscanf(argv[4], "%dx%d", &g_settings.res_w, &g_settings.res_h) == 2);
        }
        settings_save();
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "deck-dock")) {  // docked and undocked while running
        settings_load();
        settings_resolve_defaults(true);
        settings_video_recommend(&k_deck);
        // (Render scale stays 100%: g_settings.res_mode)
        assert(g_settings.res_mode == RES_MATCH && !g_settings.res_w && settings_deck_matches());
        settings_video_display(0, 0);  // (not known)
        assert(!g_settings.res_w && g_video_rec.w == 1280);
        dock(3840, 2160);
        assert(g_settings.res_mode == RES_MATCH && g_settings.res_w == 1280 && g_settings.res_h == 720 && g_default_res_mode == RES_MATCH);
        assert(settings_deck_matches() && settings_video_matches_recommended(true));
        assert(g_video_rec.known && g_video_rec.out_w == 1280 && g_video_rec.w == 3840 && g_video_rec.h == 2160);  // (what the start screen's question shows)
        settings_aspect_set(ASPECT_4_3);  // (F1's row, on the TV: that shape's size there, not the one of its own screen)
        assert(g_settings.res_w == 960 && g_settings.res_h == 720 && settings_deck_matches());
        dock(1920, 800);  // (a box in the display counts, not all of it: 1067x800 of 1920x800)
        assert(!g_settings.res_w && g_video_rec.w == 1920 && settings_deck_matches());
        g_settings.aspect = ASPECT_AUTO;
        dock(1280, 800);
        settings_deck_enter(), dock(3840, 2160), settings_deck_leave();  // (the preset's row left on the TV)
        assert(g_settings.res_auto && g_settings.res_mode == RES_MATCH && g_settings.res_w == 1280);
        settings_video_game(false), settings_video_game(true);  // (the game version is known then: the display it has now stays)
        assert(g_video_rec.w == 3840 && g_settings.res_w == 1280 && settings_deck_matches());
        dock(1280, 800);
        assert(!g_settings.res_w && settings_deck_matches());
        settings_render_set(100), g_settings.res_w = 1920, g_settings.res_h = 1080;  // (picked in F1)
        dock(3840, 2160);
        assert(g_settings.res_w == 1920 && !settings_deck_matches());
        settings_deck_enter();  // (the preset's row, on the TV)
        assert(g_settings.res_w == 1280 && settings_deck_matches());
        return 0;
    }
    if (argc == 4 && !strcmp(argv[1], "deck-dynamic")) {  // a start on a display of <width> x <height>, Dynamic resolution switched on
        settings_load();
        settings_resolve_defaults(true);
        VideoPc pc = k_deck;
        pc.w = atoi(argv[2]), pc.h = atoi(argv[3]);
        settings_video_recommend(&pc);
        const int w = pc.w > 1280 ? 1280 : 0;  // (its own size still goes with the display, in this start and the next)
        assert(g_settings.res_auto && g_settings.res_mode == RES_MATCH && g_settings.res_w == w);
        g_settings.up_dynamic = true;
        settings_save();
        settings_video_display(1280, 800);
        assert(g_settings.res_auto && !g_settings.res_w && g_settings.up_dynamic);
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "other-4k")) {  // another PC with "resolution = auto": Native, whatever its display
        settings_load();
        settings_resolve_defaults(true);
        VideoPc pc = k_deck;
        pc.w = 3840, pc.h = 2160;
        settings_video_recommend(&pc);
        settings_video_display(1280, 800), settings_video_display(3840, 2160);
        assert(g_settings.res_auto && g_settings.res_mode == RES_MATCH && !g_settings.res_w && g_default_res_mode == RES_MATCH);
        const bool full = g_settings.fullscreen;
        settings_deck_enter();
        assert(settings_deck_matches() && g_settings.res_mode == RES_MATCH && !g_settings.res_w && !g_settings.res_auto);
        assert(g_settings.fullscreen == full);  // (the preset's row leaves Fullscreen alone, only the recommendation sets it)
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "not-deck")) {  // the same GPU in another PC: as before
        settings_load();
        settings_video_recommend(&k_deck);
        assert(g_video_rec.profile == VPROF_LIGHT && g_settings.res_mode == RES_MATCH && !g_settings.res_w && !settings_deck_matches());
        // the menu's row going past Steam Deck: what only that preset sets comes back
        g_settings.res_mode = RES_X15, g_settings.fps60 = g_settings.fps60_lock = true, g_settings.fps_target = 120;
        g_settings.taa = TAA_FSR3, g_settings.antialias = AA_SMAA, g_settings.upscaler = UPSCALE_DLSS, g_settings.shadow_sharp = 3;
        g_settings.frame_generation = 2, g_settings.water_mode = 2, g_settings.game_drs = true, g_settings.aniso16 = false;
        g_settings.res_auto = true, g_settings.vsync = VSYNC_ON;
        g_settings.res_w = 1152, g_settings.res_h = 720;
        const Settings was = g_settings;
        settings_deck_enter();
        assert(!g_settings.res_w);
        assert(settings_deck_matches() && g_settings.fps_target == 45 && g_settings.upscaler != UPSCALE_DLSS && !g_settings.frame_generation);
        assert(g_settings.vsync == VSYNC_FAST);
        settings_deck_leave();
        g_settings.shadow_res = was.shadow_res, g_settings.soft_shadows = was.soft_shadows, g_settings.contact_shadows = was.contact_shadows;
        g_settings.gtao = was.gtao, g_settings.ssgi = was.ssgi, g_settings.water_ssr = was.water_ssr, g_settings.water_depth = was.water_depth;
        g_settings.water_caustics = was.water_caustics, g_settings.full_detail = was.full_detail;  // (the next preset's to set)
        g_settings.draw_dist = was.draw_dist, g_settings.appear_dist = was.appear_dist, g_settings.load_dist = was.load_dist;
        assert(!memcmp(&was, &g_settings, sizeof was));
        // changed while on it: it is the player's own mix, nothing comes back
        settings_deck_enter();
        g_settings.fps_target = 40;
        settings_deck_leave();
        assert(g_settings.fps_target == 40 && g_settings.res_mode == RES_MATCH);
        // a scaling filter chosen while on it stays; applied by the recommendation while on it, nothing comes back
        g_settings.upscaler = UPSCALE_SHARP, g_settings.res_mode = RES_X15;
        settings_deck_enter();
        g_settings.upscaler = UPSCALE_BILINEAR;
        settings_deck_leave();
        assert(g_settings.upscaler == UPSCALE_BILINEAR && g_settings.res_mode == RES_X15);
        settings_deck_enter();
        settings_deck_apply();
        settings_deck_leave();
        assert(g_settings.res_mode == RES_MATCH);
        // 45 chosen in Frame limit is stored another way and still the preset's, 60 isn't
        g_settings.fps60 = true;
        assert(g_settings.fps_target == 45 && settings_deck_matches());
        g_settings.fps_target = 0;
        assert(!settings_deck_matches());
        settings_video_game(false);  // (30 and 60 only: the preset's is 30 there)
        settings_deck_apply();
        assert(!g_settings.fps60 && settings_video_now(false).fps == 30);
        g_settings.fps_target = 0;
        assert(settings_deck_matches());
        g_settings.fps60 = true;
        assert(!settings_deck_matches());
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "res-chosen")) {  // a saved resolution is kept on an integrated GPU
        settings_load();
        assert(!g_settings.res_auto);
        int mode = g_settings.res_mode;
        settings_resolve_defaults(true);
        assert(g_settings.res_mode == mode);
        settings_save();
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "upscaler-chosen")) {  // a choice is kept on an integrated GPU
        settings_load();
        assert(!g_settings.upscaler_auto);
        settings_resolve_defaults(true);
        assert(g_settings.upscaler == UPSCALE_SHARP);
        return 0;
    }
    if (argc == 4 && !strcmp(argv[1], "video")) {  // the recommended video settings: apply or ask, and whether the note was shown
        settings_load();
        assert(g_settings.video_rec == atoi(argv[2]) && g_settings.video_note == atoi(argv[3]));
        settings_save();
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "colours")) {  // Cosmetics colour rows: palette names, #RRGGBB, older names
        settings_load();
        assert(g_settings.tunic.pick == 3);                                          // Yellow (older tunic) -> Gold
        assert(g_settings.hearts.pick == 9);                                         // Pink
        assert(g_settings.hair.pick == COL_CUSTOM && g_settings.hair.rgb == 0x12AB34);
        assert(g_settings.shield.pick == COL_DEFAULT);                               // unknown -> Default
        assert(g_settings.skin.pick == COL_RANDOM);
        settings_save();
        return 0;
    }
    if (argc == 3 && !strcmp(argv[1], "rando-options")) {  // the New seed options (an opaque seed ID), kept as saved
        settings_load();
        assert(!strcmp(g_settings.rando_options, argv[2]));
        settings_save();
        return 0;
    }
    assert(argc == 3);
    settings_load();
    assert(!g_settings.upscaler_auto);
    assert(!strcmp(settings_language(), argv[1]));
    assert(!strcmp(g_settings.rando_seed, argv[2]));
    assert(g_settings.aspect == ASPECT_ORIGINAL);
    assert(g_settings.upscaler == UPSCALE_BILINEAR);
    assert(g_settings.prompts == PROMPTS_XBOX);
    assert(g_settings.volume == 1.25f);
    settings_save();
    return 0;
}
// (ZA Recomp's settings.c sizes its recommended video settings by the machine)
int SDL_GetNumLogicalCPUCores(void) { return 8; }
// (runtime/profiles.c: the settings file as without profiles - LARECOMP_SETTINGS, else larecomp.ini)
const char *rt_settings_path(void) { const char *e = getenv("LARECOMP_SETTINGS"); return e && *e ? e : "larecomp.ini"; }
int SDL_GetSystemRAM(void) { return 16384; }
