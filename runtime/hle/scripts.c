// Pokémon Z-A 2.0.2, above 60 fps: the scripts of scenes, talks and events run at most 60 times a second.
// The game has a component that goes on with them once an update (0xdceac4). They wait for time, for something to be done,
// and in hundreds of places for "the next update", which is 33 or 17 ms on the console. At 165 fps it is 6 ms, and what a
// script leaves between two steps - a stop and the walk after it - was over too soon.
// An update without a step (rt_za_script_step) is skipped as the game skips one itself (it has "every n-th update" for
// them), and the time of the skipped ones is given to the scripts with the next: 0x1483030 makes the number they read,
// from a copy.
// Much of what a script asks for ("don't draw this one", "keep moving while out of sight", "the world stands still") holds
// for one update, so it asks again in each. In a skipped update what it asked for in its last step is asked again (ask_again):
// a character that a scene hides was seen for a moment otherwise, and one in a scene shook.
// While a script asks for buttons (the menu of a café) each update counts: a press is only seen in one.
// Log: LARECOMP_LOG_SCRIPTS=1 (each second: updates, runs, the time given, what they ask for in a step). The game's own: LARECOMP_SCRIPT_RATE=0.
#include "../hle.h"
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

enum { SCRIPTS_UPDATE = 0xdceac4, TIME_ASKED = 0x1482840, ALL_ASKED = 0x14829c0, TIME_MAKE = 0x1483030,
       ARGUMENT = 0x165360, BUTTON_ASKED = 0x16be770 };
// The component: its state (2: running), no updates wanted, what its class finds its time by, what its scripts ask with
enum { C_STATE = 0x40, RUNNING = 2, C_GROUP = 0x108, C_OFF = 0x168, C_HELD = 0x45, C_TIME = 0x190, V_GROUP = 0x80 };
enum { OWN, ALL, TIMES };  // the time of the component's own group (slow motion, a pause) and everybody's
#define AT(type, a) (*(type *)(uintptr_t)(a))

// What scripts ask for one update: functions that leave a mark (a tag, a flag, a camera's offset) which the next update reads
// and takes away. Most take an object and read one handle of it, which is known to be old when what it names is gone, and the
// heap for their own short use. (The kind, the function, its handle or how it is asked, its first words to know it again.)
enum { PLAIN = 1, TAG, SHAKE };  // (else the handle's place)
#define ASKS(X) \
    X(0, 0x634fa4, 0x40, 0xd10403ff, 0xa90e7bfd, 0xf9007bf3, 0x910383fd)    /* a character: InvisibleModel */ \
    X(1, 0xda0818, 0x40, 0xd10083ff, 0xa9017bfd, 0x910043fd, 0x910023e8)    /* go on while out of sight */ \
    X(2, 0xda08e0, 0x40, 0xd10403ff, 0xa90e7bfd, 0xf9007bf3, 0x910383fd)    /* AlwaysFrequency: each update, also far away */ \
    X(3, 0xda0c58, 0x40, 0xd10403ff, 0xa90e7bfd, 0xf9007bf3, 0x910383fd)    /* WallThrough */ \
    X(4, 0xda0d5c, 0x40, 0xd10403ff, 0xa90e7bfd, 0xf9007bf3, 0x910383fd)    /* DisableAutoBlink */ \
    X(5, 0xda10b0, 0x40, 0xd10403ff, 0xa90e7bfd, 0xf9007bf3, 0x910383fd)    /* IsEvent */ \
    X(6, 0xda13bc, 0x40, 0xd10403ff, 0xa90e7bfd, 0xf9007bf3, 0x910383fd)    /* Invincible */ \
    X(7, 0xda1e1c, 0x40, 0xd100c3ff, 0xa9017bfd, 0xa9024ff4, 0x910043fd)    /* two marks of its movement */ \
    X(8, 0xda1f30, 0x40, 0xd10083ff, 0xa9017bfd, 0x910043fd, 0x910023e8) \
    X(9, 0x28ef674, 0x40, 0xd10083ff, 0xa9017bfd, 0x910043fd, 0x910023e8)   /* no gravity */ \
    X(10, 0x4f4960, 0x40, 0xd10143ff, 0xa9037bfd, 0xf90023f3, 0x9100c3fd)   /* ChrLimitPriority: first where only so many fit */ \
    X(11, 0x735d24, 0xc0, 0xd10183ff, 0xa9047bfd, 0xf9002bf3, 0x910103fd)   /* LookAtContinue */ \
    X(12, 0x28ef55c, 0x130, 0xd10183ff, 0xa9047bfd, 0xf9002bf3, 0x910103fd) /* the same for its eyes */ \
    X(13, 0xbc60f4, TAG, 0xd10343ff, 0xa90c7bfd, 0x910303fd, 0xd284c8a8)    /* a tag by its name (g_tags) */ \
    X(14, 0x4fde24, PLAIN, 0xd100c3ff, 0xa9017bfd, 0xa9024ff4, 0x910043fd)  /* the world stands still (w0: in which way) */ \
    X(15, 0x8e5948, PLAIN, 0xa9bd7bfd, 0xf9000bf5, 0xa9024ff4, 0x910003fd)  /* the game's clock stands still */ \
    X(16, 0x55c628, SHAKE, 0xd10143ff, 0xa9037bfd, 0xa9044ff4, 0x9100c3fd)  /* a shake moves the camera (x1: by how much) */
