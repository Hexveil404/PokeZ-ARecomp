// F1 > HUD width: which way the pieces of the HUD go (runtime/hle/hud_groups.h), with rectangles read from Pokémon Z-A's own
// screens (the 16:9 screen is -1..1, y up). The touching pieces of a layout must get one answer. The second part goes through
// the real runtime/hle/layouts.c, with made-up records of a layout.
#include <pthread.h>
#include <stdio.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <ucontext.h>
#endif
#include "hle/layouts.c"
#include "hle/ui_panes.h"

static int bad;

// ---- which edges a shade goes on to (ui_panes.h): rectangles in pixels of the game's 1920x1080 screens, from the middle, y up
static void panels(void) {
    enum { L = UI_LEFT, R = UI_RIGHT, B = UI_BOTTOM, T = UI_TOP };
    static const struct { const char *name; float x0, y0, x1, y1; int wide, tall; float scale; } c[] = {
        {"the main menu's left shade", -960, -540, -168, 540, L, B | T, 1},
        {"the same as it slides in", -1004.5f, -540, -212.5f, 540, L, B | T, 1},
        {"and out", -978.3f, -540, -186.3f, 540, L, B | T, 1},
        {"the donut shop's, sliding out", -1013.5f, -540, -155.4f, 540, L, B | T, 1},
        {"a side panel at the right, sliding in", 212.5f, -540, 1004.5f, 540, R, B | T, 1},
        {"one that waits outside", -1760, -540, -960, 540, 0, B | T, 1},
        {"the rank-up's panel", -969, -540, 172, 540, L, B | T, 1},
        {"Mable's research", -960, -539, 10, 541, L, B | T, 1},
        {"the results' corner shade", -962, 27, -120, 542, L, T, 1},
        {"a link battle's backdrop", -594, -58, 962, 542, R, T, 1},
        {"the other corner", -962, -542, 594, 58, L, B, 1},
        {"a light across a corner", -1000, -544, 80, 242, 0, 0, 1},  // (the Pokédex's, the rank-up's letters: not cut off there)
        {"a full-height light in the middle", -192, -540, 108, 540, 0, B | T, 1},
        {"a menu's title", -960, 380, -420, 540, 0, 0, 1},          // (letters that end at two edges)
        {"a portrait", 380, -540, 960, -100, 0, 0, 1},              // (at two edges, but smaller)
        {"a message's backing", -960, -540, 960, -160, 0, 0, 1},    // (exec.c's own rule: a narrow image)
        {"a panel that ends short of the edges", -900, -500, -100, 500, 0, 0, 1},
        {"a narrow strip at the side", -960, -540, -860, 540, 0, 0, 1},
        {"the rank-up's, mirrored", -969, -540, 172, 540, L, B | T, -1},
        {"the corner shade, drawn smaller", -962, 27, -120, 542, L, T, 0.8f},
        {"a logo as it grows", -542, -542, 542, 542, 0, 0, 1.354f},
        {"a map's zone as it grows", -539, -539, 539, 539, 0, 0, 1.797f},
        // (the donut shop's layers, one image and two over it: none of them is a shade, so none keeps its image)
        {"a donut", -1565, -904, 1603, 944, 0, 0, 1},
        {"its shading", -1569, -862, 1455, 902, 0, 0, 1},
        {"the map's grid", -1664, -1664, 1664, 1664, 0, 0, 1},
    };
    for (size_t i = 0; i < sizeof c / sizeof *c; i++) {
        float lo[2] = {c[i].x0 / 960, c[i].y0 / 540}, hi[2] = {c[i].x1 / 960, c[i].y1 / 540};
        int wide = ui_panel(lo, hi, c[i].scale, false), tall = ui_panel(lo, hi, c[i].scale, true);
        if (wide != c[i].wide || tall != c[i].tall) printf("%s: %d in a wide window, %d in a tall one\n", c[i].name, wide, tall), bad++;
    }
}
// The character on the clothing and hair screens, 1600x1080 drawn by the GPU: only its image tells it from a side panel.
static void characters(void) {
    static const float at[2][4] = {{-0.323f, -1, 1.344f, 1}, {-0.343f, -1, 1.324f, 1}};
    for (int i = 0; i < 2; i++)
        for (int taller = 0; taller < 2; taller++) {
            int edges = ui_panel(at[i], at[i] + 2, 1, taller);
            if (!edges || ui_panel_image(edges, true) || ui_panel_image(edges, false) != edges) printf("character %d is taken for a side panel\n", i), bad++;
        }
}
// ---- plain fills (ui_panes.h)
static void fills(void) {
    if (!ui_fill(0, 0, 0) || !ui_fill(1, 16, 16) || !ui_fill(1, 64, 64)) printf("a plain fill isn't taken for one\n"), bad++;
    // (a zone on the minimap and the map: a white image, a mask and a pattern; the strip beside a finished donut)
    if (ui_fill(2, 16, 16) || ui_fill(3, 16, 16) || ui_fill(2, 48, 48)) printf("a masked shape is taken for a plain fill\n"), bad++;
    if (ui_fill(1, 65, 16) || ui_fill(1, 288, 48)) printf("a picture is taken for a plain fill\n"), bad++;
    // the outlines around a Challenger's Ticket, in the last frame each is seen: two halves that meet in the middle
    static const struct { float x, low, high; unsigned w, h; } plates[] = {{1.34f, -2.20f, 2.33f, 350, 666}, {1.01f, -1.71f, 1.76f, 272, 524}, {0.67f, -1.11f, 1.16f, 217, 414}};
    for (int i = 0; i < 3; i++)
        for (int grown = 1; grown <= 10; grown++) {
            float x = plates[i].x * (float)grown / 10, low = plates[i].low * (float)grown / 10, high = plates[i].high * (float)grown / 10;
            if (!ui_half((float[2]){-x, low}, (float[2]){0, high}, plates[i].w, plates[i].h) || !ui_half((float[2]){0, low}, (float[2]){x, high}, plates[i].w, plates[i].h))
                printf("plate %d at %d0 %%: a half of it isn't taken for one\n", i, grown), bad++;
        }
    if (ui_half((float[2]){-1, -1}, (float[2]){1, 1}, 1890, 108) || ui_half((float[2]){0, 0}, (float[2]){0.5f, 0.1f}, 288, 48) ||
        ui_half((float[2]){0.2f, -1.4f}, (float[2]){0.6f, -1.1f}, 217, 414) || ui_half((float[2]){0, -0.5f}, (float[2]){0.5f, 0.5f}, 512, 512) || ui_half((float[2]){0, 0}, (float[2]){1, 1}, 0, 0))
        printf("a backdrop, a line of text, a card or a glow is taken for half an outline\n"), bad++;
}
// ---- bands that don't make the screen one that is laid out whole (ui_panes.h)
static void bands(void) {
    static const struct { const char *what; float low, high; int images; bool is; } of[] = {
        {"a loading screen's name", -0.25f, 0.25f, 1, true}, {"a battle's messages", -1, -0.3f, 1, true}, {"a menu's header", 0.7f, 1, 1, false},
        {"a new task's message", -0.42f, 0.32f, 0, false}, {"a battle zone's card", -0.11f, 0.11f, 0, false},
        {"a backdrop", -1, 1, 1, false}, {"a backdrop that isn't quite as high", -0.8f, 0.8f, 1, false}, {"the lower part of a menu", -1, 0.4f, 1, false},
    };
    for (int i = 0; i < (int)(sizeof of / sizeof *of); i++)
        if (ui_band((float[2]){-1, of[i].low}, (float[2]){1, of[i].high}, of[i].images) != of[i].is) printf("%s: %sa band over the picture\n", of[i].what, of[i].is ? "not " : ""), bad++;
}
// ---- where a stretched pane goes (ui_panes.h), in a window of 2520 by 1080: the 16:9 screen is 1920 of it, from 300 on
static void stretched_to(const char *what, bool backdrop, bool at_low, bool at_high, float lo, float hi, float low, float high) {
    float first = 300, size = 1920;
    ui_stretch(backdrop, at_low, at_high, fmaxf(lo, -1), fminf(hi, 1), 2520, &first, &size);
    float is[2] = {first + (lo + 1) * 0.5f * size, first + (hi + 1) * 0.5f * size};
    if (fabsf(is[0] - low) > 0.5f || fabsf(is[1] - high) > 0.5f) printf("%s: %.1f..%.1f, not %.1f..%.1f\n", what, is[0], is[1], low, high), bad++;
}
static void stretches(void) {
    stretched_to("a side panel", false, true, false, -1, -0.2f, 0, 1068);
    stretched_to("a side panel on the right", false, false, true, 0.2f, 1, 1452, 2520);
    stretched_to("a bar right across", false, true, true, -1, 1, 0, 2520);
    stretched_to("a side panel sliding in", false, true, false, -1.05f, -0.25f, -68, 1020);
    // (the Pokédex's backdrop: two layers, both larger than or beside the screen, and one that grows by an edge)
    stretched_to("a backdrop", true, true, true, -1, 1, 0, 2520);
    stretched_to("the Pokédex's layer that shakes", true, true, true, -1.04f, 0.965f, -50.4f, 2475.9f);
    stretched_to("the layer under it", true, true, true, -1.16f, 1.16f, -201.6f, 2721.6f);
    static const float back[][4] = {{-1.04f, -1.0037f, 0.9646f, 1.0037f}, {-1.4871f, -1.01f, 0.5329f, 1.01f}, {-0.9896f, -1.113f, 1.0104f, -0.2241f}};
    static const float strip[][4] = {{-0.8438f, -0.113f, 1.1562f, 0.1093f}, {-0.7544f, -0.1222f, 1.6377f, 0.1222f}, {-0.7292f, -0.8352f, 1.4208f, -0.7574f}};
    for (int i = 0; i < 3; i++) {
        if (!ui_backdrop(back[i], back[i] + 2)) printf("backdrop %d isn't stretched as a whole\n", i), bad++;
        if (ui_backdrop(strip[i], strip[i] + 2)) printf("strip %d is stretched as a whole\n", i), bad++;
    }
    stretched_to("a backdrop still outside", true, true, true, 1.2f, 3.2f, 2772, 5292);
}
// ---- drawings larger than the screen (ui_panes.h)
static void drawings(void) {
    static const struct { const char *what; unsigned w, h; bool is; int at; } of[] = {
        {"a dungeon's map", 2160, 2160, true, 0}, {"a character of the donut shop", 1200, 1500, true, 0}, {"the shop's stamp", 600, 600, true, 0},
        {"a dungeon's map under the minimap's mask", 2160, 2160, true, 1}, {"the colours of a light in the Pokédex", 900, 900, false, 1},
        {"a backdrop", 1920, 1080, false, 0}, {"a small backdrop", 962, 542, false, 0}, {"a pattern", 240, 240, false, 0},
        {"a glow", 256, 256, false, 0}, {"a gradient", 512, 512, false, 0}, {"a strip", 512, 16, false, 0}, {"a white fill", 16, 16, false, 0},
    };
    for (int i = 0; i < (int)(sizeof of / sizeof *of); i++)
        if (ui_drawing(of[i].w, of[i].h, of[i].at) != of[i].is) printf("%s: %staken for a drawing\n", of[i].what, of[i].is ? "not " : ""), bad++;
    // (the grid over the city's map, 17 tiles each way; the lights and the noise in the map's background, a menu's shade)
    if (!ui_pattern((float[8]){17.06f, 0, 0, 0, 0, -17.06f, 0, 1})) printf("the map's grid is no pattern\n"), bad++;
    if (ui_pattern((float[8]){1, 0, 0, 0, 0, -1, 0, 1}) || ui_pattern((float[8]){1, 0, 0, 0, 0, -4, 0, 1})) printf("a light or a shade is a pattern\n"), bad++;
}
// ---- pictures as large as the screen (ui_panes.h)
static void screen_pictures(void) {
    static const struct { const char *what; int format; unsigned w, h; int fit; } of[] = {
        {"a room behind a shop's menu", 0x42, 1920, 1080, UI_COVERS}, {"the donut shop's kitchen", 0x46, 1920, 1080, UI_COVERS},
        {"Mable's portrait", 0x4E, 1920, 1080, UI_GOES_ON}, {"a mask", 0x49, 1920, 1080, UI_STRETCHED},
        {"a mask of two channels", 0x4B, 1920, 1080, UI_STRETCHED}, {"a vignette", 0x49, 960, 540, UI_STRETCHED},
        {"a white fill", 0x25, 16, 16, UI_STRETCHED}, {"a dungeon's map", 0x42, 2160, 2160, UI_STRETCHED},
        {"a logo's glow", 0x44, 2860, 1430, UI_STRETCHED}, {"a light", 0x42, 512, 512, UI_STRETCHED},
    };
    for (int i = 0; i < (int)(sizeof of / sizeof *of); i++)
        for (int names = 0; names < 2; names++) {  // (1.0.0 and 2.0.0, where names aren't known: the opaque ones as they always were)
            int fit = ui_picture_fit(of[i].format, of[i].w, of[i].h, names), is = !names && of[i].fit == UI_COVERS ? UI_STRETCHED : of[i].fit;
            if (fit != is) printf("%s, names %d: %d\n", of[i].what, names, fit), bad++;
        }
    // (a painting's rows 70 to 1007 of 1080 stay in the window, at 2:1, 21:9 and 32:9; a room covers all of them)
    static const float wide[] = {2, 21 / 9.f, 32 / 9.f};
    for (int i = 0; i < 3; i++) {
        float sx = wide[i] * 9 / 16, u = ui_cover(true, sx, 1);
        if ((540 - 73) * u > 540.5f || u > sx || (i && (540 - 67) * u < 540)) printf("a painting at %.2f:1: %.3f\n", wide[i], u), bad++;
        if (ui_cover(false, sx, 1) != sx || ui_cover(false, 1, sx) != sx) printf("a room doesn't cover %.2f:1\n", wide[i]), bad++;
    }
    // (a painting's first frame, a quarter there, over white, at 21:9 and 32:9: each pixel is drawn on once, black only beside it)
    for (int s = 1; s < 3; s++) {
        int w = (int)(1080 * wide[s] + 0.5f), wrong = 0;
        float size = 1920 * ui_cover(true, w / 1920.f, 1), first[3] = {(w - size) * 0.5f}, length[3] = {size};
        for (int i = 1; i < 3; i++) ui_beside(i, (float)w, size, &first[i], &length[i]);
        for (int x = 0; x < w; x++) {
            float at = 1, mid = x + 0.5f;
            for (int i = 0; i < 3; i++)
                if (mid >= first[i] && mid < first[i] + length[i]) at = at * 0.75f + 0.25f * (i ? 0 : 0.6f);
            wrong += fabsf(at - (fabsf(mid - w * 0.5f) < size * 0.5f ? 0.9f : 0.75f)) > 0.001f;
        }
        if (wrong) printf("a painting that fades in at %.2f:1: %d columns wrong\n", wide[s], wrong), bad++;
    }
    // (its black: one point of the image's upper bar, 70 of 1080 rows, for corners from 0 to 1 and for a wider range)
    for (int k = 1; k < 4; k += 2) {
        float b[140] = {0};
        for (int i = 0; i < 4; i++) b[56 + 4 * i] = (float)(k * (i & 1)), b[57 + 4 * i] = (float)(k * (i >> 1));
        ui_black_bar(b);
        for (int i = 0; i < 4; i++)
            if (fabsf(b[56 + 4 * i] - 0.5f * k) > 0.001f || b[57 + 4 * i] < 0.01f * k || b[57 + 4 * i] > 0.05f * k) printf("a painting's black: corner %d at %.3f %.3f\n", i, b[56 + 4 * i], b[57 + 4 * i]), bad++;
    }
    // (Mable at 4:3: 1440 by 1080, the 16:9 box 810 high from 135 on. Her pane fills the window, her picture stays in the box)
    float u[140] = {0}, was[2] = {135, 810}, now[2] = {0, 1080};
    u[16] = u[21] = 1, u[28] = 1, u[33] = -1;
    for (int n = 0; n < 2; n++)
        for (int i = 0; i < 4; i++) u[56 + 16 * n + 4 * i] = (float)(i & 1), u[57 + 16 * n + 4 * i] = (float)(i >> 1);
    if (ui_image_stays(u, 0, 1, was, now)) printf("a picture that fills its pane is taken for a shade's\n"), bad++;
    if (!ui_image_stays(u, 2, 1, was, now)) printf("a picture doesn't go on\n"), bad++;
    for (int n = 0; n < 2; n++)
        for (int i = 0; i < 4; i++) {
            float y = i >> 1 ? 1 + 1 / 6.f : -1 / 6.f;
            if (u[56 + 16 * n + 4 * i] != (float)(i & 1) || fabsf(u[57 + 16 * n + 4 * i] - y) > 0.001f) printf("image %d, corner %d: %.3f\n", n, i, u[57 + 16 * n + 4 * i]), bad++;
        }
}
// ---- letters and logos as wide as a backdrop (ui_panes.h), by their image and how often it lies on the pane
static void pictures(void) {
    static const struct { const char *name; unsigned w, h; float across, down; bool picture; } c[] = {
        {"a Rogue Mega Pokémon's name", 1920, 480, 1, 1, true},
        {"a link battle's start", 500, 150, 1, 1, true},
        {"a line behind a battle's VS", 980, 444, 1, 1, true},
        // (the opening's logo: its colours are 2.12 high, the red, green and blue layers over them 1.92, and its glow grows from
        // 1.93 to 1.99 of the screen's 2)
        {"the blur behind a battle's VS", 510, 346, 1, 1, true},
        {"the Royale menu's soft light", 404, 286, 1, 1, false},
        {"a logo's colours", 2860, 1430, 1, 1, true},
        {"its layers and its glow", 2600, 1300, 1, 1, true},
        {"the title's glow", 256, 256, 1, 1, false},
        {"the map's haze", 512, 512, 1, 1, false},
        {"a backdrop", 1920, 1080, 1, 1, false},
        {"another", 962, 542, 1, 1, false},
        {"a battle's wipe", 1522, 864, 1, 1, false},
        {"the results' backdrop, ten times one over the other", 1890, 108, 1, -10, false},
        {"a message's backing", 6, 380, 1, 1, false},
    };
    for (size_t i = 0; i < sizeof c / sizeof *c; i++) {
        float laid[8] = {[0] = c[i].across, [5] = c[i].down};
        if (ui_picture(c[i].w, c[i].h, laid) != c[i].picture) printf("%s: taken for %s\n", c[i].name, c[i].picture ? "a backdrop" : "a picture"), bad++;
    }
}
// ---- a pane drawn with the whole window as its viewport must land on the same pixels as in its box
static void windows(void) {
    static const float size[][2] = {{1920, 1080}, {1280, 960}, {1280, 800}, {1680, 720}, {2560, 720}, {1500, 1000}, {1440, 720}};
    for (size_t w = 0; w < sizeof size / sizeof *size; w++)
        for (int kind = 0; kind < 2; kind++) {  // (flat, or seen by a camera from 1715 away: the Pokédex's start page)
            float u[16] = {1 / 960.f, 0, 0, 0.1f, 0, 1 / 540.f, 0, -0.2f, 0, 0, 1, 0, 0, 0, 0, 1};
            if (kind) u[0] = 1.78402f, u[5] = 3.17159f, u[3] = u[7] = u[15] = 0, u[14] = -1;
            float s = fminf(size[w][0] / 1920, size[w][1] / 1080), was[16];
            float box[4] = {(size[w][0] - 1920 * s) / 2 + 7, (size[w][1] - 1080 * s) / 2 - 3, 1920 * s, 1080 * s};  // (moved a little)
            memcpy(was, u, sizeof u);
            ui_in_window(u, box, size[w]);
            for (int i = 0; i < 4; i++) {
                float p[4] = {i & 1 ? 700.f : -1200.f, i & 2 ? 500.f : -650.f, kind ? -1715.f : 0, 1}, c[2][4] = {{0}};
                for (int r = 0; r < 4; r++) for (int k = 0; k < 4; k++) c[0][r] += was[4 * r + k] * p[k], c[1][r] += u[4 * r + k] * p[k];
                float x0 = box[0] + (c[0][0] / c[0][3] + 1) / 2 * box[2], y0 = box[1] + (1 - c[0][1] / c[0][3]) / 2 * box[3];
                float x1 = (c[1][0] / c[1][3] + 1) / 2 * size[w][0], y1 = (1 - c[1][1] / c[1][3]) / 2 * size[w][1];
                if (fabsf(x0 - x1) > 0.01f || fabsf(y0 - y1) > 0.01f)
                    printf("%gx%g, kind %d: %g %g in the box, %g %g in the window\n", size[w][0], size[w][1], kind, x0, y0, x1, y1), bad++;
            }
        }
}
// The map's ground (ui_ground), zoomed out, with the cursor at each edge and corner of the map: it reaches every edge of the window,
// each part of the image stays where it was, and where it reaches the edge anyway nothing changes
static void upright(const float *u, float lo[2], float hi[2]) {  // (the bounds of a pane that isn't turned: widescreen_ui_pane_bounds)
    for (int k = 0; k < 2; k++) {
        float from = u[134 + k] - (k ? u[133] : 0), scale = u[5 * k] * u[16 + 5 * k], move = u[5 * k] * u[19 + 4 * k] + u[3 + 4 * k];
        lo[k] = from * scale + move, hi[k] = (from + u[132 + k]) * scale + move;
    }
}
static void ground(void) {
    static const float size[][2] = {{3440, 1440}, {5120, 1440}, {2560, 1080}, {1440, 1080}, {1280, 800}, {960, 1440}};
    static const struct { const char *name; float side, laid, range; } pane[] = {{"the ground", 10240, 2.5f, 1}, {"its grid", 8192, 17.06f, 2}};
    int grown = 0;
    for (size_t w = 0; w < sizeof size / sizeof *size; w++)
        for (int n = 0; n < 2; n++)
            for (int at = 0; at < 9; at++) {
                float z = 0.40625f, u[140] = {[0] = 1 / 960.f, [5] = 1 / 540.f, [10] = 1, [15] = 1, [16] = z, [21] = z, [26] = 1}, old[140], lo[2], hi[2];
                u[19] = (at % 3 - 1) * 800.f, u[23] = (at / 3 - 1) * 800.f;  // (the edge of the map in the middle of the screen)
                u[132] = u[133] = pane[n].side, u[134] = -pane[n].side / 2, u[135] = pane[n].side / 2;
                u[28] = pane[n].laid, u[33] = -pane[n].laid, u[60] = u[65] = u[68] = u[69] = pane[n].range;
                memcpy(old, u, sizeof u);
                upright(u, lo, hi);
                float s = fminf(size[w][0] / 1920, size[w][1] / 1080), box[4] = {(size[w][0] - 1920 * s) / 2, (size[w][1] - 1080 * s) / 2, 1920 * s, 1080 * s};
                bool enough = box[0] + (lo[0] + 1) / 2 * box[2] <= 0 && box[0] + (hi[0] + 1) / 2 * box[2] >= size[w][0] &&
                              box[1] + (1 - hi[1]) / 2 * box[3] <= 0 && box[1] + (1 - lo[1]) / 2 * box[3] >= size[w][1];
                ui_ground(u, lo, hi, box, size[w]);
                if (enough != !memcmp(old, u, sizeof u)) printf("%s, %gx%g, cursor %d: %s\n", pane[n].name, size[w][0], size[w][1], at, enough ? "changed" : "not changed"), bad++;
                grown += !n && !enough;
                // (the image's coordinates at a place of the pane, by the corners)
                for (int i = 0; i < 4; i++) {
                    float p[2] = {(i & 1 ? 3000.f : -1000.f), (i & 2 ? 2500.f : -2000.f)}, uv[2][2];
                    for (int k = 0; k < 2; k++) {
                        const float *q = k ? u : old;
                        uv[k][0] = q[56] + (q[60] - q[56]) * (p[0] - q[134]) / q[132], uv[k][1] = q[57] + (q[65] - q[57]) * (q[135] - p[1]) / q[133];
                    }
                    if (fabsf(uv[0][0] - uv[1][0]) + fabsf(uv[0][1] - uv[1][1]) > 0.0005f) printf("%s, %gx%g, cursor %d: the image moved\n", pane[n].name, size[w][0], size[w][1], at), bad++;
                }
                ui_in_window(u, box, size[w]);
                upright(u, lo, hi);
                if (lo[0] > -1 || lo[1] > -1 || hi[0] < 1 || hi[1] < 1)
                    printf("%s, %gx%g, cursor %d: %g %g to %g %g\n", pane[n].name, size[w][0], size[w][1], at, lo[0], lo[1], hi[0], hi[1]), bad++;
            }
    if (grown < 12) printf("the ground is large enough by itself: %d\n", grown), bad++;  // (3440x1440 and 32:9: six cursors each)
}
// An image that a stretched shade holds at its own size: the same part of it at the same place in the window
static void images(void) {
    // (laid: how often the image lies on the picture's coordinates, which run from 0 to range. The main menu's shade, and the map's
    // grid, whose place moves as the map does)
    static const struct { const char *name; float x, y, range, at, length; bool stays; } c[] = {
        {"the main menu's shade", 1, -4, 1, 180, 1080, true},      {"the map's grid", 17.06f, 17.06f, 2, -944, 3328, true},
        {"the same, moved", 17.06f, 17.06f, 2, -744, 3328, true},  {"the same, further", 17.06f, 17.06f, 2, -544, 3328, true},
        {"an image that fits its pane", 1, -1, 1, 180, 1080, false}, {"a mirrored one", 1, -1, 2, 180, 1080, false}};
    for (size_t i = 0; i < sizeof c / sizeof *c; i++)
        for (int axis = 0; axis < 2; axis++) {
            float m = axis ? c[i].y : c[i].x, R = c[i].range, was[2] = {c[i].at, c[i].length};
            float now[2] = {720 + (was[0] - 720) * 4 / 3, was[1] * 4 / 3};  // (a 4:3 window, 1920x1440)
            float u[140] = {[16] = 1, [21] = 1, [28] = c[i].x, [33] = c[i].y, [35] = 1, [60] = R, [65] = R, [68] = R, [69] = R}, old[140];
            memcpy(old, u, sizeof u);
            bool stays = ui_image_stays(u, 0, axis, was, now), want = c[i].stays && fabsf(m) > 1.01f;
            if (stays != want || (!want && memcmp(old, u, sizeof u))) printf("%s, axis %d: %d\n", c[i].name, axis, stays), bad++;
            for (int y = 100; want && y < 1440; y += 200) {
                float p = (y - now[0]) / now[1], q = (y - was[0]) / was[1];
                for (int side = 0; side < 2; side++) {  // (along both sides of the pane)
                    int a = 56 + (axis ? 4 : 8) * side + axis, b = a + (axis ? 8 : 4);
                    float got = m * (u[a] + (u[b] - u[a]) * p), right = m * R * q;
                    if (fabsf(got - right) > 0.002f) printf("%s, axis %d, at %d: %g instead of %g\n", c[i].name, axis, y, got, right), bad++;
                }
            }
        }
    float turned[140] = {[16] = -1, [21] = -1, [28] = 1, [33] = 10, [60] = 1, [65] = 1, [68] = 1, [69] = 1}, a[2] = {0, 1080}, b[2] = {-180, 1440};
    if (ui_image_stays(turned, 0, 1, a, b)) printf("a turned shade's image\n"), bad++;
}
// ---- what layouts.c asks from the rest of the runtime
volatile bool g_rec_note;
_Thread_local CmdRec *g_rec_first, *g_rec_last;
static bool boxed = true, names, hooked_by_mod;
bool widescreen_boxed(void) { return boxed; }
bool widescreen_names(void) { return names; }
bool codehooks_entry_unhooked(uint64_t addr, GuestFn to, GuestFn *body) {
    (void)addr;
    *body = hooked_by_mod ? NULL : to;
    return !hooked_by_mod;
}
bool widescreen_ui_piece(const float *u, uint64_t size, int images, HudPiece *p) {  // (made-up uniforms: the rectangle)
    if (!u || size != 560) return false;
    *p = (HudPiece){{u[0], u[1]}, {u[2], u[3]}, 0, images > 1, {0, 0}, false};
    return true;
}
// ---- the records of a layout
static _Alignas(8) uint8_t memory[2][16384];
static uint8_t *at;
static CmdRec *draws[16];
static int ndraws, calls;
static CmdRec *rec(uint32_t op, uint32_t extra) {
    CmdRec *r = (CmdRec *)at;
    uint32_t size = (uint32_t)(sizeof *r + extra + 7) & ~7u;
    memset(r, 0, size);
    r->op = op, r->size = size, at += size;
    if (g_rec_note) {
        if (!g_rec_first) g_rec_first = r;
        g_rec_last = r;
    }
    return r;
}
static NvnProgram none, one, two;  // (fragment shaders with that many images)
static bool images_first;  // (bound before their shader)
static void pane(NvnProgram *shader, int images, const float *rect) {
    static NvnProgram *bound;
    CmdRec *t = images && images_first ? rec(CMD_BIND_TEXTURES, (uint32_t)images * 8) : NULL;
    if (t) t->x[0] = 1, t->x[2] = (uint64_t)images;
    if (shader != bound || !images) {
        CmdRec *r = rec(CMD_BIND_PROGRAM, 0);
        r->x[0] = (uint64_t)(uintptr_t)(bound = shader), r->x[1] = 0x3F;
    }
    CmdRec *r = rec(CMD_BIND_UNIFORM_BUFFERS, 16);
    uint64_t range[2] = {(uint64_t)(uintptr_t)rect, 560};
    r->x[2] = 1, memcpy(r->extra, range, sizeof range);
    if (images && !images_first) r = rec(CMD_BIND_TEXTURES, (uint32_t)images * 8), r->x[0] = 1, r->x[2] = (uint64_t)images;
    draws[ndraws++] = rec(CMD_DRAW_ELEMENTS, 0);
}
static const float ICON[] = {0.41f, 0.75f, 0.48f, 0.85f}, PANEL[] = {0.404f, 0.2f, 1, 0.36f}, LETTERS[] = {0.492f, 0.28f, 0.492f, 0.28f},
                   LEFT[] = {-0.95f, -0.1f, -0.8f, 0.1f}, BASE[] = {0.404f, 0.7f, 1, 0.9f};
