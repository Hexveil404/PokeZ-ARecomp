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
static GuestFn on[HOOKS];
static int runs;
static int64_t got_own, got_all;
static bool presses;
enum { F_GROUP = 0x10, F_TIMES = 0x20 };
static struct { uint8_t kind; uint64_t of; } with;
static uint64_t with_at;

static int which_hook(uint64_t a) {
    static const uint32_t at[] = {TIME_ASKED, ALL_ASKED, TIME_MAKE, BUTTON_ASKED, SCRIPTS_UPDATE};
    for (int i = 0; i < 5; i++) if (a == g_modules[0].base + at[i]) return i;
    for (int i = 0; i < KINDS; i++) if (a == g_modules[0].base + g_asks[i].at) return 5 + i;
    abort();
}
// Characters, by handle: what they were asked in this update. A script asks in each of its steps what `wants` says.
enum { WHO = 3, HEAP = 0x4ea9, PARTY_RECOVER = 0x77 };
static uint64_t tagged[WHO], stands;  // (a tag's name; the world and the clock stand still)
static double camera_by;              // (what shakes add up to)
static int shakes;
static uint32_t asked_of[WHO];
static bool gone[WHO];
static struct { uint64_t handle; uint32_t kind; } wants[1200];
static int wants_other;  // (1: the world stands, the clock, two shakes, a tag; 2: a tag that is not to be repeated; 3: many shakes)
static int n_wants, asked_all;
static void game_ask_kind(Cpu *c, int kind) {
    asked_all++;
    if (g_asks[kind].handle == PLAIN) { stands |= kind == 14 ? 1 + c->x[0] : 4; return; }
    if (g_asks[kind].handle == SHAKE) {
        const uint64_t *of = (const uint64_t *)(uintptr_t)(c->x[0] + CAMERA), *by = (const uint64_t *)(uintptr_t)c->x[1];
        if (of[0] != 71 || of[1] != 72 || of[2] != 73 || by[SHAKE_SIZE / 8 - 1] != 74) abort();
        double much;
        memcpy(&much, by, sizeof much), camera_by += much, shakes++;
        return;
    }
    if (g_asks[kind].handle == TAG) {
        const Name *tag = (const Name *)(uintptr_t)c->x[1];
        uint64_t of = AT(uint64_t, c->x[0] + 0x40);
        if (tag->length != strlen((const char *)(uintptr_t)tag->text) || of < 1 || of > WHO) abort();
        tagged[of - 1] = tag->hash;
        return;
    }
    uint64_t handle = AT(uint64_t, c->x[0] + g_asks[kind].handle);
    if (AT(uint64_t, c->x[0] + O_HEAP) != HEAP || handle < 1 || handle > WHO) abort();
    if (!gone[handle - 1]) asked_of[handle - 1] |= 1u << kind;
}
#define X(kind, at, handle, a, b, c_, d) static void game_ask_##kind(Cpu *c) { game_ask_kind(c, kind); }
ASKS(X)
#undef X
static void ask_one(Cpu *c, uint64_t handle, uint32_t kind) {
    static uint64_t object[0x140 / 8];
    memset(object, 0xaa, sizeof object);
    object[O_HEAP / 8] = HEAP, object[g_asks[kind].handle / 8] = handle, c->x[0] = P(object);
    on[5 + kind](c);
    memset(object, 0xbb, sizeof object);  // (it can be gone by the next update)
}
static void ask_other(Cpu *c) {
    uint64_t of[9] = {0}, camera[(CAMERA + 24) / 8] = {0}, by[SHAKE_SIZE / 8] = {0};
    char text[32] = "NoRegisterPerception_ForEvent";
    Name tag = {g_tags[0].hash, P(text), 29, 0};
    double much;
    of[8] = 2, camera[CAMERA / 8] = 71, camera[CAMERA / 8 + 1] = 72, camera[CAMERA / 8 + 2] = 73, by[SHAKE_SIZE / 8 - 1] = 74;
    if (wants_other == 2) tag.hash = PARTY_RECOVER, strcpy(text, "PartyRecover"), tag.length = 12;
    if (wants_other < 3) c->x[0] = P(of), c->x[1] = P(&tag), on[5 + 13](c);
    if (wants_other == 1) c->x[0] = 1, on[5 + 14](c), on[5 + 15](c);
    for (int i = 0; i < (wants_other == 1 ? 2 : wants_other == 3 ? 20 : 0); i++) much = 1.5 * (i + 1), memcpy(by, &much, sizeof much), c->x[0] = P(camera), c->x[1] = P(by), on[5 + 16](c);
    memset(of, 0xbb, sizeof of), memset(camera, 0xbb, sizeof camera), memset(by, 0xbb, sizeof by), memset(text, 'x', sizeof text), memset(&tag, 0xbb, sizeof tag);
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
    if (AT(uint32_t, P(who) + C_STATE) == RUNNING && (!table[1].ns || AT(uint8_t, P(who) + C_HELD) & 1)) { c->x[0] = 0; return; }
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
    for (int i = 0; i < n_wants; i++) ask_one(&script, wants[i].handle, wants[i].kind);
    if (wants_other) ask_other(&script);
    c->x[0] = 1;
}
bool codehooks_entry_body(uint64_t a, GuestFn to, GuestFn *body) {
    static const GuestFn game[] = {game_own, game_all, game_make, game_button, game_update,
#define X(kind, at, handle, a, b, c, d) game_ask_##kind,
        ASKS(X)
#undef X
    };
    int i = which_hook(a);
    on[i] = to, *body = game[i];
    return true;
}
void guest_call(Cpu *c, uint64_t a) {
    if (a == F_GROUP) c->x[0] = 1;
    else if (a == F_TIMES) c->x[0] = P(&table[c->x[1]]);
    else if (a == g_modules[0].base + ARGUMENT) c->x[0] = P(&with_at);
    else on[which_hook(a)](c);  // (hooked: a call from outside gets there too)
    for (int i = 1; i < 19; i++) c->x[i] = 0xdead;  // (what a call may change)
    memset(c->v, 0xee, sizeof c->v);
}

