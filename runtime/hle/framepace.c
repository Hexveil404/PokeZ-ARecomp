// Frame pacing: the game's speed doesn't depend on the frame rate.
// The game advances its world each frame by its frame period (16.67 ms) times the swap interval its frame timer
// (f_700000c910) reads from the system object - normally 1. When a frame takes longer than a vsync (GPU-bound at
// 32:9, a hitch), the next frame starts a vsync later but still advanced only 16.67 ms: slow motion (30 fps = half
// speed). tools/patches.py FRAME_STEPS_SITE routes that read here: we return how many vsyncs really passed since
// the last frame, so the world advances by the time that passed. The game's own waiting is unaffected (it reads
// the interval nowhere else). Shared by the macOS and Windows builds.
// FINDING (2026-10-09): forcing 2 steps did NOT change Link's walking speed - gameplay is a true fixed step per
// frame; this timer feeds something else. Kept for research, off by default. (2026-10-18: the read is the game's
// dynamic resolution's frame budget - tools/patches.py GAME_DYNRES_SITE, now off, so it no longer runs at all.)
//   LARECOMP_FRAMEPACE=1     hand the timer the vsyncs elapsed (default: the game's own value)
//   LARECOMP_FRAME_STEPS_MAX maximum steps per frame (default 4: after a long stall the game doesn't jump ahead)
//   LARECOMP_FORCE_STEPS=<n> (test) always n
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "../game_addresses.h"

extern volatile uint64_t g_vsync_count;  // runtime/hle/vi.c
uint64_t g_frame_steps_late;             // (stats) frames that advanced more than one step

uint32_t rt_frame_steps(uint32_t interval) {
    static int on = -1, max_steps, forced;
    if (on < 0) {
        const char *e = ENV("LARECOMP_FRAMEPACE");
        on = e ? atoi(e) != 0 : 0;  // off by default: the world (Link's movement) doesn't use this step (tested)
        e = ENV("LARECOMP_FRAME_STEPS_MAX");
        max_steps = e ? atoi(e) : 4;
        if (max_steps < 1) max_steps = 1;
        e = ENV("LARECOMP_FORCE_STEPS");
        forced = e ? atoi(e) : 0;
    }
    static int ncall;
    if (ENV("LARECOMP_LOG_FRAMEPACE") && ncall++ % 120 == 0) LOG("[framepace] call %d interval %u vsync %llu\n", ncall, interval, (unsigned long long)g_vsync_count);
    if (forced > 0) return (uint32_t)forced;
    static uint64_t last;
    uint64_t now = __atomic_load_n(&g_vsync_count, __ATOMIC_RELAXED);
    uint64_t steps = last ? now - last : 1;
    last = now;
    if (!on) return interval;
    if (steps < interval) steps = interval;  // (the game's own 30 fps mode: it waits that many vsyncs anyway)
    if (steps < 1) steps = 1;
    if (steps > (uint64_t)max_steps) steps = (uint64_t)max_steps;
    if (steps > 1) g_frame_steps_late++;
    return (uint32_t)steps;
}

// Pokémon Z-A's frame mode (tools/patches.py ZA_BUILDS): its configured vsyncs per frame - 1 (1: 30 fps). With
// the fps60 setting (or LARECOMP_FPS=60) 0: it presents every vsync and steps its world 1/60 s a frame. A frame
// that takes longer still steps 1/60 s: below 60 fps the whole game moves in slow motion (a player's log: 35 fps
// = 58% speed; the CPU-side game code couldn't keep up, an RTX 4060 waiting half the time). So the setting backs off
// by itself: presented below FPS60_MIN for FPS60_SLOW_S seconds in a row (after FPS60_WARM_S to settle - shaders
// building right after the switch), the game goes back to 30 fps for the rest of the session and the overlay says so
// (menu_notice). Choosing 60 again in F1 tries again. LARECOMP_FPS=30: as is; LARECOMP_FPS=60 or F1's "60 fps (always)"
// (fps60_lock): 60, no backing off - for players who'd rather have some slow motion than 30 fps.
// Seconds spent building shaders, or resizing the window (#178), count neither way (#22: an RX 9070 XT with a cold pipeline cache had three 1-2 s
// shader stalls in a battle and went back to 30 for the session, holding 60 otherwise).
#include "../settings.h"
#include "../platform.h"
#define FPS60_MIN 50
#define FPS60_SLOW_S 5
#define FPS60_WARM_S 5
bool g_za_any_rate;      // (this game code runs at any rate: runtime/ui/menu.mm leaves out the options of the older pacing)
bool g_za_frame_hook;    // (the game is Pokémon Z-A: exec.c leaves its GPU timing counters alone)
bool g_fps60_fell_back;  // (60 fps chosen, but this session went back to 30: runtime/ui/menu.mm says so)
int background_fps(void);  // (nvn/objects.c: the limit without the window's focus, 0: none now)
static bool fps60_holds(void) {
    extern uint64_t renderer_present_count(void);
    extern void menu_notice(const char *text, int seconds);
    static int last_setting = -1, warm, slow;
    static uint64_t t0, p0;
    int setting = g_settings.fps60 | g_settings.fps60_lock << 1;
    if (last_setting != setting) {  // (chosen again in F1: a new try)
        last_setting = setting;
        g_fps60_fell_back = false, warm = slow = 0, t0 = 0;
    }
    if (!g_settings.fps60 || g_fps60_fell_back) return false;
    if (g_settings.fps60_lock) return true;
    if (background_fps()) { t0 = 0, slow = 0; return true; }  // (few frames on purpose, the second it ends in too)
    uint64_t now = plat_now_ns(), pc = renderer_present_count();
    if (!t0) { t0 = now, p0 = pc; return true; }
    if (now - t0 < 1000000000ull) return true;
    double fps = (double)(pc - p0) * 1e9 / (double)(now - t0);
    t0 = now, p0 = pc;
    if (warm < FPS60_WARM_S) { warm++; return true; }
    static double min = -1;  // LARECOMP_FPS60_MIN: another floor (tests: 59 makes a busy scene back off)
    if (min < 0) min = ENV("LARECOMP_FPS60_MIN") ? atof(ENV("LARECOMP_FPS60_MIN")) : FPS60_MIN;
    extern uint64_t renderer_shader_builds(void);  // (the renderer: builds done, top bit = one being built now)
    static uint64_t b0;
    uint64_t b = renderer_shader_builds();
    bool building = (b >> 63) || (b & ~(1ull << 63)) - (b0 & ~(1ull << 63)) >= 2;  // (one now, or a few this second)
    b0 = b;
    // (nor seconds with the window resized - a new swapchain or a long image acquire, vulkan/device.c, #178)
    extern uint64_t vk_window_stalls(void) __attribute__((weak));
    static uint64_t w0;
    uint64_t wn = vk_window_stalls ? vk_window_stalls() : 0;
    if (wn != w0) building = true, w0 = wn;
    if (!building) slow = fps < min ? slow + 1 : 0;
    if (slow < FPS60_SLOW_S) return true;
    g_fps60_fell_back = true;
    LOG("[pace] 60 fps not held (%.0f fps for %d s): back to 30 fps - below 60 the game moves in slow motion\n", fps, slow);
    menu_notice(UI_TR("Back to 30 FPS: this PC didn't keep 60 FPS. To try again, set Frame limit to 30 FPS and back to 60 FPS.",
                      "De volta a 30 FPS: este PC não segurou 60 FPS. Para tentar de novo, mude o Limite de quadros para 30 FPS "
                      "e volte para 60 FPS."), 8);
    return false;
}
// ---- Pokémon Z-A: the world step decoupled from the frame rate (tools/za_patches.py FRAME_DT)
// The game's frame step (the frame clock, at its `ldr x8, [x1, #8]`) is the number of 1/60 s vsyncs the frame
// spanned, read from a duration: 16.7 ms -> 0 (one tick), 33.3 -> 1 (two ticks), ... At 57 fps a 17.5 ms frame still
// counts one tick, so the world runs at ~95 % speed: slow motion everywhere below the chosen rate. And the duration
// it hands us isn't its frame period at all: measured at a steady 60 fps it is ~8.5 ms (its CPU-busy time), so its
// own catch-up never fires here. tools/za_patches.py routes that read here: the duration we report comes from a
// fixed-timestep accumulator of the real time between calls - the step is the whole vsyncs owed, the fraction kept
// for the frames after - so the simulation tracks wall-clock time at any frame rate (and still lands exactly on 60 /
// 30). F1 > Constant game speed (the frame_dt setting, on by default; LARECOMP_FRAME_DT=0 / 1 overrides it at load):
// off hands the game its own duration, as before.
//   LARECOMP_FRAME_DT_FORCE=<n> (test) always hand the game n (its step is n + 1 ticks)
//   LARECOMP_FRAME_DT_LOG=1    the first 20 calls and every 60th: the time measured and the step handed on
// ---- Pokémon Z-A at any frame rate (2.0.2; tools/za_patches.py REAL_RATE)
// The action clock (f_700013b0c8, once a frame, on channel 0's duration) rounds the duration UP to a class - 60 / 30 / 20
// / 15 / 12 fps - and action states count ticks, movement and UI timelines scale, by the class. Here the same places get
// the ticks really owed (whole 1/60 s, the fraction kept for the frames after) and the real rate. 16,666,667 ns gives 1
// tick and 60.0, 33,333,334 ns gives 2 and 30.0: the game's own values, bit for bit.
// The few steps the game writes as 1/30 s an update (camera shakes, counting numbers) take the update's own length too.
// So this game code runs at any rate: a present and one update every 1/n s, every clock channel handed the same duration.
// F1 > Frame rate: fps_target = <n> in larecomp.ini (30..1000; 0: 60 or 30, as fps60 says). LARECOMP_ZA_FPS=<n> overrides
// it; =0 takes the pacing further down in this file instead (whole 1/60 s steps, the 30 / 60 modes), which stays for the
// game versions without these code sites (1.0.0, 2.0.0) and for replays recorded with it.
static struct {
    uint32_t ticks, fps_i, part, whole;
    float ran, len, f[8];
    uint32_t update;               // (rt_za_ticks, rt_za_past) channel 0's updates,
    uint64_t before, last, step;   // the time of those before this one, the last one's and this one's
} g_rate = {2, 30, 0, 2, 0, 2, {30, 1, 1, 1 / 30.f, .35f, .18f, .00025f, 1}, 0, 0, 0, 0};
static void pace_init(void);          // (a replay's recorded pacing, below)
static int pace_mode;
static bool pace_rate;                // (the replay was recorded with this pacing)
static bool g_rate_sites;             // (rt_za_action_clock has run: this game code has the REAL_RATE sites)
static uint64_t g_rate_dur;           // (fps_target: this frame's duration, for every channel. 0: off)
volatile uint32_t g_display_mhz;      // the refresh rate of a display the frames wait for, 1/1000 Hz (the backend's window loop;
                                      // 0: they don't wait for it, or not known)
