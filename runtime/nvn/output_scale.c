// Output resolution, shared by the Metal and Vulkan backends (each calls output_scale() once per presented frame).
// Render targets the game sizes for the Switch's 1920x1080 screen are allocated at (sx, sy) times their size; the
// image is then drawn into (vx, vy, vw, vh) of the window. Video tab "Internal resolution" (g_settings.res_mode):
//   Match display  render at the window's own pixel size (default)
//   1x .. 4x       N times the Switch's docked image: 1080 lines x N (wide windows keep their shape: 32:9 at 2x =
//                  7680 x 2160); capped to the GPU's 16384-pixel texture limit. 1x on an integrated GPU: 720 lines,
//                  what the game's own scaler picked there (UHD 770); its scaler is off now (see rt_game_dynres)
//   .75x / .50x / .25x  of Match display (scaled up to the window - with MetalFX on macOS when chosen)
//   Dynamic        Match display, lowered in steps while the GPU can't hold 60 fps and raised again when it can.
//                  The render targets stay allocated at the Match display size (ax, ay) and the frame is drawn into
//                  their top-left part at (sx, sy): no reallocation at a step, so no hitch (each step reallocated
//                  every screen-sized texture before: ~325 ms on an M3 Max, seconds at 4K on Vulkan, issue #100).
// Test overrides: LARECOMP_SCALE=<f> (render height = 1080 x f), LARECOMP_WIDE_TEST=<f> (forced shape),
// LARECOMP_DYN_TEST=<f> (Dynamic pinned at factor f of the allocation: shots at a fixed part), LARECOMP_DYN_START=<f>
// (Dynamic starts at factor f).
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "../settings.h"
#include "output_scale.h"

extern bool g_za_frame_hook;  // (hle/framepace.c) the game is Pokémon Z-A
extern bool am_handheld(void);  // (services/am.c) the mode the game was told
// (runtime/settings.c: weak, tools/test_dynres.c is built without it)
extern bool settings_res_box(double w, double h, int *bw, int *bh) __attribute__((weak));
extern int settings_res_most_lines(void) __attribute__((weak));
extern double vk_taa_top_share(void) __attribute__((weak));  // (vulkan/exec.c: the Upscaling mode's share)

#define MAX_TEX 16384.0

// The game's own dynamic resolution (tools/patches.py GAME_DYNRES_SITE) is off: the resolution is the one chosen here,
// and only our Dynamic changes it. LARECOMP_GAME_DYNRES=1 (test): the game lowers its main pass under GPU load again.
int rt_game_dynres(void) {
    static int on = -1;
    if (on < 0) on = getenv("LARECOMP_GAME_DYNRES") && atoi(getenv("LARECOMP_GAME_DYNRES"));
    return on;
}
// (objects.c: vsyncs per presented frame the game asks for - 2 when Pokémon Z-A runs at 30 fps: its frame budget)
int g_out_present_interval = 1;
double g_out_frame_vsyncs;  // (Pokémon Z-A's fps_target: a frame's 1/60 s, e.g. 0.5 at 120 fps. 0: the interval above)

// Dynamic resolution: a factor on the Match display scale, from the lowest size (F1; Auto: 1/3 of the Match display, but never under 540
// lines, with upscaling the upscalers' Performance) to 1, in steps of 0.1. What it does, in the order in which it decides:
//  1. Another window size, frame limit or setting: what was learnt about the sizes is forgotten.
//  2. Every half second it takes the mean time of a frame, without the spikes (a level streaming in, a shader compiling), and the GPU's
//     work in it: the game's part G, which goes with the size, and the window step's part W (upscaler, SMAA, menu), which doesn't.
//  3. The last step showed whether the GPU's times hold or its clock follows the load, and how much of G is there at any size.
//  4. Too slow: with times that hold, G + W over 87% of the frame's time. Otherwise the frames decide: they are late, and the GPU is the
//     reason (busy for most of the frame, or its work alone longer than the frame may be).
//  5. A smaller size that brought the frames no sooner is taken back: the CPU is the limit, or the rate is out of reach. No steps down for
//     two minutes, then it looks again; with vsync in one step, if no size in between would fit. And late at the lowest size for 30 s, one
//     size larger is looked at: the GPU may no longer be the reason.
//  6. Even the lowest size is too slow and the frames wait for the display: it holds 30 fps (or 20), with the size that fits those, and
//     looks for the full rate again now and then.
//  7. Down after 3 slow half seconds of the last 4, or 2 in a row with late frames: at once to the size predicted to fit, by 0.3 at most.
//  8. Up one step after 5 s in which it was predicted to fit with room; where the frames decide, after 2.5 s on time, as a trial. One that
//     makes ten frames late ends at once.
//  9. A size that was too much waits 30 s, and twice as long each time it fails again, up to four minutes. Steps up
//     undone one after the other make that wait longer too, whatever their size: a calm picture goes before the last bit of sharpness.
// tools/test_dynres.py has a case for each of these, with a simulated GPU.
//
// Why the frames decide until the GPU's times are known to hold: many GPUs lower their clock until they are 85 to 90% busy when the frames
// are limited, so a light frame takes as long as a heavy one (Steam Deck, limit 45: 19.3 ms of 22.2 at 1100 of 1600 MHz with every frame
// on time; the resolution went to 540 lines for nothing). It shows in what a step does to the time (dyn_learn), not in the PC's name.
// With vsync, frames come after whole refreshes: 18 ms of work at 60 Hz wait for the next one, so 33 ms look half idle, and a smaller size
// shows no gain until the work fits in one refresh less.
//
// The target is the frame limit, and with "Uncapped" the display's refresh rate (nvn/objects.c); with frame generation the frames the game
// itself makes. The numbers above are those of 60 fps. Without the GPU's times (Metal's command buffers, Vulkan's timestamps) the frame
// times decide alone.
// LARECOMP_DYN_NO_GPU=1: ignore the GPU's times. LARECOMP_DYN_FRAMES=1 / 0: the frames decide on any GPU / on none.
// LARECOMP_LOG_DYNRES=1: every decision in the log. LARECOMP_SPIKE_MS (pace.c): CPU-side spikes.
#define DYN_N 30            // frames per decision at least, and half a second of them (at a high rate: up to DYN_MOST)
#define DYN_MOST 256
#define DYN_FLOOR_LINES 540.0     // the floor: at least this many render lines...
#define DYN_FLOOR_SHARE (1.0 / 3)  // ... and at least this share of the Match display's
#define DYN_UP_FLOOR_SHARE 0.5     // ... with upscaling: the upscalers' Performance, the smallest F1 offers for all of them
#define DYN_STEP 0.1        // the factor's grid (the floor below its first step)
#define DYN_BUSY 0.87       // the GPU's work per frame (G + W), as a share of the frame's time: 14.5 ms at 60 fps
#define DYN_RAISE_FIT 0.9   // a hold's raise: predicted G + W under this share of the budget
#define DYN_LOADS 30        // the last decisions whose heaviest load a raise must fit too (15 s)
#define DYN_UP_FIT 0.8      // a raise / a step down's target (not held): predicted G / this + W within the budget
#define DYN_DOWN_VOTES 3    // slow decisions out of the last 4 (2 s) before a step down
#define DYN_DOWN_FAST 2     // ... in a row when the frames come late (1 s)
#define DYN_UP_VOTES 10     // decisions in a row with the next step predicted to fit before a raise (5 s)
#define DYN_TRIAL_VOTES 5   // ... on time, where the frames decide, before a step up is tried (2.5 s)
#define DYN_LATE 1.04       // frames this much over the target are late
#define DYN_SLOWER 1.02     // a try: frames this much longer than before it are slower
#define DYN_WHY 0.85        // late frames: the GPU is the reason when it is busy for more of them
#define DYN_FULL 0.95       // ... and has nothing left at this share: what doesn't fit then, no size in between does either
#define DYN_FAIL_WAIT 30.0  // s before a size that was too much is tried again (doubles, up to DYN_FAIL_MOST); late at the lowest size: before
                            // a larger one is looked at
