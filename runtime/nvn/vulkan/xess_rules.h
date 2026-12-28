// Intel XeSS's quality modes, the sizes they take and its jitter: no Vulkan and nothing of the library in here (xess.c,
// exec.c, runtime/ui/menu_video.h; tools/test_xess.c).
#pragma once
#include <stdbool.h>
#include <stdint.h>

// Best first. pct: the number the settings file and F1 know a mode by, tenths: how much smaller than the output it draws
// (17: 1.7 times), q: Intel's number for it. A mode takes every size from its own up to the whole output - Native
// Anti-Aliasing only the whole. (The names are Intel's: DLSS and FSR call 1.5 times Quality, Intel 1.7.)
static const struct { int pct, tenths, q; } xess_modes[] = {{100, 10, 106}, {77, 13, 105}, {67, 15, 104}, {59, 17, 103}, {50, 20, 102}, {43, 23, 101}, {33, 30, 100}};
enum { XESS_MODES = 7 };

// The smallest width or height a mode draws for an output's: rounded up, as the library has it
static inline uint32_t xess_least(int mode, uint32_t out) {
    const uint32_t t = (uint32_t)xess_modes[mode].tenths;
    return (out * 10 + t - 1) / t;
}
static inline bool xess_takes(int mode, uint32_t w, uint32_t h, uint32_t ow, uint32_t oh) {
    return w <= ow && h <= oh && w >= xess_least(mode, ow) && h >= xess_least(mode, oh);
}
// The mode a percentage stands for: its own, or for one between two (typed into the file) the one below, whose range holds it
static inline int xess_mode_of(int pct) {
    int i = 0;
    while (i < XESS_MODES - 1 && xess_modes[i].pct > pct) i++;
    return i;
}
// The mode for a picture of w x h: the chosen one where it takes that size, else the best that does; -1: none
static inline int xess_mode(int pct, uint32_t w, uint32_t h, uint32_t ow, uint32_t oh) {
    int i = xess_mode_of(pct);
    if (xess_takes(i, w, h, ow, oh)) return i;
    for (i = 0; i < XESS_MODES; i++) if (xess_takes(i, w, h, ow, oh)) return i;
    return -1;
}
// The share of the output's width and height to draw at. Not pct / 100: 33 % of 3840 is 1267, and three times smaller is
// 1280, the least the library takes. spare: so many pixels more, where the size is rounded once more on its way
static inline float xess_share(int pct, uint32_t ow, uint32_t oh, uint32_t spare) {
    const int i = xess_mode_of(pct);
    if (i == 0 || !ow || !oh) return 1;
    const float x = (float)(xess_least(i, ow) + spare) / (float)ow, y = (float)(xess_least(i, oh) + spare) / (float)oh, least = x > y ? x : y;
    const float s = xess_modes[i].pct == pct || pct / 100.0f < least ? least : pct / 100.0f;
    return s < 1 ? s : 1;
}
// ... in percent, for F1's rows; the output's size not known (yet): the mode's own number
static inline int xess_share_pct(int pct, double ow, double oh) {
    return ow >= 1 && oh >= 1 ? (int)(100 * xess_share(pct, (uint32_t)(ow + .5), (uint32_t)(oh + .5), 0) + .5f) : pct;
}
// Dynamic resolution: the percentage whose mode serves all its sizes, from the chosen mode's share (top) down to the lowest.
// The lowest isn't below top (Minimum resolution, or its Auto on a small picture): no room, the chosen mode as it is
static inline int xess_dynamic_pct(int pct, double top, double lowest) {
    return lowest < top ? (int)(lowest * 100 + 1e-6) : pct;
}
// The library takes a jitter of -0.5 to 0.5 pixel; ours is 0 to 1 (exec.c fsr2_frame_jitter says why). Past half a pixel the
// same samples are the next pixel's with one less: the picture is then read from one pixel further in (*from), which needs a
// column and a row more than it has.
static inline float xess_jitter(float j, uint32_t *from) {
    *from = j > 0.5f;
    return *from ? j - 1 : j;
}
