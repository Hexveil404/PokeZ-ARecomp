// Pokémon Z-A 2.0.2: people the game's own data places a few centimetres above flat ground are drawn standing on it.
// The game keeps a placed person's height as its files give it. Its foot controller (FOOT_CONTROL) looks for the ground
// under each foot, but the legs are only bent on slopes and steps: somebody placed 9 cm too high over a flat platform
// (a boy in the train station) floats. What that controller has found is read here after it ran:
//   a person at the very place they were put, standing (sitting legs are folded), not carried by anything, all feet over
//   flat ground of one height, GAP_MIN to GAP_MAX below the soles, for a second on end -> the place is kept with that gap
// and a model at such a place is drawn lower by it: the matrix its meshes are given (MESH_PLACE) is replaced, nothing
// else. The person's place, collision, talking distance and whatever the game saves stay the game's. Known by the place,
// so whoever comes back there is right from the first frame. It is measured on, and given up when it no longer holds
// (somebody sits down; the pavement's collision came later than the road's under it). Somebody who walks off is let up
// again over FADE metres. A Pokémon has no foot controller, so none is found this way.
// Never raised, only lowered. LARECOMP_NPC_GROUND=0: off, =2: without the places known beforehand; LARECOMP_LOG_GROUND=1: who is lowered, =2: why others are not.
#include "../hle.h"
#include "../game_addresses.h"
#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#define AT(type, a) (*(type *)(uintptr_t)(a))
enum { FOOT_CONTROL = 0x25d860, MESH_PLACE = 0x185018c, HANDLES = 0x3ec21c8 };
// (the foot controller: its entity, handles to the legs' owner and the character, each foot's place, what its ray hit)
enum { F_ENTITY = 0xe8, F_LEGS = 0x140, F_NO_LEGS = 0x14c, F_FEET = 0x158, F_CHARA = 0x218, F_ROOT = 0x220, F_HIT = 0x230 };
enum { LEGS_SOLVER = 0x60, SOLVER_LIST = 0x48, LEG_GROUND = 0x80, LEG_NORMAL = 0x100, LEG_ANKLE = 0x184, LEG_HIP = 0x188 };
enum { E_SCENE = 0x38, SCENE_WORLD = 0x40, SCENE_PARENTS = 0x2e0 };  // (an entity's place in the world)
enum { C_PLACED = 0x21e0, PLACED_AT = 0x10, C_SIZE = 0x2490 };
// The least gap: some stand 2.5 cm above what the rays find (left alone: the floor in the picture need not be exactly
// that), the one who visibly floats 8.9 cm. Hip over ankle height: 6.6 to 9 standing, 4.2 and less sitting (39 people measured)
#define GAP_MIN 0.04f
#define GAP_MAX 0.15f
#define STANDING 5.5f
#define SAME 0.001f
#define FADE 0.5f
enum { FIND_NS = 1000000000, LOSE_NS = 500000000, EASE_NS = 500000000, FIND_TIMES = 20 };  // (EASE_NS: the way down or up, seen)

static GuestFn g_foot, g_mesh;  // (their bodies: codehooks_entry)
static bool g_tried;
// (since: when they were first drawn lower; below 0: when that ended; scene: who is drawn there)
typedef struct { _Atomic float x, y, z, gap; _Atomic int64_t since; _Atomic uint64_t scene; } Spot;
enum { SPOTS = 32, KNOWN = 2, WALKERS = 1024 };
static Spot g_spot[SPOTS];
static _Atomic unsigned g_spots, g_next;  // (how many are kept; the oldest one found goes when all are taken)
static struct { uint64_t w, since; unsigned times; float gap; const char *why; } g_seen[WALKERS];  // (a character's measurements that say otherwise)
static atomic_flag g_adding = ATOMIC_FLAG_INIT;
RT_ON_RESET(ground_reset) {
    g_foot = g_mesh = NULL, g_tried = false;
    g_spots = g_next = 0;
    memset(g_spot, 0, sizeof g_spot), memset(g_seen, 0, sizeof g_seen);
}

static bool logging(void) { return ENV("LARECOMP_LOG_GROUND") != NULL; }
#define GET(a) atomic_load_explicit(&(a), memory_order_relaxed)
#define PUT(a, v) atomic_store_explicit(&(a), v, memory_order_relaxed)