static void leave(void);
static int scene;
static void body(Cpu *c) {
    calls++;
    if (scene == 0) pane(&two, 2, ICON), pane(&none, 0, PANEL), pane(&one, 1, LETTERS);  // (the panel's shader reads no image)
    if (scene == 1) {  // (over a jump to more command memory)
        pane(&one, 1, LEFT);
        CmdRec *j = (CmdRec *)at;
        memset(j, 0, sizeof *j);
        j->op = CMD_JUMP, j->size = sizeof *j, j->x[0] = (uint64_t)(uintptr_t)memory[1];
        at = memory[1];
        pane(&none, 0, PANEL);
    }
    if (scene == 2) {  // (a layout within a layout)
        pane(&one, 1, LEFT);
        scene = 3, layout_draw(c), scene = 2;
        pane(&none, 0, PANEL);
    }
    if (scene == 3) pane(&one, 1, LEFT);
    if (scene == 5) pane(&one, 1, BASE), pane(&two, 2, ICON), pane(&one, 1, LETTERS);  // (the masked icon lies on a panel)
    if (scene == 6) pane(&one, 1, LEFT), leave(), pane(&none, 0, PANEL);
}
// ---- a job that goes on in another thread: its fiber is left within the layout, and another thread goes on with it
static bool job_done;
#ifdef _WIN32
static void *job, *back;
static void leave(void) { SwitchToFiber(back); }
static void WINAPI run_job(void *p) { (void)p, layout_draw(NULL), job_done = true, SwitchToFiber(back); }
static void *other(void *p) { back = ConvertThreadToFiber(NULL), SwitchToFiber(job), ConvertFiberToThread(); return p; }
static void start_job(void) {
    back = ConvertThreadToFiber(NULL), job = CreateFiber(1 << 20, run_job, NULL);
    SwitchToFiber(job), ConvertFiberToThread();
}
#else
static ucontext_t job, back;
static _Alignas(16) char job_stack[1 << 18];
static void leave(void) { swapcontext(&job, &back); }
static void run_job(void) { layout_draw(NULL), job_done = true, swapcontext(&job, &back); }
static void *other(void *p) { swapcontext(&back, &job); return p; }
static void start_job(void) {
    getcontext(&job), job.uc_stack.ss_sp = job_stack, job.uc_stack.ss_size = sizeof job_stack;
    makecontext(&job, run_job, 0), swapcontext(&back, &job);
}
#endif
static int side(int i) {  // (9: no answer)
    uint32_t tag;
    memcpy(&tag, &draws[i]->f[2], 4);
    return (tag & ~LAYOUT_BITS) == LAYOUT_PIECE ? (int)(tag & 3) - 1 : 9;
}
static void changed_thread(void) {
    pthread_t t;
    at = memory[0], ndraws = calls = 0, scene = 6;
    start_job();
    pthread_create(&t, NULL, other, NULL), pthread_join(t, NULL);
    if (!job_done || ndraws != 2 || side(0) != 9 || side(1) != 9) printf("another thread: done %d, %d draws: %d %d\n", job_done, ndraws, side(0), side(1)), bad++;
}
static Cpu *the_layout;  // (its registers: x0 is the layout)
static void layout(const char *name, int which, int n, const int *across) {
    at = memory[0], ndraws = calls = 0, scene = which;
    layout_draw(the_layout);
    if (ndraws != n || calls != (which == 2 ? 2 : 1)) printf("%s: %d draws, %d calls\n", name, ndraws, calls), bad++;
    for (int i = 0; i < n; i++) {
        if (side(i) != across[i]) printf("%s, draw %d: %d, not %d\n", name, i, side(i), across[i]), bad++;
    }
}
static void layouts(void) {
    none.stage_mask = one.stage_mask = two.stage_mask = 3;
    none.stages[1].code_addr = 0x1000, one.stages[1].code_addr = 0x2000, two.stages[1].code_addr = 0x3000;
    layout_draw_body = body;
    for (int k = 0; k < 2; k++) {
        images_first = k;
        layout("a panel without images after a masked icon", 0, 3, (const int[]){0, 1, 1});
        layout("a masked icon on a panel, letters elsewhere", 5, 3, (const int[]){1, 1, 0});
        if (!g_piece[1].cut || g_piece[0].cut || g_piece[2].cut) printf("cut, images %s: %d %d %d\n", k ? "first" : "last", g_piece[0].cut, g_piece[1].cut, g_piece[2].cut), bad++;
    }
    images_first = false;
    changed_thread();
    layout("more command memory", 1, 2, (const int[]){-1, 1});
    layout("a layout within a layout", 2, 3, (const int[]){-1, -1, 1});
    layout("nothing drawn", 4, 0, (const int[]){0});
    boxed = false;
    layout("a 16:9 window", 0, 3, (const int[]){9, 9, 9});
    if (g_rec_note) printf("records are noted at 16:9\n"), bad++;
    // the wipes and what is drawn over a place in the world, by the layout's name: whole, in a window that isn't 16:9
    static const struct { const char *name; uint32_t kind; } n[] = {{"transition_dim_00", LAYOUT_WIPE}, {"transition_dim_simple_01", LAYOUT_WIPE}, {"transition_prebattle_00", LAYOUT_WIPE},
        {"transition_switch_00", LAYOUT_WIPE}, {"field_action_help_00", LAYOUT_WORLD}, {"transition_title_00", 0}, {"transition_rankup_00", 0},
        {"hud_ryl_result_00", LAYOUT_PAST}, {"hud_ryl_info_00", 0},
        {"hud_minimap_top_00", 0}, {"transition", 0}, {"", 0}, {NULL, 0}};
    static Cpu cpu;
    static const char *object[8];
    cpu.x[0] = (uint64_t)(uintptr_t)object, the_layout = &cpu;
    for (int known = 0; known < 2; known++)
        for (int k = 0; k < 2; k++)
            for (size_t i = 0; i < sizeof n / sizeof *n; i++) {
                names = known, boxed = k, object[6] = n[i].name;
                uint32_t kind = known && k ? n[i].kind : 0;
                layout(n[i].name ? n[i].name : "no name", 0, 3, kind & ~LAYOUT_PAST ? (const int[]){0, 0, 0} : k ? (const int[]){0, 1, 1} : (const int[]){9, 9, 9});
                uint32_t tag;
                memcpy(&tag, &draws[1]->f[2], 4);
                if (k && (tag & (LAYOUT_WIPE | LAYOUT_WORLD | LAYOUT_PAST)) != kind) printf("%s: %x, not %x\n", n[i].name, tag, kind), bad++;
            }
    names = boxed = false, the_layout = NULL;
    hooked_by_mod = true;
    if (layouts_hook(8) || layouts_hook(0)) printf("a mod's hook was replaced\n"), bad++;
}

