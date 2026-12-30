// Pokémon Z-A 2.0.2: loading screens that never end (#3, #393, #414).
//
// The loading screen is one object, made at the start (0xb62808) and used each time; a byte in it says that it is up. A scene
// change is an object of its own, updated each frame (0xdff21c), and goes through steps: it fades to black, puts the loading
// screen up, waits until the new place is there, takes the loading screen away, and ends.
//
// One fault is in the game itself: just before it takes the loading screen away it looks once whether the picture is
// still black. If something has begun to fade it in (or out once more) by then - a story script has its own fades, timed with
// fixed waits -, the scene change ends without taking it away, and nothing else ever does: the game goes on behind it. So when
// a scene change ends and the loading screen it put up is still there, it is taken away with the game's own function
// (0x9b45d4), as in any other scene change.
//
// And for whatever else can hold it: the game goes on drawing its loading screen at full speed while it waits, so neither of
// the hang watch's own signs (kernel.c hang_watch: the main thread in one wait, no new frames) is there, and the log said
// nothing. The hang watch now asks here once a second; a loading screen up for a minute gets its report, with what the scene
// change waits for and the last files the game read.
// LARECOMP_LOAD_WATCH=0: none of this. LARECOMP_LOAD_END=0: only the log.
#include "../game_addresses.h"
#include "../hle.h"
#include "../platform.h"
#include "../rt.h"
#include <stdlib.h>
#include <string.h>

enum { SET_UP = 0xb62808, CLOSE = 0x9b45d4, UPDATE = 0xdff21c, SCREEN_KIND = 0x3ded358,  // (its functions' table: the object is still a loading screen)
       UP = 0x130,  // in the loading screen: 1 until it starts to go; then 0, and 1 in the next byte once it is gone
       // in a scene change: its step; what step 5 waits for, before it leaves the old place; what step 7 waits for, before it
       // takes the loading screen away (4, 8: the world's pieces, 0x20: some files it reads each time)
       STEP = 0x60, WAITS_5 = 0x70, WAITS_7 = 0x98,
       FADE = 0x612d920 };  // 0 none, 1 to black asked, 2 on its way, 3 black, 4 back asked, 5 on its way
enum { OVER = 2 };          // (what the update returns when the scene change is over)
enum { MOST = 2 };          // (reports in one run: a slow disk's loading screens can take as long)
static const uint32_t set_up_code[6] = {0xd10143ff, 0xa9037bfd, 0xf90023f3, 0x9100c3fd, 0x910063a8, 0xaa0003f3},
                      update_code[6] = {0xa9be7bfd, 0xa9014ff4, 0x910003fd, 0xf0018608, 0xaa0103f4, 0xf9450508},
                      close_code[8] = {0xd10283ff, 0xa9077bfd, 0xf90043f5, 0xa9094ff4, 0x9101c3fd, 0x3944c008, 0x34000b28, 0xf001a868};

static GuestFn g_set_up, g_update;
static _Atomic uint64_t g_screen;
static bool g_fix;
static uint64_t g_put_up;  // (the scene change that put the loading screen up)
static struct { uint64_t at; uint32_t step, waits_5, waits_7, fade; } g_change;  // (the last one's last update, for the report)
static struct { uint64_t since, last, frames, reads; int reports; bool told; } g_up;  // (the hang watch's thread only)
RT_ON_RESET(load_watch_reset) { g_screen = 0, g_set_up = g_update = NULL, g_put_up = 0, memset(&g_change, 0, sizeof g_change); }

extern uint64_t renderer_present_count(void);
extern uint64_t fs_read_count(void);  // services/fs.c
extern void fs_log_last_reads(const char *prefix);

static bool screen_up(uint64_t screen) {
    return screen && LD64(screen) == g_modules[0].base + SCREEN_KIND && LD8(screen + UP) == 1;
}

static void set_up(Cpu *c) {
    g_screen = c->x[0];
    g_set_up(c);
}

static uint32_t waits(uint64_t change, int at) {
    uint64_t flags = LD64(change + (uint64_t)at);
    return flags ? LD32(flags) : 0;
}

