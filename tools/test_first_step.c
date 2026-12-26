// Faster first step (runtime/hle/firststep.c) against a small stand-in for the game's animators: a tick reads the
// controller, then the player's component and its models update - states, clips sampled, the stored movement added to the
// place, and at the end of the tick the clips go on and the next movement is made. Built by tools/test_first_step.py,
// which runs each case in its own process; no game data.
#include <assert.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include FIRST_STEP_C

Module g_modules[6];
Settings g_settings;
bool effects_supported(void) { return true; }
bool codehooks_entry_ok(uint64_t a) { (void)a; return true; }

// ---- the stand-in
enum { CODE = 0x1f00000, NHOOK = 6 };
static uint64_t player_c[64], models_c[64], other_c[64], animator[64], bare[64], part[64], vt[64], parts[2];
static bool with_bare;         // the player has one more animator after the body's: with clips and a movement, but no states
static float place;            // where the character is, from where the tick began
static float clip, step_now;   // the walk clip's clock; this tick's step
static bool walking, want;     // the state; a change of it asked for in this tick
enum { WAIT, MOVE_END, WALK_START, MOVE, LADDER, ROLL_END, NSTATE };  // (states by name, as the game has them)
static const char *const NAME[NSTATE] = {"0_wait", "0_move_end", "0_walk_start", "0_move", "0_ladder", "0_rolling_2"};
static uint64_t state[NSTATE][2], state_def[NSTATE][8];
static int from = WAIT, to = WALK_START;
static void states_in(void) {
    for (int i = 0; i < NSTATE; i++) {
        char path[64];
        uint64_t h = 0xcbf29ce484222645ull;
        snprintf(path, sizeof path, "Top/pc_default/0_ground/%s", NAME[i]);
        for (const char *p = path; *p; p++) h = (h ^ (uint8_t)*p) * 0x100000001b3ull;
        state[i][0] = g_modules[0].base + STATE_VTABLE, state[i][1] = (uint64_t)(uintptr_t)state_def[i], state_def[i][3] = h;
    }
}
static int extra, made, asked; // how often the clips went on, movements were made and the states ran, in this tick
static int moves_in;           // the job goes on on another thread in this call (1 clips, 2 movement, 3 states; each tick's first of the first two)
static void moves(Cpu *c, int in) { if (moves_in == in) c->thread = &moves_in, c->tpidr = c->tpidrro = 2, c->fpcr = 2; }
static void back(Cpu *c, const Cpu *k) { memcpy(c->x, k->x, sizeof c->x), memcpy(c->v, k->v, sizeof c->v); }  // (a call's end)
static float *movement(void) { return (float *)((char *)part + MADE_MOVE); }
static struct { uint64_t at; GuestFn to; } hook[NHOOK];
static int nhook;
static void call(uint32_t at, Cpu *c);
static void f_player(Cpu *c) { (void)c; }
static void f_change(Cpu *c) { (void)c; walking = true, clip = 0; }
static void f_states(Cpu *c) {
    if (asked++) moves(c, 3);
    if (!want) return;
    want = false;
    c->x[1] = (uint64_t)(uintptr_t)state[from], c->x[2] = (uint64_t)(uintptr_t)state[to], call(STATE_CHANGE, c);
}
static void f_sample(Cpu *c) { (void)c; }
static void f_advance(Cpu *c) { float s; memcpy(&s, &c->v[0], 4); if (walking) clip += s; if (!extra++) moves(c, 1); }
static void f_make(Cpu *c) { float s; memcpy(&s, &c->v[0], 4); movement()[0] = walking ? s * 1.7f : 0; if (!made++) moves(c, 2); }
static void f_animator(Cpu *c) {
    Cpu k = *c;
    bool body = c->x[0] == (uint64_t)(uintptr_t)animator;
    if (body) c->x[0] = 0x51a7e, c->x[1] = 1, memcpy(&c->v[0], &step_now, 4), call(STATES_UPDATE, c);
    back(c, &k), call(CLIPS_SAMPLE, c);
    if (body) place += movement()[0];
    back(c, &k);
}
static void f_models(Cpu *c) {
    if (c->x[0] != (uint64_t)(uintptr_t)models_c) return;
    Cpu k = *c;
    c->x[0] = (uint64_t)(uintptr_t)animator, call(ANIMATOR_UPDATE, c);
    if (with_bare) c->x[0] = (uint64_t)(uintptr_t)bare, call(ANIMATOR_UPDATE, c);
    c->x[1] = 1, memcpy(&c->v[0], &step_now, 4), f_advance(c), f_make(c);  // (the end of the tick)
    back(c, &k);
}
static const struct { uint32_t at; GuestFn f; } GAME[] = {
    {PLAYER_UPDATE, f_player}, {MODELS_UPDATE, f_models}, {ANIMATOR_UPDATE, f_animator}, {STATES_UPDATE, f_states},
    {STATE_CHANGE, f_change}, {CLIPS_SAMPLE, f_sample}, {CLIPS_ADVANCE, f_advance}, {MOVE_MAKE, f_make}};
