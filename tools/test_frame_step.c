// Constant game speed (runtime/hle/framepace.c) against simulated frames, as the game's frame clock calls it each frame:
// rt_za_frame_dt (the frame's duration -> the world's step), rt_za_frame_cfg (60 / 30 fps mode), then
// rt_za_frame_step for each of its 11 clock channels. #179 #188:
//  - below 60 fps (the mode flipping frame by frame) channel 0 - the player's - gets the world's ticks (channel 1's):
//    v0.1.20 held one back at every switch into the 30 fps mode and never gave it back (16% slow at ~47 fps);
//  - channel 0's step changes seldom (#237: one / two ticks changing every frame or two left the player stuck after a
//    roll - it goes in runs instead);
//  - cases 9 to 21: any frame rate (fps_target, game 2.0.2) - one step at the cap, even ones below it, hitches, a display's sync,
//    frames that come in a pattern, updates nothing waits for;
//  - game code without the per-channel hook never runs the per-frame mode (1.0.0 / 2.0.0 before the recompile).
// Built by tools/test_frame_step.py; no game data.
#include <assert.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int test_background;
int background_fps(void) { return test_background; }
#include "../runtime/hle/framepace.c"
void rt_fatal_msg(const char *fmt, ...) { (void)fmt; }  // (rt_grow, out of memory)
void rt_fatal_trace(void) { abort(); }
#include "za_sites.h"  // (some of tools/za_patches.py's sites, as the game code gets them)

// ---- the host around it
static uint64_t now_ns = 1000000000ull;
uint64_t plat_now_ns(void) { return now_ns; }
void plat_sleep_until_ns(uint64_t t) { if (t > now_ns) now_ns = t; }
volatile uint64_t g_vsync_count;
bool g_fps60_fell_back;
Settings g_settings;
uint64_t renderer_present_count(void) { return 0; }
int plat_cpu_count(void) { return 8; }
static double gpu_ms = -1, gpu_done;  // (the GPU's time a frame; -1: no GPU timer)
int64_t pace_gpu_ns(void) { return gpu_ms >= 0 ? (int64_t)gpu_done : -1; }
uint64_t renderer_shader_builds(void) { return 0; }
// NVIDIA Reflex (vulkan/reflex.c) on: the cap's wait is made at the frame clock instead of in the present (objects.c)
static bool reflex;
void za_pace_wait(void);
bool vk_rfx_on(void) { return reflex; }
static uint64_t fg_period;  // frame generation on: the least time between two frames (vulkan/fg_present.c; 0: off)
uint64_t vk_fg_period(void) { return fg_period; }
bool vk_rfx_new_frame(void) { return true; }
void vk_rfx_frame_start(bool paced) { (void)paced; }
uint64_t vk_rfx_tick(void) { return 1; }
bool vk_alag_on(void) { return false; }
void vk_alag_frame_start(uint64_t id) { (void)id; }
void present_pace_early(void) { za_pace_wait(); }
void menu_notice(const char *text, int seconds) { (void)text; (void)seconds; }
bool settings_ui_portuguese(void) { return false; }
bool ui_zh_ready(void) { return false; }
const char *ui_zh(const char *en) { return en; }
// (the clock set function's override: no guest here - cases 1-3 run channel 0 in runs, case 4 drives ch0_duration)
Cpu *kernel_current_cpu(void) { return NULL; }
GuestFn dispatch_lookup(uint64_t addr) { (void)addr; return NULL; }
void hle_override(uint64_t guest_addr, HostFn fn, const char *name) { (void)guest_addr; (void)fn; (void)name; }
void guest_call(Cpu *c, uint64_t addr) { (void)c; (void)addr; }
uint8_t g_main_build_id[8];  // (the smooth-animation policies: not 2.0.2 here, never installed)
int g_nmodules;
Module g_modules[6];

static int frames_30;  // (frames run in the game's 30 fps mode)
// One game frame of ms milliseconds: the frame clock's three calls; ticks[] += what each channel was handed (+1: a
// channel's step n is n + 1 ticks). hook: the game code has the per-channel call (FRAME_STEP).
static int ch0_changes;  // (frames where channel 0's step differs from the frame before)
static void frame(double ms, bool hook, uint64_t ticks[11]) {
    static uint32_t prev_ch0;
    now_ns += (uint64_t)(ms * 1e6);
    g_vsync_count += (uint64_t)(ms / 16.6667 + 0.5);
    rt_za_frame_dt(16666667);
    int32_t mode = rt_za_frame_cfg(1);  // (the game's configured 30 fps mode: 1)
    bool in30 = mode == 1;
    frames_30 += in30;
    for (uint32_t ch = 0; ch < 11; ch++) {
        uint32_t game_step = in30 ? 1 : 0;  // (what the game itself hands a channel in that mode)
        uint32_t s = hook ? rt_za_frame_step(game_step, ch) : game_step;
        ticks[ch] += s + 1;
        if (ch == 0) ch0_changes += s != prev_ch0, prev_ch0 = s;
    }
}