typedef struct { HudPiece p; int across, up; } Case;  // (up: up / down; ANY: not seen, either will do)
#define ANY 9
static void run(const char *name, const Case *c, int n) {
    HudPiece p[64];
    for (int i = 0; i < n; i++) p[i] = c[i].p;
    hud_layout(p, n);
    for (int i = 0; i < n; i++)
        if ((c[i].across != ANY && p[i].side[0] != c[i].across) || (c[i].up != ANY && p[i].side[1] != c[i].up))
            printf("%s, piece %d: %d %d, not %d %d\n", name, i, p[i].side[0], p[i].side[1], c[i].across, c[i].up), bad++;
    for (int i = 0; i < n; i++)  // (those with a mark that stay where they are are told as standing in the world, and only those)
        if (c[i].across != ANY && p[i].world != (c[i].p.marks && !c[i].across && !c[i].up)) printf("%s, piece %d: world %d\n", name, i, p[i].world), bad++;
}
#define RUN(name, ...) do { const Case c[] = {__VA_ARGS__}; run(name, c, (int)(sizeof c / sizeof c[0])); } while (0)
#define PIECE(m, cut, x0, y0, x1, y1, across, up) {{{x0, y0}, {x1, y1}, m, cut, {0, 0}, false}, across, up}
#define PANE(...) PIECE(0, false, __VA_ARGS__)
#define LABEL(x, y, across, up) PIECE(0, false, x, y, x, y, across, up)
#define WORLD(m, ...) PIECE(m, false, __VA_ARGS__)  // (with the mark of a place in the world in m directions)
#define CUT(m, ...) PIECE(m, true, __VA_ARGS__)     // (with a mask)
// a row of a battle's log at the height y: dark panel, red panel, icon, text, edge
#define ROW(y) PANE(0.404f, y, 1.0f, (y) + 0.156f, 1, 0), PANE(0.404f, y, 0.617f, (y) + 0.156f, 1, 0), \
    CUT(0, 0.415f, (y) + 0.019f, 0.481f, (y) + 0.137f, 1, 0), LABEL(0.492f, (y) + 0.078f, 1, 0), PANE(0.398f, y, 0.41f, (y) + 0.156f, 1, 0)

