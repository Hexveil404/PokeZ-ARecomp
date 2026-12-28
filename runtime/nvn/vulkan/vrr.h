// Does the display wait for the frames (G-SYNC, FreeSync: a variable refresh rate), or do they have to wait for it? What frame
// generation makes of the answer; vrr.c: who gives it. The rules need no Vulkan: tools/test_framegen.py.
#pragma once
#include <math.h>
#include <stdbool.h>
#include <stdint.h>

enum { VRR_UNKNOWN, VRR_FIXED, VRR_ON };

// The least time between two of the game's frames when n are shown for each, ns: n refreshes. A little more on a display
// that waits for the frames, so that it stays the one that waits (the margin NVIDIA's own limiter leaves: 157 of 165, 224 of
// 240), and where they aren't made to wait for it (waits: V-Sync On). Never so much that the game falls below 30 frames a
// second for the margin alone: 4x on 120 Hz and 2x on 60 Hz go without
static inline uint64_t vrr_period(double hz, int n, bool waits, int vrr) {
    double all = 1e9 * n / hz, p = 1e9 * n / (hz - hz * hz / 3600);
    if (waits && vrr != VRR_ON) p = all;
    else if (p > 33333334) p = waits && all > 33333334 ? all : 33333334;
    return (uint64_t)ceil(p);  // (as it is, not a whole number of frames a second: 59 for 59.94 would repeat a frame every second)
}

// V-Sync Fast runs as On: with a fixed refresh rate, Fast at the display's own rate drops a frame here and shows one twice
// there, and below it the display repeats one several times a second
static inline bool vrr_fast_waits(bool fast, int n, int vrr) { return fast && n > 1 && vrr == VRR_FIXED; }

// AMD's answer for a display. caps: is FreeSync supported (1), by the graphics card (2), by the display (4); on: what it is
// switched on for (0: nothing). It doesn't say whether FreeSync works at this moment. In a window it mostly doesn't, so it only
// counts with whole: the game covers the whole display and has the focus. Without the card's flag the driver may not have
// filled in any, and flags can contradict each other: not known
static inline int vrr_freesync(int caps, int on, bool whole) {
    if (caps < 0 || on < 0 || !(caps & 2) || !(caps & 1) != !(caps & 4)) return VRR_UNKNOWN;
    return !(caps & 1) || !on ? VRR_FIXED : whole ? VRR_ON : VRR_UNKNOWN;
}

// The answer from what is heard once a second (moved: the window is on another display now, so what was known is worth
// nothing). Variable counts at once. Fixed only after three times in a row in the window played in: G-SYNC pauses while the
// window is in the background or its swapchain is new. Not known after three times in a row too: one question can fail.
// A change to or from fixed can make a new swapchain. So such changes are counted, and every five minutes one is forgotten. At
// four the display goes back and forth: not known for ten minutes, then for twenty, then for forty at a time
typedef struct { int is, said, times, changes, brakes; uint32_t t, forgot, until; } VrrHeard;
static inline int vrr_hear(VrrHeard *v, int said, bool focused, bool moved) {
    v->t++;
    if (moved) v->is = VRR_UNKNOWN, v->times = 0;
    if (said == VRR_FIXED && !focused) return v->times = 0, v->is;
    v->times = said == v->said ? v->times + 1 : 1, v->said = said;
    if (v->t < v->until || said == v->is || (said != VRR_ON && v->times < 3)) return v->is;
    const bool counts = said == VRR_FIXED || v->is == VRR_FIXED;
    v->is = said;
    for (; v->changes && v->t - v->forgot >= 300; v->forgot += 300) v->changes--;
    if (!v->changes) v->forgot = v->t;
    if (counts && ++v->changes >= 4) {
        v->is = VRR_UNKNOWN, v->changes = 0, v->until = v->t + (600u << v->brakes);
        if (v->brakes < 2) v->brakes++;
    }
    return v->is;
}

// While Fast runs as On: does showing the frames hold the game up? A busy or throttled compositor takes a few frames a second,
// and with On everything waits behind them. Called for each frame shown, held: how long the display kept it or its image. In a
// second like that less than three quarters of the refreshes got a frame, and the display's part in it is more than a third (a
// graphics card at its limit shows as few, but nothing waits for the display then). True after three seconds of them
typedef struct { uint64_t from, held; uint32_t shown; int bad; } VrrHeld;
static inline bool vrr_held_up(VrrHeld *h, uint64_t now, uint64_t held, double hz) {
    if (!h->from) { h->from = now; return false; }
    h->shown++, h->held += held;
    uint64_t dt = now - h->from;
    if (dt < 1000000000) return false;
    h->bad = h->shown * 1e9 < .75 * hz * (double)dt && h->held > dt / 3 ? h->bad + (int)(dt / 1000000000) : 0;
    h->from = now, h->held = 0, h->shown = 0;
    return h->bad >= 3;
}

#ifdef __cplusplus
extern "C" {
#endif
int vrr_state(void);              // (any thread)
void vrr_look(uint64_t now);      // the render thread, once a frame while frame generation is on
bool vrr_slow(void);              // Fast runs as On no more for now: the display took too few frames (any thread)
void vrr_swapchain(bool as_on);   // a new swapchain; as_on: Fast runs as On with it
void vrr_image(void);             // an image to draw into was free (the render thread)
void vrr_no_image(uint64_t ns, int images);   // ... none was, for ns; images: how many there are
void vrr_shown(uint64_t now, uint64_t held);  // ... it was given to the display, which took held ns (the presenting thread)
void vrr_give_up(const char *why);            // the display is too slow
#ifdef __cplusplus
}
#endif
