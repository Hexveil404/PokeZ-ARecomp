// Pokémon Z-A 2.0.2, F1 > Appear, Loading and Draw distance, at once. The files made for them (tools/za/pop_in.py and
// draw_dist.py), which other game versions still use, hold the world's scenes with larger numbers; here the game's own
// numbers are scaled where it uses them, by the same rules, and stay what they are: every step up and down is exact.
// Appear: a spawner (people, Pokémon, traffic, objects, item balls) acts while a flag says that the player is inside its
// trigger, a cylinder or a sphere; the physics sets it on entering and clears it on leaving. With another distance the
// flag is what the larger one says, before each of its updates. Outside it does nothing, it never takes anybody away:
// turned down, whoever is there stays until the part of the world they belong to is unloaded, as when walking off.
// Loading: a group of the world's grid is loaded nearer than one distance and unloaded past another, read each time. The
// same for the blocks of Lumiose, whose real buildings take the place of a simple model: see "Buildings" below.
// Draw: see below.
// Log: LARECOMP_LOG_DISTANCES=1 (each spawner, group and block once, with its own numbers and the factor).
#include "../hle.h"
#include "../game_addresses.h"
#include "../settings.h"
#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

enum { SPAWNER_UPDATE = 0x29c7df0, GROUP_UPDATE = 0x1141620, BLOCKS_UPDATE = 0x107a180 };
enum { TRIGGER_FIND = 0x3b59e0, SHAPE_OF = 0x339fe4 };  // (a spawner's trigger, the trigger's shape)
enum { CHARACTERS = 0x610b780, CS_CHOOSER = 0xd8, CH_PLAYER = 0x320 };  // (runtime/hle/characters.c: the player's place)
// A spawner: its kind (the class), its name, its trigger's place, what finds the trigger, the player is inside
enum { SP_PEOPLE = 0x3d7dbe0, SP_POKEMON = 0x3d7f9d8, SP_TRAFFIC = 0x3d7e598, SP_OBJECT = 0x3d80520, SP_ITEM = 0x3d7d2a8 };
enum { S_NAME = 0x150, S_CENTRE = 0x280, S_FIND = 0x298, S_INSIDE = 0x2c8, SHAPE_RADIUS = 0x1e0, SHAPE_HEIGHT = 0x1e4 };
// A group: its scene (whose file name is at +0xe0), the distances it is loaded and unloaded at
enum { G_SCENE = 0x60, SCENE_FILE = 0xe0, G_LOAD = 0x240, G_UNLOAD = 0x244 };
// Areas with something loaded inside them: the areas, the box around all of them; an area: its shape, half its sizes
enum { B_AREAS = 0x208, B_END = 0x210, B_BOX = 0x260, AREA_SIZE = 0xb0, A_IN = 0x30, A_OUT = 0x40, A_SHAPE = 0x50, SHAPE_BOX = 1 };
enum { LEVELS_A = 0x1090470, LEVELS_B = 0x109017c, CULLING = 0x1090d3c, NO_LEVELS = 0x3ed1928, NO_CULLING = 0x3ed1938 };
#define AT(type, a) (*(type *)(uintptr_t)(a))

static GuestFn g_spawner, g_group, g_blocks, g_levels_a, g_levels_b, g_culling;  // (their bodies: codehooks_entry)
static bool g_tried, g_live;
extern int g_popin_appear, g_popin_load, g_drawdist_pct;  // (runtime/services/fs.c: what this session's files hold)
static float appear_factor(void) { return (float)g_settings.appear_dist / g_popin_appear; }
static float load_factor(void) { return (float)g_settings.load_dist / g_popin_load; }
static float draw_factor(void) { return (float)g_settings.draw_dist / g_drawdist_pct; }
static bool logging(void) { return ENV("LARECOMP_LOG_DISTANCES") != NULL; }
extern void guest_call(Cpu *, uint64_t);

