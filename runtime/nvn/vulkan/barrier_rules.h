// Which commands need a barrier before them (record.c, "barriers"). No Vulkan headers: tools/test_lean_barriers.c.
//
// The commands between two such places are a stretch, and stretches are numbered. An image remembers the stretches that
// wrote and read it, and so do the buffers (all of them as one). A recorded barrier covers every stretch before it. A
// command needs one when it touches what an uncovered earlier stretch wrote, or writes what one read. Two commands of
// the same stretch need none: nobody asked for one between them.
// Of the stretches that used something only the first since the last barrier and the latest are kept. That is enough: a
// barrier is only ever recorded at the present stretch, so one of the two is uncovered whenever any is.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

// (a power of two) Images whose handles fall on one entry share it: now and then a barrier too many, never one too few.
// So nothing is searched, and an image that is gone needs no clearing up
#define BAR_IMAGES 1024
#define BAR_LAST 0xFFFFFFF0u  // (the numbers start again here: days of play)

typedef struct { uint32_t first, last; } BarUse;
typedef struct { BarUse w, r; } BarItem;
typedef struct {
    uint32_t at, covered;  // the present stretch; the first one that no barrier covers
    bool work;             // the present stretch has a command
    BarItem buf, any;      // the buffers; commands nobody can say about, which may touch everything
    BarItem img[BAR_IMAGES];
} Bar;

// (as if everything had been used just before: the first command gets its barrier)
static inline void bar_reset(Bar *b) { memset(b, 0, sizeof *b); b->at = 1; }
static inline BarItem *bar_image(Bar *b, uint64_t handle) { return &b->img[(handle * 0x9E3779B97F4A7C15ull) >> 54]; }

static inline bool bar_open(const Bar *b) { return b->covered < b->at; }  // an earlier stretch isn't covered
static inline bool bar_hit(const Bar *b, const BarUse *u) {
    return (u->first >= b->covered && u->first < b->at) || (u->last >= b->covered && u->last < b->at);
}
// Does a command that reads / writes this need a barrier before it?
static inline bool bar_read_needs(const Bar *b, const BarItem *i) { return bar_hit(b, &i->w) || bar_hit(b, &b->any.w); }
static inline bool bar_write_needs(const Bar *b, const BarItem *i) { return bar_read_needs(b, i) || bar_hit(b, &i->r) || bar_hit(b, &b->any.r); }

static inline void bar_use(Bar *b, BarUse *u) {
    if (u->first < b->covered) u->first = u->last >= b->covered ? u->last : b->at;
    u->last = b->at;
    b->work = true;
}
static inline void bar_did_read(Bar *b, BarItem *i) { bar_use(b, &i->r); }
static inline void bar_did_write(Bar *b, BarItem *i) { bar_use(b, &i->w); }

static inline void bar_next(Bar *b) {
    if (!b->work) return;
    b->work = false;
    if (++b->at >= BAR_LAST) bar_reset(b);
}
// A place asks for a barrier. false: there is nothing it could be needed for
static inline bool bar_ask(Bar *b) { bar_next(b); return bar_open(b); }
// A barrier was recorded: after every command so far / before the pass being recorded, whose own commands it doesn't cover
static inline void bar_recorded(Bar *b) { bar_next(b); b->covered = b->at; }
static inline void bar_recorded_before(Bar *b) { b->covered = b->at; }
