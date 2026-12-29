// The steps of the game's scripts above 60 fps (runtime/hle/scripts.c) against a small stand-in for the game's script
// component. Built and run by tools/test_scripts.py; no game data.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../runtime/hle/scripts.c"

#define P(p) ((uint64_t)(uintptr_t)(p))
Module g_modules[6];
int g_nmodules = 1;
static bool supported = true, hookable = true;
bool effects_supported(void) { return supported; }
bool codehooks_entry_ok(uint64_t a) { (void)a; return hookable; }
uint64_t renderer_present_count(void) { return 0; }

// The clock of framepace.c: which updates are a step
static uint64_t now_at;
static bool step;
bool rt_za_script_step(uint64_t *at) { *at = now_at; return step; }

// The game's side: a component (its state, the group its time is of), a table of times, a script that asks for both
typedef struct { uint64_t vt; uint8_t rest[0x1f8]; } Part;
static uint64_t vt[0x20], times_vt[2], times[1], ctx[1];
static struct { uint64_t at; int64_t ns; } table[2];
static GuestFn on[5];
static int runs;
static int64_t got_own, got_all;
static bool presses;
enum { F_GROUP = 0x10, F_TIMES = 0x20 };
static struct { uint8_t kind; uint64_t of; } with;
static uint64_t with_at;

static int which_hook(uint64_t a) {
    static const uint32_t at[] = {TIME_ASKED, ALL_ASKED, TIME_MAKE, BUTTON_ASKED, SCRIPTS_UPDATE};
    for (int i = 0; i < 5; i++) if (a == g_modules[0].base + at[i]) return i;
    abort();
}
static int64_t made;
static void game_make(Cpu *c) { made = AT(int64_t, c->x[0] + 8); }
static void game_ask(Cpu *c, int64_t ns) {  // (the number is made from a copy on the stack)
    int64_t copy[2] = {0, ns};
    c->x[0] = P(copy);
    on[2](c);
}
static void game_own(Cpu *c) { if (c->x[0] != 77) abort(); game_ask(c, table[1].ns); }
static void game_all(Cpu *c) { if (c->x[0] != 77) abort(); game_ask(c, table[0].ns); }
static void game_button(Cpu *c) { c->x[0] = 1; }
static void game_update(Cpu *c) {
    Part *who = (Part *)(uintptr_t)c->x[0];
    if (c->x[1] != P(ctx)) abort();
    runs++;
    with.kind = 1, with.of = P(who) + C_TIME, with_at = P(&with);
    Cpu script = {0};
    script.x[0] = 77, on[0](&script), got_own = made;
    script.x[0] = 77, on[0](&script);
    if (made != got_own) abort();  // (asked twice in a run: the same)
    script.x[0] = 77, on[1](&script), got_all = made;
    with.of = 0x1234, script.x[0] = 77, on[0](&script);
    if (made != table[1].ns) abort();  // (somebody else's: untouched)
    if (presses) on[3](&script);
    c->x[0] = 1;
}
bool codehooks_entry_body(uint64_t a, GuestFn to, GuestFn *body) {
    static const GuestFn game[] = {game_own, game_all, game_make, game_button, game_update};
    int i = which_hook(a);
    on[i] = to, *body = game[i];
    return true;
}
void guest_call(Cpu *c, uint64_t a) {
    if (a == F_GROUP) c->x[0] = 1;
    else if (a == F_TIMES) c->x[0] = P(&table[c->x[1]]);
    else if (a == g_modules[0].base + ARGUMENT) c->x[0] = P(&with_at);
    else abort();
    for (int i = 1; i < 19; i++) c->x[i] = 0xdead;  // (what a call may change)
    memset(c->v, 0xee, sizeof c->v);
}