#define DYN_FAIL_MOST 240.0
#define DYN_FAIL_KEEP 180.0 // ... s after that wait in which it still counts as the same failure
#define DYN_SEE_WAIT 60.0   // times that hold: s without a change before a size that wouldn't fit by them is tried all the same (doubles, up to 960)
#define DYN_VAIN_WAIT 120.0 // s without steps down after one that gained nothing, unless the frames change a lot or the GPU gets busier
#define DYN_MAX_DOWN 0.3    // the most a step down lowers the factor at once
#define DYN_HOLD_UP_FIT 0.8 // a hold steps up: the floor's predicted G + W under this share of the faster rate's budget
#define DYN_FIX_MOST 0.8    // the most of G that is taken as fixed
#define DYN_HOLD_MAX 50.5   // ms a hold waits at most (60 Hz: 3 refreshes, 20 fps)
static double g_dyn = 1.0;
static double g_dyn_floor = DYN_FLOOR_SHARE;  // (set from the window: dyn_set_floor)
static bool g_up;                             // an upscaler rebuilds the picture (output_scale)
static bool g_dyn_up;                         // ... and the factor is the share an upscaler rebuilds the picture from
static bool g_dyn_on;                         // Dynamic without upscaling
// What the factor's 1 stands for, per side against Output resolution: Render scale, with upscaling the mode's share
static double g_dyn_top = 1;
static unsigned g_down_hist;  // the last decisions over budget (bit 0: the latest)
static int g_down_fast_votes;  // decisions in a row missing 60 outright
static double g_dyn_gpu_sum, g_dyn_win_sum, g_last_t, g_dyn_dt[DYN_MOST], g_dyn_dt_sum;
static int g_dyn_n, g_dyn_gpu_n, g_dyn_good;
static double g_dyn_cool_until;
static double g_dyn_last_raise = -100, g_dyn_last_lower = -100;
static struct {
    double until, wait;  // too much: not again until then, s that is
} g_bad[11];                                     // per size, in tenths
static double g_undone_until = -1000, g_undone_wait;  // the same for the last step up that was undone, whatever its size
static double g_fall_f, g_fall_dt, g_fall_gpu;   // ... where the steps down under way began: factor, frame and GPU ms (0: none)
static double g_vain_until, g_vain_dt, g_vain_busy;  // ... no steps down until then, for frames about this long with the GPU so busy
static double g_trial_f;                         // the last raise was a trial, from there (0: none)
static int g_trial_late;                         // ... frames since then that missed a refresh
static double g_trial_dt;                        // ... and what a frame took before it (late for the CPU's sake: no fault of the size)
static double g_see_wait = DYN_SEE_WAIT, g_see_from;  // (from the last change on)
static double g_ok_f;      // the size the last such try held at: on time there, whatever the GPU's times say (a desktop card with little to do
                           // lowers its clock a little: 10 ms of work look like 15)
static double g_target = 1000 / 60.0;            // ms from one frame to the next, as the last decision knew it
static double g_refresh = 1000 / 60.0;           // ms from one refresh to the next, of a display the frames wait for
static double g_fix;                             // the share of G at factor 1 that is there at any size, as the steps showed
static bool g_fix_known;
static double g_load[DYN_LOADS];                 // the last decisions' G, as it would be at factor 1
static unsigned g_loads;
static int g_times;                              // what they showed of the GPU's times: < 0 they hold, > 0 they follow the load, 0 not known
static struct { bool on, on_time; double f, G, gw, interval; } g_step;  // the last step: what was measured before it
static double g_hold_dt, g_hold_w;               // held: the frame interval at the floor (> 0) and W then
static double g_probe_at, g_probe_wait = 10.0;  // looking for 60 again (from a hold)
static bool g_probing;
static double g_probe_start = -100, g_probe_ok_at = -100;  // when the last probe for 60 began / was last met
static int g_probe_good;                                     // probing: decisions in a row that met 60
static double g_probe_from;                                  // the factor the hold had when the probe began
static double g_probe_fail_gw, g_probe_fail_at = -1000;      // the last failed probe: G + W at the floor then, when
#define DYN_PROBE_MAX 60.0  // s: the longest wait between probes for 60 from a hold
// held: G at the floor followed through the scene's load - measured there as the hold began, then scaled by how G
// changed at each factor since (G right after a step is the reference at the new factor): the part of G that
// doesn't scale with the resolution makes area estimates optimistic (UHD 770 1080p: ~6.5 of 9.1 ms at 0.50)
static double g_floor_g, g_ref_g;
static bool g_ref_pending;
static int g_hold_miss, g_hold_up_votes;  // held: decisions in a row over the hold's budget / with room for the next rate
static int g_hold_met_votes;              // held at 20: decisions in a row whose frames already met 30 (with G + W in its budget)
static double g_hold_up_at = -100;        // when the hold last stepped up (20 -> 30)

static int hold_vsyncs(void) { return (int)lround(g_hold_dt / g_refresh); }
static bool at_floor(void) { return g_dyn <= g_dyn_floor + 1e-6; }
// the grid, the floor below its first step (and no step closer than half a step above the floor)
static int dyn_size(double f) { return f <= g_dyn_floor + 1e-6 ? 0 : (int)lround(f * 10); }
static double dyn_grid(double f) {
    if (f <= g_dyn_floor + DYN_STEP / 2 - 1e-6) return g_dyn_floor;
    return fmin(1.0, fmax(g_dyn_floor, round(f / DYN_STEP) * DYN_STEP));
}
// G at factor f, as a share of G at 1
static double dyn_cost(double f) { return g_fix + (1 - g_fix) * f * f; }
// the factor where G + W is predicted to fit `budget`, on the grid
static double dyn_fit(double G, double W, double budget) {
    double area = (fmax(0, budget - W) / G * dyn_cost(g_dyn) - g_fix) / (1 - g_fix);
    double f = floor(sqrt(fmax(0, area)) / DYN_STEP + 1e-6) * DYN_STEP;
    return f < g_dyn_floor + DYN_STEP / 2 - 1e-6 ? g_dyn_floor : f;
}
extern double vk_taa_least_share(void) __attribute__((weak));  // (vulkan/exec.c: what the running upscaler takes)
double output_scale_lowest(double lines, bool up, int pct) {
    double f = pct > 0 ? pct == 33 ? 1.0 / 3 : pct / 100.0 : fmax(DYN_FLOOR_SHARE, DYN_FLOOR_LINES / fmax(lines, 1));
    if (up) {
        if (pct <= 0) f = fmax(f, DYN_UP_FLOOR_SHARE);
        if (vk_taa_least_share) f = fmax(f, vk_taa_least_share());
    }
    return fmin(1.0, f);
}
// the floor for a Match display of `lines` render lines (Auto: 1 when that is 540 or less)
static void dyn_set_floor(double lines) {
    // (Minimum resolution is a percent of Render scale's size: the upscaler's output, or without one the factor's 1)
    const double top = g_dyn_up ? g_dyn_top : 1;
    double f = fmin(1.0, output_scale_lowest(lines / top, g_dyn_up, g_settings.dyn_lowest) / top);
    if (fabs(f - g_dyn_floor) < 1e-9) return;
    g_dyn_floor = f;
    if (g_dyn < f) g_dyn = f;
    else g_dyn = dyn_grid(g_dyn);
}

