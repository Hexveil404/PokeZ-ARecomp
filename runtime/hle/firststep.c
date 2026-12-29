// Pokémon Z-A 2.0.2, F1 > Controls > Reduce movement delay (first_step in larecomp.ini, off by default): the player's first step in the tick that reads the stick.
// The game's own order makes it one tick later, on the console as here (33 ms at 30 fps, 17 ms at 60): a character is
// moved by its animation, and an animator's tick is 1. its states (0x1debe60: the push starts the walk's clip, at its
// first picture), 2. its clips sampled for the pose (0x1e5e8f0), 3. the movement added to the place (0x1dce0c0), and at
// the end of the tick 4. the clips' clocks go on (0x1e5e990), 5. the movement of that step is made (0x1dce958), for 3. of
// the next tick. In the push's tick 3. still adds what was made before the push: nothing.
// Here the player's animators do 4., 5. and 1. once more between 1. and 2. of that one tick, with the game's own
// functions and the tick's own step: what the next tick would have shown, now. Everything after it is the game's own,
// one tick sooner. Only the first step: standing or just stopped to walking or running, the stick was let go before, no button was
// pressed or let go just now (a roll, an attack and the like keep the game's timing), and once a push.
// Only the player: opponents in battles and others have the same component as the player and are updated at the same time, on
// other threads. They pass through here and touch none of what is kept below (taken for the player, one of them changed g_now
// in the middle of the player's extra step: the game stopped).
// The animators' other parts at the end of a tick (the legs on the ground, timed blends, hair, cloth) go by the tick's time, not
// by the clips', and run once a tick as ever: not repeated, or hair and cloth would move twice. The sounds of the steps, counted
// with the option and without: the same ones, each one tick sooner.
// Log: LARECOMP_LOG_FIRST_STEP=1.
#include "../hle.h"
#include "../settings.h"
#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

enum { PLAYER_UPDATE = 0x1f9610,  // (a component of the player and of whoever can battle, updated before the models of the same entity)
       MODELS_UPDATE = 0x1e66080, ANIMATOR_UPDATE = 0x1e732a0, STATES_UPDATE = 0x1debe60, STATE_CHANGE = 0x1dfad20,
       CLIPS_SAMPLE = 0x1e5e8f0, CLIPS_ADVANCE = 0x1e5e990, MOVE_MAKE = 0x1dce958, STATE_VTABLE = 0x3c26fa0 };
enum { OWNER = 0xc0,                    // a component's entity
       LATE_FIRST = 0x78, LATE_END = 0x80,  // an animator's parts with work at the end of the tick, their method for it
       V_LATE = 0x50, MADE_TURN = 0xe0, MADE_MOVE = 0xf0,  // in MOVE_MAKE's object: what the next tick adds
       HOLDER = 0xe8, H_COUNT = 0x28, H_CHARACTER = 0x38,  // a component's hold on its character: how many use it (~0: gone), the character
       CHARA_NAME = 0x2b0 };            // a character's name, as its hash (FNV-1a, 64 bits, from cbf29ce484222645)
static const uint64_t PLAYER_NAME = 0x93a017d496a6d000;  // "Player"
#define AT(T, a) (*(T *)(uintptr_t)(a))
static const float PUSH_S = 0.15f, PRESS_S = 0.25f;  // how long a push may take to be answered; a press before it
enum { REST = 32767 / 5 };

static GuestFn g_player_update, g_models, g_animator, g_states, g_change, g_sample, g_advance, g_make;
static bool g_tried;
static _Atomic bool g_on;             // (all the hooks are in: until then each passes its call on)
static _Atomic uint64_t g_player;   // the player's entity, found again each tick
static bool g_pushed, g_answered;   // the stick is away from rest; this push had its step (or is too old, or came in motion)
static float g_push_s, g_press_s = 1;  // since the push, since the last button went down or up
static bool g_ran;                  // the player's models had a step since the last read
static uint64_t g_buttons;
// The player's models being updated: by which guest thread (the others only compare it), the animator in work, its states' call
static struct { Cpu *_Atomic by; uint64_t animator; float step; bool changed, decided, go; Cpu states; } g_now;
RT_ON_RESET(first_step_reset) {
    g_player_update = g_models = g_animator = g_states = g_change = g_sample = g_advance = g_make = NULL;
    g_tried = g_on = g_pushed = g_answered = g_ran = false, g_player = 0, g_buttons = 0;
    memset(&g_now, 0, sizeof g_now);
}

static bool logging(void) {
    static int on = -1;
    if (on < 0) on = getenv("LARECOMP_LOG_FIRST_STEP") != NULL;
    return on;
}