enum { KINDS = 17, ASKS_MAX = 1024, SHAKES_MAX = 8, O_HEAP = 8, CAMERA = 0x2b8, SHAKE_SIZE = 0x60 };
// Tags that hold for one update. The others a script gives by name stay, or do something at once (PartyRecover heals).
typedef struct { uint64_t hash, text, length, block; } Name;
static const Name g_tags[] = {{0xa7458eaf76a40128, (uint64_t)(uintptr_t)"NoRegisterPerception_ForEvent", 29, 0},
                              {0x85cc35b8ac14836c, (uint64_t)(uintptr_t)"Invincible", 10, 0}};

typedef struct { uint64_t a, b; uint32_t kind; } Ask;  // (the handle and the heap; the tag's number; w0; the shake's)
typedef struct { uint64_t camera[3], by[SHAKE_SIZE / 8]; } Shake;
typedef struct { uint64_t who, seen; int64_t owed[TIMES], more[TIMES]; int asks, shakes; Ask ask[ASKS_MAX]; Shake shake[SHAKES_MAX]; } Script;
static GuestFn g_update, g_asked_own, g_asked_all, g_time, g_button, g_ask[KINDS];
static __thread int64_t t_more;  // what to add to the number made next
static __thread Script *t_step;  // the component whose scripts run on this thread now
static bool g_tried;
static Script g_one[8];
static uint64_t g_asked;  // when a script last asked for a button
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
RT_ON_RESET(scripts_reset) { g_tried = false, g_asked = 0; memset(g_one, 0, sizeof g_one); }
bool rt_za_script_step(uint64_t *at);  // (framepace.c)

static Script *script_of(uint64_t who) {  // (else the one unused for the longest time)
    Script *o = &g_one[0];
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < 8; i++) {
        if (g_one[i].who == who) { o = &g_one[i]; break; }
        if (g_one[i].seen < o->seen) o = &g_one[i];
    }
    if (o->who != who) memset(o, 0, sizeof *o), o->who = who;
    pthread_mutex_unlock(&g_lock);
    return o;
}

// This update's time for the component, asked for as the function itself does
static void owe(Cpu *c, int64_t *to) {
    Cpu keep = *c;
    uint64_t who = c->x[0], times = c->x[1];
    c->x[1] = AT(uint64_t, who + C_GROUP);
    guest_call(c, AT(uint64_t, AT(uint64_t, who) + V_GROUP));
    uint32_t group[TIMES] = {(uint32_t)c->x[0], 0};
    for (int i = 0; i < TIMES; i++) {
        c->x[1] = group[i], c->x[0] = AT(uint64_t, times);
        guest_call(c, AT(uint64_t, AT(uint64_t, c->x[0])));
        to[i] += AT(int64_t, c->x[0] + 8);
    }
    memcpy(c->x, keep.x, sizeof c->x), c->sp = keep.sp, c->nzcv = keep.nzcv, memcpy(c->v, keep.v, sizeof c->v);
}

static void scripts_log(uint64_t who, bool runs, uint64_t at, int64_t given, int asks) {
    static struct { uint64_t who, from; int updates, runs; int64_t given; } l[4];
    for (int i = 0; i < 4; i++) {
        if (l[i].who && l[i].who != who) continue;
        if (!l[i].who) l[i].who = who, l[i].from = at;
        l[i].updates++, l[i].runs += runs, l[i].given += given;
        if (at - l[i].from < 1000000000ull) return;
        extern uint64_t renderer_present_count(void);
        LOG("[scripts] frame %llu: %llx: %d of %d updates, %.1f ms given in %.1f ms, asked for %d things in a step\n",
            (unsigned long long)renderer_present_count(), (unsigned long long)who, l[i].runs, l[i].updates, (double)l[i].given * 1e-6,
            (double)(at - l[i].from) * 1e-6, asks);
        l[i].from = at, l[i].updates = l[i].runs = 0, l[i].given = 0;
        return;
    }
}