static int failed;
static void check(const char *what, bool ok) { printf("%s: %s\n", what, ok ? "ok" : "FAILED"); failed += !ok; }
static uint64_t update(Part *p, bool is_step, int64_t own, int64_t all) {
    static Cpu c;
    memset(&c, 0, sizeof c);
    c.x[0] = P(p), c.x[1] = P(ctx), c.x[19] = 19, c.x[30] = 30, c.sp = 5;
    step = is_step, now_at += 6060606, table[1].ns = own, table[0].ns = all;
    on[4](&c);
    if (c.x[19] != 19 || c.x[30] != 30 || c.sp != 5) abort();
    return c.x[0];
}
static void part(Part *p, uint32_t state) {
    memset(p, 0, sizeof *p);
    p->vt = P(vt), AT(uint32_t, P(p) + C_STATE) = state;
}

int main(void) {
    vt[V_GROUP / 8] = F_GROUP, times_vt[0] = F_TIMES, times[0] = P(times_vt), ctx[0] = P(times);
    static uint8_t *game;
    game = calloc(1, 0x1700000);
    g_modules[0].base = P(game);
    supported = false, scripts_frame();
    check("another game version: left alone", !on[4]);
    supported = true, scripts_frame();
    check("code that isn't recognised: left alone", !on[4]);
    for (int i = 0; i < HOOKS; i++) memcpy(game + g_hooks[i].at, g_hooks[i].code, sizeof g_hooks[i].code);
    hookable = false, g_tried = false, scripts_frame();
    check("code that can't be hooked: left alone", !on[4]);
    hookable = true, setenv("LARECOMP_SCRIPT_RATE", "0", 1), g_tried = false, scripts_frame();
    check("turned off: left alone", !on[4]);
    unsetenv("LARECOMP_SCRIPT_RATE"), g_tried = false, scripts_frame();
    check("2.0.2: hooked", on[0] && on[1] && on[2] && on[3] && on[4]);

    static Part a, b, many[10];
    part(&a, RUNNING), part(&b, RUNNING);
    check("a step runs, with its own time", update(&a, true, 6, 7) == 1 && runs == 1 && got_own == 6 && got_all == 7);
    runs = 0;
    check("updates between two are skipped", !update(&a, false, 6, 7) && !update(&a, false, 5, 8) && runs == 0);
    check("their time comes with the next", update(&a, true, 6, 7) == 1 && runs == 1 && got_own == 17 && got_all == 22);
    check("... once", update(&a, true, 6, 7) == 1 && got_own == 6 && got_all == 7);
    update(&a, false, 1, 1), update(&b, false, 10, 20), update(&a, false, 0, 3);  // (slow motion: its own group stands)
    check("two at once: each its own", update(&a, true, 0, 1) && got_own == 1 && got_all == 5 && update(&b, true, 10, 20) && got_own == 20 && got_all == 40);

    runs = 0;
    static Part starts, ends;
    part(&starts, 1), part(&ends, 4);
    update(&starts, false, 6, 6), update(&ends, false, 6, 6);
    check("one that starts or ends isn't held up", runs == 2);
    AT(uint8_t, P(&a) + C_OFF) = 1, runs = 0, update(&a, false, 6, 6), AT(uint8_t, P(&a) + C_OFF) = 0;
    check("one without updates: the game's own way", runs == 1);

    presses = true, update(&a, true, 6, 6), runs = 0;
    for (int i = 0; i < 40; i++) update(&a, false, 6, 6);
    check("a script that asks for buttons gets each update", runs == 40 && got_own == 6);
    presses = false, update(&a, false, 6, 6), runs = 0;
    for (int i = 0; i < 200; i++) update(&a, false, 6, 6);
    check("... until half a second after it", runs > 75 && runs < 90);

    update(&a, true, 6, 6), update(&a, false, 6, 6), runs = 0, now_at -= 6060606, update(&a, false, 6, 6);
    check("the clock stands: it runs all the same", runs == 1 && got_own == 12);

    bool ok = true;
    for (int i = 0; i < 10; i++) part(&many[i], RUNNING);
    for (int k = 0; k < 3; k++)
        for (int i = 0; i < 10; i++) ok &= !update(&many[i], false, 6, 6) && update(&many[i], true, 6, 6) == 1 && got_own == 12;
    check("more of them than there is room for", ok);
    return failed != 0;
}
