// Many code mods' hooks at once (runtime/hle/codehooks.c): nine mods, 1000 hooks, each goes in and stays in over later
// passes; past the table's end a hook is reported, not lost without a word. No game data.
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hle/codehooks.h"

#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
enum { MODS = 9, FN = 16, FUNCTIONS = 1400 };  // (FN: words of a function)
static uint32_t code[FUNCTIONS * FN], view[FUNCTIONS * FN], mod_code[MODS][FUNCTIONS];
static char patched[FUNCTIONS];
static int told;

static void function(Cpu *c) { (void)c; }
static uint64_t P(const void *p) { return (uint64_t)(uintptr_t)p; }
static uint64_t guest(uint64_t host) { return host; }
static int mod_of(uint64_t a) { return a - P(mod_code) < sizeof mod_code ? (int)((a - P(mod_code)) / sizeof *mod_code) : -1; }
// (a function of its own for each address, told apart by its number: nothing here is called)
static GuestFn lifted(uint64_t a) {
    if (mod_of(a) >= 0) return (GuestFn)(void *)((char *)(void *)function + 0x100000 + (a - P(mod_code)));
    uint64_t at = a - P(code);
    return at < sizeof code && !(at % (4 * FN)) ? (GuestFn)(void *)((char *)(void *)function + 0x1000000 + at) : NULL;
}
static const char *hle_name(uint64_t a) { (void)a; return NULL; }
static GuestFn hle_swap(const char *n, GuestFn f) { (void)n, (void)f; return NULL; }
static bool patch_entry(GuestFn f, GuestFn to) {
    (void)to;
    patched[((char *)(void *)f - (char *)(void *)function - 0x1000000) / (4 * FN)]++;
    return true;
}
static void override(uint64_t a, GuestFn f) { (void)a, (void)f; }
static bool blank(uint64_t a) { (void)a; return false; }
static void logged(const char *f, ...) { told += strstr(f, "too many hooks") != NULL; }

static void hook(int i) {  // ldr x17, #8; br x17; .quad
    uint64_t to = P(&mod_code[i % MODS][i]);
    uint32_t w[4] = {0x58000051u, 0xd61f0220u, (uint32_t)to, (uint32_t)(to >> 32)};
    memcpy(view + i * FN, w, sizeof w);
}

int main(void) {
    const HookOps ops = {.guest = guest, .lifted = lifted, .mod_of = mod_of, .hle_name = hle_name, .hle_swap = hle_swap,
                         .patch_entry = patch_entry, .override = override, .log = logged, .blank = blank};
    const CodeAlias a = {.dst = P(view), .src = P(code), .size = sizeof code};
    for (int i = 0; i < FUNCTIONS * FN; i++) code[i] = 0xd503201fu;  // nop
    memcpy(view, code, sizeof code);
    hooks_reset();
    HookStats st;
    for (int i = 0; i < 1000; i++) hook(i);
    hooks_apply(&a, 1, &ops, &st);
    CHECK(st.applied == 1000 && !st.failed && !st.mid && !st.unknown && !told);
    for (int i = 0; i < FUNCTIONS; i++) CHECK(patched[i] == (i < 1000));
    hooks_apply(&a, 1, &ops, &st);
    CHECK(!st.applied && !st.removed && !st.failed);
    for (int i = 1000; i < FUNCTIONS; i++) hook(i);
    hooks_apply(&a, 1, &ops, &st);
    CHECK(st.applied && st.failed == FUNCTIONS - 1000 - st.applied && told == st.failed);
    int n = told, left = st.failed;
    hooks_apply(&a, 1, &ops, &st);  // (each said once)
    CHECK(!st.applied && st.failed == left && told == n);
    puts("many code mods' hooks: 1000 go in, those past the table's end are reported");
    return 0;
}
