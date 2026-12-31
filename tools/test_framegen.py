"""Frame generation: which counts a display has room for and the frame rate they leave the game (fg_present.c vk_fg_most,
vk_fg_period), also with a variable, a fixed and an unknown refresh rate (vrr.h), when its frames are shown (batch_start) for
games at the cap, below it, uneven and after a load, and the camera's jumps (exec.c vk_camera_cut). No GPU, no game data.

Then the wait for a window image (device.c acquire_image, framepace.c za_pace_turn): one that isn't free, and the lock.
And what the built-in engine carries to a made frame (framegen_glsl.h fg_carry and fg_near, run as C++): the nearest is kept,
whatever the order, at every size, and from the picture's edge on. (Not that a graphics card's atomics and barriers hold.)

Takes the functions out of the files, compiles them with a made-up clock and display, and simulates frames."""
import os
from pathlib import Path
import re
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parent.parent
present = (ROOT / 'runtime/nvn/vulkan/fg_present.c').read_text(encoding='utf-8')
pacing = (ROOT / 'runtime/hle/framepace.c').read_text(encoding='utf-8')
device = (ROOT / 'runtime/nvn/vulkan/device.c').read_text(encoding='utf-8')
execc = (ROOT / 'runtime/nvn/vulkan/exec.c').read_text(encoding='utf-8')
engine = (ROOT / 'runtime/nvn/vulkan/framegen.c').read_text(encoding='utf-8')
glsl = (ROOT / 'runtime/nvn/vulkan/framegen_glsl.h').read_text(encoding='utf-8')
vrr = (ROOT / 'runtime/nvn/vulkan/vrr.h').read_text(encoding='utf-8').replace('#pragma once', '')


def cut(s, start, end):
    i = s.index(start)
    return s[i:s.index(end, i) + len(end)]


code = '\n'.join((
    cut(present, 'static double shown_time(int n) {', '\n}\n'),
    cut(present, 'int vk_fg_most(void) {', '\n}\n'),
    cut(present, 'uint64_t vk_fg_period(void) {', '\n}\n'),
    cut(present, 'double vk_fg_game_rate(double hz, bool waits) {', '\n}\n'),
    cut(present, 'static struct {\n    uint64_t at, ready, period;', '} pace;\n'),
    cut(present, 'static uint64_t frame_time(uint64_t ready) {', '\n}\n'),
    cut(present, 'static uint64_t batch_start(uint64_t ready) {', '\n}\n'),
    cut(execc, 'static bool camera_at(', '\n}\n'),
    cut(execc, 'static bool camera_cut(uint64_t f) {', '\n}\n'),
    cut(execc, 'bool vk_camera_cut(uint64_t f) {', '\n}\n')))