enum { ZA_FPS_MIN = 30, ZA_FPS_MAX = 1000 };  // (the most: F1's "Uncapped". No PC gets there in play; a step is never
                                              // shorter than 1 ms, so an empty screen doesn't run too fast)
static int za_fps_chosen(void) {      // (0: off)
    static int env = -2;
    if (env == -2) env = ENV("LARECOMP_ZA_FPS") ? atoi(ENV("LARECOMP_ZA_FPS")) : -1;
    if (!g_rate_sites || !env) return 0;
    pace_init();
    if (pace_mode == 2 && !pace_rate) return 0;
    static int fps = -2;
    if (fps == -2) fps = ENV("LARECOMP_FPS") ? atoi(ENV("LARECOMP_FPS")) : -1;
    int n = env > 0 ? env : fps >= 0 ? (fps >= 60 ? 60 : 30) : g_settings.fps_target ? g_settings.fps_target : g_settings.fps60 ? 60 : 30;
    if (n < ZA_FPS_MIN) n = ZA_FPS_MIN;
    return n < ZA_FPS_MAX ? n : ZA_FPS_MAX;
}
bool za_uncapped(void) { return za_fps_chosen() == ZA_FPS_MAX; }
// (vulkan/fg_present.c) The rate of a game version that only has its own two; 0: any. Asked from the start on, when the action
// clock hasn't run yet: 2.0.2 has the sites, unless its code was translated by an older build - then channel 0 is stepped
// without it. (By g_rate_sites alone the window's images were made again twice at every start, and 4x became 2x meanwhile)
static uint32_t steps_without;        // (rt_za_frame_step: channel 0's, before the action clock has run)
int za_fps_fixed(void) {
    extern uint8_t g_main_build_id[8];
    static const uint8_t unknown[8], v202[8] = {0xB1, 0xF1, 0x2F, 0xD9, 0x19, 0xEA, 0xE8, 0x6A};
    if (za_fps_chosen()) return 0;
    if (!g_rate_sites && __atomic_load_n(&steps_without, __ATOMIC_RELAXED) < 120 && !(ENV("LARECOMP_ZA_FPS") && !atoi(ENV("LARECOMP_ZA_FPS"))) &&
        (!memcmp(g_main_build_id, v202, 8) || !memcmp(g_main_build_id, unknown, 8)))
        return 0;
    return g_settings.fps60 ? 60 : 30;
}
#ifndef __APPLE__
uint64_t vk_fg_period(void);          // (vulkan/fg_present.c)
#endif
int za_fps_target(void) {             // (0: off. Also vi.c's vsync timer and objects.c present_pace)
    int n = za_fps_chosen();
    int hz = (int)((g_display_mhz + 500) / 1000);  // (a frame a refresh is the most such a display shows)
    if (hz >= ZA_FPS_MIN && n > hz) n = hz;
#ifndef __APPLE__
    uint64_t p = n ? vk_fg_period() : 0;  // (with frame generation each frame takes several refreshes; rounded up here)
    if (p && (uint64_t)n * p > 1000000000ull) n = (int)((999999999ull + p) / p);
#endif
    return n;
}
bool za_fps_held(void) {               // (the display holds it below the chosen rate: nvn/limited.c)
    return za_fps_target() < za_fps_chosen();
}
// fps_target is only the most: a PC that makes fewer frames runs the game at its normal speed all the same, each update as
// long as the frame really took. rate_step keeps those steps even: exactly 1/fps_target s while the cap is reached, a late
// frame caught up by the next ones coming sooner (za_pace_turn), and else the smoothed frame time. Steps that jump from
// frame to frame left the player stuck after a roll in game code without the REAL_RATE sites (#237 #388).
static bool za_resync;                // (za_pace_turn: its schedule starts again from now)
static uint64_t za_waited;            // (... or that much later: a wait for a window image. vulkan/device.c acquire_image)
void za_pace_waited(uint64_t ns) { __atomic_fetch_add(&za_waited, ns, __ATOMIC_RELAXED); }
static uint64_t za_later(uint64_t now, uint64_t most) {
    // (once the images shown late are gone, the waits end. Waits that go on after 100 ms of it have another reason: then no
    // more than 1 % of the time)
    static uint64_t last, sum;
    uint64_t by = __atomic_exchange_n(&za_waited, 0, __ATOMIC_RELAXED);
    if (!by) return 0;
    if (by > most) by = most;
    uint64_t less = (now - last) / 100;
    sum = sum > less ? sum - less : 0, last = now;
    if (sum + by > 100000000) return 0;
    sum += by;
    return by;
}
static bool za_below;                 // (rate_step: the cap isn't reached, so there is no schedule to catch up with)
uint64_t za_frame_period(void) {      // (a frame at the cap; 0: fps_target off)
    uint64_t n = (uint64_t)za_fps_target();
#ifndef __APPLE__
    uint64_t p = n ? vk_fg_period() : 0;  // (frame generation's limit isn't always a whole number: 165 Hz at 2x is 82.5)
    if (n && p * n > 1000000000ull) return p;
#endif
    return n ? (1000000000ull + n - 1) / n : 0;  // (rounded up, as the game's own 16,666,667 and 33,333,334: rounded down, 15
                                                 // frames at 75 fps end just short of an animation's sixth frame)
}
// vi.c's timer: twice the rate, so that a late frame can be caught up - za_pace_turn paces. Below the cap twice the frames
// there are: uncapped, 2000 wakes a second would only take time from a small CPU
uint64_t za_vsync_period(void) {
    uint64_t p = za_frame_period(), d = __atomic_load_n(&za_below, __ATOMIC_RELAXED) ? __atomic_load_n(&g_rate_dur, __ATOMIC_RELAXED) : 0;
    return p ? (d > p ? d : p) / 2 : 16666667ull;
}
// A frame's turn, on a schedule of whole periods (objects.c present_turn, under its lock). Up to 100 ms late the schedule stands
// and the frames after come without a wait until they are back on it; later than that (a load) it starts again from now.
// again: don't catch up after a background wait. Keep a later deadline if our own cap is stricter.
uint64_t za_pace_turn(bool again, bool *even) {
    static uint64_t next;
    uint64_t now = plat_now_ns(), period = za_frame_period(), later = za_later(now, period / 4);
    bool resync = __atomic_exchange_n(&za_resync, false, __ATOMIC_RELAXED);
    if (later && next < now + period) next = (next > now ? next : now) + later;
    bool below = __atomic_load_n(&za_below, __ATOMIC_RELAXED);
    uint64_t catch_up = again ? 0 : below ? period / 8 : 100000000ull;
    if (resync || next > now + 2 * period || (next <= now && now - next > catch_up)) next = now;
    *even = !below;
    next += period;
    return next - period;
}
uint32_t rt_za_rate_u(uint32_t i) { return i == 0 ? g_rate.ticks : i == 1 ? g_rate.fps_i : i == 2 ? g_rate.part : g_rate.whole != 0; }
float rt_za_rate_f(uint32_t i) { return g_rate.f[i < 8 ? i : 0]; }
// The part of the way something goes each update, as written for 60 fps: less of it in a shorter update, the same in a second
uint32_t rt_za_ease(float part) {
    if (g_rate.f[7] < 1) part = 1 - powf(1 - part, g_rate.f[7]);
    uint32_t bits;
    memcpy(&bits, &part, 4);
    return bits;
}
// The ticks for one state's counter (`key`: its address), which stands at `at`: the whole 1/60 s since that counter started,
// less those it has. The ticks owed by the clock (g_rate.ticks) carry a fraction over from before a state started, so above
// 60 fps a state of n ticks ended up to a tick before its time - and its animation, started with it, before its last frame
// (a ladder's rungs show what comes of that). At 60 and 30 fps both are 1 and 2 an update, as in the game.
typedef struct { uint64_t key, from; uint32_t at, n, update; } TickCount;
static TickCount tick_counts[1024];
static pthread_mutex_t tick_lock = PTHREAD_MUTEX_INITIALIZER;
static TickCount *tick_find(uint64_t key, bool add) {  // (tick_lock held; NULL: none, or no room)
    TickCount *room = NULL;
    for (uint32_t i = (uint32_t)(key >> 3 ^ key >> 13), k = 0; k < 16; i++, k++) {
        TickCount *e = &tick_counts[i % 1024];
        if (e->key == key) return e;
        if (!room && (!e->key || g_rate.update - e->update > 2)) room = e;  // (its state is over)
    }
    if (!add || !room) return NULL;
    *room = (TickCount){.key = key, .at = UINT32_MAX};
    return room;
}
uint32_t rt_za_ticks(uint64_t key, uint32_t at) {
    const uint64_t tick = 16666667;
    pthread_mutex_lock(&tick_lock);
    TickCount *e = tick_find(key, true);
    uint32_t n = g_rate.ticks;
    if (e && !(e->update == g_rate.update && e->at == at)) {
        if (e->at + e->n != at || g_rate.update - e->update > 1) e->from = g_rate.before - at * tick;  // (a new one, or set by the game)
        uint64_t whole = (g_rate.before + g_rate.step - e->from + 8) / tick;
        n = g_rate.step && whole > at ? (uint32_t)(whole - at) : 0;
        e->at = at, e->n = n, e->update = g_rate.update;
    } else if (e) n = e->n;
    pthread_mutex_unlock(&tick_lock);
    return n;
}
uint32_t rt_za_ticked(uint64_t key) {  // what this update has added to it
    pthread_mutex_lock(&tick_lock);
    TickCount *e = tick_find(key, false);
    uint32_t n = e && e->update == g_rate.update ? e->n : 0;
    pthread_mutex_unlock(&tick_lock);
    return n;
}
// A number of 30 fps frames counted up (its bits, and those of the number it ends on): the frames that passed, ending on
// that number exactly
uint32_t rt_za_count(uint32_t at, uint32_t end) {
    float a, e;
    memcpy(&a, &at, 4), memcpy(&e, &end, 4);
    float n = a + g_rate.f[1];
    if (a < e && n > e) n = e;
    memcpy(&at, &n, 4);
    return at;
}
// A count of ticks the game compares before it adds this update's own (a ladder's rungs, f_70005556a4; `who`: that state):
// `end` ticks and an update more. That is end + 1 ticks at 60 fps and end + 2 at 30, but hardly more than end above 60: a
// rung of 200 ms from 75 fps on, where the game's own are 217 and 233. A rung's clip has to play to its sixth frame, 200 ms;
// one that ends just short of it takes most of the next one's rise with it, so the player climbed fast and slow in turns, and
// fell from the top where that next one was the climb over the edge. So always end + 1 ticks (at 60 and 30 the game's own
// update), and never before the clip has played `end` of them. The clip starts with the whole update that starts the count
// and hasn't had this one yet, so with this one longer than that one (the frame rate falls) the ticks alone come too soon.
bool rt_za_past(uint64_t who, uint32_t at, uint32_t end, bool runs) {
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    static uint64_t was, from;
    static uint32_t was_at, was_update;
    pthread_mutex_lock(&lock);
    // (a new count: its first update was the one before. After updates without this state - a pause - it is still the same one)
    if (who != was || at < was_at || (!at && g_rate.update - was_update > 1))
        from = g_rate.before - g_rate.last - at * 16666667ull;
    bool over = at + (runs ? g_rate.ticks : 0) > end && (g_rate.before - from) * 3 >= end * 50000000ull;
    was = who, was_at = over ? UINT32_MAX : at, was_update = g_rate.update;
    pthread_mutex_unlock(&lock);
    return over;
}
// A glide (f_700019ada0): somebody is moved to a spot, 1/n of the way that is left an update, n a byte that counts down. The
// byte holds the updates of the 60 fps class at any rate, 1/60 s each (so it always fits), and n is what is left of them,
// the part of one that has run taken off, in updates as long as this one.
float rt_za_glide(uint32_t left) {
    float n = ((float)left - g_rate.ran) / g_rate.len;
    return n > 1 ? n : 1;
}
uint32_t rt_za_glide_left(uint32_t left) {
    return (float)left - g_rate.ran > g_rate.len && left > g_rate.whole ? left - g_rate.whole : 0;
}
// A duration the game looks up by class: the frame's own with fps_target
uint64_t rt_za_period(uint64_t by_class) {
    uint64_t d = __atomic_load_n(&g_rate_dur, __ATOMIC_RELAXED);
    return d ? d : by_class;
}
static float rate_fps(uint64_t ns) { return (float)(1e9 / (double)ns); }
static void glide_clock(int64_t d, int64_t tick) {  // (rt_za_glide's part of an update that has run, this one's length, the whole ones over)
    static int64_t acc;
    g_rate.ran = (float)acc / (float)tick, g_rate.len = (float)d / (float)tick;
    acc += d;
    g_rate.whole = (uint32_t)((acc + 8) / tick);
    acc -= (int64_t)g_rate.whole * tick;
}
// The scripts' steps (scripts.c): above 60 fps not each update is one, but the first after each 1/60 s of real time - paused
// or in slow motion as well. `at`: the real time so far
static struct { int64_t acc; uint64_t at; bool due; } g_script = {0, 0, true};
bool rt_za_script_step(uint64_t *at) {
    *at = g_script.at;
    return g_script.due;
}
static void script_clock(int64_t d, int64_t tick) {
    g_script.at += (uint64_t)d, g_script.acc += d;
    int target = pace_mode > 0 ? 1000 : za_fps_target();  // (recording and replaying: by the recorded lengths alone, on any display)
    g_script.due = !target || target <= 60 || g_script.acc + 1000 >= tick;
    if (g_script.due) g_script.acc = g_script.acc > tick ? (g_script.acc - tick) % tick : 0;
}
// Channel 0's duration in, the duration the game classes by out: under 33 ms the 60 fps class with fps_target (its
// remaining uses are waits of a frame more, and flags: too long is safe, too short isn't), else the game's own rule
uint64_t rt_za_action_clock(uint64_t ns) {
    static int64_t acc;
    g_rate_sites = g_za_any_rate = true;
    const int64_t tick = 16666667;
    uint64_t took = __atomic_load_n(&g_rate_dur, __ATOMIC_RELAXED);
    script_clock(took ? (int64_t)took : tick, tick);
    g_rate.before += g_rate.step, g_rate.last = g_rate.step, g_rate.update++;
    g_rate.step = (int64_t)ns <= 0 ? 0 : ns > 100000000ull ? 100000000ull : ns;
    if ((g_rate.step + 8) % (uint64_t)tick <= 16) g_rate.step = (g_rate.step + 8) / (uint64_t)tick * (uint64_t)tick;  // (50,000,000 is three)
    if ((int64_t)ns <= 0) {  // (paused: the counters check that themselves too; a glide counts updates, paused or not)
        uint64_t real = __atomic_load_n(&g_rate_dur, __ATOMIC_RELAXED);
        glide_clock(real ? (int64_t)real : tick, tick);
        g_rate.ticks = 0;
        return ns;
    }
    const int64_t d = (int64_t)g_rate.step;
    glide_clock(d, tick);
    acc += d;
    int64_t n = (acc + 8) / tick;  // (+8: 50,000,000 ns, the game's own three ticks, is 1 ns short of them)
    acc -= n * tick;
    g_rate.ticks = (uint32_t)n;
    g_rate.part = (ns + 8) % (uint64_t)tick > 16;  // (not whole ticks: a count of them can run a fraction ahead)
    float fps = rate_fps(ns), s = 30.f / fps;
    g_rate.fps_i = (uint32_t)(fminf(fps, 750) + .5f);  // (750: a menu's wait of a third of a second counts its updates in a byte; from 766 a second on it never ended)
    g_rate.f[0] = fps, g_rate.f[1] = s, g_rate.f[2] = fps / 30.f, g_rate.f[3] = (float)((double)ns / 1e9);
    g_rate.f[4] = .35f * s, g_rate.f[5] = .18f * s, g_rate.f[6] = .00025f * (s * s), g_rate.f[7] = fps > 60.01f ? 60.f / fps : 1.f;
    // (33.37 ms, frame generation on a 59.94 Hz display: rounded up as the game does, that would be its 20 fps class)
    return !za_fps_target() ? ns : ns < 33000000ull ? 16666667ull : ns > 33333334ull && ns < 33800000ull ? 33333334ull : ns;
}
static __thread uint64_t t_timeline_ns;
void rt_za_timeline_dur(uint64_t ns) { t_timeline_ns = ns; }
float rt_za_timeline_fps(void) { return (int64_t)t_timeline_ns > 0 ? rate_fps(t_timeline_ns) : 60.f; }
// This frame's step with fps_target. At the cap: exactly its period. Below it (25 ms behind for 0.25 s, or 60 ms): the frame
// time, smoothed, plus a little of what the game still owes the clock (at most 15%), so that the world keeps real time and no
// step differs much from the one before. At the cap again after 0.5 s there.
// Smoothed: the last nine frames without the longest and the shortest say soon what a new place takes; how much longer or
// shorter than that the frames are over 0.7 s goes on top. The nine alone are off for good where frames come in a pattern:
// 50 fps on a 60 Hz display that waits for its refresh is four frames of 16.7 ms and one of 33.3.
// Never longer than 1/30 s, the Switch's own frame, so below 30 fps the game slows down as it does there: a move's hit is
// checked once an update, and a dash moved further than that passes through its target (#222).
static uint64_t rate_step(uint64_t dt, uint64_t period, bool restart) {
    enum { N = 9 };
    static uint64_t last[N], late, good;
    static unsigned at;
    static double avg, all, mid, rest, owed, more;
    static bool below;
    const double p = (double)period, most = period > 33000000ull ? p : 32900000.;  // (33 ms and up: the game's own 30 fps mode)
    if (restart) {
        for (int i = 0; i < N; i++) last[i] = period;
        avg = all = mid = p, rest = 1, owed = more = 0, late = good = 0, below = p < 2e6;  // (uncapped: nothing to be late for)
    }
    if (dt > 100000000ull && background_fps()) {  // (5 fps in the background: the longest step, whatever the cap - at a sixth of the speed)
        owed = p;
        return (uint64_t)most;
    }
    if (dt <= 100000000ull) {  // (longer: a load, a shader build - the world skips it)
        last[at++ % N] = dt;
        uint64_t sum = 0, lo = last[0], hi = last[0];
        for (int i = 0; i < N; i++) sum += last[i], lo = last[i] < lo ? last[i] : lo, hi = last[i] > hi ? last[i] : hi;
        avg += ((double)(sum - lo - hi) / (N - 2) - avg) * 0.2;
        double w = fmin(avg / 7e8, 0.2);
        all += ((double)dt - all) * w, mid += (avg - mid) * w;
        rest += (all / mid - rest) * 0.1;
        owed += (double)dt;
    } else owed = below ? avg * rest : p;
    double mean = avg * rest, step = p;
    if (!below) {
        owed -= (owed - p) * (double)dt / 1e10;  // (a display a little slower than its name, 59.94 Hz: not below the cap)
        late = owed - p > 2.5e7 ? late + dt : 0;
        if (late > 250000000ull || owed - p > 6e7) below = true, good = 0, more = 0;
    } else {
        good = mean < p * 1.003 ? good + dt : 0;
        if (good > 500000000ull) below = false, late = 0, owed = p, __atomic_store_n(&za_resync, true, __ATOMIC_RELAXED);
    }
    if (below) {
        more += (fmin(fmax((owed - mean) * 0.1, -0.15 * mean), 0.15 * mean) - more) * 0.1;
        step = fmin(fmax(mean + more, p), most);
    }
    // (updates that come faster than the cap, with nothing shown to wait for: the world doesn't run ahead of the clock)
    if (!below && owed - step < -3 * p) step = fmax(owed + 3 * p, 1e5);
    owed = fmin(owed - step, 1e8);
    __atomic_store_n(&za_below, below, __ATOMIC_RELAXED);
    return (uint64_t)step;
}
static uint32_t za_step_n;  // (the game thread) this frame's accumulator step (rt_za_frame_step hands it on)
// ---- The pacing a recorded play had (runtime/hle/input.c LARECOMP_RECORD / LARECOMP_REPLAY): one line a frame in
// <recording>.pace - the accumulator's step, whether the 60 fps mode held, and the game's time step. Replayed, the
// game gets those instead of this PC's clock: the buttons alone, keyed by the game's time, drifted within seconds -
// at another frame rate (a hidden window here ran at 30 fps where the player had 45) the steps, the per-frame 30 / 60
// fps mode and so every movement came out different, and the replay walked somewhere else.
typedef struct { uint8_t n, on, vstep; } PaceRec;
static FILE *pace_rec;
static PaceRec *pace_tab;
static size_t pace_n, pace_at;
static uint64_t *pace_dur;  // (fps_target: the updates' lengths)
static size_t pace_nd, pace_dur_at;
static int pace_mode = -1;  // 0 off, 1 recording, 2 replaying
static void pace_init(void) {
    if (pace_mode >= 0) return;
    pace_mode = 0;
    const char *p = getenv("LARECOMP_REPLAY"), *r = getenv("LARECOMP_RECORD");
    char path[1100];
    if (p && *p) {
        snprintf(path, sizeof path, "%s.pace", p);
        FILE *f = fopen(path, "rb");
        if (!f) { LOG("[replay] no %s: the pacing comes from this PC's clock (the replay drifts)\n", path); return; }
        size_t cap = 0;
        unsigned n, on, vs;
        while (fscanf(f, "%u %u %u", &n, &on, &vs) == 3) {
            if (pace_n == cap) pace_tab = rt_grow(pace_tab, (cap = cap ? cap * 2 : 65536) * sizeof *pace_tab);
            pace_tab[pace_n++] = (PaceRec){(uint8_t)n, (uint8_t)on, (uint8_t)vs};
        }
        int rate;  // (then, with fps_target: "rate <n>" where it was set, and the length of every update after it, ns)
        unsigned long long d;
        size_t cap_d = 0;
        for (;;) {
            if (fscanf(f, " rate %d", &rate) == 1) pace_rate = true;
            else if (pace_rate && fscanf(f, "%llu", &d) == 1) {
                if (pace_nd == cap_d) pace_dur = rt_grow(pace_dur, (cap_d = cap_d ? cap_d * 2 : 65536) * sizeof *pace_dur);
                pace_dur[pace_nd++] = d;
            } else break;
        }
        fclose(f);
        pace_mode = 2;
        LOG("[replay] pacing of %zu frames from %s\n", pace_n + pace_nd, path);
    } else if (r && *r) {
        snprintf(path, sizeof path, "%s.pace", r);
        if ((pace_rec = fopen(path, "wb"))) pace_mode = 1;
    }
}
static pthread_mutex_t pace_lock = PTHREAD_MUTEX_INITIALIZER;  // (pace_rec: pace_record_stop closes it from another thread)
// The pacing's recording ends here (runtime/bugrec.c: before it packs the file)
void pace_record_stop(void) {
    pthread_mutex_lock(&pace_lock);
    if (pace_rec) fclose(pace_rec), pace_rec = NULL;
    if (pace_mode == 1) pace_mode = 0;
    pthread_mutex_unlock(&pace_lock);
}
static const PaceRec *pace_replayed(void) {
    pace_init();
    return pace_mode == 2 && pace_at < pace_n ? &pace_tab[pace_at] : NULL;
}
static bool za_dyn30, za_dyn30_prev;  // (rt_za_frame_cfg: this frame / the one before ran in the game's 30 fps mode)
uint64_t rt_za_frame_dt(uint64_t real_ns) {
    static int64_t acc;  // (signed: below zero, the world is ahead of the clock - see below)
    static uint64_t last_ns;
    static bool was_on;
#ifndef __APPLE__
    {   // The cap's wait, before the game reads the controller (objects.c), then NVIDIA Reflex's (vulkan/reflex.c) or AMD
        // Anti-Lag 2's (vulkan/antilag.c). The cap isn't left to their drivers (Reflex's minimumIntervalUs): they don't know our
        // schedule, by which a late frame is caught up
        extern bool vk_rfx_new_frame(void);
        extern void vk_rfx_frame_start(void), present_pace_start(void), vk_alag_frame_start(uint64_t id);
        extern uint64_t vk_rfx_tick(void);
        bool starts = vk_rfx_new_frame();
        present_pace_start();
        if (starts) vk_rfx_frame_start();
        vk_alag_frame_start(starts ? vk_rfx_tick() : 0);  // (every tick: switching it off is told here too)
    }
#endif
    {
        static uint64_t rate_last;
        static int rate_was;
        int target = za_fps_target();
        if (target) {
            uint64_t t = plat_now_ns();
            uint64_t d = rate_step(rate_last ? t - rate_last : za_frame_period(), za_frame_period(), target != rate_was);
            if (pace_mode == 2 && pace_dur_at < pace_nd) d = pace_dur[pace_dur_at++];
            __atomic_store_n(&g_rate_dur, d, __ATOMIC_RELAXED);
            if (target != rate_was) LOG("[pace] at most %d fps: every clock channel on the frame's own duration\n", target);
            if (pace_mode == 1) {
                pthread_mutex_lock(&pace_lock);
                if (pace_rec && target != rate_was) fprintf(pace_rec, "rate %d\n", target);
                if (pace_rec) fprintf(pace_rec, "%llu\n", (unsigned long long)d), fflush(pace_rec);
                pthread_mutex_unlock(&pace_lock);
            }
            rate_last = t, rate_was = target, was_on = false, za_step_n = 0;
            return 0;
        }
        rate_last = 0, rate_was = 0;
        __atomic_store_n(&g_rate_dur, 0, __ATOMIC_RELAXED);
    }
    if (!g_settings.frame_dt) { was_on = false, za_step_n = 0; return real_ns; }
    uint64_t now = plat_now_ns();
    if (!was_on) { was_on = true, last_ns = now, acc = 0; }  // (turned on: nothing owed from before)
    uint64_t dt = now - last_ns;
    last_ns = now;
    // A stall over 100 ms (a load, a shader build) doesn't jump the world: the excess is dropped, not kept - kept, it
    // fast-forwarded the world at 4 steps a frame after every load
    if (dt > 100000000ull) dt = 100000000ull;
    const uint64_t step = 16666667ull;  // (the game's fixed step: 1/60 s)
    // The game's own bands, by its strict `>` thresholds (16,666,667 / 33,333,366 / 50,000,000 / 66,666,667 ns): a
    // duration of band[n] reads as n
    static const uint64_t band[5] = {0, 16666668ull, 33333367ull, 50000001ull, 66666668ull};
    static int force = -2;
    if (force == -2) { const char *e = ENV("LARECOMP_FRAME_DT_FORCE"); force = e ? atoi(e) : -1; }
    uint64_t n;
    if (force >= 0) n = (uint64_t)(force > 4 ? 4 : force);
    else {
        // Whole 1/60 s vsyncs owed since the last call - at least one: every frame moves the world one tick, so a
        // frame shorter than a tick is charged that tick too (#368, found and fixed by mgt1309). Charged nothing, it
        // left its time in the accumulator for a later longer frame to spend again as a second tick: frames of 10, 10
        // and 30 ms (three ticks of time) gave 1, 1, 2 ticks; uneven pacing around 60 fps ran the world up to 7%
        // fast over 11 s with the fps counter on 60. Below zero the world is ahead; no further ahead than 100 ms (the
        // dt clamp's horizon) after a run of early frames, so it doesn't hold back the catch-up for long afterwards.
        acc += (int64_t)dt;
        int64_t owed = acc / (int64_t)step;
        if (owed < 1) owed = 1;
        acc -= owed * (int64_t)step;  // (a long frame's time past the cap below is dropped, as before)
        if (acc < -100000000ll) acc = -100000000ll;
        // The subsystems' step is this value + 1 (their "0" is one tick: the 30 fps mode's configured 1 gives two), so
        // the vsyncs owed less one: 60 fps -> 0 (one tick), 40 fps -> 0, 1, 0, 1 (1.5: full speed), 30 fps -> 1
        n = (uint64_t)(owed - 1);
        // At most 1 (two ticks, the 30 fps frame): a battle move's hit is checked once a frame, and a dash moved further
        // than that passed through its target - Flame Wheel did no damage at ~22 fps, steps 1 and 2 by turns (#222: 10 of
        // 10 hits with the game's own step, most missed with the catch-up; ~45 ms on every frame missed them all; speed
        // mods on emulators break it the same way). Below 30 fps the world slows down, as on the Switch.
        // LARECOMP_ZA_MAX_STEP=<n> (up to 4, the game's own most) the catch-up below 30 fps as before v0.1.25
        static int max_step = -1;
        if (max_step < 0) max_step = ENV("LARECOMP_ZA_MAX_STEP") ? atoi(ENV("LARECOMP_ZA_MAX_STEP")) : 1;
        if (n > (uint64_t)max_step) n = (uint64_t)max_step;
        if (n > 4) n = 4;
        const PaceRec *pr = pace_replayed();
        if (pr) n = pr->n > 4 ? 4 : pr->n;  // (a replay: the recorded play's step)
    }
    static int log = -1;
    if (log < 0) log = ENV("LARECOMP_FRAME_DT_LOG") != NULL;
    if (log) {
        static int nc;
        if (nc++ < 20 || nc % 60 == 0)
            LOG("[framedt] call %d dt %llu ns (game %llu) -> step %llu (%s)\n", nc, (unsigned long long)dt,
                (unsigned long long)real_ns, (unsigned long long)n, force >= 0 ? "forced" : "accumulated");
    }
    {   // the world's speed against the clock, once every 3600 frames (#368: 64 ticks/s for 11 s at 60 fps went unseen):
        // ~60 ticks/s at 30 fps and up; below 30 fps less (two ticks a frame at most, #222). Time past 100 ms a frame
        // (a load) isn't counted - the world skips it by design.
        static uint64_t calls, ticks, ns;
        ticks += n + 1, ns += dt;
        if (++calls % 3600 == 0) {
            LOG("[pace] world: %llu ticks over %.1f s of frames (%.2f ticks/s)\n", (unsigned long long)ticks, ns / 1e9,
                ns ? ticks * 1e9 / ns : 0.0);
            ticks = ns = 0;
        }
    }
    za_step_n = (uint32_t)n;
    return band[n];
}