#define X(kind, at, handle, a, b, c, d) {at, handle},
static const struct { uint32_t at, handle; } g_asks[KINDS] = {ASKS(X)};
#undef X
static void ask(Cpu *c, uint32_t kind) {
    Script *o = t_step;
    const uint32_t handle = g_asks[kind].handle;
    const uint64_t x0 = c->x[0], x1 = c->x[1];
    if (o && o->asks < ASKS_MAX && (x0 || handle == PLAIN)) {
        Ask a = {0, 0, kind};
        bool keep = true;
        if (handle == PLAIN) a.a = x0;
        else if (handle == SHAKE) {
            if ((keep = o->shakes < SHAKES_MAX)) {
                Shake *s = &o->shake[a.a = (uint64_t)o->shakes++];
                memcpy(s->camera, (const void *)(uintptr_t)(x0 + CAMERA), sizeof s->camera);
                memcpy(s->by, (const void *)(uintptr_t)x1, sizeof s->by);  // (numbers, and the handle of where it comes from)
            }
        } else {
            a.a = AT(uint64_t, x0 + (handle == TAG ? 0x40 : handle)), a.b = AT(uint64_t, x0 + O_HEAP);
            if (handle == TAG) {
                keep = false;
                for (uint32_t i = 0; i < sizeof g_tags / sizeof *g_tags; i++) if (AT(uint64_t, x1) == g_tags[i].hash) a.b = i, keep = true;
            }
        }
        if (keep) o->ask[o->asks++] = a;
    }
    g_ask[kind](c);
}
#define X(kind, at, handle, a, b, c_, d) static void ask_##kind(Cpu *c) { ask(c, kind); }
ASKS(X)
#undef X

// An update without a step: what its last one asked for, once more (of an object that holds just what they read)
static void ask_again(Cpu *c, Script *o) {
    if (!o->asks) return;
    Cpu keep = *c;
    uint64_t object[(CAMERA + 24) / 8] = {0};
    for (int i = 0; i < o->asks; i++) {
        const Ask *a = &o->ask[i];
        const uint32_t handle = g_asks[a->kind].handle;
        c->x[0] = (uint64_t)(uintptr_t)object;
        if (handle == PLAIN) c->x[0] = a->a;
        else if (handle == SHAKE) {
            memcpy(object + CAMERA / 8, o->shake[a->a].camera, sizeof o->shake->camera);
            c->x[1] = (uint64_t)(uintptr_t)o->shake[a->a].by;
        } else {
            object[(handle == TAG ? 0x40 : handle) / 8] = a->a;
            if (handle == TAG) c->x[1] = (uint64_t)(uintptr_t)&g_tags[a->b];
            else object[O_HEAP / 8] = a->b;
        }
        guest_call(c, g_modules[0].base + g_asks[a->kind].at);
        if (handle != PLAIN && handle != SHAKE) object[(handle == TAG ? 0x40 : handle) / 8] = 0;
    }
    memcpy(c->x, keep.x, sizeof c->x), c->sp = keep.sp, c->nzcv = keep.nzcv, memcpy(c->v, keep.v, sizeof c->v);
}

static void run(Cpu *c, Script *o) {  // (what the scripts ask for in it is kept)
    Script *before = t_step;
    o->asks = o->shakes = 0, t_step = o;
    g_update(c);
    t_step = before;
}

static void scripts_update(Cpu *c) {
    uint64_t who = c->x[0], at;
    bool runs = rt_za_script_step(&at);
    Script *o = script_of(who);
    if (o->seen == at) runs = true;  // (the clock stands: never wait for it)
    o->seen = at;
    if (AT(uint32_t, who + C_STATE) != RUNNING || AT(uint8_t, who + C_OFF)) { run(c, o); return; }  // (its first, or it is off)
    int64_t now[TIMES] = {0};
    const bool held = AT(uint8_t, who + C_HELD) & 1;
    if (!held) owe(c, now);
    if (held || !now[OWN]) { g_update(c); return; }  // (it is held, or its group stands: no script runs, so nothing is lost)
    uint64_t asked = __atomic_load_n(&g_asked, __ATOMIC_RELAXED);
    if (!runs && !(asked && at - asked < 500000000ull)) {
        for (int i = 0; i < TIMES; i++) o->owed[i] += now[i];
        ask_again(c, o);
        if (ENV("LARECOMP_LOG_SCRIPTS")) scripts_log(who, false, at, 0, o->asks);
        c->x[0] = 0;
        return;
    }
    if (ENV("LARECOMP_LOG_SCRIPTS")) scripts_log(who, true, at, now[OWN] + o->owed[OWN], o->asks);
    memcpy(o->more, o->owed, sizeof o->more), memset(o->owed, 0, sizeof o->owed);
    run(c, o);
    memset(o->more, 0, sizeof o->more);
}