// One frame with fps_target (the REAL_RATE code sites): work ms of the PC's time, the wait for its turn, the game's update
static int rate_changes, rate_min, rate_max;  // (frames whose step isn't the one before's; the lowest / highest rate)
static double world_ns;                       // (the time the game's world moved on)
static uint64_t rate_ticks;
static uint64_t gpu_free;                     // (when the GPU is done with the frames so far)
static void rate_frame(double work) {
    static uint64_t prev;
    now_ns += (uint64_t)(work * 1e6);
    if (gpu_ms > 0) {  // (the game waits for the GPU to finish the frame before, as nvnWindowAcquireTexture)
        if (gpu_free > now_ns) now_ns = gpu_free;
        gpu_free = now_ns + (uint64_t)(gpu_ms * 1e6), gpu_done += gpu_ms * 1e6;
    }
    if (!reflex) za_pace_wait();
    rt_za_frame_dt(16666667);
    int32_t mode = rt_za_frame_cfg(1);
    assert(rt_za_frame_step((uint32_t)mode, 0) == 0 && rt_za_frame_step((uint32_t)mode, 1) == 0);
    uint64_t d = rt_za_period(16666667);
    assert(mode == (d > 33000000ull));  // (the game's 30 fps mode at 30 fps only)
    uint64_t by_class = rt_za_action_clock(d);
    assert(by_class == (d <= 33000000ull ? 16666667 : d > 33333334 && d < 33800000 ? 33333334 : d));
    if (prev && d != prev) rate_changes++;
    prev = d;
    int fps = (int)rt_za_rate_u(1);
    if (!rate_min || fps < rate_min) rate_min = fps;
    if (fps > rate_max) rate_max = fps;
    world_ns += (double)d, rate_ticks += rt_za_rate_u(0);
}
static void rate_start(int fps) {  // (the code sites are known from the first update on)
    g_settings.fps_target = fps == 30 || fps == 60 ? 0 : fps, g_settings.fps60 = fps > 30;
    rt_za_action_clock(16666667);
    for (int i = 0; i < 30; i++) rate_frame(1);
    rate_changes = rate_min = rate_max = 0, world_ns = 0, rate_ticks = 0;
}