static uint64_t object_of(uint64_t handle) {  // (0: none, or gone)
    if (!handle) return 0;
    uint64_t e = AT(uint64_t, g_modules[0].base + HANDLES) + (handle & 0xfffff) * 32;
    uint64_t o = AT(uint64_t, e + 0x10) == handle ? AT(uint64_t, e + 0x20) : 0;
    return o ? o - 0x28 : 0;
}
static bool same_place(const float *a, float x, float y, float z) {
    return fabsf(a[1] - y) < SAME && fabsf(a[0] - x) < SAME && fabsf(a[2] - z) < SAME;
}
static Spot *spot_at(const float *p) {
    for (unsigned i = 0, n = atomic_load(&g_spots); i < n; i++)
        if (same_place(p, GET(g_spot[i].x), GET(g_spot[i].y), GET(g_spot[i].z))) return &g_spot[i];
    return NULL;
}
static void spot_add(const float *p, float gap, int64_t since) {
    while (atomic_flag_test_and_set(&g_adding)) {}
    Spot *s = spot_at(p);
    if (!s) {
        unsigned i = g_spots < SPOTS ? g_spots : KNOWN + g_next++ % (SPOTS - KNOWN);
        s = &g_spot[i];
        PUT(s->since, 0), PUT(s->scene, 0);
        PUT(s->x, p[0]), PUT(s->y, p[1]), PUT(s->z, p[2]);
        if (i >= g_spots) atomic_store(&g_spots, i + 1);
    }
    PUT(s->gap, gap);
    atomic_store_explicit(&s->since, since, memory_order_release);
    atomic_flag_clear(&g_adding);
}
static float spot_down(Spot *s) {
    int64_t since = atomic_load_explicit(&s->since, memory_order_acquire);
    float t = since ? fminf(1, (float)((int64_t)plat_now_ns() - llabs(since)) / EASE_NS) : 1;
    return GET(s->gap) * (since > 0 ? t : 1 - t);
}
static const float *placed_at(uint64_t w) {  // (where the game's files, or a script, put this character; NULL: nowhere)
    uint64_t p = AT(uint64_t, w + C_PLACED);
    return p ? &AT(float, p + PLACED_AT) : NULL;
}

// How far the ground lies under a person whose controller just ran; 0: nothing to do, *why says what is different;
// below 0: nothing known yet
static float gap_under(uint64_t me, uint64_t w, const char **why) {
    const float *root = &AT(float, me + F_ROOT), *placed = placed_at(w);
    if (!placed || !same_place(root, placed[0], placed[1], placed[2])) return *why = "not where they were placed", 0;
    if (AT(uint8_t, me + F_NO_LEGS)) return *why = "legs left to the animation (sitting)", 0;
    uint64_t entity = AT(uint64_t, me + F_ENTITY), scene = entity ? AT(uint64_t, entity + E_SCENE) : 0;
    if (!scene || AT(uint64_t, scene + SCENE_PARENTS) != AT(uint64_t, scene + SCENE_PARENTS + 8)) return *why = "carried by something", 0;
    uint64_t owner = object_of(AT(uint64_t, me + F_LEGS)), solver = owner ? AT(uint64_t, owner + LEGS_SOLVER) : 0;
    uint64_t feet = AT(uint64_t, me + F_FEET), n = (AT(uint64_t, me + F_FEET + 8) - feet) / 16, hit = AT(uint64_t, me + F_HIT);
    if (!solver || !feet || !hit || n < 2 || n > 4) return *why = "no legs", 0;
    float low = INFINITY, high = -INFINITY;
    uint64_t end = solver + SOLVER_LIST, node = AT(uint64_t, end + 8);
    for (uint64_t k = 0; k < n; k++, node = AT(uint64_t, node + 8)) {
        if (!node || node == end) return *why = "no legs", 0;
        uint64_t leg = AT(uint64_t, node + 0x10);
        const float *foot = &AT(float, feet + 16 * k), *ground = &AT(float, leg + LEG_GROUND);
        if (AT(int, hit + 4 * k) < 1) return *why = "no ground found yet", -1;
        if (fabsf(foot[0] - ground[0]) > 0.1f || fabsf(foot[2] - ground[2]) > 0.1f) return *why = "ground found elsewhere", -1;
        if (!(AT(float, leg + LEG_NORMAL + 4) >= 0.999f)) return *why = "a slope", 0;
        float ankle = AT(float, leg + LEG_ANKLE);
        if (!(ankle > 0.02f) || !(AT(float, leg + LEG_HIP) >= STANDING * ankle)) return *why = "not standing", 0;
        low = fminf(low, ground[1]), high = fmaxf(high, ground[1]);
    }
    if (high - low > 0.01f) return *why = "a step", 0;
    float gap = root[1] - high;
    if (!(gap >= GAP_MIN && gap <= GAP_MAX)) return *why = "gap left as it is", 0;
    return gap;
}

