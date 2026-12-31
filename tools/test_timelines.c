// A timeline that waits, with updates of unequal length (runtime/hle/timelines.c), against a small stand-in for the game's
// evaluation of its tracks (0x102d380 and 0x1024bd4). Built and run by tools/test_timelines.py; no game data.
#include <stdio.h>
#include "../runtime/hle/timelines.c"

Module g_modules[6];
int g_nmodules = 1;
static bool supported = true, hookable = true;
bool effects_supported(void) { return supported; }
bool codehooks_entry_ok(uint64_t a) { (void)a; return hookable; }
uint64_t plat_now_ns(void) { return 0; }
uint64_t renderer_present_count(void) { return 0; }
static GuestFn hook, less_hook, set_hook;
#define P(p) ((uint64_t)(uintptr_t)(p))

// Two tracks: the first holds the timeline at frame 12 until `over`, the second starts at frame 12
enum { START = 10, END = 12 };
static struct { int32_t vtable; uint32_t start, end; } data = {0, START, END};
static struct { uint16_t size, table, unused[2], start, end; } fields = {12, 12, {0, 0}, 4, 8};
static uint8_t tracks[2 * TRACK_SIZE], around[0x48 + 0x90], *const timeline = around + 0x48;
static int asked;
static bool over, too_soon;
#define STATE AT(uint32_t, P(tracks) + T_STATE)
static void game_update(Cpu *c) {
    float f, s, step = AT(float, P(timeline) + 0x88);
    memcpy(&f, &c->v[0], 4), memcpy(&s, &c->v[1], 4);
    (void)s;
    if (f < START) STATE = 0;
    else if (f < END) STATE = STATE == 3 ? 3 : 1;
    else if (STATE != 3) asked++, STATE = over ? 3 : HELD;
    if (STATE == HELD && f > END - step) f = END - step;
    too_soon |= f >= END && !over;
    AT(float, P(timeline) + 0x78) = f;
}
static float update_seconds, length_set;
static uint64_t period;
uint64_t rt_za_period(uint64_t c) { (void)c; return period; }
static void game_less(Cpu *c) { memcpy(&c->v[0], &update_seconds, 4); }                            // (0xde1740)
static void game_set(Cpu *c) { memcpy(&length_set, (const void *)(uintptr_t)c->x[1], 4); }          // (0x60ce18)
bool codehooks_entry_body(uint64_t a, GuestFn to, GuestFn *body) {
    if (a == g_modules[0].base + HOLD_LESS) less_hook = to, *body = game_less;
    else if (a == g_modules[0].base + HOLD_SET) set_hook = to, *body = game_set;
    else hook = to, *body = game_update;
    return true;
}
// What a hold of this length counts to when it starts in an update of `dt` seconds (0xde1e40 and the two others like it)
static float starts(bool fixed, bool loop, float length, float dt, double speed) {
    static Cpu c;
    float off, left;
    update_seconds = (float)(dt * speed), period = fixed && dt < 1 / 60.f - 1e-6f ? (uint64_t)(dt * 1e9) : 0;
    c.x[30] = g_modules[0].base + (loop ? AFTER_LOOP : AFTER_LOOP - 0x5e8);
    (fixed ? less_hook : game_less)(&c), memcpy(&off, &c.v[0], 4);
    left = length - off, c.x[1] = P(&left);
    (fixed ? set_hook : game_set)(&c);
    return length_set;
}
static double some(void) {  // (0 to 1)
    static uint64_t x = 88172645463325252ull;
    x ^= x << 13, x ^= x >> 7, x ^= x << 17;
    return (double)(x >> 11) / 9007199254740992.;
}
// An attack that shoots every `every` seconds while its loop of `frames` holds it (its life of 0.05 s goes on after that), with
// updates of 1/fps s, `uneven` more or less; the loop begins 4 updates of 60 FPS after the attack. How many shots, how long a hold
static int shoots(bool fixed, bool loop, int frames, float every, int fps, double uneven, float *held) {
    double t = fps == 60 ? 0 : some() / fps, begins = .5, holds = begins + 4 / 60.;
    float life = 0, since = every, whole = 0, to = 0, sum = 0;
    int shots = 0, state = 0;  // (1: there, 2: held, 3: let go)
    while (whole < every) whole += 1 / 60.f;
    for (*held = 0;;) {
        float dt = (float)((1 + uneven * (2 * some() - 1)) / fps);
        t += dt;
        if (state) {
            if (state > 1) life += dt;
            if (life >= .05f) return shots;
            // (its shots as shots.c has them)
            if (since == every) shots++, since = 0;
            else if ((since += dt) >= (fps == 60 ? every : whole - 1e-4f)) shots++, since = fps == 60 ? 0 : since - whole;
        } else if (t >= begins - 1e-6) state = 1;
        bool first = state == 1 && t >= holds - 1e-6;
        if (first) state = 2, to = starts(fixed, loop, (float)frames * (1 / 30.f), dt, 1), *held = (float)(t - holds);
        else if (state == 2) *held += dt;
        if (state == 2) life -= dt, sum += dt, state = sum < to || first ? 2 : 3;  // (the first question never ends it)
    }
}

