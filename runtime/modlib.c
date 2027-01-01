// Code mods' places in guest memory (modlib.h).
#include "modlib.h"
#include "codemods.h"

#include <stdio.h>
#include <string.h>

#include "rt.h"

#define ALIGN_UP(v, a) (((v) + (a) - 1) & ~((a) - 1))

uint64_t mod_base(uint64_t main_size, int k, const uint64_t *sizes) {
    uint64_t at = ALIGN_UP(MAIN_BASE + main_size, MOD_ALIGN);
    for (int i = 0; i < k; i++) at = ALIGN_UP(at + sizes[i], MOD_ALIGN);
    return at + sizes[k] <= SDK_BASE ? at : 0;
}

// mod_base's places, with the SDK at SDK_BASE, while the mods fit there. If not, the SDK goes up to SDK_BASE_FAR: the
// mods can't go anywhere else, exlaunch takes the memory map's 2nd module as the game and the last one as the SDK. The
// smallest mod comes first then, so that a big one (mostly .bss) doesn't push another's code out of a `b`'s reach of
// main's first functions. Too much even so: the largest is left out.
// (The SDK's place is part of the game code library's id, gamebuild.c gamelib_patch_hash: a change compiles the SDK's
// part of it again.)
uint64_t mods_place(uint64_t main_size, int n, const uint64_t *sizes, uint64_t *bases) {
    uint64_t s[MAX_CODE_MODS];  // (0: left out, it takes no room)
    for (int i = 0; i < n; i++) s[i] = sizes[i], bases[i] = 0;
    while (n && !mod_base(main_size, n - 1, s)) {
        uint64_t at = MAIN_BASE + main_size;
        bool placed[MAX_CODE_MODS] = {0};
        int m = 0;
        for (int k = 0; k < n; k++) {
            m = -1;
            for (int i = 0; i < n; i++)
                if (!placed[i] && (m < 0 || s[i] < s[m])) m = i;
            placed[m] = true;
            at = ALIGN_UP(at, MOD_ALIGN);
            bases[m] = s[m] ? at : 0;
            at += s[m];
        }
        if (at <= SDK_BASE_FAR) return SDK_BASE_FAR;
        s[m] = 0;
    }
    for (int i = 0; i < n; i++) bases[i] = s[i] ? mod_base(main_size, i, s) : 0;
    return SDK_BASE;
}

uint64_t nso_image_size(const char *path) {
    unsigned char h[0x40];
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    bool ok = fread(h, 1, sizeof h, f) == sizeof h && !memcmp(h, "NSO0", 4);
    fclose(f);
    if (!ok) return 0;
    uint32_t data_mem, data_size, bss;  // (as loader.c's load_nso maps it)
    memcpy(&data_mem, h + 0x30 + 4, 4);
    memcpy(&data_size, h + 0x30 + 8, 4);
    memcpy(&bss, h + 0x3C, 4);
    return ((uint64_t)data_mem + data_size + bss + 0x3FFF) & ~0x3FFFull;
}