harness = r'''
#include <assert.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
enum { FG_MAX = 4 };
''' + vrr + r'''
static uint32_t g_display_any_mhz, g_display_mhz;
static int fg_n = 1, fixed, vrr_is;
int vrr_state(void) { return vrr_is; }
static uint64_t cap;
static int vk_fg_n(void) { return fg_n; }
static int za_fps_fixed(void) { return fixed; }
static uint64_t za_frame_period(void) { return cap; }
enum { FG_ENGINE_AUTO, FG_ENGINE_DLSS };
static struct { int fg_engine; } g_settings;
static int dlss;
static int vk_dlssg_card(void) { return dlss; }  // (also after DLSS stopped)
static int wanted;  // (F1 > Frame generation)
int vk_fg_want(void);
static uint64_t mv_frame[2];
static float mv_vp[2][16];
''' + code + r'''
int vk_fg_want(void) { int n = vk_fg_most(); return wanted < n ? wanted : n; }
static int most(uint32_t mhz, bool synced, int f) { return g_display_any_mhz = mhz, g_display_mhz = synced ? mhz : 0, fixed = f, vk_fg_most(); }
static double rate(uint32_t mhz, bool synced, int n) {
    g_display_any_mhz = mhz, g_display_mhz = synced ? mhz : 0, fg_n = n;
    return 1e9 / (double)vk_fg_period();
}
// Frames that are done every ms +- jitter (and one hitch): the time between two shown ones with n of them for each, after the
// first 60. ready: 200 frames; hitch: ms on top of the 100th. The largest and the mean difference from ms / n
static void play(const char *what, double cap_ms, double ms, double jitter, double hitch, int n, double worst_ok, double mean_ok) {
    memset(&pace, 0, sizeof pace);
    cap = (uint64_t)(cap_ms * 1e6);
    double t = 1000, worst = 0, sum = 0, last = 0, delay = 0;
    int k = 0;
    for (int i = 0; i < 400; i++) {
        t += ms + jitter * (((i * 7919) % 201) / 100. - 1) + (i == 100 ? hitch : 0);
        double at = (double)batch_start((uint64_t)(t * 1e6)) / 1e6, step = (double)pace.period / 1e6 / n;
        for (int j = 0; j < n; j++, last = at + step * (j - 1)) {
            double gap = at + step * j - last, off = fabs(gap - ms / n);
            if (i >= 60 && (!hitch || i < 100 || i > 130)) worst = off > worst ? off : worst, sum += off, k++;
        }
        if (i >= 200) delay += at - t;
    }
    printf("%s: shown every %.2f ms, off by %.2f at most, %.2f on average; waits %.2f ms\n", what, ms / n, worst, sum / k, delay / 200);
    assert(worst <= worst_ok && sum / k <= mean_ok);
    assert(delay / 200 < jitter * 2 + 1);  // (nothing kept back for good)
}
// V-Sync Fast, On and Off on a display with a variable rate, a fixed one and one that isn't known: which mode runs, how many
// are shown for each of the game's frames when `want` are asked for, and the frames shown a second
enum { FAST, ON, OFF };
static bool waits;
static double shown(int vsync, int vrr, uint32_t mhz, int want) {
    int n = 1;
    for (int again = 0; again < 3; again++) {  // (a new swapchain when the mode or the count changed: no more than two)
        bool w = vsync == ON || vrr_fast_waits(vsync == FAST, want, vrr);
        int m = most(mhz, w, 0);
        m = m < want ? m : want;
        assert(again < 2 || (w == waits && m == n));
        waits = w, n = m;
    }
    vrr_is = vrr;
    double r = rate(mhz, waits, n) * n;
    vrr_is = VRR_UNKNOWN;
    return r;
}
static int hear(VrrHeard *v, int said, int times) { int is = v->is; while (times--) is = vrr_hear(v, said, true, false); return is; }
static void display_kinds(void) {
    static const int hz[] = {60, 90, 120, 144, 165, 240};
    static const double under[] = {59, 87.75, 116, 138.24, 157.4375, 224};
    for (int i = 0; i < 6; i++)
        for (int want = 2; want <= 4; want++) {
            const uint32_t mhz = hz[i] * 1000;
            const int fast = most(mhz, false, 0) < want ? most(mhz, false, 0) : want, on = most(mhz, true, 0) < want ? most(mhz, true, 0) : want;
            const double low = fast * 30 > under[i] ? hz[i] : under[i];  // (60 Hz: the game's 30 go before the margin)
            assert(fabs(shown(FAST, VRR_ON, mhz, want) - low) < .01 && !waits);
            assert(fabs(shown(FAST, VRR_FIXED, mhz, want) - hz[i]) < .01 && waits);
            assert(fabs(shown(FAST, VRR_UNKNOWN, mhz, want) - low) < .01 && !waits);
            assert(fabs(shown(ON, VRR_ON, mhz, want) - (on * 30 > under[i] ? hz[i] : under[i])) < .01 && waits);
            assert(fabs(shown(ON, VRR_FIXED, mhz, want) - hz[i]) < .01 && waits && fabs(shown(ON, VRR_UNKNOWN, mhz, want) - hz[i]) < .01);
            for (int v = VRR_UNKNOWN; v <= VRR_ON; v++) assert(fabs(shown(OFF, v, mhz, want) - low) < .01 && !waits);
            printf("%d Hz, %dx: Fast %.1f with a variable rate (%dx), %.1f with a fixed one (%dx)\n", hz[i], want,
                   shown(FAST, VRR_ON, mhz, want), fast, shown(FAST, VRR_FIXED, mhz, want), on);
        }
    for (uint32_t mhz = 59500; mhz < 500000; mhz += 10)  // waited for: never more than the display shows, nor the game under 30 for the margin
        for (int n = most(mhz, true, 0); n > 1; n--) {
            vrr_is = VRR_ON;
            double r = rate(mhz, true, n), h = mhz / 1000.;
            assert(r * n < h + 1e-3 && (r > 29.9999 || r * n > h - 1e-3));
            vrr_is = VRR_UNKNOWN;
        }
    assert(!vrr_fast_waits(true, 1, VRR_FIXED));  // (frame generation off)

    // AMD's FreeSync flags (supported, by the card, by the display), what it is switched on for, and the game over all of the display
    for (int caps = 0; caps < 256; caps++)
        for (int on = 0; on < 16; on++) {
            const int c = caps & 7, whole = on >> 3, use = on & 7;
            assert(vrr_freesync(caps, use, whole) == (c == 2 || (c == 7 && !use) ? VRR_FIXED : c == 7 && whole ? VRR_ON : VRR_UNKNOWN));
        }
    assert(vrr_freesync(-1, 7, true) == VRR_UNKNOWN && vrr_freesync(7, -1, true) == VRR_UNKNOWN);

    VrrHeard v = {0};
    assert(hear(&v, VRR_UNKNOWN, 1) == VRR_UNKNOWN && hear(&v, VRR_FIXED, 1) == VRR_UNKNOWN);
    for (int i = 0; i < 9; i++) assert(vrr_hear(&v, VRR_FIXED, false, false) == VRR_UNKNOWN);  // (in the background)
    assert(hear(&v, VRR_FIXED, 2) == VRR_UNKNOWN && hear(&v, VRR_FIXED, 1) == VRR_FIXED);
    assert(hear(&v, VRR_UNKNOWN, 2) == VRR_FIXED && hear(&v, VRR_FIXED, 1) == VRR_FIXED);  // (one question failed)
    assert(vrr_hear(&v, VRR_ON, false, false) == VRR_ON && hear(&v, VRR_FIXED, 2) == VRR_ON && hear(&v, VRR_ON, 1) == VRR_ON);
    for (int was = VRR_FIXED; was <= VRR_ON; was++) {  // no answer any more: not known soon, and at once on another display
        memset(&v, 0, sizeof v);
        assert(hear(&v, was, 5) == was && hear(&v, VRR_UNKNOWN, 2) == was && hear(&v, VRR_UNKNOWN, 1) == VRR_UNKNOWN);
        assert(hear(&v, was, 5) == was && vrr_hear(&v, VRR_UNKNOWN, true, true) == VRR_UNKNOWN);
        memset(&v, 0, sizeof v);
        assert(hear(&v, was, 5) == was && vrr_hear(&v, VRR_FIXED, true, true) == VRR_UNKNOWN && hear(&v, VRR_FIXED, 2) == VRR_FIXED);
        assert(vrr_hear(&v, VRR_ON, true, true) == VRR_ON);
    }
    for (int kind = 0; kind < 12; kind++) {  // displays that go back and forth, for an hour: mostly not known then
        int changes = 0, unknown = 0;  // (changes to and from fixed: each a new swapchain)
        memset(&v, 0, sizeof v), srand(kind);
        for (int t = 0, is = VRR_UNKNOWN, said = VRR_FIXED; t < 3600; t++) {
            // (one that says fixed whenever the frames wait for it and variable when they don't, then by chance, then with three
            // changes every five minutes or a little less or more)
            said = !kind ? is == VRR_FIXED ? VRR_ON : VRR_FIXED : kind < 8 ? rand() % (1 + kind) ? said : rand() % 3
                         : t / (290 + 10 * (kind - 8)) % 2 ? t % (290 + 10 * (kind - 8)) / 5 == 1 ? VRR_FIXED : VRR_ON
                         : t % (290 + 10 * (kind - 8)) / 5 == 1 ? VRR_ON : VRR_FIXED;
            int now = vrr_hear(&v, said, true, false);
            changes += now != is && (now == VRR_FIXED || is == VRR_FIXED), unknown += now == VRR_UNKNOWN, is = now;
        }
        printf("a display that goes back and forth: %d changes in an hour, not known %d s of it\n", changes, unknown);
        assert(changes > 3 && changes <= 16 && unknown > 2000);
    }
    memset(&v, 0, sizeof v);
    for (int t = 0; t < 36000; t++)  // (a change every six minutes isn't back and forth)
        assert(vrr_hear(&v, t / 360 % 2 ? VRR_ON : VRR_FIXED, true, false) == (t / 360 % 2 ? VRR_ON : VRR_FIXED) || t % 360 < 2);
    memset(&v, 0, sizeof v);
    for (int t = 0; t < 3600; t++)  // (nor is FreeSync, which is known in full screen only, for a player who switches to and fro)
        assert(vrr_hear(&v, t / 20 % 2 ? VRR_UNKNOWN : VRR_ON, t / 20 % 2 == 0, false) == (t / 20 % 2 ? VRR_UNKNOWN : VRR_ON) || t % 20 < 2);

    // Fast run as On on 165 Hz: the frames a second that were shown, how long the display held each, ms; given up after s seconds
    static const struct { double fps, held; int s; } slow[] = {
        {165, 5.9, 0},   // the display takes every frame, and the next one always waits for it
        {165, 0, 0}, {100, .3, 0}, {60, .5, 0}, {8, 1, 0},  // the graphics card or the game's own limit is what is slow
        {130, 7.5, 0},   // a little slower than its name
        {82.5, 12, 3}, {21, 47, 3}, {4, 249, 4}, {.7, 1420, 4},  // a compositor that takes few
    };
    for (int i = 0; i < (int)(sizeof slow / sizeof *slow); i++) {
        VrrHeld h = {0};
        double t = 1e9, end = t + 60e9, step = 1e9 / slow[i].fps;
        while (t < end && !vrr_held_up(&h, (uint64_t)t, (uint64_t)(slow[i].held * 1e6), 165)) t += step;
        assert(slow[i].s ? fabs((t - 1e9) / 1e9 - slow[i].s) <= 1 : t >= end);
    }
    VrrHeld h = {0};  // two bad seconds (a window opens, Windows is busy for a moment) are none
    for (double t = 1e9; t < 120e9; t += (uint64_t)(t / 1e9) % 4 < 2 ? 1e9 / 20 : 1e9 / 165)
        assert(!vrr_held_up(&h, (uint64_t)t, (uint64_t)((uint64_t)(t / 1e9) % 4 < 2 ? 48e6 : 1e6), 165));
}
static void camera(float m[16], const float at[3], float turn) {  // a camera at `at`, turned around the vertical
    float s = sinf(turn), c = cosf(turn), r[3] = {c, 0, -s}, u[3] = {0, 1, 0}, f[3] = {s, 0, c};
    for (int i = 0; i < 3; i++) m[i * 4] = 1.5f * r[i], m[i * 4 + 1] = 2.7f * u[i], m[i * 4 + 2] = 1e-5f * f[i], m[i * 4 + 3] = f[i];
    for (int k = 0; k < 4; k++) m[12 + k] = -(m[k] * at[0] + m[4 + k] * at[1] + m[8 + k] * at[2]);
    m[14] += 0.1f;
}
static uint64_t frame_no = 100;
static bool cut_to(float x, float turn) {
    float at[3] = {-660 + x, 2.1f, -870};
    mv_frame[1] = mv_frame[0], memcpy(mv_vp[1], mv_vp[0], sizeof mv_vp[0]);
    mv_frame[0] = ++frame_no, camera(mv_vp[0], at, turn);
    return vk_camera_cut(frame_no);
}
int main(void) {
    assert(most(0, false, 0) == 4 && most(165000, false, 0) == 4 && most(165000, true, 0) == 4 && most(144000, false, 0) == 4);
    assert(most(120000, true, 0) == 4 && most(120000, false, 0) == 3 && most(119880, true, 0) == 3 && most(119880, false, 0) == 3);
    assert(most(100000, false, 0) == 3 && most(90000, true, 0) == 3 && most(90000, false, 0) == 2 && most(75000, true, 0) == 2);
    for (int s = 0; s < 2; s++) assert(most(60000, s, 0) == 2 && most(59940, s, 0) == 2 && most(50000, s, 0) == 1);
    assert(most(60000, false, 60) == 1 && most(120000, false, 60) == 2 && most(119880, false, 60) == 2 && most(165000, false, 60) == 2);
    assert(most(240000, false, 60) == 4 && most(60000, false, 30) == 2 && most(165000, false, 30) == 4);
    // every count offered: the frames shown fit the display, and the game keeps its 30 (59.94 Hz waited for: 29.97)
    for (uint32_t mhz = 59500; mhz < 500000; mhz += 10)
        for (int s = 0; s < 2; s++)
            for (int n = most(mhz, s, 0); n > 1; n--) {
                double r = rate(mhz, s, n), hz = mhz / 1000.;
                assert(r * n < hz + 1e-3 || (!s && n == 2 && hz < 61.1));
                assert(r > 29.9999 || (s && n == 2 && r > 29.7));
                assert(s || r * n < hz * .985 || (n == 2 && hz < 61.1));  // (room for G-SYNC)
            }
    dlss = 1;                                                              // (a card whose DLSS makes 2x only)
    assert(most(165000, false, 0) == 4);
    g_settings.fg_engine = FG_ENGINE_DLSS;
    assert(most(165000, false, 0) == 2 && most(50000, false, 0) == 1);
    dlss = 0;                                                              // (chosen, but it doesn't run: the built-in one)
    assert(most(165000, false, 0) == 4);
    printf("165 Hz: %.2f fps at 2x, %.2f at 3x, waited for; %.2f and %.2f with G-SYNC\n", rate(165000, true, 2), rate(165000, true, 3),
           rate(165000, false, 2), rate(165000, false, 3));
    assert(fabs(rate(165000, true, 2) - 82.5) < .01 && fabs(rate(165000, true, 3) - 55) < .01 && fabs(rate(119880, true, 2) - 59.94) < .01);
    assert(fabs(rate(165000, false, 2) - 78.72) < .01 && fabs(rate(165000, false, 3) - 52.48) < .01);
    assert(fabs(rate(59940, true, 2) - 29.97) < .001 && fabs(rate(59940, false, 2) - 30) < .001 && fabs(rate(119880, true, 3) - 39.96) < .001);
    assert(fabs(rate(60000, false, 2) - 30) < .001 && fabs(rate(90000, false, 2) - 43.875) < .001 && fabs(rate(120000, false, 3) - 38.667) < .001);
    // F1's start screen (no window loop yet, so no rate of its own) says the rate the game will run at
    for (uint32_t mhz = 60000; mhz <= 240000; mhz += 1000)
        for (int s = 0; s < 2; s++)
            for (wanted = 2; wanted <= 4; wanted++) {
                const int room = most(mhz, s, 0), n = wanted < room ? wanted : room;
                const double game = n > 1 ? rate(mhz, s, n) : 0;
                g_display_any_mhz = g_display_mhz = 0;
                const double said = vk_fg_game_rate(mhz / 1000., s);
                if (fabs(said - game) >= .01) printf("%u mHz waits %d, %dx: start screen %.2f, game %.2f\n", mhz, s, wanted, said, game);
                assert(fabs(said - game) < .01);
            }
    fg_n = 1;
    assert(!vk_fg_period());
    display_kinds();

    play("60 fps at the cap, 2x", 16.666667, 16.666667, .5, 0, 2, 1.1, .3);
    play("60 fps at the cap, 4x", 16.666667, 16.666667, .5, 0, 4, 1.1, .2);
    play("45 fps, cap 60, 2x", 16.666667, 22.2, 1, 0, 2, 3, .7);
    play("50 fps, cap 208 (480 Hz), 2x", 4.8, 20, .5, 0, 2, 1.5, .4);
    play("35 fps, cap 157 (360 Hz), 2x", 6.37, 28.5, .5, 0, 2, 1.5, .4);
    play("50 fps, cap 208, a load of 2 s", 4.8, 20, .5, 2000, 2, 1.5, .4);
    play("60 fps, a hitch of 80 ms", 16.666667, 16.666667, .5, 80, 2, 1.5, .3);

    float x = 0;
    assert(cut_to(0, 0));  // (no frame before it)
    for (int i = 0; i < 50; i++) assert(!cut_to(x += .3f, i * .1f));       // (running, turning by 6 degrees a frame)
    assert(cut_to(x += 5, 49 * .1f) && !cut_to(x += .3f, 49 * .1f));       // (a teleport, the view kept)
    assert(cut_to(x, 49 * .1f + .5f));                                     // (a cut to another direction)
    for (float v = .3f; v < 6; v *= 1.5f) assert(!cut_to(x += v, 5.4f));   // (getting faster and faster)
    frame_no++;
    assert(cut_to(x, 5.4f));                                               // (a frame without a scene between them)
    printf("ok\n");
    return 0;
}
'''

