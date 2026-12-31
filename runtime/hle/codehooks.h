// Code mods' hooks (runtime/hle/codehooks.c): what a mod wrote through its writable views of code (kernel.h CodeAlias)
// turned into host-side hooks. A branch written at a lifted function's start becomes a jump in that function's entry
// pad (ENTRY_PAD, tools/gen.py FN_ATTR); a call to the mod's "original" stub (its trampoline, in its own code) goes to
// the lifted function past the pad. Everything else a mod writes - hooks and instructions inside a function, code it
// makes while running, constants - goes into the guest's own memory (HookOps.write), where code that isn't lifted is
// interpreted (interp_run.c).
#pragma once
#include <stdbool.h>
#include <stdint.h>

#include "../cpu.h"
#include "../kernel.h"

// The words a hook at site took, with *target the branch's destination: 1 for `b imm26`, 4 for
// `ldr x17, #8; br x17; .quad T`, 5 for a `nop` then that (exlaunch's 8-byte alignment); 0 for anything else.
int hook_decode(const uint32_t *old_w, const uint32_t *new_w, int nwords, uint64_t site, uint64_t *target);
// A jump at w (guest address addr): its words (1 `b`, 4 `ldr x17, #8; br x17; .quad`), *dest its destination; 0: none.
int jump_at(const uint32_t *w, int nwords, uint64_t addr, uint64_t *dest);

// What the hook logic needs from the runtime (codehooks.c's own for the game; fakes in local-tests/codehooks_test.c).
typedef struct {
    uint64_t (*guest)(uint64_t host);                 // a view's address -> the guest address (the game: the same)
    GuestFn (*lifted)(uint64_t addr);                 // the lifted function starting at addr (any module); NULL: none
    int (*mod_of)(uint64_t addr);                     // the code mod whose image holds addr; -1: none (the game's)
    const char *(*hle_name)(uint64_t addr);           // the SDK function at addr is a host function: its name; NULL
    GuestFn (*hle_swap)(const char *name, GuestFn fn);  // that host function's slot runs fn from now on: the old one
    bool (*patch_entry)(GuestFn f, GuestFn to);       // f's entry pad jumps to `to`
    void (*override)(uint64_t addr, GuestFn fn);      // a call to guest address addr runs fn
    void (*log)(const char *fmt, ...);
    bool (*blank)(uint64_t addr);  // the original code at addr is 0 (udf #0): no real code, whatever was lifted there
    // (the rest may be NULL: nothing but hooks at a function's start then)
    // the code at addr as it was loaded, up to the end of its 4 KB page
    const uint32_t *(*original)(uint64_t addr);
    // the n words at addr become w in the guest's memory and in every view of it, and a function around them is
    // interpreted from now on. False: not possible, none is written (logged by it when that isn't obvious)
    bool (*write)(uint64_t addr, const uint32_t *w, int n);
    GuestFn (*generated)(uint64_t addr);  // what runs the code a mod wrote at addr (none lifted there); NULL: none
    GuestFn (*body)(GuestFn f);           // the function itself, without the mods' hooks (NULL: f past its pad)
} HookOps;

// (failed: its function's entry couldn't be patched - not recorded, tried again next pass; removed: taken out by the mod)
// (mid: writes inside a function that weren't applied; written: words that went into the guest's memory)
typedef struct { int applied, mid, unknown, stubs, failed, removed, written; } HookStats;

// Every view's writes, again from the start each time (only what's new is applied: a hook already in, a stub already
// registered are left as they are). st: totals of this pass.
void hooks_apply(const CodeAlias *al, int n, const HookOps *ops, HookStats *st);
void hooks_view_gone(const CodeAlias *a, const HookOps *ops);  // (it is unmapped)
void hooks_reset(void);  // (a reboot; tests)
