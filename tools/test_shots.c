// Shots that follow and shots in a row, at different frame rates (runtime/hle/shots.c), against small stand-ins for the
// game's own (0x26c0880 and 0x561f58). Built and run by tools/test_shots.py; no game data.
#include <math.h>
#include <stdio.h>
#include "../runtime/hle/shots.c"

Module g_modules[6];
int g_nmodules = 1;
static bool supported = true, hookable = true;
bool effects_supported(void) { return supported; }
bool codehooks_entry_ok(uint64_t a) { (void)a; return hookable; }
static GuestFn follow_hook, series_hook;
#define P(p) ((uint64_t)(uintptr_t)(p))

// The updates' lengths, uneven by so many percent
static float update_seconds;
static uint64_t update_ns;
uint64_t rt_za_period(uint64_t by_class) { return update_ns ? update_ns : by_class; }
static void next_update(int fps, int uneven, int i) {
    int64_t ns = 1000000000ll / fps + 1;
    if (uneven) ns += ns * uneven * ((i * 7919) % 201 - 100) / 10000;
    update_ns = (uint64_t)ns, update_seconds = (float)((double)ns / 1e9);
}

static struct { uint8_t before[0x50]; float way[4]; uint8_t follows, started; uint16_t part; float turned; } mover;
static struct { uint8_t before[KIND]; uint8_t kind; } row;
static struct { uint8_t before[ROW]; uint64_t row; } shot;
static float target[4], most;
static int moved;
static void game_follow(Cpu *c) {  // (the angle, the limit, then straight at the target and 1.4e-7 shorter)
    (void)c;
    float dot = mover.way[0] * target[0] + mover.way[1] * target[1] + mover.way[2] * target[2];
    mover.turned += dot < 1 ? acosf(dot) : 0, moved++;
    if (mover.turned >= most) mover.follows = 0;
    if (!mover.follows) return;
    float length = sqrtf(mover.way[0] * mover.way[0] + mover.way[1] * mover.way[1] + mover.way[2] * mover.way[2]) * (1 - 1.4e-7f);
    for (int i = 0; i < 3; i++) mover.way[i] = target[i] * length;
}
static struct { uint8_t before[0x6d0]; float interval, other[3], since; int shots; } shooter;
static void game_series(Cpu *c) {
    float s;
    memcpy(&s, &c->v[0], 4);
    if ((shooter.since += s) >= shooter.interval) shooter.since = 0, shooter.shots++;
}
bool codehooks_entry_body(uint64_t a, GuestFn to, GuestFn *body) {
    if (a == g_modules[0].base + SERIES) series_hook = to, *body = game_series;
    else follow_hook = to, *body = game_follow;
    return true;
}

// How long a shot follows a target that stands still or walks around it, in seconds (4 at most)
static float follows(GuestFn fn, int fps, int uneven, float walks) {
    static Cpu c;
    float first[4] = {.6f, 0, .8f, 0}, t = 0;
    memcpy(mover.way, first, sizeof first), mover.turned = 0, mover.follows = mover.started = 1, most = .314f;
    for (int i = 0; t < 4 && mover.follows; i++) {
        next_update(fps, uneven, i), t += update_seconds;
        target[0] = .6f * cosf(walks * t) - .8f * sinf(walks * t), target[2] = .8f * cosf(walks * t) + .6f * sinf(walks * t);
        c.x[0] = P(&mover), c.x[1] = P(&shot), fn(&c);
    }
    return t;
}
// How many are shot in a life of so many seconds, the first at once or after the interval; at `slow` times the speed
static int shoots(GuestFn fn, float interval, bool at_once, int fps, int uneven, float life, float slow) {
    static Cpu c;
    shooter.interval = interval, shooter.since = at_once ? interval : 0, shooter.shots = 0;
    float lived = 0;
    for (int i = fps % 97;; i++) {
        next_update(fps, uneven, i);
        float s = update_seconds * slow;
        if ((lived += s) >= life) return shooter.shots;  // (0x55e2f4: before it shoots)
        c.x[0] = P(&shooter), memcpy(&c.v[0], &s, 4), fn(&c);
    }
}
static int failed;
static void check(const char *what, bool ok) { printf("%s: %s\n", what, ok ? "ok" : "FAILED"); failed += !ok; }