images = r'''
#include <assert.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#define WAITING_AT(i, x) x
#define VK_NULL_HANDLE 0
typedef int VkResult;
enum { VK_SUCCESS, VK_NOT_READY, VK_TIMEOUT, VK_ERROR_DEVICE_LOST, VK_SUBOPTIMAL_KHR };
static struct { int dev, swapchain, sc_count; } g_vk = {0, 0, 8};
static struct { uint32_t image; } cur_frame;
static int acquire_sem[1], slot;
uint64_t g_blocked_ns, g_vk_frame_waits[4];
static bool swapchain_synced;
static uint64_t now_ns = 1000000000, locked_until, image_at;
static uint64_t plat_now_ns(void) { return now_ns; }
static void plat_sleep_until_ns(uint64_t t) { if (t > now_ns) now_ns = t; }
static uint64_t za_frame_period(void) { return 16666667; }
static int vk_fg_n(void) { return 3; }
static bool vk_fg_lost(void) { return false; }
static bool rq_stopping(void) { return false; }
static void vrr_look(uint64_t now) {}
static uint64_t no_image, images_got;
static void vrr_no_image(uint64_t ns, int images) { assert(images == 8), no_image += ns; }
static void vrr_image(void) { images_got++; }
static void rq_watch(const char *w, uint32_t i) {}
static void SDL_DelayNS(uint64_t ns) { now_ns += ns; }
static void vk_rfx_lock(void) { if (now_ns < locked_until) now_ns = locked_until; }
static void vk_rfx_unlock(void) {}
static VkResult vkAcquireNextImageKHR(int d, int s, uint64_t t, int sem, int f, uint32_t *i) { return now_ns < image_at ? VK_NOT_READY : VK_SUCCESS; }
''' + '\n'.join((
    cut(pacing, 'static bool za_resync;', '\n// vi.c').split('uint64_t za_frame_period(void)')[0],
    cut(pacing, 'uint64_t za_pace_turn(bool again, bool *even) {', '\n}\n'),
    cut(device, 'static VkResult acquire_image(void) {', '\n}\n'))) + r'''
// a frame, with a window image that comes free after `image` ms and a lock held for `lock` ms: when the next one starts
static double frame(double lock, double image) {
    uint64_t start = now_ns;
    locked_until = now_ns + (uint64_t)(lock * 1e6), image_at = now_ns + (uint64_t)(image * 1e6);
    bool even;
    acquire_image(), plat_sleep_until_ns(za_pace_turn(false, &even));
    return (double)(now_ns - start) / 1e6;
}
static void waits(const char *what, double lock, double image, double takes, double then) {
    for (int i = 0; i < 5; i++) frame(0, 0);
    no_image = images_got = 0;
    double a = frame(lock, image), b = frame(0, 0), c = frame(0, 0);
    printf("%s: frames of %.1f, %.1f and %.1f ms\n", what, a, b, c);
    assert(a > takes - .3 && a < takes + .3 && b > then - .1 && b < then + .1 && c > 16.6 && c < 16.7);
    assert(images_got == 3 && no_image >= image * 1e6 && no_image < image * 1e6 + 300000);  // (vrr.c: is the display too slow)
}
int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    // later by the wait, a quarter of a frame at most, and nothing caught up
    waits("no image free for 25 ms", 0, 25, 25 + 16.67 / 4, 16.67);
    waits("no image free for 10 ms", 0, 10, 16.67 * 1.25, 16.67);
    waits("no image free for 1 ms", 0, 1, 16.67, 16.67);
    // a present that sleeps with the lock: caught up as ever, unless it is the display that it waits for
    waits("the lock held for 25 ms", 25, 0, 25, 2 * 16.67 - 25);
    swapchain_synced = true;
    now_ns += 2000000000;
    waits("the lock held for 25 ms, vsync on", 25, 0, 25 + 16.67 / 4, 16.67);
    // waits that never end aren't for the images still to be shown: 100 ms later in all, then 1 % of the time
    double all = 0;
    for (int i = 0; i < 200; i++) all += frame(8, 0) - 16.666667;
    printf("the lock held for 8 ms of every frame, vsync on: %.1f ms later after 200\n", all);
    assert(all > 50 && all < 100 + 2 * 16.67 + 5);
    printf("ok\n");
    return 0;
}
'''