// (another window size or frame limit: what was learnt about the sizes is no longer true)
static void dyn_forget_sizes(void) {
    g_undone_until = -1000;
    for (int i = 0; i < 11; i++) g_bad[i].until = -1000;
    g_fall_f = 0, g_vain_until = g_vain_dt = 0, g_trial_f = 0;
    memset(g_load, 0, sizeof g_load);
    g_step.on = false, g_see_wait = DYN_SEE_WAIT, g_ok_f = 0;
}
int settings_on_steam_deck(void);  // (runtime/settings.c)
static bool dyn_frames_decide(void) {
    static int on = -1;
    if (on < 0) {
        on = getenv("LARECOMP_DYN_FRAMES") ? atoi(getenv("LARECOMP_DYN_FRAMES")) != 0 : 2;
        if (on == 2 && settings_on_steam_deck()) g_times = 2;  // (known of it from the start)
    }
    return on < 2 ? on : g_times >= 0;
}
// The first measurement after a step, against the last one before it: how much of G goes with the size, and whether the GPU's
// times say anything about its load
static void dyn_learn(double G, double gw, double interval, double now, bool late) {
    if (!g_step.on) return;
    g_step.on = false;
    const double a = g_step.f * g_step.f, b = g_dyn * g_dyn, r = G / g_step.G;
    if (!(g_step.G > 0) || interval != g_step.interval || fmax(a, b) < 1.15 * fmin(a, b)) return;
    // (G = fixed + rest x area, before and after)
    const double fix = (b > a ? r <= 1 : r >= 1) ? 1 : fmax(0, fmin(1, (b - r * a) / (r * (1 - a) - (1 - b))));
    g_fix = fmin(DYN_FIX_MOST, g_fix_known ? (g_fix + fix) / 2 : fix), g_fix_known = true;
    int say = 0;
    if (!late && g_step.on_time) say = fix > 0.7 ? 1 : fix < 0.5 && fmin(gw, g_step.gw) < 0.8 * interval && fmax(gw, g_step.gw) > 0.6 * interval ? -1 : 0;
    // (a step down that brought the frames on time: a clock that follows the load is lowered at once until the GPU is busy again)
    else if (!late && b < a) say = gw < 0.8 * interval ? -1 : gw > 0.84 * interval && g_step.gw - 0.7 * (1 - b / a) * g_step.G < 0.78 * interval ? 1 : 0;
    const int was = g_times;
    g_times += g_times + say >= -2 && g_times + say <= 2 ? say : 0;
    if (g_times > 0) g_fix = 0, g_fix_known = false;  // (those times say nothing about it)
    if ((was < 0) != (g_times < 0) || (was > 0) != (g_times > 0))
        LOG("[dynres] %.2f -> %.2f took the GPU from %.1f to %.1f ms: %s\n", g_step.f, g_dyn, g_step.gw, gw,
            g_times > 0 ? "its clock follows the load, the frames decide" : g_times < 0 ? "its times hold, they decide" : "not sure of its times");
}

// Sizes from `from` up to the one there is now are too much: not again for a while. Longer when a step up is undone and this size, or the
// last step up to any, was too much not long ago. (Steady goes before the last bit of sharpness)
static void dyn_failed(double now, double from, bool sure) {
    const int size = dyn_size(g_dyn);
    double wait = now < g_undone_until ? g_undone_wait : DYN_FAIL_WAIT;  // (one drop in several steps: the same)
    if (g_dyn_last_raise > g_dyn_last_lower) {
        if (now < g_bad[size].until + DYN_FAIL_KEEP) wait = fmax(wait, fmin(2 * g_bad[size].wait, DYN_FAIL_MOST));
        if (now < g_undone_until + DYN_FAIL_KEEP) wait = fmax(wait, fmin(2 * g_undone_wait, DYN_FAIL_MOST));
        g_undone_until = now + wait, g_undone_wait = wait;
    }
    if (sure && !dyn_frames_decide()) wait = DYN_FAIL_MOST;  // (measured, by times that hold)
    for (int i = dyn_size(fmin(from, g_dyn)); i <= size; i++) {
        g_bad[i].until = now + wait, g_bad[i].wait = wait;
    }
}
// May the size go up to f? (Not past one that was too much a moment ago)
static bool dyn_may(double f, double now) {
    for (int i = dyn_size(g_dyn) + 1; i <= dyn_size(f); i++)
        if (now < g_bad[i].until) return false;
    return true;
}
// Frames are late and take `dt` whatever the size: no steps down for a while, as long as that is so
static void dyn_in_vain(double now, double dt, double busy) {
    g_vain_until = now + DYN_VAIN_WAIT, g_vain_dt = dt, g_vain_busy = busy;
}

// The window's size changed (fullscreen <-> windowed, a resize): every scalable target is reallocated and what was
// measured belongs to the old size. The factor keeps the render height (to the nearest step), so the game's part of
// the GPU time stays about the same. Before, the factor stayed as it was: a window made larger missed 60 until the
// slow frames stepped it down, one made smaller sat blurry until a raise, and a hold (30 fps on an integrated GPU)
// ended because the window step's time changed, so the factor went down to the floor and climbed back over the next
// seconds - the image changed sharpness for a while after every switch (issue #205). A hold now keeps its frame rate
// (its floor's G scaled to the new floor, the window step measured again, a probe for 60 fps a probe wait away); the
// votes start over, no size counts as too much any more, and the next decision comes 1 s after the change, from
// frames at the new size only (a window dragged to size: none until it stops).
static void dyn_window_changed(double now, double from, double to) {
    double prev = g_dyn, prev_floor_lines = g_dyn_floor * from;
    dyn_set_floor(to);
    g_dyn = dyn_grid(prev * from / to);
    if (g_hold_dt > 0) {
        double r = g_dyn_floor * to / prev_floor_lines;
        g_floor_g *= r * r;
        g_ref_pending = true;  // (G's reference at the new size: the first decision there)
        g_hold_w = -1;         // (the window step's time at the new size: the first decision there)
        g_hold_miss = g_hold_up_votes = g_hold_met_votes = 0;
        g_probe_at = fmax(g_probe_at, now + g_probe_wait);  // (a probe for 60: once the hold has measured the new size)
    }
    dyn_forget_sizes();
    g_down_hist = 0, g_down_fast_votes = 0, g_dyn_good = 0;
    g_dyn_last_raise = g_dyn_last_lower = -100;
    g_dyn_cool_until = now + 1.0, g_see_from = now;
    g_dyn_n = g_dyn_gpu_n = 0, g_dyn_gpu_sum = g_dyn_win_sum = g_dyn_dt_sum = 0;
    LOG("[dynres] window %.0f -> %.0f lines: %.2f -> %.2f (render height %.0f -> %.0f)%s\n", from, to, prev, g_dyn, prev * from,
        g_dyn * to, g_hold_dt > 0 ? ", the hold goes on" : "");
}

static DynSplit g_split;  // sums since the last decision
static int g_split_n;
void output_scale_note_split(const DynSplit *d) {
    if (g_split_n >= 600) { memset(&g_split, 0, sizeof g_split); g_split_n = 0; }  // (not deciding: Dynamic is off)
    g_split.game += d->game; g_split.win += d->win; g_split.span += d->span; g_split.frames += d->frames;
    g_split.w_slot += d->w_slot; g_split.w_acquire += d->w_acquire; g_split.w_present += d->w_present; g_split.w_other += d->w_other;
    g_split.win_counted = d->win_counted;
    g_split_n++;
}

static double g_sum_ms;  // (Metal) spans summed since the last decision
static int g_sum_n;
void output_scale_note_sum(double ms) {
    if (g_sum_n >= 600) g_sum_ms = 0, g_sum_n = 0;
    g_sum_ms += ms, g_sum_n++;
}