// The step each clock channel is handed (the same function's update loop, `mov w2, w20`: tools/za_patches.py
// FRAME_STEP, 2.0.2). The duration above only reaches the game in its 30 fps mode: in its 60 fps mode the frame clock
// takes its configured step (0) and ignores the measured one, so the world stepped 1/60 s a frame and slowed down
// below 60 fps. Here the channels get max(the game's step, the accumulator's), the frame clock's own choice and mode
// untouched (forcing its measured-duration flag instead flipped its 60 / 30 controller and doubled the speed).
// The loop's "subsystems" are the game's clock channels (11 in 2.0.2): each update call only stores its channel's
// step, and what reads a channel runs later. Channel 0 keeps the game's own step in its 60 fps mode: given two ticks
// there - which that mode never hands a channel - it left the player stuck after a roll over changing ground height,
// roll / crouch / walk refused for good and turning still allowed (Steam Deck at ~48 fps). Found by bisecting the
// channels on a save that got stuck within a minute: channel 0 alone on one tick - never stuck, the world at full
// speed; channel 0 alone on two ticks - stuck, and slow (the world's speed is in the other channels). The 30 fps mode
// hands every channel two ticks itself and keeps the catch-up on all of them. Channel 0 is the index the bisect found
// (the channels' order isn't known from the code - the count is logged once, "[pace] clock channels: 11").
//   LARECOMP_FRAME_STEP=0              the game's step on every channel (the 60 fps mode slows down below 60 again)
//   LARECOMP_FRAME_STEP_KEEP=<i>,<j>.. the channels that keep the game's step (default 0; "none": every one takes the
//                                      accumulator's)
static bool keeps_game_step(uint32_t channel) {
    static int init;
    static uint64_t mask = 1;  // (channel 0)
    if (!init) {
        init = 1;
        const char *e = ENV("LARECOMP_FRAME_STEP_KEEP");
        if (e && *e) {  // (set but empty: the default)
            mask = 0;
            for (const char *p = e; *p;) {
                char *end;
                unsigned long v = strtoul(p, &end, 10);
                if (end == p) break;
                if (v < 64) mask |= 1ull << v;
                p = *end ? end + 1 : end;
            }
            LOG("[pace] clock channels keeping the game's step: %s\n", e);
        }
    }
    return channel < 64 && (mask >> channel & 1);
}
extern bool g_za_mode_dyn;  // (rt_za_frame_cfg, below)
static uint32_t g_ch0_world;     // (frame_step: this frame's world ticks - channel 1's step + 1)
static bool g_ch0_smooth;        // (frame_step: channel 0 gets ch0_duration this frame)
static bool g_ch0_restart = true;  // (a frame without it: the next starts afresh)
static bool g_ch_set_hooked;     // (ch_set_install: the clock's set function is ch_set_hook)
static GuestFn g_ch_set_orig;

