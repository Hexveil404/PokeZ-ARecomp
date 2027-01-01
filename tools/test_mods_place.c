// Where code mods and the SDK go in guest memory (runtime/modlib.c mods_place); run by tools/test_mods_place.py.
#include <stdio.h>
#include <stdlib.h>

#include "codemods.h"
#include "modlib.h"
#include "rt.h"

#define KB 1024ull
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)
static const uint64_t MAIN = 0x617c000;  // Pokémon Legends Z-A 2.0.2's

// what has to hold for any set: after main, before the SDK, aligned, none over another
static uint64_t place(int n, const uint64_t *sizes, uint64_t *bases) {
    uint64_t sdk = mods_place(MAIN, n, sizes, bases);
    CHECK(sdk == SDK_BASE || sdk == SDK_BASE_FAR);
    for (int i = 0; i < n; i++) {
        if (!bases[i]) continue;
        CHECK(!(bases[i] % MOD_ALIGN) && bases[i] >= MAIN_BASE + MAIN && bases[i] + sizes[i] <= sdk);
        for (int j = 0; j < i; j++) CHECK(!bases[j] || bases[i] >= bases[j] + sizes[j] || bases[j] >= bases[i] + sizes[i]);
    }
    return sdk;
}

// The places before there was SDK_BASE_FAR: in load order, a mod without room left out.
static bool fits_near(int n, const uint64_t *sizes, uint64_t *bases) {
    for (int i = 0; i < n; i++)
        if (!(bases[i] = mod_base(MAIN, i, sizes))) return false;
    return true;
}

int main(void) {
    uint64_t b[MAX_CODE_MODS];
    CHECK(place(0, NULL, b) == SDK_BASE);
    {   // what fitted before stays where it was, in load order: the SDK too, so the game code isn't built again
        uint64_t s[] = {21536 * KB, 7952 * KB};
        CHECK(place(2, s, b) == SDK_BASE && b[0] == mod_base(MAIN, 0, s) && b[1] == mod_base(MAIN, 1, s));
        uint64_t one[] = {30000 * KB};
        CHECK(place(1, one, b) == SDK_BASE && b[0] == 0x7006200000);
    }
    {   // the three mods of #582: the SDK goes up, the smallest mod is next to main
        uint64_t s[] = {1072 * KB, 30000 * KB, 7952 * KB};
        CHECK(place(3, s, b) == SDK_BASE_FAR);
        CHECK(b[0] == 0x7006200000 && b[2] == 0x7006400000 && b[1] == 0x7006c00000);
    }
    {   // equal sizes: all of them, in load order
        uint64_t s[] = {16384 * KB, 16384 * KB, 16384 * KB, 16384 * KB};
        CHECK(place(4, s, b) == SDK_BASE_FAR && b[0] && b[0] < b[1] && b[1] < b[2] && b[2] < b[3]);
    }
    {   // too much for the far place as well: the largest is left out, the others fit before the usual one
        uint64_t s[] = {1072 * KB, 100000 * KB, 7952 * KB};
        CHECK(place(3, s, b) == SDK_BASE && b[0] == 0x7006200000 && !b[1] && b[2] == 0x7006400000);
        uint64_t t[] = {40000 * KB, 1072 * KB, 50000 * KB, 60000 * KB};
        CHECK(place(4, t, b) == SDK_BASE_FAR && b[0] && b[1] && b[2] && !b[3]);
        uint64_t u[] = {100000 * KB};
        CHECK(place(1, u, b) == SDK_BASE && !b[0]);
    }
    // a `b` reaches 128 MB: from a mod next to main to all of main, and to the SDK (0xc60000 long)
    CHECK(SDK_BASE_FAR + 0xc60000 - (MAIN_BASE + MAIN) < (128ull << 20));
    int nnear = 0, nfar = 0;
    for (int i = 0; i < 200000; i++) {
        uint64_t s[MAX_CODE_MODS], old[MAX_CODE_MODS];
        int n = 1 + rand() % MAX_CODE_MODS;
        for (int k = 0; k < n; k++) s[k] = (1 + (uint64_t)rand() % (rand() % 4 ? 2000 : 7000)) << 14;
        uint64_t sdk = place(n, s, b), sum = 0;
        for (int k = 0; k < n; k++) sum += s[k] + MOD_ALIGN;
        if (fits_near(n, s, old)) {
            nnear++;
            CHECK(sdk == SDK_BASE);
            for (int k = 0; k < n; k++) CHECK(b[k] == old[k]);
        } else if (MAIN + sum <= SDK_BASE_FAR - MAIN_BASE) {
            nfar++;
            CHECK(sdk == SDK_BASE_FAR);
            for (int k = 0; k < n; k++) CHECK(b[k]);
        }
    }
    CHECK(nnear > 1000 && nfar > 1000);
    puts("code mods' places: as before while they fit, the SDK further up when they don't, nothing overlaps");
    return 0;
}
