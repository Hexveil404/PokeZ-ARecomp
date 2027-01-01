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
#include "../kernel.h"
#include "../settings.h"
#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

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

static GuestFn g_spawner, g_group, g_blocks, g_levels_a, g_levels_b, g_culling, g_pools, g_take;  // (their bodies: codehooks_entry)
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
    g_spawner = g_group = g_blocks = g_levels_a = g_levels_b = g_culling = g_pools = g_take = NULL, g_tried = g_live = false;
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

// ---- Memory for models ----
// All models (vertices, indices, skinned vertices, the culling's tables) lie in one pool of 245 MB, made at the game's start.
// At the canal by Wild Zone 20 126 MB of it are in use at the game's own distances, 245 with all three at 3x. A buffer that no
// longer fits gets a pool of its own from the game's general memory (0x74...), which the renderer's window onto the guest memory
// doesn't cover: models draw broken over the whole picture, or not at all, and the shadows take 30 ms and more (#499). So the
// pool gets 512 MB from the start, whatever the distances are then: they can be turned up while playing. A second pool, 36 MB
// that neither side caches, needs 42 MB at one place at 3x (23 to 28 at others): 96 MB. The third, for textures, keeps its
// 490 MB: 359 in use at most.
// Not where the renderer's window is just large enough for all three pools as they are (gmem_holds_pools): there a full one
// only gets one more (pool_take, below).
// The three sizes (models, textures, uncached) are the first words of the settings the function gets.
// LARECOMP_MODEL_MEMORY=<MB>: another size for models, 0: the game's own sizes (tests: a small one makes it overflow).
enum { POOLS_MAKE = 0x18a1590, MODEL_MEMORY = 245 << 20, MODEL_MEMORY_MB = 512, UNCACHED_MEMORY = 36 << 20, UNCACHED_MEMORY_MB = 96 };
static const uint32_t g_pools_code[5] = {0xd10143ff, 0xa9027bfd, 0xa90357f6, 0xa9044ff4, 0x910083fd};
static uint64_t model_memory(void) {
    const char *e = ENV("LARECOMP_MODEL_MEMORY");
    long mb = e ? atol(e) : MODEL_MEMORY_MB;
    return mb > 0 && mb <= 1024 ? (uint64_t)mb << 20 : 0;
}
#ifndef __APPLE__
extern bool gmem_holds_pools(void);  // (runtime/nvn/vulkan/exec.c)
#else
static bool gmem_holds_pools(void) { return false; }
#endif
static void pools_make(Cpu *c) {
    uint64_t *size = &AT(uint64_t, c->x[1]), want = model_memory();
    if (size[0] != MODEL_MEMORY || size[2] != UNCACHED_MEMORY || !want || gmem_holds_pools()) { g_pools(c); return; }
    LOG("[distances] memory for models: %llu MB instead of %d, uncached: %d instead of %d\n", (unsigned long long)(want >> 20),
        MODEL_MEMORY >> 20, UNCACHED_MEMORY_MB, UNCACHED_MEMORY >> 20);
    size[0] = want, size[2] = (uint64_t)UNCACHED_MEMORY_MB << 20;
    g_pools(c);
    size[0] = MODEL_MEMORY, size[2] = UNCACHED_MEMORY;
}
// A pool can still run full. The game then makes a small pool for every buffer that no longer fits, 9000 of them at the canal
// with 190 MB for models, nearly all in memory shaders can't reach (0x74...): characters' skinned vertices, written by the
// GPU, never arrived there, and what drew them read whatever lay in that memory - the flat walls. So such a buffer goes
// into one more pool like the full one, made when the first one needs it. It comes from the same general memory: a piece
// that big lies where the three pools do. Models and the uncached pool only: textures are read by the CPU, wherever they are.
// Without room for one more: the game's small pool, as before (the renderer copes: runtime/nvn/vulkan/exec.c xw_prepare).
enum { POOL_TAKE = 0x18b05b0, POOL_GIVE = 0x18b0260, POOL_MAKE = 0x18a1c80, GRAPHICS = 0x3eca320, G_MEMORY = 8, G_POOLS = 0x10,
       V_GET = 0x10, V_FREE = 0x18, V_TAKE = 0x28, P_DEVICE = 0x218, P_STORAGE = 0xf8, P_OWN_STORAGE = 0x58, V_DESTROY = 0x10, MORE_MAX = 16, MORE_MB = 64 };