// Channel 0's duration this frame (LARECOMP_DYN_CH0=6, see frame_step): the world's time averaged over the last frames,
// plus a fifth of what it is still owed - over time exactly the world's time, never jumping by a whole tick
static uint64_t ch0_duration(uint32_t world_ticks) {
    const double tick = 16666667.0;  // (the game's own table: 16,666,667 ns a tick)
    static double ema = tick, owed;
    static uint64_t frames;
    static double t_ch0, t_world;
    if (g_ch0_restart) g_ch0_restart = false, ema = tick, owed = 0;  // (just turned on: nothing carried over)
    frames++;
    double world = world_ticks * tick;
    ema = ema * 0.9 + world * 0.1;
    owed += world;
    if (owed > 6 * tick) owed = 6 * tick;  // (a load: the world far ahead - not caught up at length afterwards)
    double d = ema + (owed - ema) * 0.2;
    if (d < 0.5 * tick) d = 0.5 * tick;
    if (d > 4.2 * tick) d = 4.2 * tick;
    owed -= d;
    t_ch0 += d, t_world += world;
    if (frames % 3600 == 0)
        LOG("[pace] channel 0 smooth: %.1f s (world %.1f s), owed %.1f ms\n", t_ch0 / 1e9, t_world / 1e9, owed / 1e6);
    return (uint64_t)(d + 0.5);
}
// The clock's set function (x0 the clock's channels, w1 the channel, w2 the step): channel 0 is stored the smooth
// duration through the channels' own store (vtable +0x10), every other channel goes through the game's code
static void ch_set_hook(Cpu *c) {
    if ((uint32_t)c->x[1] != 0 || !g_ch0_smooth) { g_ch_set_orig(c); return; }
    uint64_t store = *(const uint64_t *)(uintptr_t)(*(const uint64_t *)(uintptr_t)c->x[0] + 0x10);
    c->x[2] = ch0_duration(g_ch0_world);
    guest_call(c, store);
}
// The camera judders on any frame rate between 30 and 60 (#224: turning it with the stick, ~15 px a frame and ~30 on
// every frame the world took two ticks - 15 15 15 30 at 48 fps, measured from a replay's frames): the camera's turn
// is the stick times channel 1's time (the world's), whole ticks of 16.7 / 33.3 ms by turns, while the picture comes
// at an even ~21 ms. Channel 1 is read by ~35 places a frame (LARECOMP_CLOCK_GET_LOG=1), and two of them rewrite it
// scaled (f_700013b2e4 / 7001b53f78 in 2.0.2: time scale and pause per channel); bisected on the replay, the reader
// that judders is the camera's update (f_7000370e20 in 2.0.2: its channel at +0x124, the time to seconds through
// 0x7003308200), one of five like sites in its class. Channel 1 itself stays in whole ticks - the world's code
// catches its moments on them (#309's ladder, on channel 0) and #179's banner went wrong on a changed world step -
// and only those sites get a copy of its record with a smooth duration (the same rule as channel 0's: the world's
// time averaged, what it is owed paid back gradually, so over any few frames it is the world's time).
// The sites are found by their code, not their addresses (any build): ldr w1, [x19, #0x124] / ldr x8, [x0] /
// ldr x8, [x8] / blr x8 just before the return address (a "[pace] camera" line logs each one found).
// LARECOMP_CAM_SMOOTH=0 off
static uint64_t g_cam_dur;  // (0: none this frame)
static bool g_cam_on;
static uint64_t cam_duration(uint32_t world_ticks, bool restart) {
    const double tick = 16666667.0;
    static double ema = 16666667.0, owed;
    if (restart) ema = tick, owed = 0;
    double world = world_ticks * tick;
    ema = ema * 0.9 + world * 0.1;
    owed += world;
    if (owed > 6 * tick) owed = 6 * tick;
    double d = ema + (owed - ema) * 0.2;
    if (d < 0.5 * tick) d = 0.5 * tick;
    if (d > 4.2 * tick) d = 4.2 * tick;
    owed -= d;
    return (uint64_t)(d + 0.5);
}
static bool cam_site(uint64_t lr) {
    static __thread struct { uint64_t lr; bool yes; } memo[16];  // (per thread: no lock on a call made ~1M times a minute)
    unsigned i = (unsigned)(lr >> 2) & 15;
    if (memo[i].lr == lr) return memo[i].yes;
    bool yes = lr >= 0x7000000000ull + 16 && lr < 0x7800000000ull && !(lr & 3);
    if (yes) {
        const uint32_t *w = (const uint32_t *)(uintptr_t)(lr - 16);
        yes = w[0] == 0xB9412661u && w[1] == 0xF9400008u && w[2] == 0xF9400108u && w[3] == 0xD63F0100u;
    }
    if (yes) {
        static _Atomic int logged;
        if (atomic_fetch_add(&logged, 1) < 8) LOG("[pace] camera: channel 1 smooth at %llx\n", (unsigned long long)lr);
    }
    memo[i].lr = lr, memo[i].yes = yes;
    return yes;
}
static void cam_record(Cpu *c, uint32_t ch, uint64_t lr) {
    uint64_t d = g_cam_dur;
    if (ch != 1 || !d || !cam_site(lr)) return;
    static __thread uint64_t rec[2];  // (the record's first word as it is, its duration the smooth one)
    rec[0] = ((const uint64_t *)(uintptr_t)c->x[0])[0], rec[1] = d;
    c->x[0] = (uint64_t)(uintptr_t)rec;
}
// The channels' getter (vtable +0: x0 + 16 * channel + 8, the channel's record; its duration at +8)
static void clock_get_hook(Cpu *c) {
    uint32_t ch = (uint32_t)c->x[1];
    c->x[0] = c->x[0] + ((uint64_t)(int64_t)(int32_t)ch << 4) + 8;
    cam_record(c, ch, c->x[30]);
}
// (diagnostics, LARECOMP_CLOCK_GET_LOG=1) who reads which channel: the getter (vtable +0, x0 + 16 * channel + 8)
static struct { uint64_t lr; uint32_t ch; uint64_t n; } g_get_tab[256];
static pthread_mutex_t g_get_lock = PTHREAD_MUTEX_INITIALIZER;
static void clock_get_log(Cpu *c) {
    uint32_t ch = (uint32_t)c->x[1];
    uint64_t lr = c->x[30];
    pthread_mutex_lock(&g_get_lock);
    for (int i = 0; i < 256; i++) {
        if (g_get_tab[i].lr == lr && g_get_tab[i].ch == ch) { g_get_tab[i].n++; break; }
        if (!g_get_tab[i].lr) { g_get_tab[i].lr = lr, g_get_tab[i].ch = ch, g_get_tab[i].n = 1; break; }
    }
    static uint64_t calls;
    if (++calls % 200000 == 0) {
        LOG("[clockget] after %llu calls:", (unsigned long long)calls);
        for (int i = 0; i < 256 && g_get_tab[i].lr; i++)
            LOG(" %llx/%u:%llu", (unsigned long long)g_get_tab[i].lr, g_get_tab[i].ch, (unsigned long long)g_get_tab[i].n);
        LOG("\n");
    }
    pthread_mutex_unlock(&g_get_lock);
    c->x[0] = c->x[0] + ((uint64_t)(int64_t)(int32_t)ch << 4) + 8;
    cam_record(c, ch, lr);
}
// Found from the clock's loop itself (rt_za_frame_step runs just before its call: x0 the channels, x8 the function their
// vtable +8 holds), and checked against the code it must be - adrp x8 / add x8 / ldr x2, [x8, w2, sxtw #3] / ldr x8, [x0]
// / ldr x3, [x8, #0x10] / br x3 (2.0.0, 2.0.2) - so another build's code is never overridden blindly
static void ch_set_install(void) {
    static bool tried;
    if (tried) return;
    tried = true;
    Cpu *c = kernel_current_cpu();
    uint64_t fn = c ? c->x[8] : 0, chans = c ? c->x[0] : 0;
    bool ok = fn >= 0x7000000000ull && fn < 0x7800000000ull && !(fn & 3) && chans >= 0x7000000000ull && chans < 0x7800000000ull;
    if (ok) {
        const uint32_t *w = (const uint32_t *)(uintptr_t)fn;
        uint64_t vt = *(const uint64_t *)(uintptr_t)chans;
        ok = (w[0] & 0x9F00001Fu) == 0x90000008u && (w[1] & 0xFFC003FFu) == 0x91000108u && w[2] == 0xF862D902u &&
             w[3] == 0xF9400008u && w[4] == 0xF9400903u && w[5] == 0xD61F0060u && vt >= 0x7000000000ull &&
             vt < 0x7800000000ull && *(const uint64_t *)(uintptr_t)(vt + 8) == fn;
    }
    if (ok) ok = (g_ch_set_orig = dispatch_lookup(fn)) != NULL;
    if (!ok) {
        LOG("[pace] clock set function not recognised (%llx): channel 0 in runs\n", (unsigned long long)fn);
        return;
    }
    hle_override(fn, ch_set_hook, "za_clock_set");
    g_ch_set_hooked = true;
    {   // (the clock's vtable: where its channels' durations are stored and read - diagnostics)
        const uint64_t *vt = (const uint64_t *)(uintptr_t)*(const uint64_t *)(uintptr_t)chans;
        const uint32_t *g = (const uint32_t *)(uintptr_t)vt[0];  // (add x8, x0, w1, sxtw #4 / add x0, x8, #8 / ret)
        bool get_ok = vt[0] >= 0x7000000000ull && vt[0] < 0x7800000000ull && !(vt[0] & 3) && g[0] == 0x8B21D008u &&
                      g[1] == 0x91002100u && g[2] == 0xD65F03C0u;
        const char *cs = ENV("LARECOMP_CAM_SMOOTH");
        g_cam_on = get_ok && !(cs && *cs == '0');
        if (ENV("LARECOMP_CLOCK_GET_LOG")) hle_override(vt[0], clock_get_log, "za_clock_get_log");
        else if (g_cam_on) hle_override(vt[0], clock_get_hook, "za_clock_get");
        if (!get_ok) LOG("[pace] clock getter not recognised (%llx): camera on whole ticks\n", (unsigned long long)vt[0]);
        LOG("[pace] clock at %llx, vtable %llx: %llx %llx %llx %llx %llx %llx %llx %llx\n", (unsigned long long)chans,
            (unsigned long long)(uintptr_t)vt, (unsigned long long)vt[0], (unsigned long long)vt[1], (unsigned long long)vt[2],
            (unsigned long long)vt[3], (unsigned long long)vt[4], (unsigned long long)vt[5], (unsigned long long)vt[6],
            (unsigned long long)vt[7]);
    }
    LOG("[pace] channel 0: smooth duration (clock set function %llx)\n", (unsigned long long)fn);
}
// The player on a ladder (#384): at ~37 fps the smooth duration (and runs) left the player held at the top of a ladder
// and then fallen back down, every time on a replay of the reporter's save; 60 / 30 / 17 fps climbed over. A climb's
// end needs channel 0 on the world's own ticks, frame by frame (the accumulator's step: over the edge at once on the
// replay), which is what gets a roll stuck (see frame_step) - and nobody rolls on a ladder. So while the climb's update
// runs (a vtable's per-frame call made only from a ladder's foot to its top or a fall: found by counting the functions
// a climb runs that walking doesn't), and a few frames after, channel 0 takes the world's step. 2.0.0 and 2.0.2, by
// their code; other builds keep the rule in frame_step. LARECOMP_CLIMB_CH0=0 off.
static GuestFn g_climb_orig;
static _Atomic bool g_climb_seen;  // (the climb's update ran since channel 0's last step)
static void climb_hook(Cpu *c) {
    atomic_store_explicit(&g_climb_seen, true, memory_order_relaxed);
    g_climb_orig(c);
}
static void climb_install(void) {
    static bool tried;
    if (tried) return;
    tried = true;
    const char *e = ENV("LARECOMP_CLIMB_CH0");
    if (e && !atoi(e)) { LOG("[pace] ladder: channel 0 as everywhere else (LARECOMP_CLIMB_CH0=0)\n"); return; }
    static const struct { uint8_t id[8]; uint64_t off; } builds[] = {
        {{0xB1, 0xF1, 0x2F, 0xD9, 0x19, 0xEA, 0xE8, 0x6A}, 0x26ae458},  // 2.0.2
        {{0x8A, 0x1C, 0x86, 0xC4, 0x37, 0x39, 0x4B, 0x69}, 0x26aea78},  // 2.0.0
    };
    // (its first instructions, the same in both: sub sp, sp, #0x190 / str d8 / stp x29, x30 / stp x28..x19 / add x29 /
    // ldr x10, [x0, #0x328])
    static const uint32_t code[] = {0xd10643ff, 0xfd0093e8, 0xa9137bfd, 0xa9146ffc, 0xa91567fa, 0xa9165ff8,
                                    0xa91757f6, 0xa9184ff4, 0x9104c3fd, 0xf941940a};
    if (!g_nmodules) return;
    for (size_t i = 0; i < sizeof builds / sizeof builds[0]; i++) {
        if (memcmp(g_main_build_id, builds[i].id, 8)) continue;
        uint64_t fn = g_modules[0].base + builds[i].off;
        if (memcmp((const void *)(uintptr_t)fn, code, sizeof code) || !(g_climb_orig = dispatch_lookup(fn))) {
            LOG("[pace] ladder: climb update not recognised (%llx)\n", (unsigned long long)fn);
            return;
        }
        hle_override(fn, climb_hook, "za_climb_update");
        LOG("[pace] ladder: channel 0 on the world's step while climbing (climb update %llx)\n", (unsigned long long)fn);
        return;
    }
}
static uint32_t frame_step(uint32_t game_step, uint32_t channel, bool on) {
    // The per-frame mode (rt_za_frame_cfg, below) brought the stuck-after-a-roll back: the player's code takes the
    // game's frame mode a frame late, so the first frame run in the 30 fps mode after a 60 fps one handed channel 0 two
    // ticks while that code still went by the 60 fps mode - the mismatch above. That frame keeps channel 0 on one tick.
    // The way back has the same mismatch the other way: the first frame in the 60 fps mode after a 30 fps one gave
    // channel 0 one tick while that code still went by the 30 fps mode, which on the Switch always hands two - and the
    // tick held back on the way in was never given back, so between 40 and 59 fps (the mode flipping every frame or two)
    // channel 0 ran slower than the world: the camera shaking while running and the player stuck after a few rolls
    // (#179 #188, RX 7600 at ~45-48 fps). So channel 0 goes by the previous frame's mode, as that code does: one tick
    // after a 60 fps frame, two after a 30 fps one; over any run of frames it gets the world's ticks.
    // That still left the player stuck after a roll (#237, RTX 4060 Ti at ~45 fps outside the hotel; a recorded play
    // replayed with its pacing - testes' rolagem2 - got stuck every time, ~4 s in, right after a roll). Measured on that
    // replay, several runs each: what gets the player stuck is channel 0's step changing between one and two ticks
    // every frame or two, not the frame mode nor which way the ticks lean - two ticks on the way in (=0, the Switch's
    // own rule, every channel alike) 3/3 stuck, the previous frame's mode (=3) 4/4, a stored 60 fps mode with the same
    // steps 3/3, the 30 fps mode kept in pairs 3/3; one tick always (=1) or two only now and then never got stuck, but
    // fell behind the world (16% at ~45 fps: #179's camera shake). On the Switch that step only changes when the game
    // changes its frame mode, which it does seldom. So (=5, the default) channel 0 goes in runs: one tick a frame while
    // the world is under LARECOMP_DYN_CH0_RUN (4) ticks ahead of it, then two a frame until it has caught up - the
    // world's ticks over time (2324 of 2326 on the replay), its step changing ~5 times a second instead of every frame
    // or two. Runs bisected on the replay: a change every frame or two (run 1) stuck, 2 / 4 / 8 never.
    // Runs still got the player stuck at a steady 37 and 32 fps (#224: a Xeon at ~37 fps; testes' trava37-1 / trava32-2,
    // recorded with LARECOMP_TEST_FPS_CAP, stuck every time). A step is only a duration: the clock's set function (the
    // channels' vtable +8: f_70029f43d4 in 2.0.0, f_70029f4214 in 2.0.2) reads 16.7 / 33.3 / 50 / 66.7 / 83.3 ms from a
    // table by the step and stores it in the channel (vtable +0x10). So (=6, the default) channel 0 gets no step at all
    // but a smooth duration: the world's time averaged (ema_step below), with what it is owed paid back gradually - the
    // world's time over any few frames, the same 16,666,667 ns a frame at 60 fps as before, ~27 ms every frame at 37 fps
    // instead of 16.7 and 33.3 by turns. All three recorded cases (trava37-1, trava32-2, rolagem2) roll and walk on
    // where every runs / mode rule got one of them stuck: the player's roll ends by its animation on channel 0, and its
    // end is missed when that channel's time jumps between one tick and two. Without the set function's override (code
    // not matching the pattern: ch_set_install) channel 0 goes back to runs.
    // The smooth duration left the player stuck at the top of a ladder at ~50 fps (#309: climbing, then never over the
    // edge - or only after holding up for seconds; a ladder on a 50 fps cap: stuck with =6, over at once with runs and
    // with Constant game speed off): a climb's end is caught when channel 0's time lands on whole ticks, and ~20 ms a
    // frame seldom does. So (=7, the default) channel 0 goes in runs - whole ticks - while the world takes under ~1.5
    // ticks a frame (above ~40 fps, where runs never got stuck: #237 at ~45 fps), and smooth below (#224's 32 / 37 fps),
    // with a margin so it doesn't flip back and forth (LARECOMP_DYN_CH0_SMOOTH_TICKS=<ticks a frame>, default 1.5).
    // LARECOMP_DYN_CH0=7 that (default); =6 smooth always (v0.1.24); =5 runs (v0.1.23); =3 the previous frame's mode (v0.1.21-v0.1.22); =2 v0.1.20's (one tick on the
    // way in only); =0: two ticks on the way in; =1: one tick on every frame in the 30 fps mode
    static int ch0 = -1;
    if (ch0 < 0) ch0 = ENV("LARECOMP_DYN_CH0") ? atoi(ENV("LARECOMP_DYN_CH0")) : 7;
    bool dyn0 = on && g_settings.frame_dt && channel == 0 && keeps_game_step(0) && g_za_mode_dyn;
    if (channel == 0) {
        g_ch0_world = (za_step_n > game_step ? za_step_n : game_step) + 1;
        static double ticks = 1, at = -1;  // (the world's ticks a frame, averaged; =7 smooth from `at`)
        static bool slow;
        if (at < 0) at = ENV("LARECOMP_DYN_CH0_SMOOTH_TICKS") ? atof(ENV("LARECOMP_DYN_CH0_SMOOTH_TICKS")) : 1.5;
        if (dyn0) {
            ticks = ticks * 0.97 + g_ch0_world * 0.03;
            slow = ticks > at + (slow ? -0.05 : 0.05);
        }
        {   // (the camera's smooth channel 1, once a frame: see cam_record)
            static bool was;
            bool cam = g_cam_on && on && g_settings.frame_dt && g_za_mode_dyn && g_ch_set_hooked;
            g_cam_dur = cam ? cam_duration(g_ch0_world, !was) : 0;
            was = cam;
        }
        // (on a ladder - climb_install - and LARECOMP_CLIMB_HOLD (20) frames after its update last ran: the world's step)
        static int climb, hold = -1;
        if (hold < 0) hold = ENV("LARECOMP_CLIMB_HOLD") ? atoi(ENV("LARECOMP_CLIMB_HOLD")) : 20;
        if (atomic_exchange_explicit(&g_climb_seen, false, memory_order_relaxed)) {
            if (!climb && dyn0) LOG("[pace] ladder: climbing\n");
            climb = hold + 1;
        } else if (climb) climb--;
        g_ch0_smooth = dyn0 && !climb && (ch0 == 6 || (ch0 == 7 && slow)) && g_ch_set_hooked;
        if (!g_ch0_smooth) g_ch0_restart = true;
        if (g_ch0_smooth) return g_ch0_world - 1;  // (the set function's override hands channel 0 its duration instead)
        if (dyn0 && climb) return g_ch0_world - 1;
    }
    if (dyn0 && ch0 >= 5 && ch0 <= 7) {
        static int run = -1;
        if (run < 0) run = ENV("LARECOMP_DYN_CH0_RUN") ? atoi(ENV("LARECOMP_DYN_CH0_RUN")) : 4;
        static int owed;    // (the world's ticks channel 0 has yet to get; below 0: ahead by that)
        static bool fast;   // (in a run of two-tick frames)
        static uint64_t t_world, t_ch0, t_n, t_changes;
        uint32_t world = (za_step_n > game_step ? za_step_n : game_step) + 1, give = fast ? 2 : 1;
        owed += (int)world - (int)give;
        if (owed > 30) owed = 30;  // (a load: the world far ahead - not caught up at double speed afterwards)
        bool was = fast;
        if (owed >= run) fast = true;
        else if (owed <= 0) fast = false;
        t_changes += was != fast, t_world += world, t_ch0 += give;
        if (++t_n % 3600 == 0)
            LOG("[pace] channel 0 runs: %llu ticks (world %llu), owed %d, step changes %llu\n", (unsigned long long)t_ch0,
                (unsigned long long)t_world, owed, (unsigned long long)t_changes);
        return give - 1;
    }
    if (on && g_settings.frame_dt && channel == 0 && keeps_game_step(0) && g_za_mode_dyn && ch0 == 3)
        return za_dyn30_prev ? (game_step > 1 ? game_step : 1) : (za_dyn30 ? 0 : game_step);
    if (!on || !g_settings.frame_dt || (game_step == 0 && keeps_game_step(channel))) return game_step;
    if (channel == 0 && keeps_game_step(0) && za_dyn30 && (ch0 == 1 || (ch0 == 2 && !za_dyn30_prev))) return 0;
    return za_step_n > game_step ? za_step_n : game_step;
}
bool g_za_step_hook;  // (rt_za_frame_step has run: this game code hands each clock channel its step through it)
uint32_t rt_za_frame_step(uint32_t game_step, uint32_t channel) {
    g_za_step_hook = true;
    if (channel == 0 && !g_rate_sites) __atomic_fetch_add(&steps_without, 1, __ATOMIC_RELAXED);
    if (g_rate_dur) { g_cam_dur = 0, g_ch0_smooth = false, g_ch0_restart = true; return 0; }  // (rt_za_period: the duration)
    static int on = -1;
    if (on < 0) { const char *e = ENV("LARECOMP_FRAME_STEP"); on = !e || atoi(e) != 0; }
    static uint32_t last_channel;
    static bool counted;
    if (!counted && channel == 0 && last_channel > 0) counted = true, LOG("[pace] clock channels: %u\n", last_channel + 1);
    last_channel = channel;
    if (channel == 0 && on && g_settings.frame_dt) { ch_set_install(); climb_install(); }  // (once: channel 0's smooth duration, its ladder rule)
    uint32_t r = frame_step(game_step, channel, on);
    {   // ticks handed to channel 0 and channel 1 (the world's speed), logged once a minute of channel-0 calls: with
        // the per-frame mode they must stay equal, or channel 0 runs slower than the world (see frame_step)
        static uint64_t t0, t1, calls;
        if (channel == 0) t0 += r + 1; else if (channel == 1) t1 += r + 1;
        if (channel == 0 && g_settings.frame_dt && ++calls % 3600 == 0)
            LOG("[pace] ticks over %llu frames: channel 0 %llu, channel 1 %llu\n", (unsigned long long)calls,
                (unsigned long long)t0, (unsigned long long)t1);
    }
    return r;
}

