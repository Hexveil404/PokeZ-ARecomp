// Pokémon Z-A's 2D panes in a window that isn't 16:9: rules that follow from a pane's own rectangle on the 16:9 screen (-1..1,
// y up). Pure code, no game or renderer state: vulkan/exec.c places the panes with it, tools/test_hud_groups.c tests it.
#ifndef UI_PANES_H
#define UI_PANES_H
#include <math.h>
#include <stdbool.h>
#include <string.h>

enum { UI_LEFT = 1, UI_RIGHT = 2, UI_BOTTOM = 4, UI_TOP = 8 };

// The edges that a shade has to go on to, whatever its image: a panel of the screen's full height at one side (the main menu's,
// the rank-up's, Mable's research; also while it slides in from outside), or a corner of a backdrop (the results after a Battle
// Zone's night), at least 3/4 of a half-screen each way. Titles and portraits that end at an edge are smaller. scale: the pane's, up and down; a panel has the
// screen's height by itself, a logo or a map's zone only for a moment while it grows. taller: the window is taller than 16:9,
// there is more of it above and below instead of at the sides.
static int ui_panel(const float lo[2], const float hi[2], float scale, bool taller) {
    int up = (fabsf(lo[1] + 1) < 0.01f ? UI_BOTTOM : 0) | (fabsf(hi[1] - 1) < 0.01f ? UI_TOP : 0);
    bool high = up == (UI_BOTTOM | UI_TOP);
    int at = (high ? lo[0] < -0.99f && hi[0] > -0.99f : fabsf(lo[0] + 1) < 0.01f) ? UI_LEFT : 0;
    if (high ? hi[0] > 0.99f && lo[0] < 0.99f : fabsf(hi[0] - 1) < 0.01f) at |= UI_RIGHT;
    bool one_side = at == UI_LEFT || at == UI_RIGHT, corner = one_side && up && !high;
    if (high) {
        if (hi[0] - lo[0] < 0.3f || fabsf(fabsf(scale) - 1) > 0.01f) return 0;
    } else if (!corner || hi[0] - lo[0] < 0.75f || hi[1] - lo[1] < 0.75f) return 0;
    return taller ? up : one_side ? at : 0;
}
// (the same, once its image is known: not a picture that the GPU drew, like the clothing screen's character, whose pane has the
// place of such a panel)
static int ui_panel_image(int edges, bool gpu_drawn) { return gpu_drawn ? 0 : edges; }

// A plain fill, which goes on to the window's edge where it ends at the screen's: without an image, or with one of 64 pixels or
// less. Not with a second image: that is a shape cut out by a mask, like a zone on the minimap, which was pulled out to the
// window's edge for a moment whenever its own edge came by the screen's.
static bool ui_fill(int images, unsigned image_w, unsigned image_h) { return !images || (images == 1 && image_w <= 64 && image_h <= 64); }

// Half of an outline that grows from the screen's middle: its image is a good deal higher than wide (350x666, 272x524, 217x414:
// the three around a Challenger's Ticket as it comes), and it meets its other half there.
static bool ui_half(const float lo[2], const float hi[2], unsigned image_w, unsigned image_h) {
    return image_w && image_h * 2 >= image_w * 3 && (fabsf(lo[0]) < 0.01f || fabsf(hi[0]) < 0.01f);
}

// As large as the screen, for a pane that is as wide: as high too, or a band that covers nearly all of the width.
static bool ui_backdrop(const float lo[2], const float hi[2]) {
    return hi[1] - lo[1] >= 1.95f || fminf(hi[0], 1) - fmaxf(lo[0], -1) >= 1.9f;
}

// A band that lies over the picture and doesn't say that the screen is laid out whole: in the lower half and down to the edge
// (behind a battle's messages), or in the middle, away from the upper and the lower edge, with a pattern on it (behind a loading
// screen's name; the plain ones in the middle belong to messages that are laid out whole).
static bool ui_band(const float lo[2], const float hi[2], int images) {
    return lo[1] <= -0.99f ? hi[1] <= 0 : images && hi[1] < 0.99f && hi[1] - lo[1] < 1;
}

