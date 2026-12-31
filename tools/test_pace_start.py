"""The frame rate limit's wait at a frame's start (nvn/objects.c present_pace_start and what follows it, hle/framepace.c
za_pace_turn): how old the controller's reading is when its frame is shown, and how evenly frames are shown - with the game's
tick just before or just after the submission of the frame before, uneven work, a load, a movie, below the limit, with
NVIDIA Reflex on, limited in the background, on an older version of the game, and with LARECOMP_PACE_START=0. Takes the functions out of the files and simulates frames. No game data."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parent.parent
objects = (ROOT / 'runtime/nvn/objects.c').read_text(encoding='utf-8')
pacing = (ROOT / 'runtime/hle/framepace.c').read_text(encoding='utf-8')
queue = (ROOT / 'runtime/nvn/rqueue.c').read_text(encoding='utf-8')


def cut(s, start, end):
    i = s.index(start)
    return s[i:s.index(end, i)]


code = r'''
#include <assert.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#define ENV getenv
#define LOG(...) ((void)0)
#define MS(x) ((uint64_t)((x) * 1e6))
static uint64_t now_ns = 1000000000, slept;  // (two of the game's threads: a sleep only says until when)
uint64_t plat_now_ns(void) { return now_ns; }
static void plat_sleep_until_ns(uint64_t t) { slept = t; }
static bool reflex;
bool vk_rfx_on(void) { return reflex; }
bool vk_alag_on(void) { return false; }
bool g_za_any_rate = true;
static bool back;  // (limited in the background: 5 fps)
int background_fps(void) { return back ? 5 : 0; }
static uint64_t back_next;
static bool background_wait(void) {
    if (back) slept = back_next > now_ns ? back_next : now_ns, now_ns = slept, back_next = now_ns + 200000000;
    return back;
}
static bool rq_on(void) { return true; }
bool g_za_mode_dyn, g_za_mode_dyn_interval;
int g_out_present_interval;
double g_out_frame_vsyncs;
volatile uint32_t g_display_any_mhz;
static int target = 60;
int za_fps_target(void) { return target; }
bool za_uncapped(void) { return false; }
static uint64_t period_ns = 16666667;
uint64_t za_frame_period(void) { return period_ns; }
uint64_t g_limit_wait_ns;  // (nvn/limited.c: the frame limit's waits, counted around the sleeps)
''' + cut(pacing, 'static bool za_resync;', 'uint64_t za_frame_period(void)') + cut(pacing, 'uint64_t za_pace_turn(bool again, bool *even) {', 'uint32_t rt_za_rate_u') + \
    cut(objects, 'typedef struct { uint64_t at, most; } Turn;', 'NVN(nvnQueuePresentTexture)') + r'''
// The keyboard can queue a redraw with the same frame number as the next real present.
static void dequeue(bool advance, uint64_t frame, uint64_t lists_done) {
    struct { bool advance; uint64_t frame; } it = {advance, frame};
''' + cut(queue, 'extern void present_pace_done(', 'backend_present_now(').rstrip() + r'''
}
static uint64_t frame_no, started, shown;  // (the start of the frame whose lists come next, the last present)
static double age, oldest, longest, shortest;
static uint64_t until(void) { return slept > now_ns ? slept : now_ns; }
static uint64_t tick(uint64_t at) {
    now_ns = at, slept = 0;
    present_pace_start();
    return until();
}
// `work` ms from the start to the submission, `lists` ms on our render thread; the next tick `side` ms after the submission
static void frame(double work, double lists, double side) {
    uint64_t submit = started + MS(work), next = 0;
    if (submit < shown + MS(.2)) submit = shown + MS(.2);  // (the game waits for the GPU to be done with the last one)
    if (side < 0) next = tick(submit - MS(-side));
    now_ns = submit;
    present_pace_submit();
    if (side >= 0) next = tick(submit + MS(side));
    now_ns = submit + MS(.1), slept = 0;
    present_pace(1, frame_no);
    uint64_t done = submit + MS(lists), at = until() > done ? until() : done;
    present_pace_done(frame_no++, done);
    double gap = (double)(at - shown) / 1e6;
    age = (double)(at - started) / 1e6;
    if (age > oldest) oldest = age;
    if (gap > longest) longest = gap;
    if (gap < shortest) shortest = gap;
    shown = at, started = next;
}
static void result(const char *what) {
    printf("%s: shown %.1f ms after its start (at most %.1f), every %.1f to %.1f ms\n", what, age, oldest, shortest, longest);
}
static void clear(void) { oldest = longest = 0, shortest = 1e9; }
static void many(int n, double work, double lists, double side) { for (int i = 0; i < n; i++) frame(work, lists, side); }

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    const double T = 16.67;
    reflex = argc > 1 && atoi(argv[1]);
    if (getenv("TEST_BACKGROUND_MOVIE")) {
        back = true;
        for (int i = 0; i < 20; i++) {
            if (!(i & 1)) {
                uint64_t before_tick = now_ns;
                now_ns = tick(now_ns);
                assert(now_ns == before_tick);  // only the presenter owns background waits
            }
            present_pace_submit();
            slept = 0;
            present_pace(1, frame_no++);
            now_ns = until();
            if (i) assert(now_ns - shown == MS(200));
            shown = now_ns;
        }
        return 0;
    }
    if (getenv("LARECOMP_PRESENT_INTERVAL")) {
        back = true;
        uint64_t start = now_ns;
        for (int i = 0; i < 60; i++) now_ns = tick(now_ns + MS(8));
        assert(now_ns - start <= MS(880));
        present_pace_submit();
        present_pace(0, frame_no++);
        uint64_t last = now_ns;
        now_ns = tick(now_ns + MS(8));
        present_pace_submit();
        present_pace(0, frame_no++);
        assert(now_ns - last == MS(200));
        return 0;
    }
    if (argc > 2) target = atoi(argv[2]);  // (0: the pacing of the game versions with only their own two rates)
    g_za_any_rate = !(argc > 3 && atoi(argv[3]));  // (1: an older version of the game)
    bool before = (getenv("LARECOMP_PACE_START") != NULL || !g_za_any_rate) && !reflex;
    started = tick(now_ns);
    many(2000, 4, 6, .1), clear(), many(200, 4, 6, .1), result("the tick after the submission");
    assert(before ? age > 30 : age < 11), assert(longest < T + .1 && shortest > T - .1);
    clear();
    for (int i = 0; i < 400; i++) frame(4, 6, i * 7919 % 13 < 6 ? -.05 : .1);
    result("on either side of it");
    assert(before ? oldest < 34 : oldest < 11.5), assert(longest < T + .1 && shortest > T - .1);
    for (int i = 0; i < 800; i++) {
        if (i == 400) clear();  // (the first slower one is shown later: the lead grows by it)
        frame(4 + i * 7919 % 5 * .5, 6, .1);
    }
    result("uneven work, 2 ms");
    assert(before || oldest < 14), assert(longest < T + (reflex ? 2.1 : .6));
    many(2000, 4, 6, .1), clear();
    for (int i = 0; i < 600; i++) frame(i % 100 == 99 ? 12 : 4, 6, .1);
    result("a frame 8 ms slower every 100");
    assert(longest < T + (reflex ? 8.1 : before ? .1 : 7.6));
    // a load: 60 ticks in 0.5 s and nothing presented. No more than two of them wait
    int waits = 0;
    uint64_t t = started;
    for (int i = 0; i < 60; i++) {
        uint64_t to = tick(t + MS(8));
        waits += to > now_ns, t = to;
    }
    assert(waits <= 2);
    started = t, many(30, 4, 6, .1), clear(), many(600, 4, 6, .1), result("after a load");
    assert(longest < T + .1 && shortest > T - .1), assert(before || age < T);
    // a movie: presents, and no tick
    clear();
    for (int i = 0; i < 200; i++) {
        now_ns = shown + MS(1), present_pace_submit();
        now_ns += MS(1), slept = 0, present_pace(1, frame_no);
        uint64_t at = until();
        present_pace_done(frame_no++, now_ns);
        double gap = (double)(at - shown) / 1e6;
        if (i > 2 && gap > longest) longest = gap;
        if (i > 2 && gap < shortest) shortest = gap;
        shown = at;
    }
    printf("a movie: every %.1f to %.1f ms\n", shortest, longest);
    assert(longest < T + .1 && shortest > T - .1);
    // below the limit, 20.2 ms a frame: no wait at all, and back at it even from the start
    started = tick(shown), za_below = true, many(50, 9, 20, .1), clear(), many(200, 9, 20, .1), result("below the limit");
    assert(age < 40.3 && longest < 20.3);
    za_below = false, za_resync = true, many(3, 4, 6, .1), clear(), many(100, 4, 6, .1), result("at it again");
    assert(longest < T + .1 && shortest > T - .1);
    // limited in the background: 5 fps, and back in front the delay is what it was
    double usual = age;
    back = true, back_next = 0, many(20, 4, 6, .1), clear(), many(20, 4, 6, .1), result("in the background");
    assert(shortest > 199 && longest < 201);
    double side = getenv("TEST_TICK_FIRST") ? -.1 : .1;
    back = false, clear(), many(6, 4, 6, side);
    assert(longest < 2 * T);  // drain the background frame and settle the render lead
    clear(), many(100, 4, 6, side), result("in front again");
    assert(longest < T + .1 && shortest > T - .1), assert(age < usual + 1);
    // The background wait at 30 fps must never shorten a 15 fps interval.
    now_ns = shown + MS(1000);
    period_ns = 4 * 16666667;
    Turn a = present_turn(4, true);
    now_ns += MS(33.333);
    Turn b = present_turn(4, true);
    assert(b.at == a.at + period_ns);
    // A queued redraw must leave the real frame's timing record untouched.
    turn_due[frame_no % 16] = b;
    dequeue(false, frame_no, b.at + MS(2));
    assert(turn_due[frame_no % 16].at == b.at);
    dequeue(true, frame_no, b.at + MS(5));
    assert(!turn_due[frame_no % 16].at);
    printf("ok\n");
    return 0;
}
'''

with tempfile.TemporaryDirectory() as directory:
    source, exe = Path(directory) / 'pace-start.c', Path(directory) / ('pace-start.exe' if os.name == 'nt' else 'pace-start')
    source.write_text(code, encoding='utf-8')
    subprocess.run(shlex.split(os.environ.get('CC', 'clang')) + ['-std=gnu11', '-O1', '-w', str(source), '-lm', '-lpthread', '-o', str(exe)], check=True)
    env = {k: v for k, v in os.environ.items() if not k.startswith('LARECOMP_')}
    for what, args, more in (('any rate', ['0'], {}), ("the game's own rates", ['0', '0'], {}), ('NVIDIA Reflex on', ['1'], {}),
                             ('an older version', ['0', '0', '1'], {}), ('an older version with Reflex on', ['1', '0', '1'], {}),
                             ('LARECOMP_PACE_START=0', ['0'], {'LARECOMP_PACE_START': '0'}),
                             ('tick before submit on refocus', ['0'], {'TEST_TICK_FIRST': '1'}),
                             ('background only', ['0'], {'LARECOMP_PRESENT_INTERVAL': '0'}),
                             ('unticked background presents', ['1'], {'TEST_BACKGROUND_MOVIE': '1'})):
        print(f'-- {what}', flush=True)
        subprocess.run([str(exe)] + args, check=True, env=env | more, timeout=60)
print('limit at the start: ok')