// Tests, once a frame: a PC slower than this one
static void test_slow_pc(void) {
    {   // LARECOMP_TEST_FPS_CAP=<fps> (test, #224): the game's frames no faster than that - a machine that holds ~37 fps
        // (a Xeon E5-2697A v4: two ticks on ~60% of the frames), on any PC. A steady cap, not a fixed sleep.
        static double cap = -1;
        static uint64_t next;
        if (cap < 0) cap = ENV("LARECOMP_TEST_FPS_CAP") ? atof(ENV("LARECOMP_TEST_FPS_CAP")) : 0;
        if (cap > 0) {
            uint64_t now = plat_now_ns(), per = (uint64_t)(1e9 / cap);
            if (next > now) plat_sleep_until_ns(next), now = next;
            next = (next && now - next < per) ? next + per : now + per;
        }
    }
    static uint64_t frames;
    frames++;
    {   // LARECOMP_ZA_SLOW_MS=<ms> (test): the game thread sleeps that long every frame - a machine at 40-55 fps
        static long slow = -1;
        if (slow < 0) slow = ENV("LARECOMP_ZA_SLOW_MS") ? atol(ENV("LARECOMP_ZA_SLOW_MS")) : 0;
        if (slow > 0 && frames > 1800) plat_sleep_until_ns(plat_now_ns() + (uint64_t)slow * 1000000);
    }
}