static void change_update(Cpu *c) {
    uint64_t change = c->x[0], base = g_modules[0].base, screen = g_screen;
    bool was_up = screen_up(screen);
    g_update(c);
    uint32_t r = (uint32_t)c->x[0];
    bool up = screen_up(screen);
    if (!up) g_put_up = 0;
    else if (!was_up) g_put_up = change;
    g_change.at = plat_now_ns(), g_change.fade = LD32(base + FADE);
    if (r != OVER) {
        g_change.step = LD32(change + STEP), g_change.waits_5 = waits(change, WAITS_5), g_change.waits_7 = waits(change, WAITS_7);
        return;
    }
    g_change.step = 9, g_change.waits_5 = g_change.waits_7 = 0;
    bool own = g_put_up == change;  // (an online battle has its own loading screen: that one is left alone)
    if (own) g_put_up = 0;
    if (!own || !g_fix || !up) return;
    LOG("[load] the scene change is over, but its loading screen was still up (fade %u): taken away\n", g_change.fade);
    uint64_t x0 = c->x[0];
    c->x[0] = screen;
    guest_call(c, base + CLOSE);
    c->x[0] = x0;
}

// Once a second (kernel.c hang_watch). true: up for limit_ns now, said once for each loading screen
static bool load_check(uint64_t limit_ns, char *why, size_t n) {
    uint64_t now = plat_now_ns(), gap = g_up.last ? now - g_up.last : 0;
    g_up.last = now;
    if (!screen_up(g_screen)) {
        if (g_up.told) LOG("[load] the loading screen went away after %llu s\n", (unsigned long long)((now - g_up.since) / 1000000000ull));
        g_up.since = 0, g_up.told = false;
        return false;
    }
    if (!g_up.since) g_up.since = now, g_up.frames = renderer_present_count(), g_up.reads = fs_read_count();
    else if (gap > 10000000000ull) g_up.since += gap;  // (the PC slept)
    if (g_up.told || now - g_up.since < limit_ns || g_up.reports >= MOST) return false;
    g_up.told = true, g_up.reports++;
    snprintf(why, n, "a loading screen has been up for %llu s", (unsigned long long)((now - g_up.since) / 1000000000ull));
    return true;
}

static void load_report(const char *prefix) {
    LOG("%s since the loading screen came up: %llu frames drawn, %llu reads of files other than sound\n", prefix,
        (unsigned long long)(renderer_present_count() - g_up.frames), (unsigned long long)(fs_read_count() - g_up.reads));
    uint64_t at = g_change.at, now = plat_now_ns();
    if (at) LOG("%s the last scene change: step %u, waits for %x / %x, fade %u, %.1f s ago\n", prefix, g_change.step, g_change.waits_5,
                g_change.waits_7, g_change.fade, at < now ? (now - at) / 1e9 : 0.0);
    if (!g_rt_unwind) fs_log_last_reads(prefix);  // (on the way to the start screen: it would wait for the disk)
}

// Before the game's own start (main.c), at every boot
void load_watch_hook(void) {
    extern bool codehooks_entry_body(uint64_t addr, GuestFn to, GuestFn *body);
    extern void kernel_load_watch(bool (*check)(uint64_t limit_ns, char *why, size_t n), void (*report)(const char *prefix));
    const char *e = getenv("LARECOMP_LOAD_WATCH"), *end = getenv("LARECOMP_LOAD_END");
    if (g_game_is_la || (e && !atoi(e)) || !game_is_202()) return;
    uint64_t b = g_modules[0].base;
#define SAME(at, code) !memcmp((const void *)(uintptr_t)(b + (at)), code, sizeof code)
    if (!SAME(SET_UP, set_up_code) || !codehooks_entry_body(b + SET_UP, set_up, &g_set_up)) {
        LOG("[load] no hook possible here: a loading screen that never ends won't be said\n");
        return;
    }
    g_fix = !(end && !atoi(end)) && SAME(CLOSE, close_code);
    if (!SAME(UPDATE, update_code) || !codehooks_entry_body(b + UPDATE, change_update, &g_update))
        LOG("[load] no hook possible at the scene changes: a loading screen left up stays\n");
    kernel_load_watch(load_check, load_report);
}