// ---- Appear ----
// Which spawners follow: ALL of it, HALF (up to 1.5x: objects and item balls stand in the open), NONE (trainers, medals,
// cards, random items, and what belongs to an arena). As the files' rules, which go by the scene's name (pop_in.py
// limits); the same for all 17996 of them but by the spawner's kind and name.
enum { NONE, HALF, ALL };
static bool digits_then(const char *s, const char *before, char then) {  // ("<before><digits>_<then><digit>")
    for (; (s = strstr(s, before)); s++) {
        const char *p = s + strlen(before);
        if (*p < '0' || *p > '9') continue;
        while (*p >= '0' && *p <= '9') p++;
        if (p[0] == '_' && p[1] == then && (then != 's' ? p[2] >= '0' && p[2] <= '9' : p[2] == 'p')) return true;
    }
    return false;
}
static int follows(uint64_t kind, const char *name) {
    switch (kind) {
    case SP_PEOPLE: return !strncmp(name, "spawner_ba", 10) ? NONE : !strncmp(name, "spawner_t4_sp02_npc_main_", 25) ? HALF : ALL;
    case SP_POKEMON: return !strncmp(name, "spn_boss_", 9) && strstr(name, "follower") ? NONE : ALL;
    case SP_TRAFFIC: return ALL;
    case SP_OBJECT: return strstr(name, "_reboss_") || digits_then(name, "_zdm", 'b') ? NONE : digits_then(name, "_zdm", 's') ? ALL : HALF;
    case SP_ITEM: return !strncmp(name, "itb_", 4) || !strncmp(name, "itd_", 4) ? HALF : NONE;
    }
    return NONE;
}
static float part_of(int follow, float f) { return follow == ALL ? f : follow == HALF && f > 1 ? fminf(f, 1.5f) : follow == HALF ? f : 1; }

// (seen: the frame it was last updated in - one unloaded long ago makes room; again: no shape yet, next asked then)
typedef struct { _Atomic uint64_t who; float centre[3], radius, height; uint32_t seen, again; uint8_t looked, follow, ours; } Known;
static Known g_known[8192];
static _Atomic uint32_t g_now;  // (frames)
enum { LONG_AGO = 1800, ASK_AGAIN = 30 };
RT_ON_RESET(distances_reset) {
    g_spawner = g_group = g_blocks = g_levels_a = g_levels_b = g_culling = NULL, g_tried = g_live = false;
    memset(g_known, 0, sizeof g_known);
}

