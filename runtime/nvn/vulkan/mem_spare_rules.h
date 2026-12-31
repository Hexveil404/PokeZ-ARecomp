// When a spare block of video memory is made and when it goes (mem_spare.c; tools/test_mem_spare.c)
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define SPARE_BLOCK (256ull << 20)   // VMA's block size in a heap over 1 GB (its smaller first ones: made while booting)
#define SPARE_LEAVE (1024ull << 20)  // the budget left over once there is one
#define SPARE_MOST 256
// A loading screen: this many frames in a row under that many draws. (Nine sessions of play had four such stretches, 2 to
// 12 s long with at most 104 draws a frame; the least outside them was over 300.)
enum { SPARE_LOAD_DRAWS = 200, SPARE_LOAD_FRAMES = 40 };

typedef struct { uint64_t draws; uint32_t few; } SpareLoad;

static inline bool spare_loading(SpareLoad *s, uint64_t draws) {
    s->few = draws - s->draws < SPARE_LOAD_DRAWS ? s->few + 1 : 0;
    s->draws = draws;
    return s->few >= SPARE_LOAD_FRAMES;
}

// A new one: room for it and SPARE_LEAVE more. The one there is (counted in usage) stays until half of that is gone, so
// that it isn't made and given up in turn.
static inline bool spare_fits(uint64_t usage, uint64_t budget, bool have) {
    return have ? usage + SPARE_LEAVE / 2 <= budget : usage + SPARE_BLOCK + SPARE_LEAVE <= budget;
}
