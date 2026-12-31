// Pokémon Z-A 2.0.2: a timeline that waits somewhere waits in every update, also when the updates are not equally long.
// Attacks, scenes and effects are timelines, and some of their tracks hold them: a lunge stays at its running pose until it
// hits (WazaAttackLoopFrame), a charge until it is let go. The game asks such a track once an update whether it is over
// (0x1024bd4, only from the track's last frame on), and while it isn't, the timeline is put one step in front of that frame
// (0x102d49c), so that the next update gets there again. One step of this update's length: when the next is a little
// shorter it doesn't get there, and the track isn't asked. On the console all updates are equally long; here they are as
// long as the frames took (framepace.c), so they differ whenever the PC doesn't hold the limit. A lunge's hold is what gives its
// attack back the time of each update; the attack ends when 0.05 s are missing. Take Down ended after 2.3 m instead of 7.
// Here a timeline that is held gets to the frame it is held at in each update, as it does with equal ones.
// And a hold with a length (an attack's loop, a charge, the wait for the impact) counts its updates: one is taken off the
// length at its start (0xde1740), each question adds one, and it is over once the sum is no longer below the length. At 60 FPS
// it ends up to two updates before its length, 33 ms, at 165 only 12, and in those 21 ms Water Pulse and Dragon Pulse shot a
// fourth pulse. Above 60 FPS a hold gets the length that ends it where 60 FPS does. An attack's loop also decides how many shots
// fit into it, and at 60 one is due in the very update in which Bug Buzz's fourth would come: its length is the one in the
// middle between the last shot that fits there and the first that doesn't.
// Log: LARECOMP_LOG_TIMELINES=1 (each second: updates that would have missed it). The game's own: LARECOMP_TIMELINE_HOLD=0.
#include "../hle.h"
#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

enum { TRACKS_UPDATE = 0x102d380 };  // (x0: the tracks, w1: a jump, s0: the frame, s1: the update's seconds, 0 for a seek, s2: its frames)
#define CODE 0xfc180fec, 0x6d012beb, 0x6d0223e9, 0xa9037bfd  // (its first instructions)
enum { HOLD_LESS = 0xde1740 };  // (s0: the seconds taken off a hold's length, one update; its callers are the three kinds of hold)
#define LESS_CODE 0xa9bf7bfd, 0x910003fd, 0x97ccc750, 0xf9400008
enum { AFTER_LOOP = 0xde2268 };  // (where the loop's goes on after it)
enum { HOLD_SET = 0x60ce18 };    // (x0: a timeline's value, x1: what it becomes; next after HOLD_LESS: the length less the update)
#define SET_CODE 0xa9be7bfd, 0xa9014ff4, 0x910003fd, 0xf9401008
enum { FIRST = 0x38, LAST = 0x40,             // the tracks that can hold the timeline
       STOPPED = -0x48,                       // 2 or 3: the timeline is paused (from the tracks: they are inside it)
       TRACK_SIZE = 0x118, T_STATE = 0xd0, HELD = 2, T_END = 0xa };  // (T_END: in the vtable of the track's data, a FlatBuffer)
#define AT(type, a) (*(type *)(uintptr_t)(a))

static GuestFn g_update, g_less, g_set;  // (their bodies: codehooks_entry_body)
static bool g_tried;
static _Atomic unsigned g_missed;
RT_ON_RESET(timelines_reset) { g_update = g_less = g_set = NULL, g_tried = false, g_missed = 0; }

static float track_end(uint64_t track) {  // (0x9a2a40)
    uint64_t data = AT(uint64_t, track), fields = data - (uint64_t)(int64_t)AT(int32_t, data);
    uint16_t at = AT(uint16_t, fields) > T_END ? AT(uint16_t, fields + T_END) : 0;
    return at ? (float)AT(uint32_t, data + at) : 0;
}

static void tracks_update(Cpu *c) {
    float frame, seconds, step;
    memcpy(&frame, &c->v[0], 4), memcpy(&seconds, &c->v[1], 4), memcpy(&step, &c->v[2], 4);
    if (!(c->x[1] & 1) && seconds > 0 && AT(uint32_t, c->x[0] + STOPPED) >> 1 != 1) {
        float held = INFINITY;
        for (uint64_t t = AT(uint64_t, c->x[0] + FIRST), end = AT(uint64_t, c->x[0] + LAST); t != end; t += TRACK_SIZE)
            if (AT(uint32_t, t + T_STATE) == HELD) held = fminf(held, track_end(t));
        if (frame < held && held - frame < fmaxf(2, 2 * step)) {  // (less than the last step: 1/30 s at most, 2 frames, unless it is played faster)
            memcpy(&c->v[0], &held, 4);
            atomic_fetch_add_explicit(&g_missed, 1, memory_order_relaxed);
        }
    }
    g_update(c);
}