static void let_go(Cpu *c, uint64_t object) {  // (a handle's object: its own way to give it back)
    if (!object) return;
    c->x[0] = object;
    guest_call(c, AT(uint64_t, AT(uint64_t, object) + 0x18));
}
// A spawner's trigger, as the game looks it up when it places the spawner (0x29c834c); radius 0: none
static void trigger_of(Cpu *c, uint64_t s, Known *k) {
    uint64_t found[3] __attribute__((aligned(16))) = {0}, key[2] __attribute__((aligned(16))) = {AT(uint64_t, s + S_FIND + 8), AT(uint64_t, s + S_FIND)};
    uint64_t shape __attribute__((aligned(16))) = 0;
    k->radius = k->height = 0;
    c->x[0] = (uintptr_t)found, c->x[1] = (uintptr_t)&key[1], c->x[2] = (uintptr_t)&key[0], c->x[3] = AT(uint64_t, s + S_FIND + 16);
    guest_call(c, g_modules[0].base + TRIGGER_FIND);
    if (found[0] && found[1]) {
        c->x[0] = found[2], c->x[1] = 0, c->x[8] = (uintptr_t)&shape;
        guest_call(c, g_modules[0].base + SHAPE_OF);
        if (shape) {
            k->radius = AT(float, shape + SHAPE_RADIUS), k->height = AT(float, shape + SHAPE_HEIGHT);
            // (one user less; the last one, which the trigger itself is, would have to take it down: left alone then)
            _Atomic uint16_t *users = (_Atomic uint16_t *)(uintptr_t)(AT(uint64_t, shape + 0x38) + 0x1a);
            uint16_t n = atomic_load(users);
            while (n > 1 && !atomic_compare_exchange_weak(users, &n, n - 1)) {}
        }
    }
    let_go(c, found[1]);
    let_go(c, found[0]);
}
static Known *place_of(uint64_t s, uint32_t now) {
    Known *old = NULL;
    for (unsigned h = (unsigned)((s >> 4) * 0x9e3779b97f4a7c15ull >> 51), i = 0; i < 64; i++, h = (h + 1) % 8192) {
        Known *k = &g_known[h];
        uint64_t who = atomic_load_explicit(&k->who, memory_order_acquire);
        if (who == s || (!who && atomic_compare_exchange_strong(&k->who, &who, s))) return k;
        if (now - k->seen > LONG_AGO && (!old || now - k->seen > now - old->seen)) old = k;
    }
    uint64_t who = old ? atomic_load(&old->who) : 0;
    if (!old || !atomic_compare_exchange_strong(&old->who, &who, s)) return NULL;
    old->looked = 0, old->again = 0;
    return old;
}
static Known *known(Cpu *c, uint64_t s) {
    const float *at = &AT(float, s + S_CENTRE);
    uint32_t now = atomic_load_explicit(&g_now, memory_order_relaxed);
    Known *k = place_of(s, now);
    if (!k) return NULL;
    k->seen = now;
    if ((k->looked || now < k->again) && !memcmp(k->centre, at, sizeof k->centre)) return k;  // (else another one there)
    char name[96] = "";
    const char *n = AT(const char *, s + S_NAME);
    if (n) strlcpy(name, n, sizeof name);
    Cpu keep = *c;
    trigger_of(c, s, k);
    *c = keep;
    uint64_t kind = AT(uint64_t, s) - g_modules[0].base;
    k->follow = k->radius >= 20 && k->radius < 1000 && k->height >= 0 && k->height < 1000 ? follows(kind, name) : NONE;
    k->ours = 0;
    memcpy(k->centre, at, sizeof k->centre);
    k->looked = k->radius > 0, k->again = now + ASK_AGAIN;
    if (logging() && k->looked)
        LOG("[distances] spawner %s: kind %llx, at %.1f %.1f %.1f, radius %.2f, height %.2f, factor %.3f\n", name,
            (unsigned long long)kind, at[0], at[1], at[2], k->radius, k->height, part_of(k->follow, g_settings.appear_dist / 100.0f));
    return k;
}
// The player, 1.7 m tall and 0.3 m wide, touches the trigger: a cylinder, or a sphere (traffic: no height). As the physics
// says at the game's distance: 99.8 % of 102000 updates in three places, the rest its delay when a spawner has just come
static bool inside(const Known *k, const float *p, float f) {
    float x = p[0] - k->centre[0], y = p[1] - k->centre[1], z = p[2] - k->centre[2], r = k->radius * f + 0.3f, h = k->height * f / 2;
    float over = y > 0 ? y : y < -1.7f ? -y - 1.7f : 0;  // (from the body to the centre's height)
    if (k->height < 0.01f) return x * x + z * z + over * over <= r * r;
    return x * x + z * z <= r * r && over <= h + 0.1f;
}
static void spawner_update(Cpu *c) {
    float f = appear_factor();
    uint64_t s = c->x[0], ch = AT(uint64_t, g_modules[0].base + CHARACTERS + CS_CHOOSER);
    static atomic_bool used;  // (at the game's distance from the start: nothing at all)
    if (ch && s && (f != 1 || atomic_load_explicit(&used, memory_order_relaxed) || logging())) {
        atomic_store_explicit(&used, true, memory_order_relaxed);
        Known *k = known(c, s);
        float g = k ? part_of(k->follow, f) : 1;
        if (k && (g != 1 || k->ours)) {
            AT(uint8_t, s + S_INSIDE) = inside(k, &AT(float, ch + CH_PLAYER), g);
            k->ours = g != 1;
        }
    }
    g_spawner(c);
}