// Where a pane's viewport (its first pixel and its size, along one axis) goes so that the pane reaches the window's edge at the
// low end, the high end or both: from..to is the part of the pane on the 16:9 screen, -1..1. A backdrop, as large as the screen,
// is stretched as a whole, wherever it lies: by its own edges, two layers of a picture that shakes were stretched differently,
// and one that drifts or grows jumped when its edge came by the screen's.
static void ui_stretch(bool backdrop, bool at_low, bool at_high, float from, float to, float window, float *first, float *size) {
    if (backdrop) { *first = 0, *size = window; return; }
    float low = at_low ? 0 : *first + (from + 1) * 0.5f * *size, high = at_high ? window : *first + (to + 1) * 0.5f * *size;
    *size = 2 * (high - low) / (to - from), *first = low - (from + 1) * 0.5f * *size;
}

// A drawing: its image is large both ways and isn't of the screen's shape (a dungeon's map 2160x2160, a character of the donut
// shop 1200x1500). A backdrop has the screen's shape, or a small image: a gradient, a glow, a pattern.
// at: which of the pane's images. After the first only a map counts, a minimap's under its mask: a light has its colours there, in
// a table of 900x900.
static bool ui_drawing(unsigned image_w, unsigned image_h, int at) {
    unsigned least = at ? 1024 : 513;
    return image_w >= least && image_h >= least && fabsf((float)image_w * 9 / ((float)image_h * 16) - 1) > 0.02f;
}

// An image that lies on the pane more than once both ways: a pattern (the map's grid), whose tiles keep their shape. laid: the
// rows at u[28..35].
static bool ui_pattern(const float laid[8]) { return hypotf(laid[0], laid[4]) > 1.01f && hypotf(laid[1], laid[5]) > 1.01f; }

// A picture as large as the screen: a room, the town, a story's painting. The image is 1280 wide or more and 16:9 (within 2 %);
// lights and patterns have small ones.
static bool ui_screen_sized(unsigned image_w, unsigned image_h) {
    return image_w >= 1280 && fabsf((float)image_w * 9 / ((float)image_h * 16) - 1) < 0.02f;
}
// How it fills a window of another shape, by its format (NVN's). Opaque colours (BC1): enlarged evenly until it covers the window,
// and cut off at two sides. Drawn out by its last rows instead, a room or a town got stripes. Colours with alpha (BC3, BC7): cut out,
// over a backdrop and beside other things (Mable's portrait beside her level): place and size stay, and only its empty edge goes on.
// Masks and lights (one or two channels) are stretched like the backdrops.
// names: the layouts' names are known (2.0.2). Without them a story's painting can't be told from a room and would lose its edges,
// so the opaque ones are stretched there, as they always were.
enum { UI_STRETCHED, UI_GOES_ON, UI_COVERS };
static int ui_picture_fit(int format, unsigned image_w, unsigned image_h, bool names) {
    if (!ui_screen_sized(image_w, image_h)) return UI_STRETCHED;
    if (format == 0x41 || format == 0x42 || format == 0x45 || format == 0x46) return names ? UI_COVERS : UI_STRETCHED;
    return format == 0x44 || format == 0x48 || format == 0x4D || format == 0x4E ? UI_GOES_ON : UI_STRETCHED;
}

// By how much a picture that covers the window is enlarged. sx, sy: the window's size by the 16:9 screen's. A story's painting is
// 2.05 times as wide as high, with black bars above and below it in the image (70 of 1080 rows each): it is shown whole. In a wider
// window it grows until the bars are outside, and the window is black beside it; in a taller one it goes on by its bars.
static float ui_cover(bool painting, float sx, float sy) { return painting ? fminf(fmaxf(sx, sy), sy * 1.155f) : fmaxf(sx, sy); }
// The black beside it: where the left (side 1) and the right strip (2) begins and how wide it is, in a window as wide as `window`
// with the painting `size` wide in the middle.
static void ui_beside(int side, float window, float size, float *first, float *length) {
    *length = (window - size) * 0.5f, *first = side == 1 ? 0 : *length + size;
}
// It is the painting's own draw with all four corners on one point of the image's upper bar (2 % down of its 6.5 %; the lower bar
// is as high, if the image is upside down): black at the opacity the painting has at that moment, which isn't known here.
static void ui_black_bar(float *u) {
    float *a = u + 56, at[2];
    for (int k = 0; k < 2; k++) at[k] = 0.49f * (a[k] + a[4 + k]) + 0.01f * (a[8 + k] + a[12 + k]);
    for (int i = 0; i < 4; i++) a[4 * i] = at[0], a[4 * i + 1] = at[1];
}

