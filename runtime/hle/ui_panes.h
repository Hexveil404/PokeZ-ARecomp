// Pokémon Z-A's 2D panes in a window that isn't 16:9: rules that follow from a pane's own rectangle on the 16:9 screen (-1..1,
// y up). Pure code, no game or renderer state: vulkan/exec.c places the panes with it, tools/test_hud_groups.c tests it.
#ifndef UI_PANES_H
#define UI_PANES_H
#include <math.h>
#include <stdbool.h>
#include <string.h>

enum { UI_LEFT = 1, UI_RIGHT = 2, UI_BOTTOM = 4, UI_TOP = 8 };

// The edges that a shade has to go on to, whatever its image: a panel of the screen's full height at one side (the main menu's,
// the rank-up's, Mable's research), or a corner of a backdrop (the results after a Battle Zone's night), at least 3/4 of a
// half-screen each way. Titles and portraits that end at an edge are smaller. taller: the window is taller than 16:9, there is
// more of it above and below instead of at the sides.
static int ui_panel(const float lo[2], const float hi[2], bool taller) {
    int at = (fabsf(lo[0] + 1) < 0.01f ? UI_LEFT : 0) | (fabsf(hi[0] - 1) < 0.01f ? UI_RIGHT : 0);
    int up = (fabsf(lo[1] + 1) < 0.01f ? UI_BOTTOM : 0) | (fabsf(hi[1] - 1) < 0.01f ? UI_TOP : 0);
    bool one_side = at == UI_LEFT || at == UI_RIGHT, corner = one_side && (up == UI_BOTTOM || up == UI_TOP);
    if (up == (UI_BOTTOM | UI_TOP) ? hi[0] - lo[0] < 0.3f : !corner || hi[0] - lo[0] < 0.75f || hi[1] - lo[1] < 0.75f) return 0;
    return taller ? up : one_side ? at : 0;
}

// Wide enough for a backdrop (1.95 to 3.6: about one to two screens), but a picture or letters: it doesn't cover the screen's
// height, and its image is a good deal wider than high. A backdrop's glows and shades have square images or small ones.
static bool ui_picture(const float lo[2], const float hi[2], unsigned image_w, unsigned image_h) {
    return hi[0] - lo[0] >= 1.95f && hi[0] - lo[0] <= 3.6f && !(lo[1] <= -0.99f && hi[1] >= 0.99f) && image_w > 192 && image_w * 2 >= image_h * 3;
}

// The same pane drawn with the whole window as its viewport instead of the box it lies in: the first two rows of the projection
// (u[0..7]; a text's: of its transform), scaled and moved. box: x, y, width, height in the window's pixels, y down.
static void ui_in_window(float *u, const float box[4], const float window[2]) {
    float ox = (2 * box[0] + box[2]) / window[0] - 1, oy = 1 - (2 * box[1] + box[3]) / window[1];  // (the box's middle)
    for (int i = 0; i < 4; i++) {  // (u[12..15]: what x and y are divided by, 1 or the distance)
        u[i] = u[i] * box[2] / window[0] + u[12 + i] * ox;
        u[4 + i] = u[4 + i] * box[3] / window[1] + u[12 + i] * oy;
    }
}
#endif