// A script asks for the time of its own group, or of everybody's: x0 is the script, its first argument what it asks with
static int64_t more_for(Cpu *c, int which) {
    Cpu keep = *c;
    c->x[1] = 1;
    guest_call(c, g_modules[0].base + ARGUMENT);
    uint64_t with = c->x[0] ? AT(uint64_t, c->x[0]) : 0, of = with && AT(uint8_t, with) <= 1 ? AT(uint64_t, with + 8) : 0;
    memcpy(c->x, keep.x, sizeof c->x), c->sp = keep.sp, c->nzcv = keep.nzcv, memcpy(c->v, keep.v, sizeof c->v);
    for (int i = 0; i < 8 && of; i++) if (g_one[i].who && g_one[i].who + C_TIME == of) return g_one[i].more[which];
    return 0;
}
static void asked(Cpu *c, int which, GuestFn body) {
    t_more = more_for(c, which);
    body(c);
    t_more = 0;
}
static void time_asked(Cpu *c) { asked(c, OWN, g_asked_own); }
static void all_asked(Cpu *c) { asked(c, ALL, g_asked_all); }
static void time_make(Cpu *c) {  // (x0: the time, a copy on the stack made for this one number)
    if (t_more) AT(int64_t, c->x[0] + 8) += t_more;
    g_time(c);
}

static void button_asked(Cpu *c) {
    uint64_t at;
    rt_za_script_step(&at);
    __atomic_store_n(&g_asked, at, __ATOMIC_RELAXED);
    g_button(c);
}

static const struct { uint32_t at, code[4]; GuestFn to, *body; } g_hooks[] = {
    {TIME_ASKED, {0xd10183ff, 0xa9047bfd, 0xa9054ff4, 0x910103fd}, time_asked, &g_asked_own},
    {ALL_ASKED, {0xd10183ff, 0xa9047bfd, 0xa9054ff4, 0x910103fd}, all_asked, &g_asked_all},
    {TIME_MAKE, {0xa9bb7bfd, 0xf9000bf9, 0xa9025ff8, 0xa90357f6}, time_make, &g_time},
    {BUTTON_ASKED, {0xa9be7bfd, 0xf9000bf3, 0x910003fd, 0x52800021}, button_asked, &g_button},
#define X(kind, at, handle, a, b, c, d) {at, {a, b, c, d}, ask_##kind, &g_ask[kind]},
    ASKS(X)
#undef X
    {SCRIPTS_UPDATE, {0xa9bd7bfd, 0xf9000bf5, 0xa9024ff4, 0x910003fd}, scripts_update, &g_update}};
enum { HOOKS = sizeof g_hooks / sizeof *g_hooks };

// Each frame (runtime/hle/widescreen.c, the present): hooked at the first
void scripts_frame(void) {
    extern bool effects_supported(void);  // (2.0.2)
    if (g_tried || !effects_supported()) return;
    g_tried = true;
    const char *e = getenv("LARECOMP_SCRIPT_RATE");
    if (e && !atoi(e)) return;
    extern bool codehooks_entry_body(uint64_t addr, GuestFn to, GuestFn *body);
    extern bool codehooks_entry_ok(uint64_t addr);
    uint64_t base = g_modules[0].base;
    bool ok = true;
    for (int i = 0; i < HOOKS && ok; i++)
        ok = !memcmp((const void *)(uintptr_t)(base + g_hooks[i].at), g_hooks[i].code, sizeof g_hooks[i].code) && codehooks_entry_ok(base + g_hooks[i].at);
    for (int i = 0; i < HOOKS && ok; i++) ok = codehooks_entry_body(base + g_hooks[i].at, g_hooks[i].to, g_hooks[i].body);
    if (!ok || ENV("LARECOMP_LOG_SCRIPTS")) LOG("[scripts] %s\n", ok ? "at most 60 times a second" : "each update (their code not recognised)");
}