int main(void) {
    panels();
    characters();
    fills();
    bands();
    screen_pictures();
    drawings();
    stretches();
    pictures();
    windows();
    ground();
    images();
    // a battle's log, one to three rows: out in a wider window, in the middle of a taller one, wherever a new one pushes them
    for (float y = 0.2f; y <= 0.275f; y += 0.01f) {
        RUN("log, one row", ROW(y));
        RUN("log, three rows", ROW(y - 0.348f), ROW(y - 0.174f), ROW(y));
    }
    // the party's panel and level; its icon bounces. The word that comes up over the list grows past the middle: it stays on its side
    for (float d = 0; d < 0.03f; d += 0.005f)
        RUN("party", PANE(-1.71f, -1.302f, -0.171f, -0.302f, -1, -1), PANE(-0.91f, -0.693f - d, -0.779f, -0.459f - d, -1, -1),
            PANE(-0.827f, -0.737f, -0.457f, -0.419f, -1, -1), LABEL(-0.71f, -0.494f, -1, -1));
    for (float x = -0.3f; x <= 0.4f; x += 0.05f)
        RUN("switch", PANE(-1, -0.95f, -0.45f, -0.6f, -1, -1), PANE(-0.6f, -1, x, -0.4f, -1, -1));
    RUN("run hint", PANE(-1, -0.383f, -0.883f, -0.328f, -1, -1), PANE(-0.992f, -0.448f, -0.888f, -0.263f, -1, -1), PANE(-0.91f, -0.376f, -0.888f, -0.335f, -1, -1));
    // a battle's message and its "go on" arrow, before a shade
    RUN("message", PANE(-1, -1, 1, -0.296f, 0, -1), PANE(-0.499f, -0.924f, 0.505f, -0.576f, 0, -1), LABEL(-0.438f, -0.674f, 0, -1), PANE(0.458f, -0.902f, 0.498f, -0.844f, 0, -1));
    // the big "VS" at a battle's start: the V is two panes, the S a third, and the small one over them; growing. And with masks, on nothing
    for (float k = 0.7f; k < 1.5f; k += 0.1f)
        for (int m = 0; m < 2; m++)
            RUN("VS", PIECE(0, m, -0.433f * k, -0.327f * k, -0.223f * k, 0.239f * k, 0, 0), PIECE(0, m, -0.223f * k, -0.327f * k, -0.013f * k, 0.239f * k, 0, 0),
                PIECE(0, m, 0.035f * k, -0.345f * k, 0.568f * k, 0.256f * k, 0, 0), PIECE(0, m, -0.263f * k, -0.365f * k, 0.263f * k, 0.269f * k, 0, 0));
    // at a place in the world: a move's name over the target, some pieces with half of the mark; the brackets around it, scaled; a
    // panel that comes up while a pointer without a mark is there too
    RUN("name", WORLD(1, 0.38f, 0.42f, 0.42f, 0.47f, 0, 0), WORLD(2, 0.17f, 0.42f, 0.536f, 0.56f, 0, 0), WORLD(1, 0.41f, 0.51f, 0.41f, 0.51f, 0, 0));
    RUN("brackets", WORLD(1, 0.18f, -0.178f, 0.233f, 0.093f, 0, 0), WORLD(1, 0.432f, -0.678f, 0.485f, -0.453f, 0, 0));
    RUN("prompt", WORLD(1, 0.45f, -0.6f, 0.75f, -0.5f, 0, 0), WORLD(1, 0.47f, -0.58f, 0.5f, -0.52f, 0, 0), PANE(-0.95f, 0.7f, -0.87f, 0.85f, -1, 1));
    // the minimap: its ring, the map (far bigger than the screen, cut by the round mask; its middle anywhere), zones that reach past
    // the middle of the screen and hang together, and icons; their places look like the mark by chance, all at once
    for (int m = 0; m < 2; m++)
        for (float x = -0.4f; x <= 0.4f; x += 0.1f)
            RUN("minimap", PANE(-0.969f, 0.389f, -0.656f, 0.944f, -1, 1), CUT(0, x - 2.67f, x - 4.7f, x + 2.67f, x + 4.7f, -1, 1), PANE(-0.95f, 0.422f, -0.675f, 0.911f, -1, 1),
                CUT(m, -0.7f, 0.5f, -0.3f, 0.9f, -1, 1), CUT(m, -0.32f, 0.515f, 0.22f, 0.996f, ANY, ANY), CUT(m, -0.95f, 0.3f, 0.3f, 0.8f, -1, 1),
                WORLD(m, -0.81f, 0.84f, -0.76f, 0.93f, -1, 1), WORLD(m, -0.812f, 0.842f, -0.762f, 0.932f, -1, 1), LABEL(-0.815f, 0.92f, -1, 1));
    // photo mode's button help: a row from the right edge past the middle, and the dials at the left and right edge
    RUN("photo mode", PANE(-0.24f, -1.01f, -0.05f, -0.82f, 1, -1), LABEL(-0.02f, -0.91f, 1, -1), PANE(0, -1.01f, 0.4f, -0.82f, 1, -1), PANE(0.42f, -1.01f, 0.98f, -0.82f, 1, -1),
        PANE(-0.97f, -0.3f, -0.9f, 0.3f, -1, 0), PANE(0.88f, -0.3f, 0.97f, 0.3f, 1, 0));
    // the sign over a wild Pokémon that sees the player: its two arrows fly apart, the eye between them; then it shrinks, only its
    // masked images are left, and their common height looks like the mark by chance
    for (float d = 0; d < 0.12f; d += 0.01f)
        RUN("warning", PANE(-0.403f - d, 0.376f, -0.14f - d, 0.909f, 0, 1), PANE(0.14f + d, 0.376f, 0.403f + d, 0.909f, 0, 1),
            CUT(0, -0.179f, 0.509f, 0.029f, 0.776f, 0, 1), CUT(0, 0.029f, 0.509f, 0.179f, 0.776f, 0, 1), CUT(0, -0.066f, 0.583f, 0.066f, 0.702f, 0, 1));
    RUN("warning, small", CUT(1, -0.141f, 0.746f, 0.091f, 0.835f, 0, 1), CUT(1, 0.091f, 0.746f, 0.141f, 0.835f, 0, 1), CUT(1, -0.022f, 0.764f, 0.022f, 0.817f, 0, 1));
    // The order in which the pieces are drawn doesn't matter (a cut one follows what it lies on).
    {
        const Case c[] = {ROW(0.27f), ROW(0.096f)};
        HudPiece p[10];
        for (int turn = 0; turn < 10; turn++) {
            for (int i = 0; i < 10; i++) p[i] = c[(i * 3 + turn) % 10].p;
            hud_layout(p, 10);
            for (int i = 0; i < 10; i++) if (p[i].side[0] != 1 || p[i].side[1]) printf("order %d, piece %d: %d %d\n", turn, i, p[i].side[0], p[i].side[1]), bad++;
        }
    }
    // pieces by themselves (their layout isn't known): a log's row and the party's icons go to their side, the VS stays
    {
        const Case c[] = {ROW(0.096f), PANE(-0.52f, -0.9f, -0.45f, -0.8f, -1, -1), PANE(-0.223f, -0.327f, -0.013f, 0.239f, 0, 0), LABEL(-0.438f, 0, -1, 0),
                          WORLD(2, 0.5f, 0.42f, 0.7f, 0.56f, 0, 0), PANE(-1, -1, 1, 1, 0, 0)};
        for (int i = 0; i < (int)(sizeof c / sizeof c[0]); i++)
            if (hud_alone(&c[i].p, 0) != c[i].across || hud_alone(&c[i].p, 1) != c[i].up) printf("alone, piece %d: %d %d\n", i, hud_alone(&c[i].p, 0), hud_alone(&c[i].p, 1)), bad++;
    }
    // photo mode's button help, a row from the right edge past the middle: it goes to that side as a whole from the second frame
    // on, mirrored to the other. One that ends before the edge stays with its middle pieces in the middle.
    {
        static const float x[][2] = {{-0.2104f, 0.1896f}, {-0.1359f, -0.0526f}, {-0.1135f, -0.0323f}, {-0.0932f, 0.3068f},
                                       {-0.0526f, 0.0307f}, {-0.0120f, 0.0953f}, {0.0271f, 0.0708f}, {0.0776f, 0.4776f}, {0.0953f,
                                       0.1786f}, {0.1193f, 0.3057f}, {0.1583f, 0.2021f}, {0.3021f, 0.7021f}, {0.3057f, 0.3891f},
                                       {0.3297f, 0.5443f}, {0.3688f, 0.4125f}, {0.5349f, 0.9349f}, {0.5443f, 0.6276f}, {0.5682f,
                                       0.7714f}, {0.6073f, 0.6510f}, {0.7068f, 1.1068f}, {0.7714f, 0.8547f}, {0.7953f, 0.8880f},
                                       {0.8344f, 0.8781f}, {0.8880f, 0.9714f}};
        int n = (int)(sizeof x / sizeof *x), last = n - 9;  // (without the pieces further right: it ends at 0.70)
        for (int kind = 0; kind < 3; kind++) {  // (right, mirrored, ends before the edge)
            HudRow row = {.left = -2, .right = 2};
            for (uint64_t frame = 1; frame < 4; frame++)
                for (int i = 0; i < (kind == 2 ? last : n); i++) {
                    HudPiece p = {{kind == 1 ? -x[i][1] : x[i][0], -1.0111f}, {kind == 1 ? -x[i][0] : x[i][1], -0.8185f}, 0, false, {0, 0}, false};
                    int in_row = hud_row(&row, &p, frame), side = hud_alone(&p, 0), want = kind == 1 ? -1 : 1;
                    if (!side) side = in_row;
                    if (kind == 2 || frame == 1) want = x[i][1] > 0.4f ? want : 0;
                    if (side != want) printf("row %d, frame %d, piece %d: %d, not %d\n", kind, (int)frame, i, side, want), bad++;
                }
        }
    }
    // more pieces than there is room for: those past it by themselves, no write past the end
    static HudPiece many[HUD_PIECES + 100];
    for (int i = 0; i < HUD_PIECES + 100; i++) many[i] = (HudPiece){{0.8f, 0.8f}, {0.9f, 0.9f}, 0, i % 3 == 0, {0, 0}, false};
    hud_layout(many, HUD_PIECES + 100);
    for (int i = 0; i < HUD_PIECES + 100; i++) if (many[i].side[0] != 1 || many[i].side[1] != 1) printf("many, piece %d\n", i), bad++;
    hud_layout(many, 0);
    layouts();
    printf(bad ? "%d wrong\n" : "HUD groups: all as expected\n", bad);
    return bad != 0;
}