static _Thread_local float g_update_s, g_at_60;  // (for the length set next: this update's seconds and one's at 60 FPS, 0: none)
static _Thread_local bool g_loop;
static void hold_less(Cpu *c) {
    extern uint64_t rt_za_period(uint64_t);  // (runtime/hle/framepace.c; 0: the game's own frame rates)
    float update, part = (float)(rt_za_period(0) * 60 / 1e9);
    g_loop = c->x[30] == g_modules[0].base + AFTER_LOOP;
    g_less(c);
    memcpy(&update, &c->v[0], 4);
    if (!(update > 0 && part > 0 && part < .95f)) return;
    g_update_s = update, g_at_60 = update / part;  // (less in slow motion)
    if (fabsf(g_at_60 * 60 - 1) < .1f) g_at_60 = 1 / 60.f;
    memset(&c->v[0], 0, 4);  // (hold_set gets the length to the last bit)
}

// What a hold of `length` counts to in updates of `update` seconds, for the end it has at 60 FPS
static float hold_length(float length, float update, float at_60, bool loop) {
    float to = length - at_60;
    if (to < 1.2e-7f) return to;  // (it has no length there either and waits for something else)
    int n = 2;  // (the question that ends it, never the first, with the game's sums: it is often a tie, and their rounding decides)
    for (float sum = at_60 + at_60; sum < to && n < 100000; sum += at_60) n++;
    return fmaxf(loop ? (n - 1.875f) * at_60 + .75f * update : (n - 1) * at_60, update / 2);
}

static void hold_set(Cpu *c) {
    if (g_update_s > 0) {
        float length;
        memcpy(&length, (const void *)(uintptr_t)c->x[1], 4);
        length = hold_length(length, g_update_s, g_at_60, g_loop), g_update_s = 0;
        memcpy((void *)(uintptr_t)c->x[1], &length, 4);  // (on the caller's stack)
    }
    g_set(c);
}

// Each frame (runtime/hle/widescreen.c, the present): hooked at the first
void timelines_frame(void) {
    extern bool effects_supported(void);  // (2.0.2)
    if (g_tried) {
        static uint64_t last;
        if (!ENV("LARECOMP_LOG_TIMELINES") || plat_now_ns() - last < 1000000000ull) return;
        last = plat_now_ns();
        unsigned n = atomic_exchange(&g_missed, 0);
        extern uint64_t renderer_present_count(void);
        if (n) LOG("[timelines] frame %llu: %u updates would have missed their wait\n", (unsigned long long)renderer_present_count(), n);
        return;
    }
    if (!effects_supported()) return;
    g_tried = true;
    const char *e = getenv("LARECOMP_TIMELINE_HOLD");
    if (e && !atoi(e)) return;
    static const uint32_t code[] = {CODE}, less[] = {LESS_CODE}, set[] = {SET_CODE};
    extern bool codehooks_entry_body(uint64_t addr, GuestFn to, GuestFn *body);
    extern bool codehooks_entry_ok(uint64_t addr);
    uint64_t at = g_modules[0].base + TRACKS_UPDATE, off = g_modules[0].base + HOLD_LESS, to = g_modules[0].base + HOLD_SET;
    bool ok = !memcmp((const void *)(uintptr_t)at, code, sizeof code) && !memcmp((const void *)(uintptr_t)off, less, sizeof less) &&
              !memcmp((const void *)(uintptr_t)to, set, sizeof set) && codehooks_entry_ok(at) && codehooks_entry_ok(off) && codehooks_entry_ok(to) &&
              codehooks_entry_body(at, tracks_update, &g_update) && codehooks_entry_body(to, hold_set, &g_set) &&
              codehooks_entry_body(off, hold_less, &g_less);  // (last: the length is then hold_set's)
    if (!ok || ENV("LARECOMP_LOG_TIMELINES")) LOG("[timelines] %s\n", ok ? "a wait holds in every update" : "the game's own (its code not recognised)");
}
