// When a spare block of video memory is made and given up (runtime/nvn/vulkan/mem_spare_rules.h).
// python3 tools/test_mem_spare.py
#undef NDEBUG
#include <assert.h>
#include <stdio.h>

#include "nvn/vulkan/mem_spare_rules.h"

#define MB (1ull << 20)

int main(void) {
    SpareLoad s = {0};
    uint64_t d = 0;
    // the city: never a loading screen, a single frame with little in it included
    for (int i = 0; i < 1000; i++) assert(!spare_loading(&s, d += i % 10 ? 1300 : 0));
    // a loading screen: from its 40th frame on, until the first 100 frames of play are over
    d += 1300, spare_loading(&s, d);
    for (int i = 1; i <= 100; i++) assert(spare_loading(&s, d += 80) == (i >= SPARE_LOAD_FRAMES));
    for (int i = 1; i <= 200; i++) assert(spare_loading(&s, d += 1300) == (i < SPARE_AFTER));
    assert(!spare_loading(&s, d += 80));

    // Steam Deck: 6031 MB of budget, 2530 in use
    assert(spare_fits(2530 * MB, 6031 * MB, false));
    // a 4 GB card with 3 GB in use has no room for one
    assert(!spare_fits(3000 * MB, 3700 * MB, false));
    // one just made is not given up at once, and not made again right after it was given up
    for (uint64_t budget = 512 * MB; budget < 9000 * MB; budget += 64 * MB)
        for (uint64_t use = 0; use < 10000 * MB; use += 64 * MB) {
            if (spare_fits(use, budget, false)) assert(spare_fits(use + SPARE_BLOCK, budget, true));
            if (use >= SPARE_BLOCK && !spare_fits(use, budget, true)) assert(!spare_fits(use - SPARE_BLOCK, budget, false));
        }
    // (no budget known, or one already passed)
    assert(!spare_fits(0, 0, false) && !spare_fits(100 * MB, 0, true));
    puts("mem_spare: ok");
    return 0;
}