int main(void) {
    static const uint32_t follow_code[] = {FOLLOW_CODE}, series_code[] = {SERIES_CODE};
    static uint8_t text[FOLLOW - SERIES + 64];
    memcpy(text, series_code, sizeof series_code), memcpy(text + FOLLOW - SERIES, follow_code, sizeof follow_code);
    g_modules[0].base = P(text) - SERIES;
    row.kind = KIND_ANGLES, shot.row = P(&row);
    supported = false, shots_frame();
    check("another game version: left alone", !follow_hook && !series_hook);
    supported = true, hookable = false, shots_frame();
    check("code that can't be hooked: left alone", !follow_hook && !series_hook);
    hookable = true, g_tried = false, shots_frame();
    check("2.0.2: hooked", follow_hook && series_hook);

    float still = follows(game_follow, 60, 0, 0), walking = follows(game_follow, 60, 0, .15f);
    check("before: following ends earlier the more updates there are", follows(game_follow, 165, 0, 0) < .5f * still && follows(game_follow, 240, 0, .15f) < .6f * walking);
    check("30 and 60 FPS: the game's own", follows(follow_hook, 60, 0, 0) == still && follows(follow_hook, 60, 0, .15f) == walking &&
                                               follows(follow_hook, 30, 0, .15f) == follows(game_follow, 30, 0, .15f));
    bool same = true;
    for (int fps = 60; fps <= 1000; fps += 15)
        for (int uneven = 0; uneven <= 6; uneven += 3) {
            float a = follows(follow_hook, fps, uneven, 0), b = follows(follow_hook, fps, uneven, .15f);
            if (fabsf(a - still) < .07f * still && fabsf(b - walking) < .07f * walking) continue;
            printf("%d FPS, %d %%: %.3f (%.3f), %.3f (%.3f)\n", fps, uneven, a, still, b, walking), same = false;
        }
    check("above it: as long as at 60, give or take a few updates", same);
    next_update(240, 0, 0), mover.follows = 1, mover.turned = .1f, moved = 0;
    Cpu c = {0};
    c.x[0] = P(&mover), c.x[1] = P(&shot), mover.part = 0, follow_hook(&c);
    check("in between it flies on and still follows", moved == 1 && mover.follows && mover.turned == .1f);
    row.kind = 3, follow_hook(&c);
    check("the other kinds are left alone", mover.turned != .1f);

    static const struct { float interval, life; bool at_once; } rows[] = {{.12f, .78f, 1}, {.18f, .8f, 1}, {.1f, .8f, 1}, {.15f, .7f, 1}, {.25f, .8f, 1}, {.3f, 1.2f, 1},
        {.1f, 1, 1}, {.2f, 1.2f, 1}, {.2f, .52f, 1}, {.4f, 2.7f, 1}, {.2f, .3f, 0}, {.85f, .85f, 0}, {.3f, 1, 0}, {1, 1.5f, 0}};
    check("before: a seventh above 60 FPS", shoots(game_series, .12f, true, 60, 0, .78f, 1) == 6 && shoots(game_series, .12f, true, 165, 0, .78f, 1) == 7);
    same = true;
    for (unsigned k = 0; k < sizeof rows / sizeof *rows; k++)
        for (float slow = 1; slow > .4f; slow -= .5f) {
            int was = shoots(game_series, rows[k].interval, rows[k].at_once, 60, 0, rows[k].life, slow);
            for (int fps = 60; fps <= 1000; fps++)
                for (int uneven = 0; uneven <= 6; uneven += 3) {
                    int is = shoots(series_hook, rows[k].interval, rows[k].at_once, fps, uneven, rows[k].life, slow);
                    if (is != was) printf("%d FPS, %d %%, each %.2f s of %.2f at %.1f: %d (%d)\n", fps, uneven, rows[k].interval, rows[k].life, slow, is, was), same = false;
                }
        }
    check("as many as at 60 FPS", same);
    Cpu pause = {0};
    next_update(165, 0, 0), shooter.interval = .12f, shooter.since = .125f, shooter.shots = 0;
    pause.x[0] = P(&shooter), series_hook(&pause);
    check("none in a pause", !shooter.shots && shooter.since == .125f);
    printf("%s\n", failed ? "FAILED" : "all ok");
    return failed != 0;
}