// ---- Loading ----
// The scenes with people, Pokémon and objects follow Appear, as what appears farther away must be loaded; the rest
// follows Loading (pop_in.py limits)
static bool any_of(const char *s, const char *const *w) {
    for (; *w; w++) if (strstr(s, *w)) return true;
    return false;
}
static float group_factor(const char *file, float appear, float load) {
    static const char *const own[] = {"random_pop", "royale", "medal", "trainer", "dim_battle", "ba_area", "ba_battle", NULL},
                      *const alive[] = {"pokemon", "npc", "item", "medal", "royale", "random_pop", "_mob", "spawn", "span",
                                        "sapwner", NULL};
    const char *n = strrchr(file, '/');
    n = n ? n + 1 : file;
    bool gim = strstr(n, "gimi") || strstr(n, "gimmi") || strstr(n, "gimmmi");  // (gim+i)
    float a = any_of(n, own) ? 1 : gim || strstr(n, "item_ball") ? (appear > 1.5f ? 1.5f : appear) : appear;
    for (const char *p = n; (p = strstr(p, "_a")); p++) {  // (_a<digits>_b<digits>_placement)
        const char *q = p + 2, *d = q;
        while (*q >= '0' && *q <= '9') q++;
        if (q == d || strncmp(q, "_b", 2)) continue;
        for (d = q += 2; *q >= '0' && *q <= '9'; q++) {}
        if (q != d && !strncmp(q, "_placement", 10)) a = 1;
    }
    if (!strcmp(n, "wild.trscn")) return 1;  // (which wild zones are there at all, from 340 m: the files leave it as it is too)
    return gim || any_of(n, alive) ? a : load > 2 ? 2 : load;  // (3x: only the buildings below)
}
static void group_update(Cpu *c) {
    float a = appear_factor(), l = load_factor();
    uint64_t g = c->x[0];
    float *load = &AT(float, g + G_LOAD), *unload = &AT(float, g + G_UNLOAD), was[2] = {*load, *unload}, f = 1;
    if ((a != 1 || l != 1 || logging()) && was[0] >= 40 && was[0] < 5000 && was[1] >= 40 && was[1] < 5000) {
        uint64_t scene = AT(uint64_t, g + G_SCENE);
        const char *file = scene ? AT(const char *, scene + SCENE_FILE) : NULL;
        if (file) f = group_factor(file, a, l);
        static _Atomic uint64_t said[1024];
        if (logging() && atomic_exchange(&said[(g >> 4) * 0x9e3779b97f4a7c15ull >> 54], g) != g)
            LOG("[distances] group %s: load %.2f, unload %.2f, factor %.3f\n", file ? file : "?", was[0], was[1],
                file ? group_factor(file, g_settings.appear_dist / 100.0f, g_settings.load_dist / 100.0f) : 1);
    }
    if (f == 1) { g_group(c); return; }
    *load = was[0] * f, *unload = was[1] * f;  // (one thread has the group at a time)
    g_group(c);
    *load = was[0], *unload = was[1];
}

// ---- Buildings ----
// Lumiose is 5 x 5 blocks of 200 m. A block's buildings and ground are loaded while the player is inside a box around its
// centre, 200 m to each side (out again at 205), so only four blocks are ever there; the others are one simple model
// each (t1_clod*), shown by the game for as long as the real one isn't. That is all the detail the buildings have: no
// simpler meshes of their own, nothing in the tables below, which is why no other distance reaches them.
static void blocks_update(Cpu *c) {
    float f = load_factor();
    uint64_t g = c->x[0], a = AT(uint64_t, g + B_AREAS), end = AT(uint64_t, g + B_END);
    // (one box to a block; the opening's own places, 400 m and more, stay as they are)
    float *in = &AT(float, a + A_IN), *out = &AT(float, a + A_OUT), *box = &AT(float, g + B_BOX), was[16];
    if ((f == 1 && !logging()) || end != a + AREA_SIZE || AT(uint32_t, a + A_SHAPE) != SHAPE_BOX || !(in[0] >= 100 && out[0] <= 250)) {
        g_blocks(c);
        return;
    }
    static _Atomic uint64_t said[256];
    if (logging() && atomic_exchange(&said[(g >> 4) * 0x9e3779b97f4a7c15ull >> 56], g) != g) {
        uint64_t scene = AT(uint64_t, g + G_SCENE);
        LOG("[distances] block %s: at %.0f %.0f, load %.2f, unload %.2f, factor %.3f\n", scene ? AT(const char *, scene + SCENE_FILE) : "?",
            AT(float, a + 0x10), AT(float, a + 0x18), in[0], out[0], f);
    }
    memcpy(was, in, 8 * sizeof *was), memcpy(was + 8, box, 8 * sizeof *was);
    for (int i = 0; i < 3; i++) {
        float middle = (box[i] + box[4 + i]) / 2, half = (box[4 + i] - box[i]) / 2 * f;
        in[i] *= f, out[i] *= f, box[i] = middle - half, box[4 + i] = middle + half;
    }
    g_blocks(c);  // (one thread has the group at a time)
    memcpy(in, was, 8 * sizeof *was), memcpy(box, was + 8, 8 * sizeof *was);
}

