// The button icons inside message text follow the prompts' set while playing (#343).
//
// Pokémon Z-A draws the icons inside its message text ("press (R) on the main menu") as glyphs of two icon fonts of
// its own, or_font and or_font_eng. The prompt sets relabel them (tools/za/prompt_textures.py): romfs.patch for the
// set chosen at boot, and since #343 every set's fonts on their own too, textures/prompts/<set>/fonts/<name>.ttf, each
// named inside <name>_<set>. The game renders glyphs with the SDK's font engine (nn::fontll::ScalableFontEngine, in the
// SDK module: its calls reach us by name) into a glyph cache texture of nn::font::TextureCache (compiled into the game).
//   - LoadFont: when the game loads one of the icon fonts into an engine, every set's version is loaded into that
//     engine next to it.
//   - SetFont: an icon font asked for by name is the live set's version instead (runtime/hle/pl.c
//     pl_prompt_set_now, published by runtime/nvn/vulkan/textures.c prompts_switch).
//   - When the set changes, the glyphs already in the cache are of the old one: the game is asked to start its font
//     caches again, as it does itself. Its per-frame UI update (2.0.2: around f_70012833xx) first reads each font cache
//     owner's "start again" flag (owner.flag, f_7001b40460: the u32 at owner+0x301c4) and, set, empties every cache
//     and lays its text out again (f_70012872c0: owner.Reset -> TextureCache::ResetTextureCache, and the text's own
//     glyph references); then it calls owner.Update(owner) for each (f_7001b4041c). With a switch armed, the
//     function-entry hook (runtime/fnprof.c, FN_ENTER) sets the flag at each owner.Update's entry - the next frame
//     restarts the caches - and marks the engines' current font unknown (the cache asks SetFont again). owner.Update
//     is found by its bytes (FN_SIG below: one match on 2.0.2). Not found (another game build): the text icons stay
//     the boot set's, said once.
// LARECOMP_ICON_FONT_SWAP=0: off (the boot set's fonts only, as before).
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"

uint64_t loader_find_symbol(const char *name);
void guest_call(Cpu *c, uint64_t addr);  // (the SDK's own functions, called from the wrappers)

#define SYM_LOAD "_ZN2nn6fontll18ScalableFontEngine8LoadFontEPcPKvjj"
#define SYM_SET "_ZN2nn6fontll18ScalableFontEngine7SetFontEPc"
#define SYM_INIT "_ZN2nn6fontll18ScalableFontEngine10InitializeEPvj"
#define SYM_FINI "_ZN2nn6fontll18ScalableFontEngine8FinalizeEv"

static const char *const k_sets[] = {"keyboard", "xbox", "steamdeck", "playstation", "nintendo", "switch"};
#define NSETS 6
#define NAME_MAX_ 0x32  // (the game's name buffers: 50 bytes)

// One icon font in one engine: the game's name for it, and each set's version's name (a guest buffer; 0 = not loaded)
typedef struct { uint64_t engine; char name[NAME_MAX_]; uint64_t alt[NSETS]; } IconFont;
static IconFont g_fonts[64];
static int g_nfonts;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic int g_live = -1;  // index in k_sets of the live set (-1: not said yet - the boot set)

static int on(void) {
    static int v = -1;
    if (v < 0) { const char *e = getenv("LARECOMP_ICON_FONT_SWAP"); v = !e || atoi(e) != 0; }
    return v;
}
static int set_index(const char *set) {
    for (int i = 0; set && i < NSETS; i++)
        if (!strcmp(set, k_sets[i])) return i;
    return -1;
}

static uint64_t orig(const char *name, uint64_t *cache) {
    if (!*cache) *cache = loader_find_symbol(name);
    if (!*cache) FATAL("fontswap: no SDK implementation of %s\n", name);
    return *cache;
}
#define CALL(sym)                                    \
    do {                                             \
        static uint64_t a_;                          \
        uint64_t lr_ = c->x[30];                     \
        guest_call(c, orig(sym, &a_));               \
        c->x[30] = lr_;                              \
    } while (0)

static uint8_t *read_file(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *d = n > 0 ? malloc((size_t)n) : NULL;
    if (d && fread(d, 1, (size_t)n, f) != (size_t)n) { free(d); d = NULL; }
    fclose(f);
    *len = d ? (size_t)n : 0;
    return d;
}

static bool is_icon_font(const char *name) { return !strcmp(name, "or_font") || !strcmp(name, "or_font_eng"); }