static int cmp_double(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

// game_ms: the game's GPU time of the last frame (< 0: unknown); win_ms: the window step's (< 0: unknown / not counted)
int background_fps(void) __attribute__((weak));  // (objects.c: the limit without the window's focus, 0: none now; not in the tests)
static void dyn_update(double now, double game_ms, double win_ms, double lines) {
    if (background_fps && background_fps()) {  // (few frames on purpose, and a GPU that clocks down for them: nothing to go by)
        g_dyn_n = g_dyn_gpu_n = 0, g_dyn_gpu_sum = g_dyn_win_sum = 0, g_last_t = 0;
        return;
    }
    static int no_gpu = -1;
    if (no_gpu < 0) no_gpu = getenv("LARECOMP_DYN_NO_GPU") && atoi(getenv("LARECOMP_DYN_NO_GPU"));
    if (no_gpu) game_ms = -1;
    static double prev_lines;
    if (prev_lines > 0 && fabs(lines - prev_lines) > 0.5) dyn_window_changed(now, prev_lines, lines);
    prev_lines = lines;
    dyn_set_floor(lines);
    static int start = -1;  // LARECOMP_DYN_START=<f>: Dynamic starts at factor f (tests: climbing back from the floor)
    if (start < 0) {
        start = 0;
        if (getenv("LARECOMP_DYN_START")) g_dyn = dyn_grid(fmin(1.0, atof(getenv("LARECOMP_DYN_START"))));
    }
    double dt = g_last_t > 0 ? (now - g_last_t) * 1000.0 : 16.7;
    g_last_t = now;
    static Settings set;  // (a setting changed - an upscaler, an effect: what is measured now belongs to neither)
    if (memcmp(&set, &g_settings, sizeof set)) {
        memcpy(&set, &g_settings, sizeof set);
        dyn_forget_sizes(), g_fix = 0, g_fix_known = false;
        g_dyn_cool_until = fmax(g_dyn_cool_until, now + 1.5);
        dt = 1000;
    }
    // (a trial that makes frame after frame miss a refresh ends before the next decision: with vsync that is half the rate)
    if (g_trial_f > 0 && dt > 1.5 * fmax(g_target, g_trial_dt) && dt <= 250 && ++g_trial_late >= 10) {
        LOG("[dynres] %.2f was tried and is too much: back to %.2f\n", g_dyn, g_trial_f);
        dyn_failed(now, 1, true);
        if (!dyn_frames_decide()) g_ok_f = 0;
        g_dyn = g_trial_f, g_trial_f = 0, g_dyn_good = 0, g_step.on = false;
        g_dyn_last_lower = g_see_from = now, g_dyn_cool_until = now + 1.0;
        g_dyn_n = g_dyn_gpu_n = 0, g_dyn_gpu_sum = g_dyn_win_sum = g_dyn_dt_sum = 0;
        return;
    }
    if (dt > 250) {  // (loading, menus, a stall: not the GPU's steady state)
        if (dt >= 1000) g_dyn_n = g_dyn_gpu_n = 0, g_dyn_gpu_sum = g_dyn_win_sum = g_dyn_dt_sum = 0;
        return;
    }
    g_dyn_dt[g_dyn_n++] = dt, g_dyn_dt_sum += dt;
    if (game_ms >= 0) { g_dyn_gpu_sum += game_ms; g_dyn_win_sum += fmax(0, win_ms); g_dyn_gpu_n++; }
    const int n = g_dyn_n;
    if (n < DYN_N || (g_dyn_dt_sum < 450 && n < DYN_MOST)) return;  // decide every ~half second
    // frame times: median, and the mean without the outliers (single CPU-side spikes)
    double sorted[DYN_MOST], kept = 0;
    memcpy(sorted, g_dyn_dt, (size_t)n * sizeof *sorted);
    qsort(sorted, (size_t)n, sizeof *sorted, cmp_double);
    double med = (sorted[(n - 1) / 2] + sorted[n / 2]) / 2;
    int nkept = 0;
    for (int i = 0; i < n; i++) if (sorted[i] <= 3 * med) { kept += sorted[i]; nkept++; }
    bool gpu = g_dyn_gpu_n >= n / 2;
    double avg_dt = kept / nkept, G = gpu ? g_dyn_gpu_sum / g_dyn_gpu_n : -1, W = gpu ? g_dyn_win_sum / g_dyn_gpu_n : 0;
    double avg_gpu = gpu ? G + W : -1;
    int spikes = n - nkept;
    g_dyn_gpu_sum = g_dyn_win_sum = g_dyn_dt_sum = 0;
    g_dyn_n = g_dyn_gpu_n = 0;
    double sum_ms = g_sum_n ? g_sum_ms / g_sum_n : -1;
    g_sum_ms = 0, g_sum_n = 0;
    if (now < g_dyn_cool_until) return;
    double prev = g_dyn;
    static int log = -1;  // LARECOMP_LOG_DYNRES=1: every decision, not only the steps
    if (log < 0) log = getenv("LARECOMP_LOG_DYNRES") != NULL;
    // the budget is the game's frame period: Pokémon Z-A at 30 fps (interval 2) takes 33 ms a frame by design - judged
    // against 60 fps it read as too slow, lowering the resolution to the floor (#18)
    double iv = g_out_present_interval >= 1 && g_out_present_interval <= 4 ? g_out_present_interval : 1;
    if (g_out_frame_vsyncs > 0) iv = g_out_frame_vsyncs;
    const double target = iv * 1000 / 60;  // ms from one frame to the next
    const double target_budget = target * DYN_BUSY;
    g_target = target;
    double budget = target_budget;
    // (a hold counts the refreshes of a display that the frames wait for; not known: 60 Hz)
    extern volatile uint32_t g_display_mhz;  // (hle/framepace.c)
    const bool waits = g_display_mhz > 0;
    g_refresh = waits ? 1e6 / g_display_mhz : 1000 / 60.0;
    const int own = (int)fmax(1, lround(target / g_refresh));  // refreshes a frame takes at the target
    const bool whole = fabs(target - own * g_refresh) < 0.05 * g_refresh;
    bool slow, hold_next = false;  // (hold_next: a hold may begin at the next decision)
    bool hold_up = false;  // (20 -> 30 fps this time: the factor was set to fit it already)
    if (gpu) {
        if (g_hold_dt > 0 && g_hold_w < 0) g_hold_w = W;  // (the window's size changed: its step's time there)
        else if (g_hold_dt > 0 && fabs(W - g_hold_w) > fmax(1.0, 0.25 * g_hold_w)) {  // another upscaler / AA
            LOG("[dynres] window step %.1f -> %.1f ms: hold at %.0f fps ended\n", g_hold_w, W, 1000 / g_hold_dt);
            g_hold_dt = 0, g_probing = false, g_probe_wait = 10.0, g_hold_miss = g_hold_up_votes = g_hold_met_votes = 0;
        }
        // held at 20 while the frames already come at 30 (every 33.3 ms) with G + W inside the 30 hold's budget (10%
        // to spare), 1 s in a row: it holds 30 again right away (no probe wait - unless the last step up was undone)
        int hvs = g_hold_dt > 0 ? hold_vsyncs() : 0;
        double faster = (hvs - 1) * g_refresh;
        bool met = hvs > own + 1 && avg_dt <= 1.05 * faster && avg_gpu <= faster * DYN_BUSY * DYN_RAISE_FIT;
        g_hold_met_votes = met ? g_hold_met_votes + 1 : 0;
        if (g_hold_dt > 0 && g_ref_pending) g_ref_g = G, g_ref_pending = false;  // (the first measure at a new factor)
        if (g_hold_dt > 0 && g_ref_g > 0) {
            // the next faster rate: 20 -> 30 fps, 30 -> looking for 60; the floor must fit it with room, 2 s in a row
            double g_floor = g_floor_g * G / g_ref_g;
            int vs = hvs;  // (the fewest refreshes the floor fits; one less than now to look at)
            while (vs > own + 2 && g_floor + W <= (vs - 2) * g_refresh * DYN_BUSY * DYN_HOLD_UP_FIT) vs--;
            double up_budget = vs > own + 1 ? (vs - 1) * g_refresh * DYN_BUSY : target_budget;
            bool room = g_floor + W <= up_budget * DYN_HOLD_UP_FIT;
            g_hold_up_votes = room ? g_hold_up_votes + 1 : 0;
            bool met_now = met && g_hold_met_votes >= 2 && (g_probe_wait <= 10.0 || now >= g_probe_at);
            if ((room && g_hold_up_votes >= 4 && now >= g_probe_at) || met_now) {
                g_hold_up_votes = g_hold_miss = g_hold_met_votes = 0;
                if (vs > own + 1) {
                    g_hold_dt = (vs - 1) * g_refresh;
                    g_hold_up_at = now, g_probe_at = now + g_probe_wait;
                    double to = fmin(g_dyn, dyn_fit(G, W, g_hold_dt * DYN_BUSY * DYN_RAISE_FIT));
                    if (met_now)
                        LOG("[dynres] frames already meet %.0f fps (every %.1f ms, game %.1f + window %.1f ms at %.2f): holding "
                            "%.0f fps\n", 1000 / g_hold_dt, avg_dt, G, W, g_dyn, 1000 / g_hold_dt);
                    else
                        LOG("[dynres] the floor would fit %.0f fps now (game %.1f ms at %.2f: ~%.1f at %.2f, window %.1f): holding "
                            "%.0f fps, %.2f -> %.2f\n", 1000 / g_hold_dt, G, g_dyn, g_floor, g_dyn_floor, W, 1000 / g_hold_dt, g_dyn, to);
                    if (to != g_dyn) g_floor_g *= G / g_ref_g, g_ref_pending = true, g_dyn = to;
                    hold_up = true;
                } else {
                    LOG("[dynres] the floor would fit %.0f fps now (game %.1f ms at %.2f: ~%.1f at %.2f, window %.1f): looking for it\n",
                        1000 / target, G, g_dyn, g_floor, g_dyn_floor, W);
                    g_hold_dt = 0, g_probing = true, g_probe_start = now, g_probe_good = 0;
                }
            }
        }
        // Held at 30 with the GPU 30% idle or more: G may be inflated by a lowered clock (an integrated GPU clocks down
        // while frames wait for the display: UHD 770, 1080p window, G 15.9 ms at 0.50 held at 30 against 9-11 at 60),
        // so the hold's own measure may never show 60 fitting again (it stayed at 30 for the rest of a run). Every probe
        // wait (10 s, doubling each time a probe fails, at most a minute) it tries 60 at the floor; a probe that fails is
        // back in the hold within ~1.5 s at the factor it had, with frames that were at 30 anyway. After a failed probe
        // the next one waits until the floor's estimate is 10% under what that probe measured there (the scene got
        // lighter) or 2 minutes have passed: a hold that is real (SMAA + FSR 1 at 1080p on the UHD 770) probes rarely.
        double floor_gw = g_ref_g > 0 ? g_floor_g * G / g_ref_g + W : -1;
        bool probe_ok = now - g_probe_fail_at > 120.0 || (floor_gw > 0 && floor_gw < 0.9 * g_probe_fail_gw);
        if (g_hold_dt > 0 && !hold_up && hold_vsyncs() == own + 1 && (avg_gpu < 0.7 * g_hold_dt || g_times > 0) && now >= g_probe_at && probe_ok) {
            LOG("[dynres] held at %.0f with the GPU %.0f%% busy (game %.1f + window %.1f ms at %.2f): its clock may be down, "
                "trying %.0f at %.2f\n", 1000 / g_hold_dt, 100 * avg_gpu / g_hold_dt, G, W, g_dyn, 1000 / target, g_dyn_floor);
            g_hold_dt = 0, g_probing = true, g_probe_start = now, g_probe_good = 0;
            g_hold_up_votes = g_hold_miss = g_hold_met_votes = 0;
            g_probe_from = g_dyn, g_dyn = g_dyn_floor;
        }
        if (g_hold_dt > 0) budget = g_hold_dt * DYN_BUSY;
        // 60 out of reach at the floor and the frames wait for the display: lower gains nothing, hold that frame rate
        // (whole refreshes of a 60 Hz display: a floor that alternates 1 and 2 of them - 40 fps - beats 30 at a higher
        // factor; at most 3 refreshes, 20 fps)
        double vsyncs = fmin(floor(avg_dt / g_refresh + 0.1), floor(DYN_HOLD_MAX / g_refresh));
        static int votes;  // (two half seconds in a row)
        bool held_back = g_hold_dt == 0 && whole && at_floor() && avg_gpu > target_budget && vsyncs > own && avg_dt >= 1.25 * avg_gpu &&
                         now - g_probe_start >= 1.5;  // (a probe: the clock comes back up first)
        votes = held_back ? votes + 1 : 0;
        hold_next = held_back;
        if (held_back && votes >= 2) {
            g_hold_dt = vsyncs * g_refresh, g_hold_w = W;
            g_floor_g = g_ref_g = G, g_ref_pending = false;
            g_hold_miss = g_hold_up_votes = g_hold_met_votes = 0;
            // a probe that failed, or one met a moment ago that didn't last: wait longer for the next
            if (g_probing) g_probe_wait = fmin(g_probe_wait * 2, DYN_PROBE_MAX);
            else if (now - g_probe_ok_at < 60) g_probe_wait = fmin(g_probe_wait * 2, 4 * DYN_PROBE_MAX);
            if (now - fmax(g_probe_start, g_probe_ok_at) < 60) g_probe_fail_gw = G + W, g_probe_fail_at = now;
            // (a probe failed, or what it found didn't last: the hold's factor again)
            if (now - fmax(g_probe_start, g_probe_ok_at) < 60 && g_probe_from > g_dyn) {
                LOG("[dynres] %.0f fps didn't fit: back to %.2f\n", 1000 / target, g_probe_from);
                g_ref_pending = true;  // (the floor's G as just measured; G's reference at that factor next)
                g_dyn = g_probe_from;
            }
            g_probing = false;
            g_probe_at = now + g_probe_wait;
            budget = g_hold_dt * DYN_BUSY;
            if (W >= 0.4 * target || W >= G)
                LOG("[dynres] window step %.1f ms is the limit (game %.1f ms at %.2f, a frame every %.1f ms): %.0f fps out of "
                    "reach, holding %.0f fps; the factor goes up while G + W fits %.1f ms\n", W, G, g_dyn, avg_dt, 1000 / target,
                    1000 / g_hold_dt, budget);
            else
                LOG("[dynres] game %.1f + window %.1f ms at %.2f (a frame every %.1f ms): %.0f fps out of reach, holding %.0f "
                    "fps; the factor goes up while G + W fits %.1f ms\n", G, W, g_dyn, avg_dt, 1000 / target, 1000 / g_hold_dt, budget);
        }
        // a probe met 60: two decisions in a row (one could be the game's own frames before its 30 fps mode ends)
        g_probe_good = g_probing && g_hold_dt == 0 && avg_dt <= DYN_LATE * target ? g_probe_good + 1 : 0;
        if (g_probe_good >= 2) g_probing = false, g_probe_good = 0, g_probe_ok_at = now;
        if (g_hold_dt == 0 && !g_probing && now - g_probe_ok_at > 60) g_probe_wait = 10.0, g_probe_from = 0;  // (it lasted)
    }
    slow = gpu ? avg_gpu > budget : avg_dt > 17.4 * iv;
    const double interval = g_hold_dt > 0 ? g_hold_dt : target;
    static double last_iv;
    if (iv != last_iv) dyn_forget_sizes(), last_iv = iv;
    const bool late = avg_dt > DYN_LATE * interval;
    const double busy = gpu ? avg_gpu / avg_dt : 0;
    // Late frames, and the GPU is the reason: busy for most of them, or - with vsync - its work alone takes longer than a frame may
    // (18 ms at 60 Hz wait for the next refresh: of 33 ms that looks half idle)
    // (vsync not known: only what is longer than a frame may be, at any rate)
    const double beat = waits ? g_refresh : interval;
    const bool beats = med > 1.5 * beat && fabs(med - round(med / beat) * beat) < 0.06 * beat;  // (frames that wait for the display)
    // Such frames come after two, three... refreshes, and one sooner only once the GPU's work fits in one less: while it doesn't, the GPU is
    // the reason, and a smaller size shows no gain yet
    const bool next = gpu && beats && avg_gpu > 0.95 * (round(med / beat) - 1) * beat;
    const bool why = busy > DYN_WHY || (avg_gpu > interval && (next || !waits));
    if (gpu) dyn_learn(G, avg_gpu, interval, now, late);
    double heaviest = 0;
    if (gpu) {
        g_load[g_loads++ % DYN_LOADS] = G / dyn_cost(g_dyn);
        for (int i = 0; i < DYN_LOADS; i++) heaviest = fmax(heaviest, g_load[i]);
    }
    const bool by_frames = gpu && dyn_frames_decide();  // (see the top)
    bool stepped = false;
    bool cpu = false;  // late for another reason: a smaller picture gains nothing
    if (gpu) {
        cpu = late && !why;
        const bool lean = !by_frames && g_hold_dt == 0 && (g_trial_f > 0 || g_dyn <= g_ok_f + 1e-6);
        if (lean && late && why) g_ok_f = 0;
        const bool known = lean && !late;
        slow = by_frames ? late && why : known ? avg_gpu > DYN_FULL * interval : slow && !cpu;
    }

    if (g_hold_dt == 0) {
        if (!late) g_fall_f = 0;
        else if (g_fall_f > g_dyn && avg_dt * DYN_LATE > g_fall_dt && avg_dt < 1.1 * g_fall_dt &&
                 // (without the GPU's times: four sizes, for vsync shows a gain only once the work fits in one refresh less)
                 (!gpu ? at_floor() || g_dyn <= g_fall_f - 4 * DYN_STEP + 1e-6 :
                  // (at the lowest size: not where a hold can come, nor where the work just came to fit in one refresh less, so that some
                  // frames are sooner already)
                  cpu || (busy < DYN_FULL && (at_floor() ? !hold_next && !(next && avg_gpu <= (round(med / beat) - 1) * beat) :
                                              g_dyn <= g_fall_f - 2 * DYN_STEP + 1e-6 && !next)))) {
            LOG("[dynres] %.2f -> %.2f left a frame at %.1f ms (%.1f): gained nothing, back to %.2f\n", g_fall_f, g_dyn, avg_dt,
                g_fall_dt, g_fall_f);
            g_dyn = g_fall_f, g_fall_f = 0, g_dyn_last_raise = now;
            dyn_in_vain(now, avg_dt, g_fall_gpu / g_fall_dt);
            g_dyn_good = 0, g_down_hist = 0, g_down_fast_votes = 0;
        }
        // (until the frames take much longer or less long - a CPU's load swings - or the GPU is busier than it was)
        // (a larger size on trial that is as fast as the one before: a busier GPU is no reason)
        if (late && g_trial_f > 0 && g_trial_dt > 0 && avg_dt <= DYN_SLOWER * g_trial_dt) g_vain_busy = fmax(g_vain_busy, busy);
        if (late && now < g_vain_until && avg_dt < 1.25 * g_vain_dt && avg_dt > 0.8 * g_vain_dt &&
            (!gpu || busy < g_vain_busy + 0.06)) slow = false, cpu = true;
    }
    // Late at the lowest size for a while: the GPU was the reason once and may no longer be, then a larger size is as fast. One that isn't goes
    // back at once
    if (gpu && g_hold_dt == 0 && late && g_trial_f > 0 && g_trial_dt > 0 && avg_dt > DYN_SLOWER * g_trial_dt) {
        dyn_failed(now, 1, true);
        g_dyn = g_trial_f, g_trial_f = 0, g_dyn_good = 0, g_fall_f = 0, g_dyn_last_lower = now;
        slow = false, stepped = true;
    } else if (gpu && g_hold_dt == 0 && !g_probing && late && why && !cpu && at_floor() && g_dyn < 1 &&
               now - g_see_from > DYN_FAIL_WAIT && dyn_may(dyn_grid(g_dyn + DYN_STEP), now)) {
        g_trial_f = g_dyn, g_trial_late = 0, g_trial_dt = avg_dt, g_fall_f = 0;
        g_dyn = dyn_grid(g_dyn + DYN_STEP), g_dyn_good = 0, g_dyn_last_raise = now;
        // (as long as frames take no longer than now, none of it is the size's fault)
        dyn_in_vain(now, avg_dt, 1);
        slow = false, stepped = true;
    }
    if (g_hold_dt == 0 && at_floor() && !late) slow = false;  // (nothing lower, and in time)
    if (g_hold_dt > 0) g_fall_f = 0;  // (a step down before the hold says nothing about one after it)
    // held, but the frames came slower than the hold's (the display waits one more refresh): over budget too
    if (gpu && g_hold_dt > 0 && avg_dt > 1.2 * g_hold_dt && avg_gpu > 0.8 * budget) slow = true;
    bool hold_wait = hold_up;  // held and over its budget, not yet long enough to act on it (or the hold just stepped up)
    if (gpu && g_hold_dt > 0) {
        g_hold_miss = slow && !hold_up ? g_hold_miss + 1 : 0;
        // nothing lower: the hold steps down (30 -> 20 fps). Not while the frames come in time: a clock that follows the load looks full too
        if (slow && at_floor() && g_hold_miss >= 3 && (late || avg_gpu > DYN_FULL * g_hold_dt)) {
            int vs = hold_vsyncs();
            if ((vs + 1) * g_refresh < DYN_HOLD_MAX) {
                LOG("[dynres] game %.1f + window %.1f ms at %.2f misses the %.0f fps hold's %.1f ms (a frame every %.1f ms): "
                    "holding %.0f fps\n", G, W, g_dyn, 1000 / g_hold_dt, budget, avg_dt, 1000 / ((vs + 1) * g_refresh));
                g_hold_dt = (vs + 1) * g_refresh;
                budget = g_hold_dt * DYN_BUSY;
                g_floor_g = g_ref_g = G, g_ref_pending = false;
                if (now - g_hold_up_at < 30.0) g_probe_wait = fmin(g_probe_wait * 2, 4 * DYN_PROBE_MAX);  // (the step up didn't hold)
                g_probe_at = now + g_probe_wait;
                g_hold_up_votes = 0;
            }
            g_hold_miss = 0;
            hold_wait = true;
        } else if (slow && (at_floor() || g_hold_miss < 2)) hold_wait = true;
        if (slow && !hold_wait) g_hold_miss = 0;
    }
    // Slow for a while (not held: a hold acts on its own misses above). A load near the budget is over and under it in turn from one half
    // second to the next: 3 of the last 4. Late frames act sooner
    bool must = false;
    if (g_hold_dt == 0 && !hold_wait) {
        g_down_hist = (g_down_hist << 1 | slow) & 15;
        bool missing = by_frames ? slow : gpu ? slow && avg_gpu > target : avg_dt > 20.0;
        g_down_fast_votes = missing ? g_down_fast_votes + 1 : 0;
        must = __builtin_popcount(g_down_hist) >= DYN_DOWN_VOTES || g_down_fast_votes >= DYN_DOWN_FAST;
    }
    if (stepped) ;
    else if (slow && !at_floor() && g_hold_dt == 0 && !hold_wait && !must) g_dyn_good = 0;  // (over: waiting to be sure)
    else if (hold_wait || (slow && at_floor())) g_dyn_good = 0;  // (at the floor: nothing lower)
    else if (slow) {
        double down = g_dyn - DYN_STEP;
        if (gpu && G > 0) {  // straight to where G + W is predicted to fit, with the room a raise would need
            down = fmin(down, by_frames && g_times > 0 ? dyn_fit(G, W, interval * DYN_FULL) : g_hold_dt > 0 ? dyn_fit(G, W, budget * DYN_RAISE_FIT) :
                              dyn_fit(G / (g_fix_known ? DYN_RAISE_FIT : DYN_UP_FIT), W, budget));
            down = fmax(down, g_dyn - DYN_MAX_DOWN);
            // (steps down gained nothing a while ago, the frames still take as long and wait for the display, and no size in between would
            // fit: seen in one step this time, not in three or four)
            if (next && now < g_vain_until + DYN_VAIN_WAIT && fabs(avg_dt - g_vain_dt) < (DYN_SLOWER - 1) * g_vain_dt &&
                dyn_fit(G, W, interval) <= g_dyn_floor + DYN_STEP) down = g_dyn_floor;
            if (g_trial_f > 0) down = fmax(down, g_trial_f);  // (a trial: that size did)
        }
        if (late && g_hold_dt == 0 && !(g_fall_f > 0)) g_fall_f = g_dyn, g_fall_dt = avg_dt, g_fall_gpu = avg_gpu;
        // (a full GPU: nor would the sizes in between have fit)
        dyn_failed(now, busy > DYN_FULL ? dyn_fit(G, W, interval * DYN_FULL) + DYN_STEP : 1, late && avg_gpu > DYN_FULL * interval);
        g_dyn = fmax(g_dyn_floor, down);
        g_dyn_good = 0;
        g_down_hist = 0, g_down_fast_votes = 0;
        g_dyn_last_lower = now, g_trial_f = 0;
    } else if (g_dyn < 1.0) {
        // room for a while (every decision of it): the next step is predicted to fit; without the GPU's times: frames at the target
        double up = dyn_grid(g_dyn + DYN_STEP);
        double g_up = G * dyn_cost(up) / dyn_cost(g_dyn);
        if (g_fix_known) g_up = heaviest * dyn_cost(up) / DYN_RAISE_FIT;
        else g_up /= DYN_UP_FIT;
        bool fits = !gpu ? avg_dt < 16.9 * iv :
                    g_hold_dt > 0 ? G * dyn_cost(up) / dyn_cost(g_dyn) + W <= budget * DYN_RAISE_FIT : g_up + W <= budget;
        // On time with a GPU that may only look full: try it. (Times that hold may hold no longer: seldom)
        const bool see = gpu && !by_frames && !fits && !late && g_hold_dt == 0 && now - g_see_from > g_see_wait && dyn_may(up, now);
        const bool trial = (by_frames && !fits && (!late || cpu)) || see;
        g_dyn_good = fits || trial ? g_dyn_good + 1 : 0;
        if (g_dyn_good >= (by_frames ? DYN_TRIAL_VOTES : DYN_UP_VOTES) && ((gpu && fits && !by_frames) || dyn_may(up, now))) {
            g_trial_f = (by_frames || see) && g_hold_dt == 0 ? g_dyn : 0, g_trial_late = 0, g_trial_dt = cpu ? avg_dt : 0;
            if (see) g_see_wait = fmin(g_see_wait * 2, 960);
            if (cpu) {
                g_fall_f = 0;  // (a step down after this one is measured from the size it starts at, not from an older fall)
                // (as long as frames take no longer than now, none of it is this size's fault)
                if (now >= g_vain_until) dyn_in_vain(now, avg_dt, 1);
            }
            g_dyn = up, g_dyn_good = 0, g_down_hist = 0, g_dyn_last_raise = now;
        }
    }
    g_dyn = dyn_grid(g_dyn);
    if (g_dyn != prev && gpu) g_step.on = !g_probing, g_step.interval = g_hold_dt > 0 ? g_hold_dt : target, g_step.on_time = !late, g_step.f = prev, g_step.G = G, g_step.gw = avg_gpu;
    if (g_trial_f > 0 && now - g_dyn_last_raise > 5) g_trial_f = 0, g_ok_f = g_dyn;  // (it held)
    if (gpu && g_hold_dt > 0 && g_dyn != prev && !g_ref_pending && g_ref_g > 0)  // the floor's G as of now; G's new reference next time
        g_floor_g *= G / g_ref_g, g_ref_pending = true;
    if (g_dyn != prev || log) {
        if (g_dyn != prev) g_dyn_cool_until = now + 1.0, g_see_from = now;
        char split[320] = "";
        if (g_split_n) {  // (Vulkan) per frame: GPU by part, and where the CPU waited
            double n = g_split_n, nf = g_split.frames > 0 ? g_split.frames : n;
            snprintf(split, sizeof split, "; per frame: gpu game %.1f + window %.1f%s, span %.1f, gap %.1f ms; cpu waits slot %.1f acquire %.1f "
                     "present %.1f other %.1f ms", g_split.game / n, g_split.win / n, g_split.win_counted ? "" : " (not counted)",
                     g_split.span / nf, g_split.span / nf - (g_split.game + g_split.win) / n, g_split.w_slot / n, g_split.w_acquire / n,
                     g_split.w_present / n, g_split.w_other / n);
        }
        if (sum_ms >= 0) snprintf(split, sizeof split, "; spans summed %.1f ms", sum_ms);
        char hold[48] = "";
        if (g_hold_dt > 0) snprintf(hold, sizeof hold, ", holding %.0f fps", 1000 / g_hold_dt);
        LOG("[dynres] %.2f -> %.2f (frame %.1f ms, median %.1f, %d spike%s left out, gpu %.1f ms = game %.1f + window %.1f, "
            "budget %.1f%s%s)\n", prev, g_dyn, avg_dt, med, spikes, spikes == 1 ? "" : "s", avg_gpu, G, W,
            budget, hold, split);
    }
    memset(&g_split, 0, sizeof g_split);
    g_split_n = 0;
}

double output_scale_dynamic_factor(void) { return g_dyn; }
static double last_w, last_h;
// (never quite the whole: at 1 the scene fills its images, and what upscaling does with a part of them - the HUD over it at
// the full size, the column and row more that XeSS reads - would be switched off and on around it)
double output_scale_up_share(void) {
    // LARECOMP_SHARE_TEST=<low>,<high>,<frames>: another share between the two every so many frames; =<frames>:<share>,<share>...:
    // these in turn
    static double test[3] = {-1}, list[16];
    static int n_list;
    static double pinned = -1;     // LARECOMP_DYN_TEST=<f>: always that one
    if (pinned < 0) {
        const char *e = getenv("LARECOMP_SHARE_TEST");
        if (!e || sscanf(e, "%lf,%lf,%lf", &test[0], &test[1], &test[2]) != 3 || !(test[2] >= 1)) test[0] = 0;
        const char *l = e ? strchr(e, ':') : NULL;
        if (l && atof(e) >= 1) {
            for (test[2] = atof(e); l && n_list < 16; l = strchr(l + 1, ',')) list[n_list++] = atof(l + 1);
            test[0] = list[0];
        }
        pinned = getenv("LARECOMP_DYN_TEST") ? atof(getenv("LARECOMP_DYN_TEST")) : 0;
    }
    double f = g_dyn * g_dyn_top, least = fmin(g_dyn_top, output_scale_lowest(last_h, true, g_settings.dyn_lowest));
    if (pinned > 0) f = pinned;
    if (test[0] > 0) {
        extern uint64_t vk_frame_counter(void) __attribute__((weak));
        const uint64_t n = vk_frame_counter ? vk_frame_counter() / (uint64_t)test[2] : 0;
        f = n_list ? list[n % (uint64_t)n_list] : test[0] + (test[1] - test[0]) * (double)(n * 2654435761u % 1000 / 999.0);
    }
    return fmin(fmax(f, least), 1 - 2 / fmax(last_h, 100));
}
// (F1 > Show FPS) the share of the full width and height the game is drawn at now; 0: not Dynamic
double output_scale_dynamic_share(void) { return g_dyn_up ? output_scale_up_share() : g_dyn_on ? g_dyn * g_dyn_top : 0; }
// The game's own image is 1280x720 (handheld), not 1920x1080: as its last picture was, which follows the mode it was told
// a frame or two later when that changes in play (services/am.c am_mode_frame)
bool output_scale_handheld(void) {
    extern int g_present_crop[4];
    return g_za_frame_hook && (g_present_crop[3] > 0 ? g_present_crop[3] <= 720 : am_handheld());
}
// The frame rate Dynamic aims for, as dyn_update takes it (nvn/objects.c: the Frame limit, uncapped the display's rate,
// with frame generation the game's own frames)
double output_scale_dynamic_target_fps(void) {
    double iv = g_out_present_interval >= 1 && g_out_present_interval <= 4 ? g_out_present_interval : 1;
    if (g_out_frame_vsyncs > 0) iv = g_out_frame_vsyncs;
    return 60 / iv;
}
double output_scale_dynamic_hold_fps(void) { return g_hold_dt > 0 ? 1000 / g_hold_dt : 0; }

void output_scale_log(unsigned long long frame, double dw, double dh, const OutScale *o) {
    static double psx, psy, pdw, pdh;
    static int nlog;
    extern void pace_hitch(const char *why);  // pace.c: new targets at the new size, a stall
    // (Dynamic's steps, the same images with a smaller or larger part of them drawn, are none)
    static double pax, pay;
    const bool part = o->ax == pax && o->ay == pay && dw == pdw && dh == pdh && (g_dyn_up || g_dyn_on);
    pax = o->ax, pay = o->ay;
    if (psx && !part && (o->sx != psx || o->sy != psy || dw != pdw || dh != pdh)) pace_hitch("a render scale change");
    if ((o->sx != psx || o->sy != psy || dw != pdw || dh != pdh) && nlog++ < 200)
        LOG("[scale] frame %llu drawable %.0fx%.0f -> render scale %.3fx%.3f (reshape %d)\n", frame, dw, dh, o->sx, o->sy,
            o->shape != 1.0);
    psx = o->sx, psy = o->sy, pdw = dw, pdh = dh;
}

// (DevTools, runtime/ui/devtools.mm: while its IDE layout is up the game goes in a box of the window - weak)
extern bool devtools_view(double dw, double dh, double *x, double *y, double *w, double *h) __attribute__((weak));
// (vulkan/exec.c: DLSS or FSR draws the scene smaller and rebuilds it. The size it is rebuilt at is F1 > Output resolution
// times Render scale)
extern bool vk_taa_upscaling(void) __attribute__((weak));
extern bool vk_taa_up_stopped(void) __attribute__((weak));  // (... off after errors)
extern bool vk_taa_dynamic(void) __attribute__((weak));  // (... and its share follows the load)
void output_scale_size(double *w, double *h) { *w = last_w; *h = last_h; }

void output_scale(double dw, double dh, bool reshape_allowed, double now, double game_ms, double win_ms, OutScale *o) {
    double bx = 0, by = 0, bw = dw, bh = dh;
    bool boxed = devtools_view && devtools_view(dw, dh, &bx, &by, &bw, &bh);
    if (boxed) { dw = bw, dh = bh, reshape_allowed = false; }  // (16:9 in the box: a panel resize reallocates nothing)
    double fit = fmin(dw / 1920.0, dh / 1080.0);
    static double forced = -1, wide_test = -1;
    if (forced < 0) forced = getenv("LARECOMP_SCALE") ? atof(getenv("LARECOMP_SCALE")) : 0;
    if (wide_test < 0) wide_test = getenv("LARECOMP_WIDE_TEST") ? atof(getenv("LARECOMP_WIDE_TEST")) : 0;
    // F1 > Aspect ratio's fixed shapes: the largest such box in the window, bars around it (a window within 2% of the shape
    // is filled: 21:9 monitors are 2.37 to 2.4)
    static const double fixed[] = {[ASPECT_4_3] = 4.0 / 3, [ASPECT_16_10] = 1.6, [ASPECT_21_9] = 64.0 / 27};
    double ox = 0, oy = 0, a = reshape_allowed && g_settings.aspect >= ASPECT_4_3 && g_settings.aspect <= ASPECT_21_9 ? fixed[g_settings.aspect] : 0;
    if (a > 0 && fabs(dw / dh / a - 1) > 0.02) {
        double w = fmin(dw, dh * a), hh = w / a;
        ox = (dw - w) / 2, oy = (dh - hh) / 2, dw = w, dh = hh;
        fit = fmin(dw / 1920.0, dh / 1080.0);
    }
    double shape = wide_test > 0 ? wide_test : (dw / dh) / (16.0 / 9.0);
    bool reshape = reshape_allowed && fabs(shape - 1.0) > 0.005;
    if (!reshape) shape = 1.0;
    // render height in units of the Switch's 1080 lines
    double h, dyn = 1.0;
    bool hh = output_scale_handheld();  // (Pokémon Z-A told it runs handheld: its image is 720 lines)
    const bool up = vk_taa_upscaling && vk_taa_upscaling();
    g_up = up;
    int mode = g_settings.res_mode;  // (with upscaling: what the upscaler puts out)
    // F1 > Output resolution below Native: the picture is drawn at it and enlarged. An older file's N x goes its own way
    int box_w = 0, box_h = 0;
    const bool small = !(mode >= 1 && mode <= 8) && mode != RES_X15 && settings_res_box && // (without reshaping the picture is the 16:9 one in the window)
        settings_res_box(reshape ? dw : 1920.0 * fit, reshape ? dh : 1080.0 * fit, &box_w, &box_h);
    // The user changed a setting that changes the GPU's load (the menu, the start screen; Dynamic's own steps are g_dyn,
    // not a setting): the frame pacer's 30 fps hold and backoff were learned under the old load (pace.c).
    static int p_mode = -1, p_ups, p_aa, p_box, p_pct, p_dyn;
    if (p_mode >= 0) {
        extern void pace_settings_changed(const char *what);
        if (mode != p_mode || (small ? box_h : 0) != p_box || (mode == RES_PCT && g_settings.render_pct != p_pct) || g_settings.up_dynamic != p_dyn)
            pace_settings_changed("resolution");
        else if (g_settings.upscaler != p_ups) pace_settings_changed("upscaler");
        else if (g_settings.antialias != p_aa) pace_settings_changed("anti-aliasing");
    }
    p_mode = mode, p_ups = g_settings.upscaler, p_aa = g_settings.antialias, p_box = small ? box_h : 0, p_pct = g_settings.render_pct, p_dyn = g_settings.up_dynamic;
    double full = (reshape ? dh / 1080.0 : fit);  // Resolution, before Render scale
    if (small) full = fmin(full, box_h / 1080.0);
    if (hh) full *= 1080.0 / 720.0;
    if (forced > 0) h = forced;
    else if (mode >= 1 && mode <= 8) h = mode == 1 && g_gpu_integrated && !up && !hh ? 720 / 1080.0 : mode;
    else if (mode == RES_X15) h = 1.5;  // (between 1x and 2x: most of 2x's smoothing for about half its cost)
    else {
        h = full;
        if (mode == RES_Q75) h *= 0.75;
        else if (mode == RES_Q25) h *= 0.25;
        else if (mode == RES_Q50) h *= 0.5;
        else if (mode == RES_PCT) h *= g_settings.render_pct / 100.0;
    }
    // (an older file's 3x and 4x: no more than 200% of a small display)
    if (!(forced > 0) && !up && mode >= 3 && mode <= 8 && settings_res_most_lines && settings_res_most_lines() > 0)
        h = fmin(h, settings_res_most_lines() / (hh ? 720.0 : 1080.0));
    if (!(forced > 0) && vk_taa_up_stopped && vk_taa_up_stopped()) h = fmin(h, full);  // (drawn whole: 100% at most)
    h = fmax(h, 0.1);  // (.25x of a small window)
    g_dyn_up = up && vk_taa_dynamic && vk_taa_dynamic();
    g_dyn_on = !up && g_settings.up_dynamic;
    g_dyn_top = 1;
    if (g_dyn_up) {  // (output_scale_up_share)
        if (vk_taa_top_share) g_dyn_top = vk_taa_top_share();
        dyn_update(now, game_ms, win_ms, h * (hh ? 720 : 1080) * g_dyn_top);
    } else if (g_dyn_on) {
        g_dyn_top = h / full;
        static double pinned = -1;
        if (pinned < 0) pinned = getenv("LARECOMP_DYN_TEST") ? atof(getenv("LARECOMP_DYN_TEST")) : 0;
        if (pinned > 0) dyn = pinned;
        else { dyn_update(now, game_ms, win_ms, h * (hh ? 720 : 1080)); dyn = g_dyn; }
    }
    // The game sizes its render targets for the screen of the mode it was told (handheld: 1280x720, else 1920x1080), and
    // sx/sy are relative to that size. A fixed N x means N times the game's own image; only "match the display" and dynamic
    // resolution come from the window in units of the docked 1080 lines and need 1080/720 for a handheld game.
    double base_w = hh ? 1280.0 : 1920.0, base_h = hh ? 720.0 : 1080.0;
    double ax = h * shape, ay = h;
    double cap = fmin(MAX_TEX / (base_w * ax), MAX_TEX / (base_h * ay));
    if (cap < 1.0) { ax *= cap; ay *= cap; }
    o->ax = ax; o->ay = ay;
    o->sx = ax * dyn; o->sy = ay * dyn; o->shape = shape;
    last_w = base_w * ax, last_h = base_h * ay;
    // where the image goes in the window: fills it when reshaped, else a fitted 16:9 box
    if (reshape) { o->vw = dw; o->vh = dh; }
    else { o->vw = 1920.0 * fit; o->vh = 1080.0 * fit; }
    if (wide_test > 0) {
        double f2 = fmin(dw / (1920.0 * wide_test), dh / 1080.0);
        o->vw = 1920.0 * wide_test * f2; o->vh = 1080.0 * f2;
    }
    o->vx = (dw - o->vw) / 2; o->vy = (dh - o->vh) / 2;
    o->lines = o->vh > 0 ? base_h * o->sy / o->vh : 1;
    o->vx += ox, o->vy += oy;
    if (boxed) o->vx += bx, o->vy += by;
}