static float update(GuestFn fn, float ms, bool jump) {  // (30 frames a second)
    static Cpu c;
    float s = ms / 1000, step = s * 30, f = AT(float, P(timeline) + 0x78) + step;
    AT(float, P(timeline) + 0x88) = step;
    c.x[0] = P(timeline), c.x[1] = jump, memcpy(&c.v[0], &f, 4), memcpy(&c.v[1], &s, 4), memcpy(&c.v[2], &step, 4);
    fn(&c);
    return AT(float, P(timeline) + 0x78);
}
static void begin(void) { memset(timeline + 0x78, 0, 4), STATE = 0, asked = 0, over = too_soon = false; }
static int failed;
static void check(const char *what, bool ok) { printf("%s: %s\n", what, ok ? "ok" : "FAILED"); failed += !ok; }

int main(void) {
    static const uint32_t code[] = {CODE}, less[] = {LESS_CODE}, set[] = {SET_CODE};
    static uint8_t text[TRACKS_UPDATE - HOLD_SET + 64];
    memcpy(text, set, sizeof set), memcpy(text + HOLD_LESS - HOLD_SET, less, sizeof less), memcpy(text + TRACKS_UPDATE - HOLD_SET, code, sizeof code);
    g_modules[0].base = P(text) - HOLD_SET;
    data.vtable = (int32_t)((int64_t)P(&data) - (int64_t)P(&fields));
    AT(uint64_t, P(tracks)) = P(&data), AT(uint64_t, P(tracks) + TRACK_SIZE) = P(&data);
    AT(uint64_t, P(timeline) + FIRST) = P(tracks), AT(uint64_t, P(timeline) + LAST) = P(tracks + TRACK_SIZE);
    supported = false, timelines_frame();
    check("another game version: left alone", !hook);
    supported = true, hookable = false, timelines_frame();
    check("code that can't be hooked: left alone", !hook);
    hookable = true, g_tried = false, timelines_frame();
    check("2.0.2: hooked", hook != NULL);
    // (Bubble Beam, Mystical Fire, Scorching Sands, Water Pulse, Razor Leaf, Bug Buzz, Flamethrower)
    static const struct { int frames; float every; } moves[] = {{20, .12f}, {30, .12f}, {15, .12f}, {15, .2f}, {20, .15f}, {20, .25f}, {30, .1f}};
    static const int rates[] = {90, 100, 120, 144, 165, 200, 240, 360, 500, 1000};
    int more = 0, wrong = 0, off = 0;
    for (int m = 0; m < 7; m++) {
        float at_60, held;
        int shots = shoots(false, true, moves[m].frames, moves[m].every, 60, 0, &at_60);
        for (int k = 0; k < 10 * 300; k++) {
            int fps = rates[k % 10];
            double uneven = k % 3 * .03;
            more += shoots(false, true, moves[m].frames, moves[m].every, fps, uneven, &held) > shots;
            wrong += shoots(true, true, moves[m].frames, moves[m].every, fps, uneven, &held) != shots;
            off += fabsf(held - at_60) > 1 / 60.f + 1.f / (float)fps;
            shoots(true, false, moves[m].frames, moves[m].every, fps, uneven, &held);
            off += fabsf(held - at_60) > 1.1f / (float)fps;
        }
    }
    for (int k = 0; k < 14 * 100; k++) {  // (short ones)
        float at_60, held;
        int fps = rates[k % 10];
        shoots(false, false, k % 14 + 1, 9, 60, 0, &at_60), shoots(true, false, k % 14 + 1, 9, fps, .03, &held);
        off += fabsf(held - at_60) > 1.1f / (float)fps;
    }
    int at_75 = 0;
    for (int k = 0; k < 7 * 300; k++) {
        float held;
        at_75 += shoots(true, true, moves[k % 7].frames, moves[k % 7].every, 75, .03, &held) != shoots(false, true, moves[k % 7].frames, moves[k % 7].every, 60, 0, &held);
    }
    check("before: a hold fits more shots above 60 FPS", more > 2000);
    check("as many as at 60 FPS above it", wrong <= 7 * 10 * 300 / 1000);
    check("and nearly always at 75", at_75 <= 7 * 300 / 50);
    check("held as long as at 60 FPS above it", !off);
    bool same = true, limited = true, slow = true;
    for (int f = 1; f < 200; f++) {
        float length = (float)f * (1 / 30.f);
        same &= starts(true, true, length, 1 / 60.f, 1) == length - 1 / 60.f && starts(true, f & 1, length, 1 / 30.f, 1) == length - 1 / 30.f;
        limited &= starts(true, true, length, 1 / 240.f, 1) > 1e-3f && starts(true, false, length, 1 / 62.f, 1) == length - 1 / 62.f;
        slow &= fabsf(starts(true, true, length, 1 / 240.f, .5) - length) < 2 / 60.f;
    }
    check("60 and 30 FPS: the game's own", same);
    check("no hold without an end, and 60 with uneven frames the game's own", limited);
    check("in slow motion: near its length", slow);
    static const float row[] = {6.06f, 6.3f, 5.9f, 6.2f, 6.1f, 6.0f, 6.5f};
    int n[2], held[2];
    for (int fixed = 0; fixed < 2; fixed++) {
        begin();
        while (!asked) update(fixed ? hook : game_update, 6, false);
        n[fixed] = asked = held[fixed] = 0;
        for (int i = 0; i < 700; i++) n[fixed]++, update(fixed ? hook : game_update, row[i % 7], false), held[fixed] += STATE == HELD;
        held[fixed] = asked;
    }
    check("before: updates of unequal length are missed", held[0] < n[0] * 3 / 4);
    check("the track is asked in each update", held[1] == n[1]);
    check("nothing behind the wait begins", !too_soon);
    for (int fps = 30; fps <= 240; fps *= 2) {
        float at[2];
        int count[2];
        for (int fixed = 0; fixed < 2; fixed++) {
            begin();
            for (int i = 0; i < 100; i++) update(fixed ? hook : game_update, 1000.f / (float)fps, false);
            over = true;
            for (int i = 0; i < 5; i++) at[fixed] = update(fixed ? hook : game_update, 1000.f / (float)fps, false);
            count[fixed] = asked;
        }
        check("equal updates: the game's own to the last bit", at[0] == at[1] && count[0] == count[1]);
    }
    begin();
    while (!asked) update(hook, 6, false);
    STATE = HELD, asked = 0, AT(float, P(timeline) + 0x78) = 0;
    update(hook, 6, false);
    check("begun again from its start: not thrown to the wait", AT(float, P(timeline) + 0x78) < 1 && !asked);
    begin();
    while (!asked) update(hook, 6, false);
    asked = 0, update(hook, 5, true);
    check("a jump: the game's own", !asked);
    begin();
    while (!asked) update(hook, 6, false);
    asked = 0, update(hook, 0, false);
    check("no time passed: not asked", !asked);
    begin();
    while (!asked) update(hook, 6, false);
    asked = 0, AT(uint32_t, P(timeline) + STOPPED) = 2, update(hook, 5, false);
    check("paused: not asked", !asked);
    return failed != 0;
}