static const uint32_t g_take_code[5] = {0xd101c3ff, 0xa9037bfd, 0xa9045ff8, 0xa90557f6, 0xa9064ff4};
typedef struct { uint64_t block, pool; int64_t at; uint64_t size; } Taken;  // (at < 0: no room)
static struct { uint64_t pool[MORE_MAX]; _Atomic int n; uint32_t retry; } g_more[2];  // (models, uncached; kept until the next boot)
// (one thread makes a pool at a time. Not a mutex: a restart takes the thread out of the game's code in between, and nobody
// would give it back. The others leave from here then)
static _Atomic bool g_making;
RT_ON_RESET(pools_reset) { memset(g_more, 0, sizeof g_more), atomic_store(&g_making, false); }
static bool in_games_memory(uint64_t a) {  // (the big region the renderer's window lies in)
    uint64_t at = 0, size = kernel_phys_largest(&at);
    return a - at < size;
}
static bool more_take(Cpu *c, int kind, int from, uint64_t size, uint64_t align, Taken *t) {
    for (int i = from, n = atomic_load(&g_more[kind].n); i < n; i++) {
        uint64_t pool = g_more[kind].pool[i];
        c->x[8] = (uintptr_t)t, c->x[0] = pool, c->x[1] = size, c->x[2] = align;
        guest_call(c, AT(uint64_t, AT(uint64_t, pool) + V_TAKE));
        if (t->at >= 0) return true;
    }
    return false;
}
// One more pool with the full one's device and flags, of 64 MB or what there is room for
static bool more_make(Cpu *c, int kind, uint64_t graphics, uint64_t full, uint64_t need) {
    int n = atomic_load(&g_more[kind].n);
    if (2 * need > (uint64_t)MORE_MB << 20) return false;  // (a pool of its own is a big piece then, too)
    if (n == MORE_MAX || (g_more[kind].retry && (int32_t)(atomic_load(&g_now) - g_more[kind].retry) < 0)) return false;
    uint64_t from = AT(uint64_t, graphics + G_MEMORY);
    for (uint64_t size = (uint64_t)MORE_MB << 20; size >= 8 << 20 && size >= 2 * need; size /= 2) {
        // (asked for first: the game stops when a pool gets no memory)
        c->x[0] = from, c->x[1] = size, c->x[2] = 0x1000;
        guest_call(c, AT(uint64_t, AT(uint64_t, from) + V_GET));
        uint64_t piece = c->x[0];
        if (!piece) continue;
        c->x[0] = from, c->x[1] = piece, c->x[2] = size, c->x[3] = 0x1000;
        guest_call(c, AT(uint64_t, AT(uint64_t, from) + V_FREE));
        if (!in_games_memory(piece)) continue;
        // (the pool's own piece can still come from elsewhere: kept while two more are tried, then given back)
        uint64_t pool = 0, astray[3], at = 0;
        int k = 0;
        for (; k < 3; k++) {
            c->x[8] = (uintptr_t)&pool, c->x[0] = from, c->x[1] = (uintptr_t)&from, c->x[2] = (uintptr_t)&size, c->x[3] = full + P_DEVICE;
            guest_call(c, g_modules[0].base + POOL_MAKE);
            if (in_games_memory(at = AT(uint64_t, pool + P_STORAGE))) break;
            astray[k] = pool;
        }
        bool ok = k < 3;
        while (k) c->x[0] = astray[--k], guest_call(c, AT(uint64_t, AT(uint64_t, astray[k]) + V_DESTROY));
        if (!ok) break;
        LOG("[distances] the pool for %s is full: %llu MB more at %llx\n", kind ? "uncached data" : "models", (unsigned long long)(size >> 20), (unsigned long long)at);
        g_more[kind].pool[n] = pool;
        atomic_store(&g_more[kind].n, n + 1);
        return true;
    }
    LOG("[distances] the pool for %s is full, and there is no room for one more\n", kind ? "uncached data" : "models");
    g_more[kind].retry = (atomic_load(&g_now) + 1800) | 1;
    return false;
}
// Memory for a buffer: its place (x8) in pool x1 of the pools x0, for x2 bytes at a multiple of x3
static void pool_take(Cpu *c) {
    uint64_t pools = c->x[0], size = c->x[2], align = c->x[3];
    uint32_t kind = (uint32_t)c->x[1];
    Taken *out = &AT(Taken, c->x[8]);
    g_take(c);
    if (kind > 1 || !out->pool || out->pool == AT(uint64_t, pools + 8 * kind) || in_games_memory(AT(uint64_t, out->pool + P_OWN_STORAGE))) return;
    uint64_t graphics = AT(uint64_t, AT(uint64_t, g_modules[0].base + GRAPHICS));
    if (pools != AT(uint64_t, graphics + G_POOLS)) return;  // (somebody's own pools)
    Taken t = {0, 0, -1, 0}, own = *out;
    int n = atomic_load(&g_more[kind].n);
    bool ok = more_take(c, kind, 0, size, align, &t);
    if (!ok) {
        while (atomic_exchange(&g_making, true)) rt_unwind_point(), usleep(100);
        ok = more_take(c, kind, n, size, align, &t) || (more_make(c, kind, graphics, AT(uint64_t, pools + 8 * kind), size + align) &&
                                                       more_take(c, kind, atomic_load(&g_more[kind].n) - 1, size, align, &t));
        atomic_store(&g_making, false);
    }
    if (!ok) return;
    *out = t;
    c->x[0] = (uintptr_t)&own;  // (the small pool goes)
    guest_call(c, g_modules[0].base + POOL_GIVE);
}
// ---- Entries for model data ----
// What the game keeps per frame for a part of a model (its place, its material: written by the CPU, two or three copies in
// turn) has a number: its entry in a list that says which copies are to be written again. The list has 32768, and the game
// stops (abort) when they run out. At the game's own distances about 11000 are in use on a street in Lumiose, with Loading at
// 3x up to 29800, and mods that bring more Pokémon need the rest (#594). A number has 16 bits where the free ones are kept, 18
// where it is packed into an address (0xe77d3c, 0x1805030) and 32 everywhere else, so the list gets 65536: two arrays twice as
// long (96 KB more), before the first one is taken.
// Two tests in the game still go by 32768. Taking one looks at how many are in use: that count starts over from 0 long before
// (entry_take), the real one is ours. Giving one back leaves larger numbers out: done here instead (entry_give).
// LARECOMP_MODEL_ENTRIES=0: the game's own list (tests).
enum { O_ENTRY = 0x2c, O_OWNER = 0x80, OWNER_ENTRIES = 0x148 };  // (entry + 1, 0: none; whose list it is)
enum { E_LOCK = 2, E_WAITING = 3, E_NEXT = 8, E_HEAD = 0x28, E_COUNT = 0x30, E_MASKS = 0x38, E_SIZE = 0x48 };  // (an array: where, whose memory, size, alignment. E_SIZE: the masks' size, one byte an entry)
enum { E_UNLOCKED = 0x5f, E_WAIT = 0x3160670, E_WAKE = 0x3160680 };
enum { ENTRIES_GAME = 0x8000, ENTRIES = 0x10000, E_START_OVER = 0x4000, E_SPARE = 256 };
static const struct { uint32_t at, code[5]; } g_entry_fn[5] = {  // (the destructor of what has an entry, and the four functions that take one)
    {0x1811cfc, {0xb0011fc8, 0x91140108, 0x91004109, 0x91014108, 0xf9000009}},
    {0x1812100, {0xa9bc7bfd, 0xa9015ff8, 0xa90257f6, 0xa9034ff4, 0x910003fd}},
    {0x1811e80, {0xd10303ff, 0xa9067bfd, 0xa9076ffc, 0xa90867fa, 0xa9095ff8}},
    {0x18122b0, {0xd10303ff, 0xa9067bfd, 0xa9076ffc, 0xa90867fa, 0xa9095ff8}},
    {0x44e390, {0xd10303ff, 0xa9067bfd, 0xa9076ffc, 0xa90867fa, 0xa9095ff8}}};