// The game reads the controller, once a tick, before the tick's updates (runtime/hle/input.c fill_state)
void first_step_read(uint64_t buttons, int32_t lx, int32_t ly) {
    if (!g_on) return;
    g_player = 0;
    buttons &= ~0xff0000ull;  // (the sticks' own directions)
    if (buttons != g_buttons) g_press_s = 0;  // (let go too: an aimed throw leaves on the release)
    g_buttons = buttons;
    bool rest = (int64_t)lx * lx + (int64_t)ly * ly < (int64_t)REST * REST;
    if (rest) g_pushed = g_answered = false;
    else {
        if (!g_pushed) g_pushed = true, g_push_s = 0;
        if (!g_ran) g_answered = true;  // (held through a load, a scene, a menu: what comes after isn't the push's)
    }
    g_ran = false;
}

static bool mine(const Cpu *c) { return g_now.by == c; }

// Whether the component is the player's, as it tests that itself when it starts (0x831e6c): by its character's name
static bool is_player(uint64_t component) {
    uint64_t hold = AT(uint64_t, component + HOLDER);
    if (!hold || AT(uint32_t, hold + H_COUNT) == ~0u) return false;
    uint64_t character = AT(uint64_t, hold + H_CHARACTER);
    return character && AT(uint64_t, character + CHARA_NAME) == PLAYER_NAME;
}

static void player_update(Cpu *c) {
    if (is_player(c->x[0])) g_player = AT(uint64_t, c->x[0] + OWNER);
    g_player_update(c);
}

static void models_update(Cpu *c) {
    if (!g_on || !g_settings.first_step || !g_player || AT(uint64_t, c->x[0] + OWNER) != g_player) { g_models(c); return; }
    Cpu *none = NULL;  // (one at a time, should two ever have the player's name)
    if (!atomic_compare_exchange_strong(&g_now.by, &none, c)) { g_models(c); return; }
    g_now.decided = g_now.go = false, g_now.step = 0;
    g_models(c);
    g_now.by = NULL;
    if (g_now.step > 0) g_ran = true;
    if (g_pushed) g_push_s += g_now.step;
    g_press_s += g_now.step;
}

static void animator_update(Cpu *c) {
    if (mine(c)) g_now.animator = c->x[0], g_now.states.v[0] = 0;  // (one without states has no step here)
    g_animator(c);
}

static void states_update(Cpu *c) {
    if (mine(c)) g_now.states = *c, g_now.changed = false, memcpy(&g_now.step, &c->v[0], sizeof g_now.step);
    g_states(c);
}

// The first step: from standing, or from the end of a stop, to walking or running. Any other answer to a push - a ladder, the
// end of a roll, a hit, a wall - keeps the game's timing. A state's definition (+8) has the hash of its name (+0x18: FNV-1a,
// 64 bits, from cbf29ce484222645), here of "Top/pc_default/0_ground/..."
static uint64_t state_name_hash(uint64_t state) {
    if (!state || AT(uint64_t, state) != g_modules[0].base + STATE_VTABLE) return 0;
    uint64_t def = AT(uint64_t, state + 8);
    return def ? AT(uint64_t, def + 0x18) : 0;
}
static bool is_first_step(uint64_t from, uint64_t to) {
    from = state_name_hash(from), to = state_name_hash(to);
    return (from == 0xea4864acb68ad45eull /* 0_wait */ || from == 0x35424f66f75f1bc0ull /* 0_move_end */) &&
           (to == 0x02c454494ef48d8dull /* 0_walk_start */ || to == 0x07b9937ce22941deull /* 0_move */);
}
static void state_change(Cpu *c) {
    if (mine(c) && is_first_step(c->x[1], c->x[2])) g_now.changed = true;
    g_change(c);
}

static bool still(uint64_t make) {
    const float *t = &AT(float, make + MADE_TURN), *m = &AT(float, make + MADE_MOVE);
    return fabsf(t[0]) + fabsf(t[1]) + fabsf(t[2]) < 1e-4f && fabsf(m[0]) + fabsf(m[1]) + fabsf(m[2]) < 1e-4f;
}

// A call's registers. The rest of a Cpu is the thread's (its identity, the float modes) and stays as it is now: a job that waits
// inside one of the calls below can go on on another thread (runtime/hle/fiber.c)
static void registers(Cpu *to, const Cpu *from) {
    memcpy(to->x, from->x, sizeof to->x), to->sp = from->sp, to->nzcv = from->nzcv, memcpy(to->v, from->v, sizeof to->v);
}

