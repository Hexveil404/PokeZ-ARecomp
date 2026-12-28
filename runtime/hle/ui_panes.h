// Pokémon Z-A's 2D panes in a window that isn't 16:9: rules that follow from a pane's own rectangle on the 16:9 screen (-1..1,
// y up). Pure code, no game or renderer state: vulkan/exec.c places the panes with it, tools/test_hud_groups.c tests it.
#ifndef UI_PANES_H
#define UI_PANES_H
#include <math.h>
#include <stdbool.h>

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

// A pane stretched out to the window's edge whose image doesn't fill it once: laid at its own size, with its last row going on
// from there (the main menu's shade, whose notch belongs beside a line of text), or repeated as a pattern. That image stays
// where it was, at its size, and only goes on further. axis 0: across, 1: down; was, now: where the pane begins on it (its left
// or upper end) and how long it is, in pixels. Of several images only the patterns: the others lie over each other as they are.
// u[28..]: two rows of four for each image, from the place on the pane (0..1, from its upper left) to the place on the image.
static bool ui_image_stays(float *u, int images, int axis, const float was[2], const float now[2]) {
    if (!(u[16] > 0 && u[21] > 0) || fabsf(u[17]) + fabsf(u[20]) > 0.001f || !(was[1] > 0)) return false;  // (turned or mirrored)
    float longer = now[1] / was[1], from = (now[0] - was[0]) / was[1], least = images == 1 ? 1.01f : 4;
    bool any = false;
    for (int i = 0; i < images && i < 3; i++) {
        float *m = u + 28 + 8 * i, laid = hypotf(m[axis], m[4 + axis]);
        if (!(laid > least)) continue;
        for (int row = 0; row < 8; row += 4) m[row + 3] += m[row + axis] * from, m[row + axis] *= longer;
        any = true;
    }
    return any;
}
#endif