def shader(name):  # (its text out of the C string, without the declarations: `carry` below has those)
    text = ''.join(re.findall(r'^    "(.*)"(?:;|  //.*)?$', cut(glsl, f'static const char {name}[] =\n', '}\\n";\n'), re.M)).replace('\\n', '\n')
    return text[text.index('const int FAR' if 'const int FAR' in text else 'void main()'):].replace('void main()', f'static void {name}()')


# GLSL as C++: what the two shaders use of it. The motion is a function, so that a picture of 16384x16384 needs no memory
carry = r"""
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef unsigned uint;
struct vec2 { float x, y; vec2() = default; explicit vec2(float a) : x(a), y(a) {} vec2(float a, float b) : x(a), y(b) {} explicit vec2(struct ivec2 v); };
struct ivec2 { int x, y; ivec2() = default; explicit ivec2(int a) : x(a), y(a) {} ivec2(int a, int b) : x(a), y(b) {} explicit ivec2(vec2 v) : x((int)v.x), y((int)v.y) {} };
struct bvec2 { bool x, y; };
struct vec4 { union { struct { float x, y, z, w; }; vec2 xy; }; vec4() = default; explicit vec4(float a) : x(a), y(a), z(a), w(a) {} vec4(float a, float b, float c, float d) : x(a), y(b), z(c), w(d) {} };
struct uvec4 { uint r; };
inline vec2::vec2(ivec2 v) : x((float)v.x), y((float)v.y) {}
#define OP(o) \
    static vec2 operator o(vec2 a, vec2 b) { return vec2(a.x o b.x, a.y o b.y); } static vec2 operator o(vec2 a, float b) { return a o vec2(b); } \
    static vec2 operator o(float a, vec2 b) { return vec2(a) o b; } \
    static ivec2 operator o(ivec2 a, ivec2 b) { return ivec2(a.x o b.x, a.y o b.y); } static ivec2 operator o(ivec2 a, int b) { return a o ivec2(b); }
OP(+) OP(-) OP(*) OP(/)
static float clamp(float v, float lo, float hi) { return fminf(fmaxf(v, lo), hi); }
static vec2 clamp(vec2 v, float lo, float hi) { return vec2(clamp(v.x, lo, hi), clamp(v.y, lo, hi)); }
static int least(int a, int b) { return a < b ? a : b; }
static int most_of(int a, int b) { return a > b ? a : b; }
static uint max(uint a, uint b) { return a > b ? a : b; }
static ivec2 min(ivec2 a, ivec2 b) { return ivec2(least(a.x, b.x), least(a.y, b.y)); }
static ivec2 max(ivec2 a, ivec2 b) { return ivec2(most_of(a.x, b.x), most_of(a.y, b.y)); }
static ivec2 min(ivec2 a, int b) { return min(a, ivec2(b)); }
static ivec2 max(ivec2 a, int b) { return max(a, ivec2(b)); }
static ivec2 clamp(ivec2 v, ivec2 lo, ivec2 hi) { return min(max(v, lo), hi); }
static vec2 floor(vec2 v) { return vec2(floorf(v.x), floorf(v.y)); }
static bvec2 greaterThanEqual(ivec2 a, ivec2 b) { return {a.x >= b.x, a.y >= b.y}; }
static bvec2 equal(ivec2 a, ivec2 b) { return {a.x == b.x, a.y == b.y}; }
static bool any(bvec2 a) { return a.x || a.y; }
static ivec2 mix(ivec2 a, ivec2 b, bvec2 k) { return ivec2(k.x ? b.x : a.x, k.y ? b.y : a.y); }

struct Motion { ivec2 size; } motion;     // (fg_motion's)
struct Picture { ivec2 size; } fb;        // (the shown picture: its size is all that is read)
struct Cells { ivec2 size; uint *v; } cells_, *carry_ = &cells_;
struct Near { ivec2 size; vec4 *v; } near_;
struct Part { union { struct { float x, y, z, w; }; vec2 xy; }; };
static struct { vec4 a; Part part; } pc;
static struct { ivec2 xy; } gl_GlobalInvocationID;
static vec4 (*at_texel)(ivec2 q);
static long writes;
static vec4 texelFetch(Motion &m, ivec2 q, int) { assert(q.x >= 0 && q.y >= 0 && q.x < m.size.x && q.y < m.size.y); return at_texel(q); }
static uvec4 texelFetch(Cells &c, ivec2 q, int) { assert(q.x >= 0 && q.y >= 0 && q.x < c.size.x && q.y < c.size.y); return {c.v[q.y * c.size.x + q.x]}; }
template <class T> static ivec2 textureSize(T &t, int) { return t.size; }
template <class T> static ivec2 imageSize(T &t) { return t.size; }
static void imageAtomicMax(Cells &c, ivec2 q, uint v) {
    assert(q.x >= 0 && q.y >= 0 && q.x < c.size.x && q.y < c.size.y);
    uint &o = c.v[q.y * c.size.x + q.x];
    o = max(o, v), writes++;
}
static void imageStore(Near &n, ivec2 q, vec4 v) { n.v[q.y * n.size.x + q.x] = v; }

#define dst cells_
""" + shader('fg_carry_glsl') + r"""
#undef dst
#define dst near_
#define carry cells_
""" + shader('fg_near_glsl') + r"""
#undef dst
#undef carry

static int wide_of(uint32_t w, uint32_t h) {
    struct { struct { uint32_t w, h; } m; } mo = {{w, h}};
    const bool own = true;
    """ + cut(engine, 'uint32_t wide = 1;', 'wide *= 2;') + r"""
    return (int)wide;
}
static ivec2 images;                      // (Dynamic resolution: the images' size, if the picture fills only a part of them)
static void begin(int w, int h, float t) {
    const int pw = w, ph = h;
    if (images.x) w = images.x, h = images.y;
    const int e = wide_of((uint32_t)w, (uint32_t)h);
    motion.size = ivec2(w, h), fb.size = ivec2(pw, ph), cells_.size = (ivec2(w, h) + (8 * e - 1)) / (8 * e), near_.size = (ivec2(w, h) + 7) / 8;
    free(cells_.v), cells_.v = (uint *)calloc((size_t)cells_.size.x * (size_t)cells_.size.y, 4);
    free(near_.v), near_.v = (vec4 *)calloc((size_t)near_.size.x * (size_t)near_.size.y, sizeof(vec4));
    pc.a = vec4(t, (float)e, 0, 0);
    pc.part.x = pc.part.z = (float)pw, pc.part.y = pc.part.w = (float)ph;
}
static void carry_cell(int x, int y) { gl_GlobalInvocationID.xy = ivec2(x, y), fg_carry_glsl(); }
static vec4 near_cell(int x, int y) { gl_GlobalInvocationID.xy = ivec2(x, y), fg_near_glsl(); return near_.v[y * near_.size.x + x]; }

// two things in a large picture, one in its first block and one in its last, that come to the same place in its middle
static vec4 two[2];
static vec4 two_things(ivec2 q) {
    const int b = 4 * (int)pc.a.y;
    if (q.x < b && q.y < b) return two[0];
    ivec2 last = (motion.size - 1) / b;
    return q.x / b == last.x && q.y / b == last.y ? two[1] : vec4(0.f);
}
// a small picture: ground, sky, and rectangles before it that move in all directions, some cut by the picture's edge
enum { W = 333, H = 190 };
static vec4 scene[H][W];
static vec4 in_scene(ivec2 q) { assert(q.x < W && q.y < H); return scene[q.y][q.x]; }  // (nothing read past the picture's part)
static void rectangle(int x0, int y0, int x1, int y1, vec4 v) {
    for (int y = most_of(y0, 0); y < y1 && y < H; y++) for (int x = most_of(x0, 0); x < x1 && x < W; x++) if (v.z > scene[y][x].z) scene[y][x] = v;
}
static int R(int n) {
    static uint32_t r = 1;
    r = r * 1664525u + 1013904223u;
    return (int)(r >> 8) % n;
}

int main() {
    static const int sizes[][2] = {{333, 190}, {960, 540}, {1920, 1080}, {3840, 2160}, {5120, 2160}, {7680, 4320}, {10240, 4320}, {16384, 9216}, {16384, 16384}};
    at_texel = two_things;
    for (auto &s : sizes) for (int nearer = 0; nearer < 2; nearer++) for (float z = 1.6e-5f; z < .9f; z *= 1.7f) {  // (10 cm to 6 km away)
        begin(s[0], s[1], .5f);
        const float mx = (float)s[0] / 2, my = (float)s[1] / 2;
        two[0] = vec4(-2 * mx, -2 * my, nearer ? z : z * 1.012f, 0), two[1] = vec4(2 * mx, 2 * my, nearer ? z * 1.012f : z, 0);
        const ivec2 last = cells_.size - 1;
        for (int i = 0; i < 2; i++) i == nearer ? carry_cell(0, 0) : carry_cell(last.x, last.y);  // (and in either order)
        const vec4 got = near_cell(near_.size.x / 2, near_.size.y / 2);
        assert(got.z == two[nearer].z && got.x == two[nearer].x && got.y == two[nearer].y);
    }
    printf("the first and the last block of a picture come back as themselves, the nearer one kept, up to 16384x16384\n");

    at_texel = in_scene;
    static const float ts[] = {.5f, 1 / 3.f, 2 / 3.f, .25f, .75f};
    long checked = 0;
    for (int n = 0; n < 120; n++) {
        const float t = ts[n % 5];
        images = n < 60 ? ivec2(0) : ivec2(W + R(300), H + R(200));
        for (auto &row : scene) for (auto &v : row) v = vec4(3, 1, &row - scene < 30 ? 0 : 1e-3f, 0);
        for (int i = 0; i < 12; i++) {
            const int x = R(W + 40) - 40, y = R(H + 40) - 40;
            rectangle(x, y, x + 3 + R(80), y + 3 + R(80), vec4((float)(R(161) - 80), (float)(R(161) - 80), 2e-3f * (float)(1 + R(200)), 0));
        }
        begin(W, H, t);
        const int cells = cells_.size.x * cells_.size.y;
        static int order[4096]; static uint first[4096];
        for (int turn = 0; turn < 2; turn++) {
            for (int i = 0; i < cells; i++) order[i] = i;
            for (int i = cells - 1; i > 0; i--) { const int k = R(i + 1), o = order[i]; order[i] = order[k], order[k] = o; }
            memset(cells_.v, 0, (size_t)cells * 4);
            for (int i = 0; i < cells; i++) carry_cell(order[i] % cells_.size.x, order[i] / cells_.size.x);
            if (!turn) memcpy(first, cells_.v, (size_t)cells * 4);
        }
        assert(!memcmp(first, cells_.v, (size_t)cells * 4));
        // the same worked out from the other side: for every place, the nearest of what comes to the cells around it
        for (int cy = 0; cy * 8 < H; cy++) for (int cx = 0; cx * 8 < W; cx++) {
            float z = 0;
            const ivec2 last = (ivec2(W, H) + 7) / 8 - 1;
            for (int by = 0; by * 4 < H; by++) for (int bx = 0; bx * 4 < W; bx++) {
                int qx = -1, qy = 0;
                for (int i = 0; i < 16; i++) {
                    const int x = least(bx * 4 + i % 4, W - 1), y = least(by * 4 + i / 4, H - 1);
                    if (scene[y][x].z > (qx < 0 ? 0 : scene[qy][qx].z)) qx = x, qy = y;
                }
                if (qx < 0) continue;
                const vec4 v = scene[qy][qx];
                const int x = (int)floorf(((float)qx + .5f - (1 - t) * v.x) / 8), y = (int)floorf(((float)qy + .5f - (1 - t) * v.y) / 8);
                const bool left = bx == 0, right = bx * 4 + 4 >= W, up = by == 0, down = by * 4 + 4 >= H;
                const int x0 = left ? 0 : x, x1 = right ? last.x : x, y0 = up ? 0 : y, y1 = down ? last.y : y;
                if (most_of(x0, 0) <= cx + 1 && least(x1, last.x) >= cx - 1 && most_of(y0, 0) <= cy + 1 && least(y1, last.y) >= cy - 1 &&
                    x0 <= last.x && x1 >= 0 && y0 <= last.y && y1 >= 0) z = fmaxf(z, v.z);
            }
            const vec4 got = near_cell(cx, cy);
            assert(got.z <= z && got.z * 1.0055f >= z);  // (a step of the key: 1/128 of a doubling)
            checked++;
        }
    }
    printf("carried in any order the cells are the same, and %ld places have the nearest around them, from the picture's edge on too\n", checked);

    // the camera turned so fast that the corner's block goes to the other end: what it fills has a limit, and is next to where it goes to
    images = ivec2(0), begin(3840, 2160, .25f), two[0] = vec4(-4900, -2700, .5f, 0), two[1] = vec4(0.f), at_texel = two_things, writes = 0;
    carry_cell(0, 0);
    assert(writes == (FAR + 1) * (FAR + 1));
    const ivec2 to = ivec2((int)(.75f * 4900 / 8), (int)(.75f * 2700 / 8));
    assert(cells_.v[to.y * cells_.size.x + to.x] && cells_.v[(to.y - FAR) * cells_.size.x + to.x - FAR] && !cells_.v[0]);
    printf("a block fills %ld of %d cells at most\nok\n", writes, cells_.size.x * cells_.size.y);
    return 0;
}
"""

with tempfile.TemporaryDirectory() as d:
    for name, text in (('framegen', harness), ('images', images), ('carry', carry)):
        src = Path(d) / (name + ('.cpp' if name == 'carry' else '.c'))
        src.write_text(text, encoding='utf-8')
        exe = Path(d) / (name + ('.exe' if os.name == 'nt' else ''))
        subprocess.run(shlex.split(os.environ.get('CC', 'clang')) + ['-O1', '-Wall', *(['-std=gnu++17', '-Wno-unused-function'] if name == 'carry' else ['-std=gnu11']), str(src), '-lm', '-o', str(exe)], check=True)
        subprocess.run([str(exe)], check=True)
print('PASS: room for the display, frame rates, pacing, camera cuts, window images and carried motion of frame generation')