GuestFn dispatch_lookup(uint64_t a) {
    for (unsigned i = 0; i < sizeof GAME / sizeof *GAME; i++) if (g_modules[0].base + GAME[i].at == a) return GAME[i].f;
    return NULL;
}
// The hooks going in on the present's thread while a tick runs: before[k] of them are in when the tick makes its call k
static int before[7], ncall = -1;
static sem_t patch, patched;
static pthread_t present;
static void *present_thread(void *a) { first_step_frame(); return a; }
static void hooks_upto(int n) {
    while (nhook < n) sem_post(&patch), sem_wait(&patched);
    if (n == NHOOK && present) pthread_join(present, NULL), present = 0;
}
static void call(uint32_t at, Cpu *c) {
    if (ncall >= 0 && ncall < 7) hooks_upto(before[ncall++]);
    for (int i = 0; i < nhook; i++) if (hook[i].at == g_modules[0].base + at) { hook[i].to(c); return; }
    dispatch_lookup(g_modules[0].base + at)(c);
}
bool codehooks_entry_body(uint64_t at, GuestFn to, GuestFn *body) {
    if (ncall >= 0) sem_wait(&patch);
    *body = dispatch_lookup(at), hook[nhook].at = at, hook[nhook++].to = to;
    if (ncall >= 0) sem_post(&patched);
    return true;
}
// One tick of the game; `change`: the state changes in it. How far the character moved
static Cpu c;
static float tick(int32_t ly, uint64_t buttons, bool change, float step) {
    place = 0;
    first_step_read(buttons, 0, ly);
    want = change, step_now = step, extra = made = asked = 0;
    c.x[0] = (uint64_t)(uintptr_t)player_c, call(PLAYER_UPDATE, &c);
    c.x[0] = (uint64_t)(uintptr_t)other_c, call(MODELS_UPDATE, &c);
    c.x[0] = (uint64_t)(uintptr_t)models_c, call(MODELS_UPDATE, &c);
    return place;
}
static void still_for(int n) { walking = false, movement()[0] = 0; while (n--) assert(tick(0, 0, false, 1 / 60.f) == 0); }
static void code_in(void) {
    static const uint32_t code[8][7] = {
        {PLAYER_UPDATE, 0xd10443ff, 0x6d092beb, 0xf90063fc, 0x6d0a23e9, 0xa90b7bfd, 0xa90d67fa},
        {MODELS_UPDATE, 0xd10243ff, 0xfd0013e8, 0xa9037bfd, 0xa9046ffc, 0xa90567fa, 0xa9065ff8},
        {ANIMATOR_UPDATE, 0xd10303ff, 0x6d0523e9, 0xa9067bfd, 0xa9076ffc, 0xa90867fa, 0xa9095ff8},
        {STATES_UPDATE, 0xfc1b0fe8, 0xa900fbfd, 0xf9000ff9, 0xa9025ff8, 0xa90357f6, 0xa9044ff4},
        {STATE_CHANGE, 0xd10303ff, 0x6d062beb, 0x6d0723e9, 0xa9087bfd, 0xa9095ff8, 0xa90a57f6},
        {CLIPS_ADVANCE, 0xfc1d0fe8, 0xa900fbfd, 0xf9000ff5, 0xa9024ff4, 0x910023fd, 0xa944d414},
        {MOVE_MAKE, 0xd101c3ff, 0xa9047bfd, 0xf9002bf5, 0xa9064ff4, 0x910103fd, 0xf9404014},
        {CLIPS_SAMPLE, 0xa9bd7bfd, 0xf9000bf5, 0xa9024ff4, 0x910003fd, 0xa944d414, 0xeb15029f}};
    for (int i = 0; i < 8; i++) memcpy((char *)(uintptr_t)g_modules[0].base + code[i][0], code[i] + 1, 24);
}
static void on(void) { code_in(), first_step_frame(), assert(nhook == NHOOK); }