static GuestFn g_entry[5];
static atomic_bool g_entries_ready;   // (all five hooked)
static _Atomic uint64_t g_entries;    // (the longer list, for the log)
static _Atomic int64_t g_entries_in;  // (in use without those the game's count still has; written with the list locked)
static int g_entries_said;
RT_ON_RESET(entries_reset) {
    memset(g_entry, 0, sizeof g_entry), g_entries_said = 0;
    atomic_store(&g_entries_ready, false), atomic_store(&g_entries, 0), atomic_store(&g_entries_in, 0);
}
// What a call in between must leave as it was for the game's function (not the whole Cpu: the thread's own part is the system's)
typedef struct { uint64_t x[31], nzcv; __uint128_t v[32]; } Regs;
static void regs_keep(const Cpu *c, Regs *r) { memcpy(r->x, c->x, sizeof r->x), r->nzcv = c->nzcv, memcpy(r->v, c->v, sizeof r->v); }
static void regs_back(Cpu *c, const Regs *r) { memcpy(c->x, r->x, sizeof r->x), c->nzcv = r->nzcv, memcpy(c->v, r->v, sizeof r->v); }
// The list's lock, as the game takes it: a byte with the thread's number, and how many wait
static void entries_lock(Cpu *c, uint64_t e) {
    uint8_t *at = &AT(uint8_t, e + E_LOCK), me = c->tpidr >> 13 & 0x7f, is = E_UNLOCKED;
    if (__atomic_compare_exchange_n(at, &is, me, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) return;
    Regs was;
    regs_keep(c, &was);
    __atomic_fetch_add(&AT(uint8_t, e + E_WAITING), 1, __ATOMIC_SEQ_CST);
    while (is = E_UNLOCKED, !__atomic_compare_exchange_n(at, &is, me, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
        c->x[0] = e, guest_call(c, g_modules[0].base + E_WAIT);
    __atomic_fetch_sub(&AT(uint8_t, e + E_WAITING), 1, __ATOMIC_SEQ_CST);
    regs_back(c, &was);
}
static void entries_unlock(Cpu *c, uint64_t e) {
    __atomic_store_n(&AT(uint8_t, e + E_LOCK), E_UNLOCKED, __ATOMIC_SEQ_CST);
    if (!__atomic_load_n(&AT(uint8_t, e + E_WAITING), __ATOMIC_SEQ_CST)) return;
    Regs was;
    regs_keep(c, &was);
    c->x[0] = e, guest_call(c, g_modules[0].base + E_WAKE);
    regs_back(c, &was);
}
static uint64_t entries_count(uint64_t e) { return __atomic_load_n(&AT(uint64_t, e + E_COUNT), __ATOMIC_RELAXED); }
// (ours first: entry_room moves the game's count into it, count first. In between it is too few for a moment, never too many)
static int64_t entries_used(uint64_t e) { int64_t in = atomic_load(&g_entries_in); return in + (int64_t)entries_count(e); }
static void entries_free(Cpu *c, uint64_t from, uint64_t array, uint64_t size, uint64_t align) {
    c->x[0] = from, c->x[1] = array, c->x[2] = size, c->x[3] = align;
    guest_call(c, AT(uint64_t, AT(uint64_t, from) + V_FREE));
}
static uint64_t entries_array(Cpu *c, uint64_t from, uint64_t size, uint64_t align) {
    c->x[0] = from, c->x[1] = size, c->x[2] = align;
    guest_call(c, AT(uint64_t, AT(uint64_t, from) + V_GET));
    return c->x[0];
}
static uint64_t entries_size(uint64_t e) { return __atomic_load_n(&AT(uint64_t, e + E_SIZE), __ATOMIC_ACQUIRE); }
// Before the very first one is taken, while nothing points into the two arrays yet: longer ones instead
static bool entries_new(uint64_t e) {
    const uint64_t *next = &AT(uint64_t, e + E_NEXT), *masks = &AT(uint64_t, e + E_MASKS);
    return entries_size(e) == ENTRIES_GAME && !entries_count(e) && !AT(uint16_t, e + E_HEAD) && next[0] && next[1] &&
           next[2] == 2 * ENTRIES_GAME && next[3] == 2 && masks[0] && masks[1] && masks[3] == 1;
}
static void entries_grow(Cpu *c, uint64_t e) {
    Regs was;
    regs_keep(c, &was);
    uint64_t *next = &AT(uint64_t, e + E_NEXT), *masks = &AT(uint64_t, e + E_MASKS), of_next = next[1], of_masks = masks[1];
    uint64_t n = entries_array(c, of_next, 2 * ENTRIES, 2), m = entries_array(c, of_masks, ENTRIES, 1), size = ENTRIES;
    if (n && m) {
        for (int i = 0; i < ENTRIES; i++) AT(uint16_t, n + 2 * i) = (uint16_t)(i + 1);
        memset(&AT(uint8_t, m), 0, ENTRIES);
        entries_lock(c, e);
        if (entries_new(e)) {  // (else another thread was faster)
            uint64_t n0 = next[0], m0 = masks[0];
            next[0] = n, next[2] = 2 * ENTRIES, masks[0] = m;
            atomic_store(&g_entries_in, 0), atomic_store(&g_entries, e);
            __atomic_store_n(&AT(uint64_t, e + E_SIZE), ENTRIES, __ATOMIC_RELEASE);
            n = n0, m = m0, size = ENTRIES_GAME;
        }
        entries_unlock(c, e);
    }
    if (n) entries_free(c, of_next, n, 2 * size, 2);
    if (m) entries_free(c, of_masks, m, size, 1);
    regs_back(c, &was);
    LOG("[distances] entries for model data: %d\n", (int)entries_size(e));
}
// Before one is taken: the game's count only goes up (entry_give takes nothing off it) and starts over here, so that it stays
// under 32768 whatever other threads take between this and the game's test.
static void entry_room(Cpu *c) {
    uint64_t e = AT(uint64_t, AT(uint64_t, c->x[0] + O_OWNER) + OWNER_ENTRIES);
    if (atomic_load(&g_entries_ready) && entries_new(e)) entries_grow(c, e);
    if (entries_size(e) != ENTRIES) return;
    if (entries_count(e) < E_START_OVER && entries_used(e) < ENTRIES - E_SPARE) return;
    entries_lock(c, e);
    uint64_t had = entries_count(e);
    int64_t in = atomic_load(&g_entries_in) + (int64_t)(had % ENTRIES_GAME);  // (ENTRIES_GAME: full, below)
    bool full = in >= ENTRIES - E_SPARE;  // (the game stops at its own test then, as it always did)
    __atomic_store_n(&AT(uint64_t, e + E_COUNT), full ? ENTRIES_GAME : 0, __ATOMIC_SEQ_CST);
    atomic_store(&g_entries_in, in);  // (in this order: entries_used)
    entries_unlock(c, e);
    if (full && had < ENTRIES_GAME) LOG("[distances] model data: the list of %d entries is full\n", ENTRIES);
}
static void entry_take1(Cpu *c) { entry_room(c); g_entry[1](c); }
static void entry_take2(Cpu *c) { entry_room(c); g_entry[2](c); }
static void entry_take3(Cpu *c) { entry_room(c); g_entry[3](c); }
static void entry_take4(Cpu *c) { entry_room(c); g_entry[4](c); }
static void entry_give(Cpu *c) {
    uint64_t o = c->x[0], e = 0;
    uint32_t n = AT(uint32_t, o + O_ENTRY);
    if (n && n <= ENTRIES) e = AT(uint64_t, AT(uint64_t, o + O_OWNER) + OWNER_ENTRIES);
    if (e && entries_size(e) == ENTRIES) {
        entries_lock(c, e);
        AT(uint16_t, AT(uint64_t, e + E_NEXT) + 2 * (n - 1)) = AT(uint16_t, e + E_HEAD);
        AT(uint16_t, e + E_HEAD) = (uint16_t)(n - 1);
        atomic_fetch_sub(&g_entries_in, 1);
        entries_unlock(c, e);
        AT(uint32_t, o + O_ENTRY) = 0;  // (the game's own part of it is done)
    }
    g_entry[0](c);
}
static void entries_boot(void) {
    extern bool codehooks_entry_ok(uint64_t addr), codehooks_entry_body(uint64_t addr, GuestFn to, GuestFn *body);
    static const GuestFn to[5] = {entry_give, entry_take1, entry_take2, entry_take3, entry_take4};
    const char *off = ENV("LARECOMP_MODEL_ENTRIES");
    uint64_t base = g_modules[0].base;
    bool ok = !(off && *off == '0');
    for (int i = 0; i < 5 && ok; i++)
        ok = !memcmp((const void *)(uintptr_t)(base + g_entry_fn[i].at), g_entry_fn[i].code, sizeof g_entry_fn[i].code) && codehooks_entry_ok(base + g_entry_fn[i].at);
    for (int i = 0; i < 5 && ok; i++) ok = codehooks_entry_body(base + g_entry_fn[i].at, to[i], &g_entry[i]);
    atomic_store(&g_entries_ready, ok);
    if (!ok) LOG("[distances] entries for model data: the game's own %d\n", ENTRIES_GAME);
}
// For a player's log: each 4096 more than ever before, from 28672 on
static void entries_log(void) {
    uint64_t e = atomic_load_explicit(&g_entries, memory_order_acquire);
    int n = e ? (int)entries_used(e) : 0;
    if (n / 4096 <= g_entries_said || n < 28672 || n > ENTRIES) return;
    LOG("[distances] model data: %d of %d entries in use\n", n, ENTRIES);
    g_entries_said = n / 4096;
}

// At the graphics device's start (runtime/nvn/objects.c), before the game makes its pools: once a boot
void distances_boot(void) {
    extern bool effects_supported(void), codehooks_entry_body(uint64_t addr, GuestFn to, GuestFn *body);
    if (g_take || !effects_supported()) return;
    uint64_t make = g_modules[0].base + POOLS_MAKE, take = g_modules[0].base + POOL_TAKE;
    if (memcmp((const void *)(uintptr_t)make, g_pools_code, sizeof g_pools_code) || memcmp((const void *)(uintptr_t)take, g_take_code, sizeof g_take_code)) return;
    if (model_memory() && !codehooks_entry_body(make, pools_make, &g_pools)) LOG("[distances] memory for models: not hooked\n");
    if (!codehooks_entry_body(take, pool_take, &g_take)) LOG("[distances] a full pool: not hooked\n");
    entries_boot();
}

// Each frame (runtime/hle/widescreen.c, the present): hooked the first time it is needed, until the next boot
void distances_frame(void) {
    atomic_fetch_add_explicit(&g_now, 1, memory_order_relaxed);
    entries_log();
    static int said[3] = {100, 100, 100};  // (for a player's log)
    int now[3] = {g_settings.appear_dist, g_settings.load_dist, g_settings.draw_dist};
    if (memcmp(said, now, sizeof said)) LOG("[distances] appear %d %%, loading %d %%, draw %d %%\n", now[0], now[1], now[2]), memcpy(said, now, sizeof said);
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