// ---- Draw ----
// How far away models keep their detail and are drawn at all. The game asks for both, model by model (0x108c9d0), in
// the tables of the world's scene parts: three distances at which a simpler model follows (two lookups: with and without
// the model's own group), and one past which it isn't drawn. The answers are places in those tables; ours are a copy with
// the distances times the factor. Models no table names keep the game's distance.
// The answer (n distances of `all`) for one from a table; no_answer: where the game keeps the one for unnamed models
static void scaled(Cpu *c, float *copy, int n, int all, uint64_t no_answer) {
    uint64_t from = c->x[0];
    float f = draw_factor();
    if (f == 1 || !from || from == AT(uint64_t, g_modules[0].base + no_answer)) return;
    if (n < all && AT(float, from + 4 * n) != 0) return;  // (the menus' scene, the only one with a second number: as it is)
    for (int i = 0; i < all; i++) {
        float d = AT(float, from + 4 * i);
        copy[i] = i < n && d > 0 && d < 100000 ? d * f : d;
    }
    c->x[0] = (uintptr_t)copy;
}
static _Thread_local float t_levels[3], t_culling[2];  // (the caller is done with one before it asks for the next)
static void levels_a(Cpu *c) { g_levels_a(c); scaled(c, t_levels, 3, 3, NO_LEVELS); }
static void levels_b(Cpu *c) { g_levels_b(c); scaled(c, t_levels, 3, 3, NO_LEVELS); }
static void culling(Cpu *c) { g_culling(c); scaled(c, t_culling, 1, 2, NO_CULLING); }

static const struct { uint32_t at, code[5]; } g_fn[6] = {
    {SPAWNER_UPDATE, {0xd10103ff, 0xa9017bfd, 0xf90013f5, 0xa9034ff4, 0x910043fd}},
    {GROUP_UPDATE, {0xd10703ff, 0x6d1523e9, 0xa9167bfd, 0xa9176ffc, 0xa91867fa}},
    {BLOCKS_UPDATE, {0xd10383ff, 0xa9087bfd, 0xa9096ffc, 0xa90a67fa, 0xa90b5ff8}},
    {LEVELS_A, {0xa9bf7bfd, 0x910003fd, 0xf9401800, 0x94000009, 0xb0017208}},
    {LEVELS_B, {0xa9bf7bfd, 0x910003fd, 0xf9401800, 0x9400000a, 0xb0017208}},
    {CULLING, {0xa9bf7bfd, 0x910003fd, 0xf9403800, 0x9400000a, 0xb0017208}}};
// This game is known, its code as expected: the files made for the distances stay out (runtime/services/fs.c)
bool distances_live(void) {
    extern bool effects_supported(void);
    if (g_live) return true;
    if (!effects_supported() || ENV("LARECOMP_DISTANCES_FILES")) return false;
    extern bool codehooks_entry_ok(uint64_t addr);
    for (int i = 0; i < 6; i++)
        if (memcmp((const void *)(uintptr_t)(g_modules[0].base + g_fn[i].at), g_fn[i].code, sizeof g_fn[i].code) || !codehooks_entry_ok(g_modules[0].base + g_fn[i].at)) return false;
    return true;
}
// The appear distance people are played with now (runtime/hle/characters.c)
int distances_appear(void) { return g_live ? g_settings.appear_dist : g_popin_appear; }

// Each frame (runtime/hle/widescreen.c, the present): hooked the first time it is needed, until the next boot
void distances_frame(void) {
    atomic_fetch_add_explicit(&g_now, 1, memory_order_relaxed);
    if (g_tried || (appear_factor() == 1 && load_factor() == 1 && draw_factor() == 1 && !logging()) || !distances_live()) return;
    g_tried = true;
    GuestFn to[6] = {spawner_update, group_update, blocks_update, levels_a, levels_b, culling},
            *body[6] = {&g_spawner, &g_group, &g_blocks, &g_levels_a, &g_levels_b, &g_culling};
    extern bool codehooks_entry_body(uint64_t addr, GuestFn to, GuestFn *body);
    bool ok = true;
    for (int i = 0; i < 6; i++) ok = ok && codehooks_entry_body(g_modules[0].base + g_fn[i].at, to[i], body[i]);
    g_live = ok;
    LOG("[distances] appear, loading and draw distance: %s\n", ok ? "at once" : "not hooked");
}