// nn::fontll::ScalableFontEngine::LoadFont(char *name_out, const void *data, u32 index, u32 name_len): the font's own
// name comes back in name_out. An icon font: the sets' versions loaded into the same engine after it.
HLE_FUNC(SYM_LOAD, fontswap_load) {
    uint64_t engine = c->x[0], name_out = c->x[1], len = c->x[4];
    CALL(SYM_LOAD);
    if (!on() || !name_out) return;
    char name[NAME_MAX_];
    snprintf(name, sizeof name, "%.*s", (int)(len && len < sizeof name ? len : sizeof name - 1), (const char *)(uintptr_t)name_out);
    if (!is_icon_font(name)) return;
    // (the game loads its fonts into an engine more than once: the sets' versions are there from the first time - a
    // second load of one comes back renamed "A <name>" by the engine, and was another copy in its memory)
    pthread_mutex_lock(&g_lock);
    bool have = false;
    for (int i = 0; i < g_nfonts && !have; i++) have = g_fonts[i].engine == engine && !strcmp(g_fonts[i].name, name);
    pthread_mutex_unlock(&g_lock);
    if (have) return;
    uint64_t ret = c->x[0];
    uint64_t save[8];
    memcpy(save, c->x, sizeof save);
    IconFont f = {.engine = engine};
    snprintf(f.name, sizeof f.name, "%s", name);
    int loaded = 0;
    for (int s = 0; s < NSETS; s++) {
        char path[160];
        snprintf(path, sizeof path, "textures/prompts/%s/fonts/%s.ttf", k_sets[s], name);
        size_t n;
        uint8_t *d = read_file(path, &n);
        if (!d) continue;
        uint8_t *g = hle_alloc(n + 16), *nb = hle_alloc(NAME_MAX_ + 2);
        memcpy(g, d, n);
        free(d);
        c->x[0] = engine, c->x[1] = (uint64_t)(uintptr_t)nb, c->x[2] = (uint64_t)(uintptr_t)g, c->x[3] = 0, c->x[4] = NAME_MAX_;
        CALL(SYM_LOAD);
        char want[NAME_MAX_];
        snprintf(want, sizeof want, "%s_%s", name, k_sets[s]);
        if (strcmp((const char *)nb, want)) {
            LOG("[fontswap] %s: loaded as \"%.*s\", not \"%s\" (result %#llx): left out\n", path, NAME_MAX_, (const char *)nb, want,
                (unsigned long long)c->x[0]);
            continue;
        }
        f.alt[s] = (uint64_t)(uintptr_t)nb;
        loaded++;
    }
    memcpy(c->x, save, sizeof save);
    c->x[0] = ret;
    pthread_mutex_lock(&g_lock);
    if (g_nfonts < (int)(sizeof g_fonts / sizeof *g_fonts)) g_fonts[g_nfonts++] = f;
    pthread_mutex_unlock(&g_lock);
    static int told;
    if (told++ < 8)
        LOG("[fontswap] engine %llx: %s, %d set version(s) loaded next to it\n", (unsigned long long)engine, name, loaded);
}

// An engine started again or finished: its fonts (and the sets' versions) are gone
static void forget_engine(uint64_t engine) {
    pthread_mutex_lock(&g_lock);
    int k = 0;
    for (int i = 0; i < g_nfonts; i++)
        if (g_fonts[i].engine != engine) g_fonts[k++] = g_fonts[i];
    g_nfonts = k;
    pthread_mutex_unlock(&g_lock);
}
void textsharp_engine_gone(uint64_t engine);  // (textsharp.c: its cache's sharp letters)
HLE_FUNC(SYM_INIT, fontswap_init) {
    forget_engine(c->x[0]);
    textsharp_engine_gone(c->x[0]);
    CALL(SYM_INIT);
}
HLE_FUNC(SYM_FINI, fontswap_fini) {
    forget_engine(c->x[0]);
    textsharp_engine_gone(c->x[0]);
    CALL(SYM_FINI);
}

// nn::fontll::ScalableFontEngine::SetFont(char *name): an icon font is the live set's version
HLE_FUNC(SYM_SET, fontswap_set) {
    if (on() && c->x[1]) {
        int live = g_live;
        if (live < 0) {
            extern const char *pl_prompt_set(void);
            live = set_index(pl_prompt_set());
        }
        const char *name = (const char *)(uintptr_t)c->x[1];
        if (live >= 0 && is_icon_font(name)) {
            pthread_mutex_lock(&g_lock);
            for (int i = 0; i < g_nfonts; i++)
                if (g_fonts[i].engine == c->x[0] && !strcmp(g_fonts[i].name, name) && g_fonts[i].alt[live]) {
                    c->x[1] = g_fonts[i].alt[live];
                    break;
                }
            pthread_mutex_unlock(&g_lock);
        }
    }
    CALL(SYM_SET);
}

// ---- the caches emptied when the set changes
// owner.Update, owner.flag, owner.Reset as on 2.0.2 (f_7001b4041c..f_7001b40488), branch targets masked: the offsets
// below are in these instructions
static const uint32_t FN_SIG[] = {
    0x9140c008u, 0x91132108u, 0x39400109u, 0x340001a9u, 0xa9be7bfdu, 0xf9000bf3u, 0x910003fdu, 0x3900011fu,
    0x9140b808u, 0x9117e113u, 0xaa1303e0u, 0x94000000u, 0xaa1303e0u, 0xf9400bf3u, 0xa8c27bfdu, 0x14000000u,
    0xd65f03c0u, 0x9140c008u, 0x91071109u, 0xb9400128u, 0x34000048u, 0xb900013fu, 0x7100011fu, 0x1a9f07e0u,
    0xd65f03c0u, 0x9140b808u, 0x9117e100u, 0x14000000u};