// (60 fps with frame_dt; LARECOMP_FRAME_MODE_DYN, default 1) A frame the accumulator says is behind (rt_za_frame_dt's
// step 1+, read earlier in the same function) runs in the game's own 30 fps mode, the rest in its 60 fps mode. The
// per-channel catch-up (rt_za_frame_step) alone gave channel 1 - the world's speed - two ticks while the game believed
// it was in its 60 fps mode, and its UI timelines then never finished: the ambush's "ADVANTAGE / Now's your chance!"
// stayed on screen, the Victory banner cut off without its fade (Steam Deck at ~47 fps: channel 1 by bisect; the game's
// own 30 fps mode, two ticks on every channel, showed both right). In its 30 fps mode the game hands every channel
// max(1, the step) itself, as it does on the Switch. Its present interval of 2 on those frames is held at 1
// (g_za_mode_dyn: runtime/nvn/objects.c present_pace) - the accumulator, not the interval, keeps the speed.
// LARECOMP_FRAME_MODE_DYN=0: off (the 60 fps mode on every frame); =2 keeps the game's interval on those frames (a
// frame that moved the world two ticks stays on screen two vsyncs; no visible difference on the Deck).
bool g_za_mode_dyn, g_za_mode_dyn_interval;
static void anim_frame(uint64_t dur);  // (below: how often distant characters are animated)
int32_t rt_za_frame_cfg(int32_t cfg) {
    g_za_frame_hook = true;
    anim_frame(g_rate_dur);
    test_slow_pc();
    if (g_rate_dur) {
        extern uint64_t g_game_vsyncs;
        g_za_mode_dyn = g_za_mode_dyn_interval = false, za_dyn30 = za_dyn30_prev = false;
        static uint64_t acc;  // (the 1/60 s ticks of the updates: a replay's clock, see below)
        acc += g_rate_dur;
        g_game_vsyncs += (acc + 8) / 16666667, acc = (acc + 8) % 16666667 > 8 ? (acc + 8) % 16666667 - 8 : 0;
        return g_rate_dur > 33000000ull;  // (30 fps: the game's own 30 fps mode)
    }
    const char *e = ENV("LARECOMP_FPS");
    const PaceRec *pr = pace_replayed();
    bool on = pr ? pr->on != 0 : e ? atoi(e) >= 60 : fps60_holds();
    static int dyn = -1;
    if (dyn < 0) dyn = ENV("LARECOMP_FRAME_MODE_DYN") ? atoi(ENV("LARECOMP_FRAME_MODE_DYN")) : 1;
    // Only with the per-channel hook (rt_za_frame_step: game code built with tools/za_patches.py FRAME_STEP, which
    // was 2.0.2's alone up to v0.1.20): without it every channel takes the game's two ticks on a frame in its 30 fps
    // mode, channel 0 included, while the player's code still goes by the 60 fps mode - stuck after a few rolls on
    // 1.0.0 at ~45 fps (#188). There the 60 fps mode stays on (below 60 the world is slower, as with Constant game
    // speed off) until the game code is built again with the hook. LARECOMP_FRAME_MODE_DYN=1 forces it, =0 off.
    extern bool g_za_step_hook;
    static uint64_t frames;
    frames++;
    bool hook_known = g_za_step_hook || frames > 2;  // (the hook runs after this, in the same function: frame 2 knows)
    if (hook_known && !g_za_step_hook && dyn == 1 && !ENV("LARECOMP_FRAME_MODE_DYN")) {
        LOG("[pace] no per-channel step in this game code: the game's 30 fps mode is not used per frame (#188)\n");
        dyn = 0;
    }
    g_za_mode_dyn = dyn && on && g_settings.frame_dt && cfg > 0;
    g_za_mode_dyn_interval = g_za_mode_dyn && dyn == 2;
    static int logged = -1;
    if (logged != (int)on + 2 * g_za_mode_dyn) {
        logged = (int)on + 2 * g_za_mode_dyn;
        LOG("[pace] game frame mode %d -> %d (%s)\n", cfg, on ? 0 : cfg,
            g_za_mode_dyn ? (g_za_mode_dyn_interval ? "60 fps, its 30 fps mode and interval on frames that are behind"
                                                    : "60 fps, its 30 fps mode on frames that are behind")
                          : on ? "60 fps" : "as is");
    }
    bool behind = g_za_mode_dyn && za_step_n >= 1;
    za_dyn30_prev = za_dyn30, za_dyn30 = behind;
    if (behind) {
        static uint64_t n30;
        if (++n30 % 600 == 1) LOG("[pace] frames in the game's 30 fps mode (behind): %llu so far\n", (unsigned long long)n30);
    }
    int32_t mode = behind ? cfg : on ? 0 : cfg;
    {   // the game's own time, in vsyncs: each frame it steps max(mode + 1, the vsyncs that really passed) - a replay
        // keyed by this lands its inputs on the same moment of the game on a faster or slower PC (runtime/hle/input.c)
        extern uint64_t g_game_vsyncs;
        static uint64_t last;
        uint64_t now = __atomic_load_n(&g_vsync_count, __ATOMIC_RELAXED), passed = last ? now - last : 0;
        uint64_t step = (uint64_t)mode + 1;
        if (passed > step) step = passed > 8 ? 8 : passed;  // (a long stall: the game caps its step too)
        if (pr) step = pr->vstep;
        last = now;
        g_game_vsyncs += step;
        if (pace_mode == 1) {
            pthread_mutex_lock(&pace_lock);
            if (pace_rec) {
                fprintf(pace_rec, "%u %u %u\n", za_step_n, on ? 1u : 0u, (unsigned)step);
                fflush(pace_rec);  // (the game may be closed any way)
            }
            pthread_mutex_unlock(&pace_lock);
        } else if (pace_mode == 2 && pace_at < pace_n && ++pace_at == pace_n)
            LOG("[replay] end of the recorded pacing (frame %zu): this PC's clock from here\n", pace_n);
    }
    return mode;
}
uint64_t g_game_vsyncs;  // (see rt_za_frame_cfg)

