// Pokémon Z-A 2.0.2, F1 > Bloom, Menu & cutscene blur: the game's own switches for bloom and depth of field, turned off on
// their way into the passes that make them. Depth of field is on in the few frames of which the main menu keeps one as its
// background, and in some cutscenes (their light settings, .trlgt, have a DofEnable of 1 to 3). Not seen in normal play.
// Its passes take each camera's post-processing settings from one list (EFFECT_VIEWS: 0x240
// bytes a camera), the named ones through one lookup (EFFECT_LOOKUP: settings, name, where to write the value):
//   "DofEnable"  0 off, 1 / 2 one or both sides blurred, 3 high. Read by the passes that prepare the blur
//                (f_7000f2a730: 0, the camera is left out) and by the one that puts the picture together (f_7000f2fd50)
//   bloom        a camera's strength, a float at +0x110. Read by the latter, which takes its shader's variant without
//                bloom at 0
// The lookup's answer is replaced; the strengths are 0 while the picture is put together and put back after it, so
// both options work from the next frame on, either way. Both functions are found at their 2.0.2 place by their code.
#include "../hle.h"
#include "../game_addresses.h"
#include "../settings.h"
#include <string.h>

enum { EFFECT_LOOKUP = 0xe95ca0, EFFECT_COMPOSITE = 0xf2fd50, EFFECT_VIEWS = 0x3f7fa40 };
enum { VIEW_SIZE = 0x240, VIEW_ON = 0x81, VIEW_BLOOM = 0x110, VIEW_USED = 0x230, VIEW_MAX = 64 };
#define DOF_ENABLE 0x9b50af8dab1112d5ull  // (FNV-1a 64 of "DofEnable", as the lookup's names carry it)

static GuestFn g_lookup, g_composite;  // (their bodies: codehooks_entry)
static bool g_tried;
RT_ON_RESET(effects_reset) { g_lookup = g_composite = NULL; g_tried = false; }

static void effect_lookup(Cpu *c) {
    uint64_t name = c->x[1], out = c->x[2];
    bool off = !g_settings.dof && *(const uint64_t *)(uintptr_t)name == DOF_ENABLE;
    g_lookup(c);
    if (off) *(float *)(uintptr_t)out = 0;
}

static void effect_composite(Cpu *c) {
    float *at[VIEW_MAX], was[VIEW_MAX];
    int n = 0;
    uint64_t list = g_settings.bloom ? 0 : *(const uint64_t *)(uintptr_t)(g_modules[0].base + EFFECT_VIEWS);
    if (list) {
        uint64_t v = *(const uint64_t *)(uintptr_t)(list + 0x38), end = *(const uint64_t *)(uintptr_t)(list + 0x40);
        for (; v && v + VIEW_SIZE <= end && n < VIEW_MAX; v += VIEW_SIZE) {
            float *b = (float *)(uintptr_t)(v + VIEW_BLOOM);
            if (!*(const uint32_t *)(uintptr_t)(v + VIEW_USED) || !*(const uint8_t *)(uintptr_t)(v + VIEW_ON) || !(*b > 0)) continue;
            at[n] = b, was[n++] = *b, *b = 0;
        }
    }
    g_composite(c);
    while (n--) if (*at[n] == 0) *at[n] = was[n];
}

bool effects_supported(void) {  // (F1: the rows are greyed out otherwise)
    static const uint8_t b202[8] = {0xB1, 0xF1, 0x2F, 0xD9, 0x19, 0xEA, 0xE8, 0x6A};
    return g_nmodules && !memcmp(g_main_build_id, b202, 8);
}

// Each frame (runtime/hle/widescreen.c, the present): hooked the first time one of them is off, until the next boot
void effects_frame(void) {
    if (g_tried || (g_settings.dof && g_settings.bloom) || !effects_supported()) return;
    g_tried = true;
    static const uint32_t code[2][6] = {{0xf9400c28, 0xb4000068, 0xaa0803e1, 0x14266191, 0xd10103ff, 0xa9027bfd},
                                        {0xfc180fea, 0x6d0123e9, 0xa9027bfd, 0x910083fd, 0xa9036ffc, 0xa90467fa}};
    uint64_t base = g_modules[0].base;
    extern bool codehooks_entry_body(uint64_t addr, GuestFn to, GuestFn *body);
    if (memcmp((const void *)(uintptr_t)(base + EFFECT_LOOKUP), code[0], sizeof code[0]) ||
        memcmp((const void *)(uintptr_t)(base + EFFECT_COMPOSITE), code[1], sizeof code[1])) {
        LOG("[effects] the game's effect settings not recognised: depth of field and bloom stay the game's\n");
        return;
    }
    bool ok = codehooks_entry_body(base + EFFECT_LOOKUP, effect_lookup, &g_lookup) &&
              codehooks_entry_body(base + EFFECT_COMPOSITE, effect_composite, &g_composite);
    LOG("[effects] depth of field %s, bloom %s%s\n", g_settings.dof ? "on" : "off", g_settings.bloom ? "on" : "off",
        ok ? "" : ": not applied (game code built before code mods)");
}