// Letters, lines and logos as wide as a backdrop, told by their image alone: a pane's own size changes while it grows, and the
// layers of one logo have different sizes, but all of them need one answer. Such an image is a good deal wider than high (the
// least of them is the blur behind a battle's VS, 510x346), and not of the screen's shape (within 2 %), as a backdrop's is; glows
// and shades have square images or small ones, or one of 404x286 (the Royale menu's). laid: the rows at
// u[28..35], how often the image lies on the pane (the results' backdrop: 1890x108, ten times one over the other).
static bool ui_picture(unsigned image_w, unsigned image_h, const float laid[8]) {
    float w = (float)image_w * fmaxf(hypotf(laid[0], laid[4]), 1), h = (float)image_h * fmaxf(hypotf(laid[1], laid[5]), 1);
    return image_w > 192 && image_w * 100 >= image_h * 145 && fabsf(w * 9 / (h * 16) - 1) > 0.02f;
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

// A shade stretched out to the window's edge whose one image is laid at its own size, with its last row going on from there
// (the main menu's, whose notch belongs beside a line of text): the image stays where it was, at its size, and only goes on
// further. Not for other stretched panes: their layers, one image here and two there, would part.
// pictures: 0 for such a shade; for a picture that goes on (ui_picture_fit) up to how many images move with it.
// axis 0: across, 1: down; was, now: where the pane begins on it (its left or upper end) and how long it is, in pixels.
// u[28..35]: two rows, from the picture's coordinates to the place on it; u[56..71]: those at the pane's corners (upper left,
// upper right, lower left, lower right), 0 to 1 or any other range; the second and third image's follow, 16 each.
static bool ui_image_stays(float *u, int pictures, int axis, const float was[2], const float now[2]) {
    if (!(u[16] > 0 && u[21] > 0) || fabsf(u[17]) + fabsf(u[20]) > 0.001f || !(was[1] > 0)) return false;  // (turned or mirrored)
    if (!pictures && !(hypotf(u[28 + axis], u[32 + axis]) > 1.01f)) return false;  // (it fills the pane: stretched with it)
    float from = (now[0] - was[0]) / was[1], to = from + now[1] / was[1];
    for (int i = 0; i < 2 * (pictures ? pictures : 1); i++) {
        float *a = u + 56 + 16 * (i / 2) + (axis ? 4 : 8) * (i % 2), *b = a + (axis ? 8 : 4);
        for (int k = 0; k < 2; k++) {
            float start = a[k], length = b[k] - a[k];
            a[k] = start + length * from, b[k] = start + length * to;
        }
    }
    return true;
}

// The map's ground and the grid on it go on to the window's edges. The map is a square of a finite size: zoomed out, with the cursor
// at its edge, it reaches 1.19 times the screen's height from the middle, and the world showed beside it in a window wider than
// 2.37:1. The image covers less than half of the pane, and the game lets it go on from there by its last pixels, one plain colour
// (the grid: by its tiles). So the pane grows on the sides where it falls short, and what lies on it stays where it is.
// lo, hi: the pane's bounds on the 16:9 screen (-1..1, y up), box: that screen in the window: x, y, width, height, y down.
static void ui_ground(float *u, const float lo[2], const float hi[2], const float box[4], const float window[2]) {
    for (int axis = 0; axis < 2; axis++) {
        float was[2] = {box[axis] + (axis ? 1 - hi[1] : lo[0] + 1) * 0.5f * box[2 + axis], (hi[axis] - lo[axis]) * 0.5f * box[2 + axis]};
        float end = was[0] + was[1], first = was[0] > 0 ? -1 : was[0], last = end < window[axis] ? window[axis] + 1 : end;  // (a pixel over)
        float now[2] = {first, last - first}, *size = u + 132 + axis, *at = u + 134 + axis;
        if ((first == was[0] && last == end) || !ui_image_stays(u, 1, axis, was, now)) continue;
        *at += (axis ? was[0] - first : first - was[0]) / was[1] * *size;
        *size *= now[1] / was[1];
    }
}
#endif