// Smooth distant animation (Pokemon Z-A 2.0.2; F1 > Smooth distant animation; LARECOMP_SMOOTH_ANIM=0 / 1 overrides the
// setting at load). Each animated entity runs two update channels a frame: the entity update's first (policy at
// ctx+0x180, result at ctx+0x1f0 / +0x1f4, the components' update at vtable +0x48), then its second (policy at ctx+0x1c0,
// result at ctx+0x1f8 / +0x1fc, vtable +0x50). A policy updates the entity only when its rank (by distance and view) is
// within a limit both policies share, and the second advances it: that is what moves distant characters and Pokemon in
// visible steps. The option lowers the rank to the limit for the duration of each policy call, so both channels update
// every frame together, each policy keeping its own timing, accumulators and skip rules. A character that isn't drawn
// (the policies' third argument: f_7001e66780 squares its rank then, up to one update in 60 frames) keeps the game's
// rate: nobody sees it, and updating it every frame was work for nothing (LARECOMP_SMOOTH_HIDDEN=1: as before, for
// comparison). Until #187 it forced only the first channel's flag (tools/za_patches.py SMOOTH_ANIM, the byte at
// 0x7001dcdf60): the second stayed at the reduced rate and the two disagreed - the café's blonde woman's head and an
// Eevee alternated between two poses every frame (#187, #270; reproduced on NVIDIA too, every report on 2.0.2). Cause
// and approach from MonZaMac by @lucabravi (lucabravi/MonZaMac#178, a Totodile's head). The four policies are found by
// their code (2.0.2 only); not recognised, the old flag forcing stays. LARECOMP_SMOOTH_POLICY=0: the old flag forcing,
// for comparison.
// On a processor with few threads (up to 4) every frame is too much: two cores, a street with 40 people and Pokémon shown:
// 117 fps, 126 at the game's own rate. There the option gives a distant character 60 updates a second at least, and one
// so far away that the game would skip three frames or more for it 30 (its own rate on the Switch: 7 or fewer), 124 fps:
// at 60 fps those are every frame and every second one, at 120 every second and every fourth. With 4 cores or more it
// made no difference: every frame. Which of the frames goes by the character, so that each has its share of them (all in
// the same one would make that a long one); the policies add up the time between, so nothing slows down. Both channels
// ask within one frame and get the same answer: the frame's number and the rates are set by the game thread before the
// updates start (anim_frame). LARECOMP_SMOOTH_HZ=<updates a second>[,<far away>] for any processor, 0: every frame.
#define ANIM_FAR 3  // (frames the game skips)
static uint32_t g_anim_every[2] = {1, 1}, g_anim_frame;
static void anim_frame(uint64_t dur) {  // (dur: this frame's length in ns; 0: the game's own 60 or 30 fps)
    static double mean;
    static int hz[2] = {-1, -1};
    if (hz[0] < 0) {
        const char *e = ENV("LARECOMP_SMOOTH_HZ");
        int n = plat_cpu_count();
        bool few = n && n <= 4;
        hz[0] = few ? 60 : 0, hz[1] = few ? 30 : 0;
        if (e && sscanf(e, "%d,%d", &hz[0], &hz[1]) == 1) hz[1] = hz[0];
    }
    if (!hz[0] && !hz[1]) return;
    __atomic_store_n(&g_anim_frame, g_anim_frame + 1, __ATOMIC_RELAXED);
    if (!dur || dur > 100000000ull) return;
    mean = mean > 0 ? mean + ((double)dur - mean) / 32 : (double)dur;
    for (int i = 0; i < 2; i++) {
        uint32_t every = g_anim_every[i];
        // (up as soon as the rate is reached, a hair of slack for caps of 119.88 fps; down only when clearly below it)
        while (hz[i] > 0 && every < 8 && 1e9 / mean >= (double)hz[i] * (every + 1) * 0.995) every++;
        while (every > 1 && 1e9 / mean < (double)hz[i] * every * 0.92) every--;
        __atomic_store_n(&g_anim_every[i], hz[i] > 0 ? every : 1, __ATOMIC_RELAXED);
    }
}
static bool anim_turn(uint64_t who, uint32_t rank) {  // (who: an address of the character's own; rank: the frames the game skips)
    uint32_t every = __atomic_load_n(&g_anim_every[rank >= ANIM_FAR], __ATOMIC_RELAXED);
    return every < 2 || (__atomic_load_n(&g_anim_frame, __ATOMIC_RELAXED) + (uint32_t)((who >> 4) * 0x9e3779b97f4a7c15ull >> 40)) % every == 0;
}
static GuestFn g_anim_policy_orig[4];
static bool g_anim_policies;  // (the four policies are overridden: the flag read below stays the game's)
static void anim_policy(Cpu *c, int i) {
    uint64_t hidden_p = c->x[2], rank_p = c->x[3], limit_pp = c->x[5];
    uint32_t rank = 0;
    bool lowered = false;
    static int hidden_too = -1;
    if (hidden_too < 0) hidden_too = ENV("LARECOMP_SMOOTH_HIDDEN") != NULL;
    const bool hidden = !hidden_too && hidden_p >> 36 == 7 && *(const uint8_t *)(uintptr_t)hidden_p & 1;
    if (g_settings.smooth_anim && !hidden && rank_p >> 36 == 7 && !(rank_p & 3) && limit_pp >> 36 == 7 && !(limit_pp & 7)) {
        uint64_t limit_p = *(const uint64_t *)(uintptr_t)limit_pp;
        if (limit_p >> 36 == 7 && !(limit_p & 3)) {
            rank = *(const uint32_t *)(uintptr_t)rank_p;
            int32_t limit = *(const int32_t *)(uintptr_t)limit_p;
            if ((int32_t)rank > limit && anim_turn(limit_p, rank)) {  // (the rank is a stack local of the caller, read by the policy synchronously)
                *(int32_t *)(uintptr_t)rank_p = limit;
                lowered = true;
            }
        }
    }
    g_anim_policy_orig[i](c);
    if (lowered) *(uint32_t *)(uintptr_t)rank_p = rank;
}
static void anim_policy0(Cpu *c) { anim_policy(c, 0); }
static void anim_policy1(Cpu *c) { anim_policy(c, 1); }
static void anim_policy2(Cpu *c) { anim_policy(c, 2); }
static void anim_policy3(Cpu *c) { anim_policy(c, 3); }
static void anim_policies_install(void) {
    static bool tried;
    if (tried) return;
    tried = true;
    const char *e = ENV("LARECOMP_SMOOTH_POLICY");
    if (e && !atoi(e)) { LOG("[anim] smooth animation: the first channel's flag only (LARECOMP_SMOOTH_POLICY=0)\n"); return; }
    static const uint8_t b202[8] = {0xB1, 0xF1, 0x2F, 0xD9, 0x19, 0xEA, 0xE8, 0x6A};
    if (!g_nmodules || memcmp(g_main_build_id, b202, 8)) return;
    static const uint64_t off[4] = {0x1e70db4, 0x1e70f04, 0x29019f8, 0x2901a54};
    static const uint32_t code[4][6] = {  // (their first instructions: the arguments' loads)
        {0xbd400020, 0x39400041, 0xb9400062, 0xf9400083, 0xf94000a4, 0xf9400000},
        {0xbd400020, 0x39400041, 0xb9400062, 0xf9400083, 0xf94000a4, 0xf9400000},
        {0xf9400088, 0xbd400020, 0xf94000aa, 0xb9400069, 0xbd400101, 0x1e212801},
        {0xf9400089, 0xbd400020, 0xf94000a8, 0xb940006b, 0xbd400121, 0x1e212801}};
    static const HostFn hook[4] = {anim_policy0, anim_policy1, anim_policy2, anim_policy3};
    uint64_t base = g_modules[0].base;
    for (int i = 0; i < 4; i++)
        if (memcmp((const void *)(uintptr_t)(base + off[i]), code[i], sizeof code[i]) ||
            !(g_anim_policy_orig[i] = dispatch_lookup(base + off[i]))) {
            LOG("[anim] smooth animation: update policy %d not recognised, the first channel's flag only\n", i);
            return;
        }
    for (int i = 0; i < 4; i++) hle_override(base + off[i], hook[i], "za_anim_policy");
    g_anim_policies = true;
    LOG("[anim] smooth animation: both update channels relaxed through their four policies\n");
}
uint8_t rt_za_smooth_anim(uint8_t flag) {  // (the first channel's flag, read at 0x7001dcdf60: tools/za_patches.py SMOOTH_ANIM)
    anim_policies_install();
    if (g_anim_policies) return flag;  // (the policies set it themselves, for both channels)
    return g_settings.smooth_anim ? 1 : flag;
}