int main(int argc, char **argv) {
    int n = argc > 1 ? atoi(argv[1]) : 1;
    const float s = 1 / 60.f, one = s * 1.7f;
    g_modules[0].base = (uint64_t)(uintptr_t)calloc(1, CODE);
    player_c[OWNER / 8] = models_c[OWNER / 8] = 0x1234, other_c[OWNER / 8] = 0x5678;
    states_in();
    vt[V_LATE / 8] = g_modules[0].base + MOVE_MAKE, part[0] = (uint64_t)(uintptr_t)vt, parts[0] = (uint64_t)(uintptr_t)part;
    animator[LATE_FIRST / 8] = (uint64_t)(uintptr_t)parts, animator[LATE_END / 8] = (uint64_t)(uintptr_t)(parts + 1), memcpy(bare, animator, sizeof bare);
    g_settings.first_step = n != 1;
    if (n == 1) {         // off: no hook, and the game's own tick later
        first_step_frame(), assert(!nhook);
        still_for(30);
        assert(tick(32767, 0, true, s) == 0 && tick(32767, 0, false, s) == one);
    } else if (n == 2) {  // on: in the push's tick, once, and as many movements a tick as ever after it
        on(), still_for(30);
        assert(tick(32767, 0, true, s) == one && extra == 2 && made == 2);
        for (int i = 0; i < 20; i++) assert(tick(32767, 0, i == 5, s) > 0 && extra == 1 && made == 1);
        still_for(3);
        assert(tick(32767, 0, true, s) == one);
        g_settings.first_step = false, still_for(30);  // (turned off during play)
        assert(tick(32767, 0, true, s) == 0 && extra == 1);
    } else if (n == 3) {  // the hooks go in during a tick, in every order the two threads can have: each call passes through
        code_in(), sem_init(&patch, 0, 0), sem_init(&patched, 0, 0);
        int runs = 0;
        for (int w = 0; w < 7 * 7 * 7 * 7 * 7 * 7 * 7; w++) {
            bool rises = true;
            for (int k = 6, v = w; k >= 0; k--, v /= 7) before[k] = v % 7, rises &= k == 6 || before[k] <= before[k + 1];
            if (!rises) continue;
            first_step_reset(), g_now.animator = 0, nhook = 0, ncall = 0, walking = false, movement()[0] = 0;
            assert(!pthread_create(&present, NULL, present_thread, NULL));
            assert(tick(32767, 0, true, s) == 0 && extra == 1);
            hooks_upto(NHOOK), ncall = -1, still_for(20);
            assert(tick(32767, 0, true, s) == one), runs++;
        }
        assert(runs == 1716);
    } else if (n == 4) {  // a button with the push: pressed, let go in the push's tick, let go a little before it
        on(), still_for(30);
        assert(tick(32767, 1, true, s) == 0 && extra == 1);
        still_for(30);
        for (int i = 0; i < 30; i++) tick(0, 1 << 6, false, s);
        assert(tick(32767, 0, true, s) == 0 && extra == 1);
        still_for(30);
        for (int i = 0; i < 30; i++) tick(0, 1 << 6, false, s);
        still_for(5);
        assert(tick(32767, 0, true, s) == 0 && extra == 1);
        still_for(30);
        for (int i = 0; i < 30; i++) tick(0, 1 << 1, false, s);  // (held long before the push: that is a push)
        assert(tick(32767, 1 << 1, true, s) == one);
    } else if (n == 5) {  // the stick held through a load (reads without an update) or a stopped game (updates without a step)
        on(), still_for(30);
        for (int i = 0; i < 40; i++) first_step_read(0, 0, 32767);
        assert(tick(32767, 0, true, s) == 0 && extra == 1);
        still_for(30);
        for (int i = 0; i < 40; i++) tick(32767, 0, false, 0);
        assert(tick(32767, 0, true, s) == 0 && extra == 1);
        still_for(30);
        assert(tick(32767, 0, true, s) == one);  // (the next push is one again)
    } else if (n == 6) {  // not from rest: too late after the push, in motion, a tilt under the game's own rest
        on(), still_for(30);
        for (int i = 0; i < 12; i++) tick(32767, 0, false, s);
        assert(tick(32767, 0, true, s) == 0 && extra == 1);
        still_for(30), walking = true, tick(0, 0, false, s);
        tick(32767, 0, true, s), assert(extra == 1);
        still_for(30);
        assert(tick(5000, 0, true, s) == 0 && extra == 1);
    } else if (n == 7) {  // only to walking or running, from standing or the end of a stop
        on();
        for (from = 0; from < NSTATE; from++) for (to = 0; to < NSTATE; to++) {
            bool first = (from == WAIT || from == MOVE_END) && (to == WALK_START || to == MOVE);
            still_for(30);
            assert(tick(32767, 0, true, s) == (first ? one : 0) && extra == (first ? 2 : 1));
        }
        from = WAIT, to = WALK_START, state[to][0] = 0, still_for(30);  // (an object of another kind, none at all)
        assert(tick(32767, 0, true, s) == 0);
    } else if (n == 8) {  // an animator without states: the body's are not run for it once more, and the push's age is the body's
        on(), with_bare = true, still_for(30);
        assert(tick(32767, 0, true, s) == one && asked == 2 && extra == 2 && made == 2);
        for (int i = 0; i < 5; i++) assert(tick(32767, 0, false, s) == one && asked == 1 && extra == 1);
        still_for(30);
        for (int i = 0; i < 12; i++) tick(32767, 0, false, s);
        assert(tick(32767, 0, true, s) == 0 && asked == 1);
    } else if (n == 9) {  // the job goes on on another thread inside one of the extra calls: it stays that thread's
        on();
        for (int in = 1; in <= 3; in++) {
            still_for(30), c.thread = &nhook, c.tpidr = c.tpidrro = c.fpcr = 1, c.x[20] = 0x20, moves_in = in;
            assert(tick(32767, 0, true, s) == one && asked == 2);
            assert(c.thread == &moves_in && c.tpidr == 2 && c.tpidrro == 2 && c.fpcr == 2 && c.x[20] == 0x20);
            moves_in = 0;
        }
    }
    printf("case %d ok\n", n);
    return 0;
}