static void foot_control(Cpu *c) {
    uint64_t me = c->x[0];
    g_foot(c);
    uint64_t w = object_of(AT(uint64_t, me + F_CHARA));
    if (!w) return;
    const float *root = &AT(float, me + F_ROOT);
    const char *why = "";
    float gap = gap_under(me, w, &why);
    extern uint64_t renderer_present_count(void);
    __typeof__(g_seen[0]) *seen = &g_seen[w / C_SIZE % WALKERS];
    if (seen->w != w) memset(seen, 0, sizeof *seen), seen->w = w;
    if (logging() && atoi(ENV("LARECOMP_LOG_GROUND")) > 1 && seen->why != why) {
        seen->why = why;
        if (*why) LOG("[ground] frame %llu: left alone at %.3f %.4f %.3f: %s\n", (unsigned long long)renderer_present_count(), root[0], root[1], root[2], why);
    }
    Spot *s = g_spots ? spot_at(root) : NULL;
    const bool on = s && GET(s->since) > 0, low = gap > 0;
    if (gap < 0 || (low == on && !(on && fabsf(GET(s->gap) - gap) > 0.01f))) { seen->times = 0; return; }
    // (as it is until the other has held for a while: somebody about to sit stands for a few frames first)
    uint64_t now = plat_now_ns();
    if (!seen->times || fabsf(seen->gap - gap) > 2 * SAME) seen->times = 0, seen->since = now, seen->gap = gap;
    if (++seen->times < FIND_TIMES || now - seen->since < (on ? LOSE_NS : FIND_NS)) return;
    seen->times = 0;
    if (on) PUT(s->since, -(int64_t)now); else spot_add(root, gap, (int64_t)now);  // (another gap: up first, then found anew)
    if (logging()) LOG("[ground] frame %llu: a person at %.3f %.4f %.3f drawn %.4f lower%s\n", (unsigned long long)renderer_present_count(),
                       root[0], root[1], root[2], on ? GET(s->gap) : gap, on ? " no more" : "");
}

// How much lower a model is drawn. m: its matrix in the world, the place in its last column
static float down_by(const float *m) {
    const float *p = m + 12;
    uint64_t scene = (uintptr_t)m - SCENE_WORLD;
    unsigned n = atomic_load(&g_spots);
    Spot *s = spot_at(p);
    if (s) {
        PUT(s->scene, scene);
        return spot_down(s);
    }
    for (unsigned i = 0; i < n; i++) {
        s = &g_spot[i];
        if (GET(s->scene) != scene) continue;
        // (on their way from there: a walker is put on the ground by the game, so what it has lowered itself is taken off)
        float x = p[0] - GET(s->x), z = p[2] - GET(s->z), sunk = GET(s->y) - p[1], up = fmaxf(-sunk, 0), far = sqrtf(x * x + z * z + up * up);
        if (far < FADE) return fmaxf(spot_down(s) * (1 - far / FADE) - fmaxf(sunk, 0), 0);
        PUT(s->scene, 0);
    }
    return 0;
}

static void mesh_place(Cpu *c) {  // (a mesh, the matrix of the model it belongs to)
    float down = g_spots ? down_by((const float *)(uintptr_t)c->x[1]) : 0;
    if (!(down > 0)) { g_mesh(c); return; }
    float m[16] __attribute__((aligned(16)));
    uint64_t was = c->x[1];
    memcpy(m, (const void *)(uintptr_t)was, sizeof m);
    m[13] -= down;
    c->x[1] = (uintptr_t)m;
    g_mesh(c);
    if (c->x[1] == (uintptr_t)m) c->x[1] = was;
}

// Each frame (runtime/hle/widescreen.c, the present): hooked once, until the next boot
void ground_frame(void) {
    extern bool effects_supported(void);
    if (g_tried || !effects_supported()) return;
    g_tried = true;
    if (ENV("LARECOMP_NPC_GROUND") && !atoi(ENV("LARECOMP_NPC_GROUND"))) return;
    static const struct { uint32_t at, code[6]; } known[2] = {
        {MESH_PLACE, {0x3dc00820, 0x6e20dc01, 0x39470008, 0x6e21d423, 0xad400422, 0x6e21dc25}},
        {FOOT_CONTROL, {0xfc190fe8, 0xa9017bfd, 0x910043fd, 0xa9026ffc, 0xa90367fa, 0xa9045ff8}}};
    uint64_t base = g_modules[0].base;
    for (int i = 0; i < 2; i++) if (memcmp((const void *)(uintptr_t)(base + known[i].at), known[i].code, sizeof known[i].code)) {
        LOG("[ground] the game's foot controller not recognised: people stay at the height they were placed at\n");
        return;
    }
    // (the one that finds them last: without the other nothing may be kept)
    extern bool codehooks_entry_body(uint64_t addr, GuestFn to, GuestFn *body);
    bool ok = codehooks_entry_body(base + MESH_PLACE, mesh_place, &g_mesh) && codehooks_entry_body(base + FOOT_CONTROL, foot_control, &g_foot);
    // (the boy in the first train station and his Staryu: lowered from the first frame, not before the player's eyes)
    static const float station[KNOWN][3] = {{2008.2108f, 1.1032f, -10.1788f}, {2009.2048f, 1.1032f, -10.6677f}};
    if (ok && !(ENV("LARECOMP_NPC_GROUND") && atoi(ENV("LARECOMP_NPC_GROUND")) == 2)) for (int i = 0; i < KNOWN; i++) spot_add(station[i], 0.0891f, 1);
    LOG("[ground] people placed above flat ground are drawn on it%s\n", ok ? "" : ": not applied (game code built before code mods)");
}