static void step_sooner(Cpu *c) {
    uint64_t make = 0, late = g_modules[0].base + MOVE_MAKE;
    for (uint64_t p = AT(uint64_t, g_now.animator + LATE_FIRST); p < AT(uint64_t, g_now.animator + LATE_END); p += 8) {
        uint64_t part = AT(uint64_t, p);
        if (AT(uint64_t, AT(uint64_t, part) + V_LATE) == late) { make = part; break; }
    }
    float s;
    memcpy(&s, &g_now.states.v[0], sizeof s);
    if (!make || !(s > 0)) return;
    if (!g_now.decided) {  // (the body's: the first; hair, clothes and shoes are animators of their own and follow it)
        g_now.decided = true;
        if (!g_pushed || g_answered) return;
        bool stands = still(make);
        if (!stands || g_push_s > PUSH_S) { g_answered = true; return; }
        if (!g_now.changed) return;
        g_answered = true, g_now.go = g_press_s > PRESS_S;
        if (logging()) LOG("[first step] %s, %.0f ms after the push, step %.2f ms\n", g_now.go ? "sooner" : "the game's (a button)", g_push_s * 1000, s * 1000);
    }
    if (!g_now.go) return;
    Cpu keep = *c;
    c->x[1] = g_now.states.x[1], c->v[0] = g_now.states.v[0];
    g_advance(c);  // (x0: the clips, as in the call this is in)
    registers(c, &keep);
    c->x[0] = make, c->x[1] = g_now.states.x[1], c->v[0] = g_now.states.v[0];
    g_make(c);
    registers(c, &g_now.states);
    g_states(c);
    registers(c, &keep);
}

static void clips_sample(Cpu *c) {
    if (mine(c)) step_sooner(c);
    g_sample(c);
}

// Each frame (runtime/hle/widescreen.c, the present): hooked the first time the option is on, until the next boot
void first_step_frame(void) {
    extern bool effects_supported(void);
    if (g_tried || !g_settings.first_step || !effects_supported()) return;
    g_tried = true;
    static const struct { uint32_t at, code[6]; GuestFn to, *body; } f[] = {
        {PLAYER_UPDATE, {0xd10443ff, 0x6d092beb, 0xf90063fc, 0x6d0a23e9, 0xa90b7bfd, 0xa90d67fa}, player_update, &g_player_update},
        {MODELS_UPDATE, {0xd10243ff, 0xfd0013e8, 0xa9037bfd, 0xa9046ffc, 0xa90567fa, 0xa9065ff8}, models_update, &g_models},
        {ANIMATOR_UPDATE, {0xd10303ff, 0x6d0523e9, 0xa9067bfd, 0xa9076ffc, 0xa90867fa, 0xa9095ff8}, animator_update, &g_animator},
        {STATES_UPDATE, {0xfc1b0fe8, 0xa900fbfd, 0xf9000ff9, 0xa9025ff8, 0xa90357f6, 0xa9044ff4}, states_update, &g_states},
        {STATE_CHANGE, {0xd10303ff, 0x6d062beb, 0x6d0723e9, 0xa9087bfd, 0xa9095ff8, 0xa90a57f6}, state_change, &g_change},
        {CLIPS_ADVANCE, {0xfc1d0fe8, 0xa900fbfd, 0xf9000ff5, 0xa9024ff4, 0x910023fd, 0xa944d414}, NULL, &g_advance},
        {MOVE_MAKE, {0xd101c3ff, 0xa9047bfd, 0xf9002bf5, 0xa9064ff4, 0x910103fd, 0xf9404014}, NULL, &g_make},
        {CLIPS_SAMPLE, {0xa9bd7bfd, 0xf9000bf5, 0xa9024ff4, 0x910003fd, 0xa944d414, 0xeb15029f}, clips_sample, &g_sample}};
    enum { N = sizeof f / sizeof *f };
    extern bool codehooks_entry_body(uint64_t addr, GuestFn to, GuestFn *body);
    extern bool codehooks_entry_ok(uint64_t addr);
    uint64_t base = g_modules[0].base;
    bool ok = true;
    for (int i = 0; i < N && ok; i++)
        ok = !memcmp((const void *)(uintptr_t)(base + f[i].at), f[i].code, sizeof f[i].code) &&
             (f[i].to ? codehooks_entry_ok(base + f[i].at) : (*f[i].body = dispatch_lookup(base + f[i].at)) != NULL);
    for (int i = 0; i < N && ok; i++) if (f[i].to) ok = codehooks_entry_body(base + f[i].at, f[i].to, f[i].body);
    g_on = ok;
    LOG("[first step] %s\n", ok ? "in the tick that reads the stick" : "the game's own (its code not recognised)");
}