static int failed;
static void check(const char *what, bool ok) { printf("%s: %s\n", what, ok ? "ok" : "FAILED"); failed += !ok; }
static uint64_t update(Part *p, bool is_step, int64_t own, int64_t all) {
    static Cpu c;
    static uint64_t stack[8];
    memset(asked_of, 0, sizeof asked_of), memset(tagged, 0, sizeof tagged), stands = 0, camera_by = 0, shakes = 0;
    memset(&c, 0, sizeof c);
    c.x[0] = P(p), c.x[1] = P(ctx), c.x[19] = 19, c.x[30] = 30, c.sp = P(&stack[8]);
    step = is_step, now_at += 6060606, table[1].ns = own, table[0].ns = all;
    on[4](&c);
    if (c.x[19] != 19 || c.x[30] != 30 || c.sp != P(&stack[8])) abort();
    return c.x[0];
}
static void part(Part *p, uint32_t state) {
    memset(p, 0, sizeof *p);
    p->vt = P(vt), AT(uint32_t, P(p) + C_STATE) = state;
}

int main(void) {
    vt[V_GROUP / 8] = F_GROUP, times_vt[0] = F_TIMES, times[0] = P(times_vt), ctx[0] = P(times);
    static uint8_t *game;
    game = calloc(1, 0x2900000);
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
    update(&a, false, 1, 1), update(&b, false, 10, 20), update(&a, false, 2, 3);
    check("two at once: each its own", update(&a, true, 1, 1) && got_own == 4 && got_all == 5 && update(&b, true, 10, 20) && got_own == 20 && got_all == 40);
    update(&a, false, 1, 1), runs = 0, update(&a, false, 0, 3), update(&a, true, 0, 3);  // (a pause: its own group stands)
    check("a pause: nothing runs, and what was owed before comes after it", !runs && update(&a, true, 1, 1) && got_own == 2 && got_all == 2);
    update(&a, false, 1, 1), AT(uint8_t, P(&a) + C_HELD) = 1, runs = 0, update(&a, false, 3, 3), update(&a, true, 3, 3), AT(uint8_t, P(&a) + C_HELD) = 0;
    check("... the same for one that is held", !runs && update(&a, true, 1, 1) && got_own == 2 && got_all == 2);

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

    // What scripts ask of a character is asked again in a skipped update, and no longer than their last step did
    n_wants = 3, wants[0].handle = 1, wants[0].kind = 0, wants[1].handle = 1, wants[1].kind = 5, wants[2].handle = 3, wants[2].kind = 12;
    update(&a, true, 6, 6);
    bool ok = asked_of[0] == 0x21 && !asked_of[1] && asked_of[2] == 0x1000;
    for (int i = 0; i < 3; i++) ok &= !update(&a, false, 6, 6) && asked_of[0] == 0x21 && !asked_of[1] && asked_of[2] == 0x1000;
    check("what they ask of a character holds until the next step", ok);
    update(&b, false, 6, 6);
    check("... each component its own", !asked_of[0] && !asked_of[2]);
    gone[2] = true, update(&a, false, 6, 6);
    check("... not of one that is gone", asked_of[0] == 0x21 && !asked_of[2]);
    gone[2] = false, n_wants = 1, update(&a, true, 6, 6), update(&a, false, 6, 6);
    check("... not what the last step left out", asked_of[0] == 1 && !asked_of[2]);
    n_wants = 0, update(&a, true, 6, 6), asked_all = 0, update(&a, false, 6, 6);
    check("... nothing asked: nothing done", !asked_all);
    Cpu other = {0};
    ask_one(&other, 2, 0), update(&a, false, 6, 6);
    check("... nothing the game asks for by itself", !asked_of[1]);
    n_wants = 1, wants[0].handle = 1, wants[0].kind = 0, update(&a, true, 6, 6), update(&a, false, 0, 6);
    check("a pause: no script runs, so nothing is asked", !asked_of[0]);
    update(&a, true, 0, 6), update(&a, false, 6, 6);
    check("... and after it the same as before", asked_of[0]);
    AT(uint8_t, P(&a) + C_HELD) = 1, update(&a, false, 6, 6), AT(uint8_t, P(&a) + C_HELD) = 0;
    check("one that is held asks for nothing", !asked_of[0]);
    static Part fresh, beside;
    part(&fresh, 1), part(&beside, 1), update(&fresh, false, 6, 6), update(&beside, false, 6, 6), AT(uint32_t, P(&fresh) + C_STATE) = RUNNING, update(&fresh, false, 6, 6);
    check("what one asks in its first update is asked again too", asked_of[0]);
    n_wants = 0, AT(uint8_t, P(&fresh) + C_OFF) = 1, update(&fresh, false, 6, 6), AT(uint8_t, P(&fresh) + C_OFF) = 0, update(&fresh, false, 6, 6);
    check("... and is forgotten when it is turned off", !asked_of[0]);
    wants_other = 1, update(&a, true, 6, 6);
    ok = stands == 6 && camera_by == 4.5 && tagged[1] == g_tags[0].hash;
    for (int i = 0; i < 3; i++) ok &= !update(&a, false, 6, 6) && stands == 6 && camera_by == 4.5 && tagged[1] == g_tags[0].hash;
    check("the world and the clock stand, a camera shakes, a tag stays: in each update", ok);
    wants_other = 0, update(&a, true, 6, 6), update(&a, false, 6, 6);
    check("... and no longer than asked", !stands && !shakes && !tagged[1]);
    wants_other = 2, update(&a, true, 6, 6), ok = tagged[1] == PARTY_RECOVER, update(&a, false, 6, 6);
    check("a tag that does something at once: once", ok && !tagged[1]);
    wants_other = 3, update(&a, true, 6, 6), ok = shakes == 20, update(&a, false, 6, 6);
    check("more shakes than there is room for", ok && shakes == SHAKES_MAX), wants_other = 0;
    n_wants = 1200;
    for (int i = 0; i < n_wants; i++) wants[i].handle = 1 + i % 3, wants[i].kind = i % 13;
    update(&a, true, 6, 6), asked_all = 0, update(&a, false, 6, 6);
    check("... more than there is room for", asked_all == ASKS_MAX), n_wants = 0;

    ok = true;
    for (int i = 0; i < 10; i++) part(&many[i], RUNNING);
    for (int k = 0; k < 3; k++)
        for (int i = 0; i < 10; i++) ok &= !update(&many[i], false, 6, 6) && update(&many[i], true, 6, 6) == 1 && got_own == 12;
    check("more of them than there is room for", ok);
    return failed != 0;
}
