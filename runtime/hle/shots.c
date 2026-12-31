// Pokémon Z-A 2.0.2: shots do at every frame rate above 60 what they do at 60.
// Following (Ember, Shadow Ball, Moonblast): in each update a shot is turned to its target, and it stops following when the
// angles add up to its limit. The turn makes its direction about 1.4e-7 shorter each time, and the angle to the target, an
// acos of that direction, is then never 0, also when the shot points straight at it. The more updates, the more of that adds
// up: at 60 FPS the weakest followed for 1.6 s, at 240 for 0.4, and flew past a target that walked. So a shot follows 60
// times a second, and in the updates in between it only flies on.
// Several in a row (Bubble Beam, Mystical Fire, Scorching Sands): one each 0.12 s, which is 8 updates at 60 FPS, 0.133 s.
// Above that it was nearly 0.12, enough for a seventh bubble. So the time between two is what it is at 60 FPS, and what an
// update is late by is taken off the next one's.
// The game's own: LARECOMP_SHOTS=0. Log: LARECOMP_LOG_SHOTS=1.
#include "../hle.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

enum { FOLLOW = 0x26c0880 };  // (x0: the shot's mover, x1: +0x18 its row of the table, s0: the update's seconds)
#define FOLLOW_CODE 0xd103c3ff, 0xfd0053e8, 0xa90b7bfd, 0xa90c5ff8  // (their first instructions)
enum { FOLLOWS = 0x60, STARTED = 0x61, PART = 0x62, TURNED = 0x64,  // (PART: two bytes the game doesn't use)
       ROW = 0x18, KIND = 0x354, KIND_ANGLES = 2 };
enum { SERIES = 0x561f58 };   // (x0: the one that shoots, s0: the update's seconds, which it only adds to SINCE)
#define SERIES_CODE 0x6db923e9, 0xa9017bfd, 0x910043fd, 0xa9026ffc
enum { INTERVAL = 0x6d0, SINCE = 0x6e0 };
#define AT(type, a) (*(type *)(uintptr_t)(a))

static GuestFn g_follow, g_series;  // (their bodies: codehooks_entry_body)
static bool g_tried;
RT_ON_RESET(shots_reset) { g_follow = g_series = NULL, g_tried = false; }

// This frame's length in 1/60 s, 1 at most: those are the game's own
static double part_of_60(void) {
    extern uint64_t rt_za_period(uint64_t);  // (runtime/hle/framepace.c; 0: the game's own frame rates)
    double part = (double)rt_za_period(0) / (1e9 / 60);
    return part > 0 && part < 1 ? part : 1;
}

static void follow(Cpu *c) {
    uint64_t mover = c->x[0], row = AT(uint64_t, c->x[1] + ROW);
    double part = part_of_60();
    // (60 FPS with uneven frames: each of them)
    if (part < .95 && row && AT(uint8_t, row + KIND) == KIND_ANGLES && AT(uint8_t, mover + FOLLOWS) && AT(uint8_t, mover + STARTED)) {
        uint32_t sum = AT(uint16_t, mover + PART) + (uint32_t)(part * 65536 + .5);
        AT(uint16_t, mover + PART) = (uint16_t)sum;
        if (sum < 65536) {
            float turned = AT(float, mover + TURNED);
            AT(uint8_t, mover + FOLLOWS) = 0;
            g_follow(c);
            AT(uint8_t, mover + FOLLOWS) = 1, AT(float, mover + TURNED) = turned;
            return;
        }
    }
    g_follow(c);
}

static void series(Cpu *c) {
    uint64_t from = c->x[0];
    float seconds, interval = AT(float, from + INTERVAL), since = AT(float, from + SINCE), whole = 0;
    double part = part_of_60();
    memcpy(&seconds, &c->v[0], 4);
    // (the first may be due at once: SINCE then starts at the interval, and is never just that later)
    if (seconds == 0 && since != interval) return;  // (a pause: SINCE may be past the interval)
    if (part < 1 && seconds > 0 && interval > 0 && since != interval) {
        float at_60 = (float)(seconds / part);  // (an update's seconds there; less in slow motion)
        if (fabsf(at_60 * 60 - 1) < .1f) at_60 = 1 / 60.f;
        for (int i = 0; i < 1000 && whole < interval; i++) whole += at_60;
        if (whole >= interval) {
            const float about = 1e-4f;  // (sums of many short updates aren't exact)
            AT(float, from + INTERVAL) = whole - about;
            g_series(c);
            AT(float, from + INTERVAL) = interval, since += seconds;
            float now = AT(float, from + SINCE);
            if (since >= whole - about && now == 0) AT(float, from + SINCE) = fminf(since - whole, seconds);
            else if (now == interval) AT(float, from + SINCE) = nextafterf(interval, 0);
            return;
        }
    }
    g_series(c);
}

// Each frame (runtime/hle/widescreen.c, the present): hooked at the first
void shots_frame(void) {
    extern bool effects_supported(void);  // (2.0.2)
    if (g_tried || !effects_supported()) return;
    g_tried = true;
    const char *e = getenv("LARECOMP_SHOTS");
    if (e && !atoi(e)) return;
    extern bool codehooks_entry_body(uint64_t addr, GuestFn to, GuestFn *body);
    extern bool codehooks_entry_ok(uint64_t addr);
    static const uint32_t follow_code[] = {FOLLOW_CODE}, series_code[] = {SERIES_CODE};
    uint64_t f = g_modules[0].base + FOLLOW, s = g_modules[0].base + SERIES;
    bool ok = !memcmp((const void *)(uintptr_t)f, follow_code, sizeof follow_code) && !memcmp((const void *)(uintptr_t)s, series_code, sizeof series_code) &&
              codehooks_entry_ok(f) && codehooks_entry_ok(s) && codehooks_entry_body(f, follow, &g_follow) && codehooks_entry_body(s, series, &g_series);
    if (!ok || ENV("LARECOMP_LOG_SHOTS")) LOG("[shots] %s\n", ok ? "above 60 FPS as at 60" : "the game's own (its code not recognised)");
}