int main(int argc, char **argv) {
    reflex = getenv("TEST_REFLEX") != NULL;
    int which = argc > 1 ? atoi(argv[1]) : 1;
    if (which < 9) setenv("LARECOMP_FPS", "60", 1);
    g_settings.frame_dt = true, g_settings.fps60 = true, g_settings.fps60_lock = true;
    uint64_t t[11] = {0};
    if (which == 1) {  // ~45 fps for 3000 frames with the hook: the mode flips, channel 0 keeps the world's pace
        for (int i = 0; i < 3000; i++) frame(22.2, true, t);
        double drift = (double)t[0] / (double)t[1], tps = (double)t[1] / 66.6;  // (3000 x 22.2 ms of game time)
        printf("hook, ~45 fps: %d of 3000 frames in the 30 fps mode; ticks channel 0 %llu, channel 1 %llu (%.3f); "
               "channel 0's step changed on %d frames; world %.1f ticks/s\n", frames_30, (unsigned long long)t[0],
               (unsigned long long)t[1], drift, ch0_changes, tps);
        assert(frames_30 > 300);               // (the per-frame mode ran)
        assert(drift > 0.97 && drift < 1.03);  // (v0.1.20's rule: ~0.84)
        assert(ch0_changes < 3000 / 6);        // (runs: every frame or two got the player stuck after a roll, #237)
        assert(tps > 55 && tps < 65);          // (the world at full speed)
    } else if (which == 2) {  // game code without the hook: the per-frame mode never runs
        for (int i = 0; i < 600; i++) frame(22.2, false, t);
        printf("no hook, ~45 fps: %d of 600 frames in the 30 fps mode\n", frames_30);
        assert(frames_30 <= 2);  // (the first frames, before the hook's absence is known)
    } else if (which == 4 || which == 5) {  // channel 0's smooth duration (#224): ~33 fps / 60 fps (=6, smooth always)
        g_ch_set_hooked = true;  // (as if the set function had been recognised)
        if (which == 5) setenv("LARECOMP_DYN_CH0", "6", 1);  // (by default 60 fps goes in runs: one tick, the same)
        double ms = which == 4 ? 30.0 : 16.6667, sum = 0, world = 0, prev = 0, jump = 0;
        int n = which == 4 ? 3000 : 600, exact = 0;
        for (int i = 0; i < n; i++) {
            frame(ms, true, t);
            assert(g_ch0_smooth || i < 200);  // (=7: smooth once the average says below ~40 fps)
            if (!g_ch0_smooth) continue;      // (not yet: the frames before don't count)
            double d = (double)ch0_duration(g_ch0_world);
            sum += d, world += g_ch0_world * 16666667.0;
            if (i > 230 && fabs(d - prev) > jump) jump = fabs(d - prev);  // (after the switch to smooth: =7)
            exact += d == 16666667.0;
            prev = d;
        }
        printf("smooth channel 0, %.1f ms frames: %.3f s (world %.3f s), largest change between frames %.2f ms, "
               "%d of %d frames exactly one tick\n", ms, sum / 1e9, world / 1e9, jump / 1e6, exact, n);
        assert(fabs(sum - world) < 0.1e9);  // (the world's time, within what is still owed)
        if (which == 4) assert(jump < 0.5 * 16666667.0);  // (never a whole tick from one frame to the next)
        else assert(exact == n);  // (60 fps: the game's own 16,666,667 ns every frame, as before)
    } else if (which == 3) {  // 60 fps: nothing changes - one tick a frame everywhere, never the 30 fps mode
        for (int i = 0; i < 600; i++) frame(16.6667, true, t);
        printf("hook, 60 fps: %d frames in the 30 fps mode; ticks channel 0 %llu, channel 1 %llu\n", frames_30,
               (unsigned long long)t[0], (unsigned long long)t[1]);
        assert(frames_30 <= 5 && t[0] == t[1]);
    } else if (which == 6) {  // below 30 fps (#222): never more than two ticks a frame - a dash passed through its target
        setenv("LARECOMP_FPS", "30", 1);
        g_settings.fps60 = false;
        uint64_t most = 0;
        for (int i = 0; i < 600; i++) {
            now_ns += i % 50 == 49 ? 300000000ull : 0;  // (now and then a stall, as on a laptop paging memory)
            uint64_t before[11];
            memcpy(before, t, sizeof before);
            frame(i % 2 ? 50.0 : 40.9, true, t);  // (~22 fps: steps 1 and 2 by turns before the cap)
            for (int ch = 0; ch < 11; ch++) if (t[ch] - before[ch] > most) most = t[ch] - before[ch];
        }
        printf("hook, ~22 fps in the 30 fps mode: at most %llu ticks a frame on any channel\n", (unsigned long long)most);
        assert(most == 2);  // (the game's own 30 fps frame; v0.1.24's catch-up handed up to 5)
    } else if (which == 7) {  // ~50 fps (#309): channel 0 in whole ticks, in runs - a ladder's top is never missed
        g_ch_set_hooked = true;
        int smooth = 0;
        for (int i = 0; i < 3000; i++) frame(20.0, true, t), smooth += g_ch0_smooth;
        double drift = (double)t[0] / (double)t[1];
        printf("hook, ~50 fps: %d of 3000 frames smooth; ticks channel 0 %llu, channel 1 %llu (%.3f); channel 0's step "
               "changed on %d frames\n", smooth, (unsigned long long)t[0], (unsigned long long)t[1], drift, ch0_changes);
        assert(smooth == 0);                   // (v0.1.24: every frame - stuck at the top of a ladder)
        assert(drift > 0.97 && drift < 1.03);  // (the world's pace)
        assert(ch0_changes < 3000 / 6);        // (runs, #237)
    } else if (which == 8) {  // uneven pacing around 60 fps (#368): the world's ticks follow the clock, not the frames
        // the step alone (rt_za_frame_dt: n + 1 ticks a call), counting the first call (nothing owed yet: one tick)
        static const uint64_t uneven[] = {10000000, 10000000, 30000001};  // (three ticks of time in three frames)
        static const char *name[] = {"steady 60 fps", "10 / 10 / 30 ms", "jitter +-6 ms around 60 fps"};
        uint64_t seed = 368;  // (an LCG of its own: Windows' rand() stops at 32767)
        for (int k = 0; k < 3; k++) {
            g_settings.frame_dt = false, rt_za_frame_dt(16666667), g_settings.frame_dt = true;  // (off and on: afresh)
            uint64_t ticks = 0, elapsed = 0;
            rt_za_frame_dt(16666667), ticks += za_step_n + 1;
            for (int i = 0; i < 600; i++) {
                seed = seed * 6364136223846793005ull + 1442695040888963407ull;
                uint64_t d = k == 0 ? 16666667 : k == 1 ? uneven[i % 3] : 10666667 + (seed >> 33) % 12000001;
                now_ns += d, elapsed += d;
                rt_za_frame_dt(16666667), ticks += za_step_n + 1;
            }
            double want = (double)elapsed / 16666667.0 + 1;
            printf("%s: %llu ticks for %.1f ticks of time (+1, the first call)\n", name[k], (unsigned long long)ticks,
                   want - 1);
            assert(fabs((double)ticks - want) <= 2);  // (before #368: 801 for 10 / 10 / 30 ms - a third too fast)
        }
    } else if (which == 24) {  // in the background (F1 > Background limit): 30 fps at the game's speed, 5 fps at a sixth of it
        static const int caps[] = {40, 60, 120, 1000};
        for (int c = 0; c < 4; c++)
            for (int fps = 30; fps > 0; fps -= 25) {
                rate_start(caps[c]);
                test_background = fps;
                for (int i = 0; i < 300; i++) rate_frame(1000.0 / fps);
                world_ns = 0;
                for (int i = 0; i < 300; i++) rate_frame(1000.0 / fps);
                double speed = world_ns / (300e9 / fps);
                test_background = 0;
                printf("cap %d, %d fps in the background: %.3f of the speed\n", caps[c], fps, speed);
                assert(fps == 30 ? speed > 0.96 && speed < 1.01 : speed > 0.16 && speed < 0.17);
            }
    } else if (which == 9) {  // every rate a PC holds: one step all along, the world and the action ticks on the clock
        static const int caps[] = {30, 40, 45, 50, 60, 72, 75, 90, 100, 120, 144, 165, 240, 400};
        for (size_t k = 0; k < sizeof caps / sizeof caps[0]; k++) {
            rate_start(caps[k]);
            uint64_t t0 = now_ns;
            for (int i = 0; i < caps[k] * 60; i++) rate_frame(i % 7 ? 2 : caps[k] > 240 ? 3 : 4);
            double real = (double)(now_ns - t0);
            printf("%d fps: %d step changes, world %.4f, ticks %.4f of real time\n", caps[k], rate_changes, world_ns / real,
                   (double)rate_ticks * 16666667 / real);
            assert(!rate_changes && rate_min == caps[k] && rate_max == caps[k]);
            assert(fabs(world_ns / real - 1) < 1e-3 && fabs((double)rate_ticks * 16666667 / real - 1) < 1e-3);
        }
        rate_start(60), assert(rt_za_period(1) == 16666667 && rt_za_rate_u(0) == 1 && !rt_za_rate_u(2) && rt_za_rate_f(1) == .5f);
        rate_start(30), assert(rt_za_period(1) == 33333334 && rt_za_rate_u(0) == 2 && !rt_za_rate_u(2) && rt_za_rate_f(1) == 1.f);
    } else if (which == 22) {  // frame generation's limit below the chosen rate: that rate, turned on and off as it runs too
        // (a 165 Hz display at 2x, 3x and 4x, not waited for and waited for; 119.88 Hz at 2x; 59.94 Hz at 2x, waited for:
        // a little below 30, at normal speed and still in the game's 30 fps class, see rate_frame)
        static const struct { int cap; double most; } c[] = {{1000, 78.72}, {1000, 82.5}, {120, 52.48}, {120, 55}, {60, 39.36}, {1000, 41.25},
                                                              {60, 30}, {60, 59.94}, {60, 78.72}, {80, 82.5}, {30, 41.25}, {60, 29.97}};
        for (size_t k = 0; k < sizeof c / sizeof c[0]; k++) {
            const uint64_t most = (uint64_t)ceil(1e9 / c[k].most), own = (1000000000ull + (uint64_t)c[k].cap - 1) / (uint64_t)c[k].cap;
            fg_period = 0, rate_start(c[k].cap);
            for (int i = 0; i < 600; i++) rate_frame(2);
            uint64_t t0 = now_ns;
            world_ns = 0;
            for (int j = 0; j < 6; j++) {
                fg_period = j % 2 ? 0 : most;
                for (int i = 0; i < 600; i++) rate_frame(2);
            }
            double speed = world_ns / (double)(now_ns - t0);
            fg_period = most;
            for (int i = 0; i < 600; i++) rate_frame(2);
            rate_changes = 0, t0 = now_ns, world_ns = 0;
            for (int i = 0; i < 6000; i++) rate_frame(2);
            double fps = 6000 / ((double)(now_ns - t0) / 1e9), held = world_ns / (double)(now_ns - t0);
            printf("cap %d, frame generation at most %.2f: %.2f fps, %d step changes, world %.4f, %.4f while it goes on and off\n",
                   c[k].cap, c[k].most, fps, rate_changes, held, speed);
            assert(fabs(fps - 1e9 / (double)(own > most ? own : most)) < 0.01 && !rate_changes);
            assert(fabs(held - 1) < 1e-3 && fabs(speed - 1) < 2e-3);
        }
        fg_period = 0;
    } else if (which == 23) {  // is it a version with only its own two rates (frame generation asks): known before the clocks run
        static const uint8_t v202[8] = {0xB1, 0xF1, 0x2F, 0xD9, 0x19, 0xEA, 0xE8, 0x6A};
        g_settings.fps60 = true;
        assert(za_fps_fixed() == 0);                  // (no game chosen yet)
        g_main_build_id[0] = 1;
        assert(za_fps_fixed() == 60);                 // (another version)
        memcpy(g_main_build_id, v202, 8);
        assert(za_fps_fixed() == 0);
        for (int i = 0; i < 200; i++) rt_za_frame_step(0, 0);
        assert(za_fps_fixed() == 60);                 // (2.0.2 translated before it had the sites: they never run)
        rt_za_action_clock(16666667);
        assert(za_fps_fixed() == 0);
        printf("a version with only its own two rates is known as one from the start\n");
    } else if (which == 10) {  // fewer frames than the cap: the frames' own time, normal speed, no jumps
        static const struct { int cap; double ms, jitter; } c[] = {{240, 6.3, .4}, {165, 7.5, 1}, {60, 20, 2}, {120, 25, 3},
                                                                   {60, 10, 4}, {240, 3, 1}, {144, 7, .3}, {40, 31, 1}, {60, 16.9, .5}, {30, 20, 3},
                                                                   {1000, 2.2, .1}, {1000, 3.4, .5}, {1000, 6, .5}, {1000, 13, 1}, {1000, 25, 3}};
        for (size_t k = 0; k < sizeof c / sizeof c[0]; k++) {
            rate_start(c[k].cap);
            double jump = 0, prev = 0, p = 1000. / c[k].cap;
            int exact = 0, n = 0;
            for (int i = 0; i < 200; i++) rate_frame(c[k].ms);
            uint64_t t0 = now_ns; world_ns = 0;
            for (; now_ns - t0 < 60000000000ull; n++) {
                uint64_t w0 = (uint64_t)world_ns;
                rate_frame(c[k].ms + c[k].jitter * (((n * 7919) % 201) / 100. - 1) + (n % 700 == 699 ? 45 : 0));
                double s = (world_ns - (double)w0) / 1e6;
                if (prev && fabs(s - prev) > jump) jump = fabs(s - prev);
                prev = s, exact += fabs(s - p) < 1e-4;
            }
            double speed = world_ns / (double)(now_ns - t0);
            printf("cap %d, %.1f +-%.1f ms of work, a 45 ms hitch every 700 frames: world %.4f, largest step change %.2f ms, the cap's own step on %d%% of frames\n",
                   c[k].cap, c[k].ms, c[k].jitter, speed, jump, exact * 100 / n);
            fflush(stdout);
            assert(speed > 0.985 && speed < 1.005);
            assert(jump < c[k].ms * .1);
            if (c[k].ms + c[k].jitter < p * .9) assert(exact == n);
        }
        rate_start(120);  // (a busy stretch and back: how soon the cap is there again)
        for (int i = 0; i < 1000; i++) rate_frame(4);
        for (int i = 0; i < 40; i++) rate_frame(20);
        int back = 0; uint64_t t1 = now_ns;
        for (; back < 5000; back++) { double w0 = world_ns; rate_frame(4); if (fabs((world_ns - w0) / 1e6 - 1000. / 120) < 1e-4) break; }
        printf("120 fps, 0.8 s at 20 ms, then light again: the cap's step after %.2f s\n", (double)(now_ns - t1) / 1e9);
        assert(now_ns - t1 < 1500000000ull);
    } else if (which == 11) {  // hitches (60 ms every 5 s, 300 ms every 30 s) on a PC that holds the rate: the step stays
        rate_start(120);
        for (int i = 0; i < 120 * 120; i++) rate_frame(i % 3600 == 3599 ? 300 : i % 600 == 599 ? 60 : 5);
        printf("120 fps with hitches: %d step changes\n", rate_changes);
        assert(!rate_changes);
    } else if (which == 12) {  // a heavy place for 20 s, then a light one: normal speed all along, and at the cap again at once
        rate_start(120);
        uint64_t t0 = now_ns;
        for (double end = (double)now_ns + 20e9; (double)now_ns < end;) rate_frame(12);
        int low = (int)rt_za_rate_u(1);
        uint64_t t1 = now_ns;
        while (now_ns - t1 < 20000000000ull && rt_za_rate_u(1) < 120) rate_frame(5);
        double back = (double)(now_ns - t1) / 1e9;
        while (now_ns - t1 < 20000000000ull) rate_frame(5);
        printf("120 fps, 12 ms a frame for 20 s: %d fps, then 120 again after %.2f s, world %.4f\n", low, back, world_ns / (double)(now_ns - t0));
        assert(low == 83 && back < 1.5 && fabs(world_ns / (double)(now_ns - t0) - 1) < 2e-3);
    } else if (which == 13) {  // below 30 fps: the game's 30 fps step, slower, as on the console
        rate_start(60);
        for (double end = (double)now_ns + 10e9; (double)now_ns < end;) rate_frame(50);
        uint64_t t0 = now_ns;
        world_ns = 0;
        for (int i = 0; i < 600; i++) rate_frame(50);
        printf("20 fps: a step of %d fps, world %.3f\n", (int)rt_za_rate_u(1), world_ns / (double)(now_ns - t0));
        assert(rt_za_rate_u(1) == 30 && fabs(world_ns / (double)(now_ns - t0) - 32.9 / 50) < 0.01);
    } else if (which == 14) {  // V-Sync On: never above the display's rate; a display a little slower than its name
        g_display_mhz = 59940;
        rate_start(1000);
        assert(rt_za_rate_u(1) == 60);
        uint64_t vblank = now_ns;
        for (int i = 0; i < 60 * 600; i++) {  // (each frame shown at the display's next refresh: the PC waits there)
            vblank += 16683350;
            rate_frame(4);
            if (now_ns < vblank) now_ns = vblank;
        }
        printf("uncapped, synced to a 59.94 Hz display: %d to %d fps in 10 min\n", rate_min, rate_max);
        assert(rate_min == 60 && rate_max == 60);
    } else if (which == 16) {  // the GPU is what limits it: the same
        static const struct { int cap; double gpu; } c[] = {{120, 14}, {60, 20}, {240, 8}, {1000, 5}};
        for (size_t k = 0; k < sizeof c / sizeof c[0]; k++) {
            gpu_ms = c[k].gpu;
            rate_start(c[k].cap);
            for (int i = 0; i < 200; i++) rate_frame(4);
            uint64_t t0 = now_ns;
            world_ns = 0, rate_min = rate_max = 0;
            while (now_ns - t0 < 60000000000ull) rate_frame(4);
            printf("cap %d, GPU %.0f ms: %d to %d fps, world %.4f\n", c[k].cap, c[k].gpu, rate_min, rate_max, world_ns / (double)(now_ns - t0));
            assert(fabs(world_ns / (double)(now_ns - t0) - 1) < 1e-3 && rate_min >= (int)(1000 / c[k].gpu) - 1 && rate_max <= (int)(1000 / c[k].gpu) + 1);
        }
    } else if (which == 17) {  // frames in a pattern, whose usual length isn't their mean: normal speed all the same, even steps
        static const struct { int cap, hz; double ms[12]; int n; } c[] = {
            {60, 60, {17.5}, 1}, {60, 60, {20}, 1}, {60, 60, {24}, 1}, {60, 60, {28}, 1}, {1000, 120, {11}, 1}, {1000, 144, {8}, 1},
            {1000, 144, {10}, 1}, {1000, 144, {11}, 1}, {1000, 165, {6.3}, 1}, {1000, 240, {6}, 1},  // (a display that waits for its refresh)
            {1000, 0, {5, 5, 5, 20}, 4}, {1000, 0, {12, 12, 4}, 3}, {1000, 0, {7, 7, 14}, 3}, {1000, 0, {5, 5, 5, 5, 5, 5, 5, 5, 5, 40}, 10}};
        for (size_t k = 0; k < sizeof c / sizeof c[0]; k++) {
            g_display_mhz = (uint32_t)c[k].hz * 1000;
            rate_start(c[k].cap);
            double ready = (double)now_ns, refresh = c[k].hz ? 1e9 / c[k].hz : 0, lo = 1e9, hi = 0;
            uint64_t t0 = 0;
            int n = 0;
            for (int i = 0; !t0 || now_ns - t0 < 60000000000ull; i++) {
                double ms = c[k].ms[i % c[k].n];
                if (refresh) {  // (images are made ahead, two at most, and each waits for a refresh)
                    ready = fmax(ready, (double)now_ns - 2 * refresh) + ms * 1e6;
                    double shown = ceil(ready / refresh) * refresh;
                    if (shown > (double)now_ns) now_ns = (uint64_t)shown;
                    ms = 0;
                }
                if (i == 3000) t0 = now_ns, world_ns = 0;
                double w0 = world_ns;
                rate_frame(ms);
                double step = (world_ns - w0) / 1e6;
                if (t0) lo = fmin(lo, step), hi = fmax(hi, step), n++;
            }
            double real = (double)(now_ns - t0), mean = real / n / 1e6;
            printf("%d Hz display, cap %d, %.1f ms%s: %.1f fps, world %.4f, steps %.2f to %.2f ms\n", c[k].hz, c[k].cap, c[k].ms[0],
                   c[k].n > 1 ? " ..." : "", 1000 / mean, world_ns / real, lo, hi);
            assert(fabs(world_ns / real - 1) < 5e-3 && lo > mean * .85 && hi < mean * 1.15);
        }
    } else if (which == 18) {  // updates that nothing holds back (no picture shown): the world stays with the clock
        rate_start(60);
        uint64_t t0 = now_ns;
        world_ns = 0;
        for (int i = 0; i < 6000; i++) now_ns += 8333333, rt_za_frame_dt(16666667), world_ns += (double)rt_za_period(16666667);
        printf("60 fps cap, 120 updates a second: world %.4f\n", world_ns / (double)(now_ns - t0));
        assert(fabs(world_ns / (double)(now_ns - t0) - 1) < 1e-2);
    } else if (which == 15) {  // a number counted up in 30 fps frames ends on its last one exactly, after the same time
        static const int caps[] = {30, 45, 60, 144, 240};
        for (size_t k = 0; k < sizeof caps / sizeof caps[0]; k++) {
            rate_start(caps[k]);
            float at = 0, end = 20;
            uint32_t a, e;
            int n = 0;
            memcpy(&e, &end, 4);
            while (at < end) memcpy(&a, &at, 4), a = rt_za_count(a, e), memcpy(&at, &a, 4), n++;
            printf("%d fps: 20 frames of 30 fps in %.3f s\n", caps[k], (double)n / caps[k]);
            assert(at == end && fabs((double)n / caps[k] - 20 / 30.) < 1.01 / caps[k]);
        }
    } else if (which == 19) {  // a glide's length is the same at every rate, its speed even, with a byte to count in
        static const struct { int cap; double ms[3]; int n; } c[] = {{30, {1}, 1}, {60, {1}, 1}, {45, {1}, 1}, {144, {1}, 1}, {300, {1}, 1},
            {1000, {.2}, 1}, {1000, {3.3}, 1}, {1000, {7}, 1}, {1000, {12, 12, 4}, 3}, {1000, {21}, 1}};
        for (size_t k = 0; k < sizeof c / sizeof c[0]; k++) {
            for (uint32_t length = 30; length <= 240; length *= 2) {  // (updates of the 60 fps class)
                rate_start(c[k].cap);
                for (int i = 0; i < 2000; i++) rate_frame(c[k].ms[i % c[k].n]);
                uint32_t left = length;
                double x = 0, t0 = world_ns, worst = 0;
                while (left) {
                    double w = world_ns;
                    rate_frame(c[k].ms[0]);
                    float n = rt_za_glide(left);
                    if (c[k].cap == 60) assert(n == (float)left);  // (the game's own numbers)
                    if (c[k].cap == 30) assert(n == (float)left / 2);
                    double was = x;
                    x += (1 - x) / n;
                    left = rt_za_glide_left(left);
                    double even = (world_ns - w) / (length * 1e9 / 60);  // (this update's share of the whole way)
                    if (left) worst = fmax(worst, fabs((x - was) / even - 1));
                }
                double s = (world_ns - t0) / 1e9;
                if (length == 30 || length == 240) printf("%d fps cap, %.1f ms: a %.2f s glide in %.3f s, speed within %.1f%%\n", c[k].cap, c[k].ms[0], length / 60., s, worst * 100);
                assert(x == 1 && s > length / 60. - 1.01 / 60 && s < length / 60. + 1.01 / 30 && worst < .04);
            }
        }
        rate_start(144);  // (paused it goes on, as in the game, at the same speed)
        for (int i = 0; i < 300; i++) rate_frame(1);
        int n = 0;
        for (uint32_t left = 30; left && n < 1000; n++) rt_za_action_clock(0), assert(rt_za_rate_u(0) == 0), left = rt_za_glide_left(left);
        printf("paused at 144 fps: a 0.50 s glide in %.3f s\n", n / 144.);
        assert(abs(n - 72) <= 3);
        // A landing's check: after 6 ticks, with more than 6 passed since, also where the frames get even again meanwhile
        double least = 1e9;
        for (int k = 0; k < 4000; k++) {
            rate_start(60), srand(k);
            for (int i = 0; i < 40; i++) rt_za_action_clock(16666667 + (uint64_t)(16e6 * rand() / RAND_MAX));
            int even = rand() % 6;
            uint32_t at = 0;
            double played = 0;
            for (int i = 0;; i++) {  // (it starts in update 0; the count is looked at before this update's ticks)
                uint64_t d = i < even ? 16666667 + (uint64_t)(16e6 * rand() / RAND_MAX) : 16666667;
                rt_za_action_clock(d);
                if (i && at - rt_za_rate_u(2) + 1 > 6) break;
                if (i) at += rt_za_ticks(0x7300000000, at);
                played += (double)d / 1e6;
            }
            least = fmin(least, played);
        }
        printf("a landing is checked after %.1f ms at least\n", least);
        assert(least > 100);
    } else if (which == 20) {  // a ladder's rungs: 13 ticks each as at 60 fps, up to 14 below it (30 fps, the game's own)
        static const int caps[] = {30, 40, 45, 50, 60, 72, 75, 90, 100, 120, 144, 165, 240, 1000};
        for (size_t k = 0; k < sizeof caps / sizeof caps[0]; k++) {
            for (int loads = 0; loads < 2; loads++) {  // (held; and with a load that jumps up and down all the time)
                rate_start(caps[k]), srand(7);
                for (int i = 0; i < 3000; i++) rate_frame(.2);
                assert(rt_za_period(1) * (uint64_t)caps[k] >= 1000000000ull);  // (never short of a whole number of frames)
                // A rung's clip has its first step in the update that starts it, and none in the one that ends it.
                double work = .2, clip = 0, lo = 1e9, sum = 0;
                uint32_t at = 0;
                for (int rungs = -2; rungs < (loads ? 5000 : 200);) {
                    if (loads && rand() % 40 == 0) work = 4 + 21. * rand() / RAND_MAX;
                    double was = world_ns;
                    rate_frame(work);
                    bool over = rt_za_past(0x7001000, at, 12, true);
                    if (!loads && rungs > 0 && (caps[k] == 60 || caps[k] == 30)) assert(over == (at >= 12));  // (the game's own rule)
                    at += rt_za_rate_u(0);
                    if (over) {
                        if (++rungs > 0) lo = fmin(lo, clip / 1e6), sum += clip / 1e6;
                        clip = 0, at = 0;
                    }
                    clip += world_ns - was;
                }
                double mean = sum / (loads ? 5000 : 200);
                printf("%d fps%s: a rung in %.1f ms, %.1f at least\n", caps[k], loads ? ", the load jumps" : "", mean, lo);
                // (between the game's own at 60 and 30 fps, and none ends before its clip's sixth frame)
                assert(mean > 1300 / 6. * .99 && mean < 1400 / 6. * 1.01 && (loads || caps[k] < 60 || mean < 1300 / 6. * 1.01));
                assert(lo >= 200);
            }
        }
        // Any steps from 1 to 33 ms, and pauses in which the state isn't updated
        double least = 1e9, played = 0;
        rate_start(1000), srand(5);
        uint32_t at = 0;
        for (int rung = 0; rung < 40000;) {
            if (rand() % 40 == 0) for (int n = 1 + rand() % 3; n; n--) rt_za_action_clock(0);
            uint64_t d = rand() % 3 ? 1000000 : 1000000 + (uint64_t)(32.3e6 * rand() / RAND_MAX);
            rt_za_action_clock(d);
            if (rt_za_past(1, at, 12, true)) {
                if (rung++) least = fmin(least, played);
                at = 0, played = 0;
            } else at += rt_za_rate_u(0);
            played += (double)d / 1e6;
        }
        printf("any steps, with pauses: a rung's clip plays %.1f ms at least\n", least);
        assert(least >= 200);
    } else if (which == 21) {  // action states' own tick counters, counts of updates, and a turn of a tenth an update
        static const int caps[] = {30, 40, 45, 60, 72, 90, 120, 144, 165, 240, 1000};
        const int ends[] = {7, 20, 33};
        for (size_t k = 0; k < sizeof caps / sizeof caps[0]; k++) {
            rate_start(caps[k]), srand(3);
            for (int i = 0; i < 1500; i++) rate_frame(.2);
            struct { uint32_t at; double played; int updates; } s[300] = {0};  // (a state's animation: as a rung's clip in case 20)
            double before = world_ns, early = 0, late = 0, angle = 1;
            uint32_t turns = 0;
            rate_frame(.2);  // (they start in this one)
            for (int j = 0; j < 300; j++) s[j].played = world_ns - before;
            before = world_ns;
            for (int i = 0; i < 6 * caps[k]; i++) {
                double was = world_ns;
                rate_frame(.2);
                turns += rt_za_rate_u(3);
                uint32_t bits = rt_za_ease(.1f);
                float part;
                memcpy(&part, &bits, 4);
                angle *= 1 - part;
                for (int j = 0; j < 300; j++) {
                    int end = ends[j % 3];
                    uint64_t key = 0x7100000000 + (uint64_t)j * 0x90;
                    uint32_t n = rt_za_ticks(key, s[j].at);
                    assert(rt_za_ticks(key, s[j].at) == n && rt_za_ticked(key) == n);
                    s[j].at += n, s[j].updates++;
                    if (s[j].at >= (uint32_t)end || (i < 40 && s[j].at && rand() % 9 == 0)) {
                        if (s[j].at >= (uint32_t)end && i > 80) {
                            double off = s[j].played / 1e6 - end * 1000 / 60.;
                            early = fmin(early, off), late = fmax(late, off);
                            if (caps[k] == 60) assert(s[j].updates == end);  // (the game's own)
                            if (caps[k] == 30) assert(s[j].updates == (end + 1) / 2);
                        }
                        s[j].at = 0, s[j].played = 0, s[j].updates = 0;
                    }
                    s[j].played += world_ns - was;
                }
            }
            double secs = (world_ns - before) / 1e9, whole = caps[k] < 60 ? caps[k] : 60;
            printf("%d fps: a state's end %.2f ms early to %.1f late; %.1f counts and x%.2e of the angle a second\n", caps[k], -early, late,
                   turns / secs, pow(angle, 1 / secs));
            assert(early > -.001 && late < 1000. / caps[k] + .01);
            assert(fabs(turns / secs - whole) < 1 && fabs(log(angle) / secs / log(.9) - whole) < .6);
        }
        uint32_t at = rt_za_ticks(0x7200000000, 0);
        for (int i = 0; i < 50; i++) rt_za_action_clock(0), assert(rt_za_ticks(0x7200000000, at) == 0 && rt_za_ticked(0x7200000000) == 0);  // (paused)
        // As the game code has them: a state's count at +0x60 (0x698d08), what it does on 48 of them (0x698e18), and 3 degrees an
        // update (0x1d8dc44)
        static uint32_t state[32];
        static Cpu cpu;
        cpu.x[20] = (uint64_t)(uintptr_t)state;
        for (size_t k = 0; k <= sizeof caps / sizeof caps[0]; k++) {
            int cap = k < sizeof caps / sizeof caps[0] ? caps[k] : 0, events = 0, states = 0;  // (0: any steps)
            rate_start(cap ? cap : 1000), srand(9), state[0x18] = 0;
            for (int i = 0; cap && i < 1500; i++) rate_frame(.2);
            double before = world_ns, turned = 0;
            for (int i = 0; i < (cap ? 20 * cap : 20000); i++) {
                if (cap) rate_frame(.2);
                else rt_za_action_clock(1000000 + (uint64_t)(32.3e6 * rand() / RAND_MAX));
                site_698d08(&cpu), state[0x18] += (uint32_t)cpu.x[8];
                site_698e18(&cpu), events += (uint32_t)cpu.x[8] == 0x30;
                if (state[0x18] >= 70) assert(events == 1), events = 0, states++, state[0x18] = 0;
                site_1d8dc44(&cpu);
                uint32_t bits = (uint32_t)cpu.v[1];
                float turn;
                memcpy(&turn, &bits, 4);
                turned += turn;
            }
            assert(states > 10);
            if (cap) assert(fabs(turned / ((world_ns - before) / 1e9) / (.05235988 * (cap < 60 ? cap : 60)) - 1) < .02);
        }
    } else if (which == 25) {  // the scripts' steps (scripts.c): each update up to 60 fps, 60 a second above it, none lost
        static const int caps[] = {30, 45, 60, 72, 75, 90, 120, 144, 165, 240, 1000};
        for (size_t k = 0; k < sizeof caps / sizeof caps[0]; k++) {
            for (int loads = 0; loads < 2; loads++) {
                rate_start(caps[k]), srand(5);
                uint64_t from, at, last;
                rt_za_script_step(&from), last = from;
                int steps = 0, n = caps[k] * 20;
                double longest = 0;
                for (int i = 0; i < n; i++) {
                    rate_frame(loads && rand() % 40 == 0 ? 4 + 21. * rand() / RAND_MAX : .2);
                    if (!rt_za_script_step(&at)) continue;
                    steps++, longest = fmax(longest, (double)(at - last) / 1e6), last = at;
                }
                double secs = (double)(at - from) / 1e9, rate = steps / secs;
                printf("%d fps%s: %.2f steps a second, %.1f ms between two at most\n", caps[k], loads ? ", the load jumps" : "", rate, longest);
                if (caps[k] <= 60) assert(steps == n);
                else if (!loads) assert(fabs(rate - 60) < .1 && longest < 1000. / 60 + 1000. / caps[k] + .1);
                else assert(rate > 55 && rate < 60.1);
            }
        }
        rate_start(165);
        int steps = 0;
        uint64_t at;
        for (int i = 0; i < 165; i++) rt_za_action_clock(0), steps += rt_za_script_step(&at);  // (paused: the scripts go on)
        assert(steps >= 59 && steps <= 61);
        pace_mode = 2, g_settings.fps_target = 0, steps = 0;  // (a replay of 165 fps where 60 is chosen: as it was recorded)
        for (int i = 0; i < 165; i++) g_rate_dur = 6060606, rt_za_action_clock(6060606), steps += rt_za_script_step(&at);
        pace_mode = 0;
        assert(steps >= 59 && steps <= 61);
    }
    printf("ok\n");
    return 0;
}