#define SIG_N (sizeof FN_SIG / sizeof *FN_SIG)
#define TC_IN_OWNER 0x2e5f8    // the TextureCache in its owner (add #0x2e, lsl #12; add #0x5f8)
#define OWNER_RESTART 0x301c4  // owner.flag's u32 (add #0x30, lsl #12; add #0x1c4)
#define TC_FACE 0x1ba8         // its engine's current font (-1: none), then the other engines' (8 x s32)
static uint64_t g_update;  // owner.Update (0: not looked for; 1: not found)

static void find_owner_fns(void) {
    if (g_update) return;
    g_update = 1;
    const Module *m = &g_modules[0];
    const uint32_t *w = (const uint32_t *)(uintptr_t)(m->base + m->text_off);
    uint64_t n = m->text_size / 4, hits = 0, at = 0;
    for (uint64_t i = 0; i + SIG_N <= n; i++) {
        if (w[i] != FN_SIG[0]) continue;
        uint64_t k = 1;
        for (; k < SIG_N; k++) {
            uint32_t mask = (FN_SIG[k] & 0x7C000000u) == 0x14000000u && !(FN_SIG[k] & 0x03FFFFFFu) ? 0xFC000000u : 0xFFFFFFFFu;
            if ((w[i + k] & mask) != FN_SIG[k]) break;
        }
        if (k == SIG_N) hits++, at = m->base + m->text_off + i * 4;
    }
    if (hits == 1) {
        g_update = at;
        LOG("[fontswap] the font caches' update at %llx\n", (unsigned long long)g_update);
    } else
        LOG("[fontswap] the font caches' update not found (%llu matches): the icons in message text stay as at the start\n",
            (unsigned long long)hits);
}

// Armed (fontswap_set_live): every owner.Update entered in the next frames asks for its caches' restart, once per switch
static _Atomic int g_armed;
static _Atomic unsigned g_gen;
static uint64_t g_done[16];
static unsigned g_done_gen[16];
static int g_ndone;
static uint64_t g_armed_frame;

void fontswap_fn_entry(uint64_t a, uint64_t x0) {
    if (a != g_update || g_update < 2) return;
    unsigned gen = g_gen;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < g_ndone; i++)
        if (g_done[i] == x0 && g_done_gen[i] == gen) { pthread_mutex_unlock(&g_lock); return; }
    int slot = g_ndone < 16 ? g_ndone++ : 0;
    for (int i = 0; i < g_ndone; i++) if (g_done[i] == x0) slot = i;
    g_done[slot] = x0, g_done_gen[slot] = gen;
    pthread_mutex_unlock(&g_lock);
    // The owner's "start the caches again" flag (owner.flag, read and cleared by the UI's frame update before the
    // owners update): next frame the game empties every font cache and lays its text out again itself. (Emptying the
    // cache alone - owner.Reset - left the text already laid out pointing at glyphs that weren't there any more: the
    // menu's words came out as scraps of other letters.)
    *(volatile uint32_t *)(uintptr_t)(x0 + OWNER_RESTART) = 1;
    int32_t *face = (int32_t *)(uintptr_t)(x0 + TC_IN_OWNER + TC_FACE);
    for (int i = 0; i < 9; i++) face[i] = -1;  // (the next glyph asks SetFont again: the live set's font)
    LOG("[fontswap] font cache %llx: started again for the new set\n", (unsigned long long)(x0 + TC_IN_OWNER));
}

// The prompts' set now (runtime/nvn/vulkan/textures.c prompts_switch, between frames): SetFont picks its fonts from
// now on, and the caches are emptied over the next frames (the hook stays on two frames: every owner updates each
// frame).
void fontswap_set_live(const char *set) {
    if (!on()) return;
    int s = set_index(set);
    int was = atomic_exchange(&g_live, s);
    if (was == s || !g_nfonts) return;
    find_owner_fns();
    if (g_update < 2) return;
    extern uint64_t renderer_present_count(void);
    g_gen++;
    g_armed_frame = renderer_present_count();
    if (!g_armed) {
        g_armed = 1;
        if (!g_fnprof) g_fnprof = 2;  // (runtime/fnprof.c: only fontswap_fn_entry while 2)
    }
    LOG("[fontswap] icons in message text: %s\n", set ? set : "the game's own");
}
// Each frame (prompts_switch): the hook off again two frames after the switch
void fontswap_frame(void) {
    if (!g_armed) return;
    extern uint64_t renderer_present_count(void);
    if (renderer_present_count() < g_armed_frame + 3) return;
    g_armed = 0;
    if (g_fnprof == 2) g_fnprof = 0;
}
bool fontswap_armed(void) { return g_armed; }

RT_ON_RESET(fontswap_reset) {  // (the engines and their fonts were in guest memory: gone with the game)
    g_nfonts = 0, g_ndone = 0, g_live = -1, g_armed = 0;
    if (g_fnprof == 2) g_fnprof = 0;
}
