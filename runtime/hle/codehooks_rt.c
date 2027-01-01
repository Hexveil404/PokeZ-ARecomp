// Code mods' hooks in the running game (codehooks.h): the views the kernel recorded (kernel.h CodeAlias) handed to the
// hook logic (codehooks.c) with the runtime's own lookups, and the host side of a hook - a jump written over a lifted
// function's 5-byte entry pad (tools/gen.py FN_ATTR) to a small thunk (movabs rax, <hook>; jmp rax), within the
// 2 GB a rel32 reaches. hooks_capture runs after the code mods' start code (main.c rtld_init_sdk) and at every
// svcUnmapProcessMemory (exlaunch / Hakkun map a view per hook, write the branch, unmap it). hooks_poll looks for what
// is written later through a view that stays mapped (a cheat turned on in a mod's menu).
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

#include "../hle.h"
#include "../kernel.h"
#include "../platform.h"
#include "../rt.h"
#include "../game_addresses.h"
#include "codehooks.h"
#include "interp_run.h"
#include "patched_sites.h"

HostFn hle_swap_impl(const char *name, HostFn fn);  // dispatch.c
const char *loader_symbol_at(uint64_t addr, uint64_t *offset);

static uint64_t identity(uint64_t host) { return host; }

static int mod_of(uint64_t a) {
    for (int i = 2; i < g_nmodules; i++)
        if (a >= g_modules[i].base && a < g_modules[i].base + g_modules[i].size) return i - 2;
    return -1;
}

static const char *hle_name(uint64_t a) {
    extern const char *hle_name_at(uint64_t pc);  // dispatch.c: a stand-in address (a host function's symbol)
    if (a >= HLE_BASE && a < HLE_BASE + HLE_SIZE) return a & 15 ? NULL : hle_name_at(a);
    if (a < g_modules[1].base || a >= g_modules[1].base + g_modules[1].size) return NULL;  // (the SDK's only)
    uint64_t off = 1;
    const char *s = loader_symbol_at(a, &off);
    extern bool net_mod_only(const char *name);  // (hle/net_socket.c: the SDK's own code for the game, not the host's)
    return s && !off && hle_lookup_impl(s) && !net_mod_only(s) ? s : NULL;
}

// What a boot's hooks changed outside guest memory, undone by a reboot (back to the start screen, then Play: the next
// boot's mods may differ, and their start code must run before any hook does): the host functions swapped, in order,
// and the lifted functions' entries patched (below).
static struct { char name[160]; GuestFn was; } swaps[1024];
static int nswaps;

static GuestFn hle_swap(const char *name, GuestFn fn) {
    // (a slot nothing imports yet - an SDK-internal function the host implements too, hid's detail::GetNpadStates,
    // which the host's GetNpadState calls through it: made now, so the hook sits in it and its original is the host's)
    hle_register(name, hle_lookup_impl(name));
    GuestFn was = hle_swap_impl(name, fn);
    if (nswaps < (int)(sizeof swaps / sizeof *swaps)) snprintf(swaps[nswaps].name, sizeof swaps[nswaps].name, "%s", name), swaps[nswaps++].was = was;
    return was;
}

static void override(uint64_t addr, GuestFn fn) { hle_override(addr, fn, "<code mod trampoline>"); }

// ---- the code as it was loaded: what a mod writes goes into the guest's memory (code_write below), a page's own words
// are kept before its first write. Read without a lock (dispatch.c, any thread): a page is listed once its copy is there.
#define KEPT 4096
static struct { _Atomic uint64_t page; uint32_t *was; } kept[KEPT];
static int nkept;
static unsigned kept_slot(uint64_t page) {
    unsigned h = (unsigned)((page >> 12) * 0x9E3779B1u) >> 7 & (KEPT - 1);
    for (uint64_t p; (p = atomic_load_explicit(&kept[h].page, memory_order_acquire)) && p != page;) h = (h + 1) & (KEPT - 1);
    return h;
}
static const uint32_t *original(uint64_t at) {
    uint64_t page = at & ~0xFFFull;
    unsigned h = kept_slot(page);
    // (compared, not only looked at: keep_page can put another page into a slot that was empty a moment ago)
    const bool mine = atomic_load_explicit(&kept[h].page, memory_order_acquire) == page;
    const uint32_t *w = mine ? kept[h].was : (const uint32_t *)(uintptr_t)page;
    return w + (at & 0xFFF) / 4;
}
static bool keep_page(uint64_t at) {
    uint64_t page = at & ~0xFFFull;
    unsigned h = kept_slot(page);
    if (kept[h].page) return true;
    if (nkept >= KEPT * 3 / 4 || !(kept[h].was = malloc(0x1000))) return false;
    memcpy(kept[h].was, (const void *)(uintptr_t)page, 0x1000);
    atomic_store_explicit(&kept[h].page, page, memory_order_release);
    nkept++;
    return true;
}

// ---- the entry pad: 0f 1f 44 00 08 (nopl 8(%rax,%rax,1)), as clang emits patchable_function_entry(5, 0)
static const uint8_t PAD[ENTRY_PAD] = {0x0f, 0x1f, 0x44, 0x00, 0x08};
static uint8_t *thunks;
static size_t thunks_used;
#define THUNK_PAGE 0x10000

static void *alloc_near(uintptr_t close_to) {
    uintptr_t base = close_to & ~(uintptr_t)(THUNK_PAGE - 1);
    for (uintptr_t d = THUNK_PAGE; d < 0x70000000u; d += THUNK_PAGE)
        for (int s = 0; s < 2; s++) {
            uintptr_t at = s ? base + d : base - d;
#ifdef _WIN32
            void *p = VirtualAlloc((void *)at, THUNK_PAGE, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
            if (p) return p;
#else
            void *p = mmap((void *)at, THUNK_PAGE, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (p == MAP_FAILED) continue;
            if ((uintptr_t)p == at) return p;
            munmap(p, THUNK_PAGE);  // (the hint not taken)
#endif
        }
    return NULL;
}

static bool entry_store(uint8_t *p, const uint8_t five[ENTRY_PAD]) {
    uint64_t q;
    memcpy(&q, p, 8);  // (the pad and 3 bytes after it, one aligned word: one store)
    memcpy(&q, five, ENTRY_PAD);
#ifdef _WIN32
    DWORD old;
    if (!VirtualProtect(p, 8, PAGE_EXECUTE_READWRITE, &old)) return false;
    InterlockedExchange64((volatile LONG64 *)p, (LONG64)q);
    VirtualProtect(p, 8, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, 8);
#else
    uintptr_t pg = (uintptr_t)p & ~(uintptr_t)(sysconf(_SC_PAGESIZE) - 1);
    if (mprotect((void *)pg, (uintptr_t)p + 8 - pg, PROT_READ | PROT_WRITE | PROT_EXEC)) return false;
    __atomic_store_n((uint64_t *)p, q, __ATOMIC_SEQ_CST);
    mprotect((void *)pg, (uintptr_t)p + 8 - pg, PROT_READ | PROT_EXEC);
    __builtin___clear_cache((char *)p, (char *)p + 8);
#endif
    return true;
}

static uint8_t *thunk_room(uintptr_t by, size_t n) {
    for (int again = 0; again < 2; again++) {
        if (!thunks || thunks_used + n > THUNK_PAGE) {
            thunks = alloc_near(by), thunks_used = 0;
            if (!thunks) { LOG("[mods] no memory near the game code for a hook's thunk\n"); return NULL; }
        }
        uint8_t *t = thunks + thunks_used;
        int64_t rel = (int64_t)((uintptr_t)t - by);
        if (rel > -0x7FF00000ll && rel < 0x7FF00000ll) { thunks_used += n; return t; }
        thunks = NULL;  // (a page too far: another near this one)
    }
    return NULL;
}

// What runs at a lifted function's entry: its pad's jump -> the mods' hook, the last one first -> the runtime's own
// (codehooks_entry) -> the function past its pad, or the interpreter where a mod changed it inside. Three jumps with a
// target that can change at any time (jmp [rip + 2]; its target, 8 bytes aligned), so what a hook was given as "the
// original" stays right whatever comes after it.
typedef struct { GuestFn f, mod, own; uint8_t *outer, *ours, *code; bool in; } Entry;
static Entry entries[2048 + 256];  // (the mods' hooks, the functions they change inside, and the runtime's own)
static int nentries;

static GuestFn past_pad(GuestFn f) { return (GuestFn)(void *)((uint8_t *)(void *)f + ENTRY_PAD); }
static GuestFn as_fn(uint8_t *t) { return (GuestFn)(void *)t; }
static void aim(uint8_t *t, GuestFn to) { __atomic_store_n((uint64_t *)(void *)(t + 8), (uint64_t)(uintptr_t)(void *)to, __ATOMIC_SEQ_CST); }

// (NULL: no entry pad - game code built before code mods - or no thunk memory; the callers say so, once)
static Entry *entry_of(GuestFn f) {
    for (int i = 0; i < nentries; i++)
        if (entries[i].f == f) return &entries[i];
    uint8_t *p = (uint8_t *)(void *)f, *t;
    if (((uintptr_t)p & 7) || memcmp(p, PAD, ENTRY_PAD) || nentries == (int)(sizeof entries / sizeof *entries)) return NULL;
    if (!(t = thunk_room((uintptr_t)p, 48))) return NULL;
    static const uint8_t jump[8] = {0xFF, 0x25, 2, 0, 0, 0, 0x66, 0x90};
    for (int i = 0; i < 3; i++) memcpy(t + 16 * i, jump, 8);
    entries[nentries] = (Entry){.f = f, .outer = t, .ours = t + 16, .code = t + 32};
    aim(t + 32, past_pad(f)), aim(t + 16, as_fn(t + 32)), aim(t, past_pad(f));
    return &entries[nentries++];
}

static bool entry_set(Entry *e) {
    GuestFn own = e->own ? e->own : as_fn(e->code);
    aim(e->ours, own);
    aim(e->outer, e->mod ? e->mod : own);
    if (e->in) return true;
    uint8_t *p = (uint8_t *)(void *)e->f, jmp[ENTRY_PAD] = {0xE9};
    int32_t rel = (int32_t)(e->outer - (p + ENTRY_PAD));
    memcpy(jmp + 1, &rel, 4);
    return e->in = entry_store(p, jmp);
}

static GuestFn body(GuestFn f) {  // (without the mods' hooks)
    Entry *e = entry_of(f);
    return e ? as_fn(e->ours) : past_pad(f);
}
static bool patch_entry(GuestFn f, GuestFn to) {
    Entry *e = entry_of(f);
    if (!e) return false;
    GuestFn was = e->mod;
    e->mod = to == as_fn(e->ours) ? NULL : to;
    if (entry_set(e)) return true;
    e->mod = was;
    return false;
}

// ---- code that isn't lifted, run by the interpreter: one thunk for each place it is entered at (movabs rax, <Interp>;
// mov [c + pc], rax; movabs rax, interp_run; jmp rax). They lie in a page of their own, as whole addresses are all they
// use: thunk_room's page is near the game's code, which can be too far from this one, and each change between the two
// looked for a new page.
#define CODE_THUNK 32
static struct { Interp at; GuestFn fn; } codes[2048];
_Static_assert(sizeof codes / sizeof *codes * CODE_THUNK <= THUNK_PAGE, "a thunk for each of codes[]");
static uint8_t *code_thunks;  // (made once and kept over a reboot: the thunk of codes[n] is always the same)
static _Atomic int ncodes;  // (codes[] is only added to: read without a lock)
static int g_failed;  // (passes with a hook that couldn't be put in)
extern bool dispatch_span(uint64_t pc, uint64_t *lo, uint64_t *hi);  // dispatch.c

static const Module *text_of(uint64_t a) {
    for (int i = 0; i < g_nmodules; i++)
        if (a - g_modules[i].base - g_modules[i].text_off < g_modules[i].text_size) return &g_modules[i];
    return NULL;
}
static GuestFn code_known(uint64_t pc) {
    for (int i = 0, n = atomic_load_explicit(&ncodes, memory_order_acquire); i < n; i++)
        if (codes[i].at.pc == pc) return codes[i].fn;
    return NULL;
}
static GuestFn code_at(uint64_t pc) {  // (hooks_lock held)
#if defined(__x86_64__)
    if ((pc & 3) || !text_of(pc) || !*(const uint32_t *)(uintptr_t)pc) return NULL;
    GuestFn known = code_known(pc);
    if (known) return known;
    const int n = ncodes;
    if (n == (int)(sizeof codes / sizeof *codes)) return NULL;
    if (!code_thunks && !(code_thunks = alloc_near((uintptr_t)(void *)interp_run))) return NULL;
    uint8_t *t = code_thunks + CODE_THUNK * n;
    Interp *at = &codes[n].at;
    *at = (Interp){pc, ~0ull, ~0ull};
    if (*original(pc)) dispatch_span(pc, &at->lo, &at->hi);  // (inside a function: its own jumps stay in the interpreter)
    uint64_t a = (uint64_t)(uintptr_t)at, run = (uint64_t)(uintptr_t)(void *)interp_run;
    uint32_t off = offsetof(Cpu, pc);
    t[0] = 0x48, t[1] = 0xB8, memcpy(t + 2, &a, 8);
#ifdef _WIN32
    t[10] = 0x48, t[11] = 0x89, t[12] = 0x81;  // (the Cpu in rcx)
#else
    t[10] = 0x48, t[11] = 0x89, t[12] = 0x87;  // (in rdi)
#endif
    memcpy(t + 13, &off, 4);
    t[17] = 0x48, t[18] = 0xB8, memcpy(t + 19, &run, 8);
    t[27] = 0xFF, t[28] = 0xE0;
    codes[n].fn = as_fn(t);
    atomic_store_explicit(&ncodes, n + 1, memory_order_release);
    return codes[n].fn;
#else
    (void)pc, (void)original, (void)code_thunks;
    return NULL;
#endif
}

// ---- the game's functions a mod changed inside
static struct { uint64_t lo, hi; GuestFn f; const char *why; bool on; } changed[1024];
static int nchanged;

static bool calls_setjmp(uint64_t lo, uint64_t hi) {  // (the lifted code takes a host setjmp there: tools/gen.py _import_stubs)
    for (uint64_t a = lo; a < hi; a += 4) {
        uint32_t w = *original(a);
        if (w >> 26 != 0x25) continue;
        uint64_t t = a + (uint64_t)((int64_t)((uint64_t)w << 38) >> 36), off = 1;
        if (!text_of(t) || !text_of(t + 12)) continue;
        uint32_t s0 = *original(t), s1 = *original(t + 4);
        if ((s0 & 0x9F00001F) != 0x90000010 || (s1 & 0xFFC003FF) != 0xF9400211 || *original(t + 12) != 0xD61F0220) continue;
        int64_t pages = (int64_t)((uint64_t)((s0 >> 5 & 0x7FFFF) << 2 | (s0 >> 29 & 3)) << 43) >> 43;
        uint64_t to = *(const uint64_t *)(uintptr_t)((t & ~0xFFFull) + (uint64_t)(pages * 4096) + (s1 >> 10 & 0xFFF) * 8);
        const char *s = hle_name(to);
        if (!s) s = loader_symbol_at(to, &off), s = off ? NULL : s;
        if (s && (!strcmp(s, "setjmp") || !strcmp(s, "_setjmp"))) return true;
    }
    return false;
}

static const char *why_not(uint64_t lo, uint64_t hi, GuestFn f) {
    if (!f || !entry_of(f)) return "its entry can't be patched";
    if (hle_name(lo)) return "the runtime has its own";
    if (lo >= g_modules[0].base && lo < g_modules[0].base + g_modules[0].size) {
        if (g_game_is_la) return "not in this game";
        static const struct { uint8_t id; const uint32_t *at; int n; } builds[] = {  // (the build ID's first byte)
            {0x72, patched_100, sizeof patched_100 / 4}, {0x8a, patched_200, sizeof patched_200 / 4}, {0xb1, patched_202, sizeof patched_202 / 4}};
        const uint64_t base = g_modules[0].base;
        for (int b = 0; b < 3; b++)
            for (int i = 0; i < builds[b].n && builds[b].id == g_main_build_id[0]; i++)
                if (base + builds[b].at[i] >= lo && base + builds[b].at[i] < hi) return "the runtime changes it too";
    }
    return calls_setjmp(lo, hi) ? "it calls setjmp" : NULL;
}

// The words go into the guest's memory and every view of it (code a mod makes, a constant, an instruction inside a
// function of the game). Such a function runs in the interpreter from the end of this pass on (settle).
static bool word_ok(uint64_t at, uint32_t w, bool data) {
    const Module *m = text_of(at);
    if (!m) {  // (constants too, but not a module's variables: the game writes those itself, the view is an old copy)
        for (int i = 0; i < g_nmodules && !m; i++)
            if (at - g_modules[i].base - g_modules[i].ro_off < g_modules[i].ro_size) m = &g_modules[i];
        if (!m) return false;
    } else if (m - g_modules < 2 && *original(at)) {
        uint64_t lo, hi;
        if (!dispatch_span(at, &lo, &hi)) return false;
        int i = 0;
        while (i < nchanged && changed[i].lo != lo) i++;
        if (i == nchanged) {
            if (i == (int)(sizeof changed / sizeof *changed)) return false;
            GuestFn f = dispatch_lookup(lo);
            changed[nchanged++] = (__typeof__(changed[0])){lo, hi, f, why_not(lo, hi, f), false};
            if (changed[i].why)
                LOG("[mods] %llx can't be changed inside: %s\n", (unsigned long long)lo, changed[i].why);
        }
        if (changed[i].why && w != *original(at)) return false;  // (its own words can always come back)
        if (!data && w != *original(at) && !interp_known(w) && interp_known(*original(at))) return false;
    }
    return keep_page(at);
}
static bool code_write(uint64_t at, const uint32_t *w, int n) {
    extern void kernel_code_write(uint64_t at, uint32_t w);  // kernel.c
    uint64_t to;
    for (int i = 0, data = 0; i < n; i++, data--) {
        const uint32_t jump[4] = {w[i], i + 1 < n ? w[i + 1] : 0};
        if (data <= 0 && jump_at(jump, 4, 0, &to) == 4) {  // (its address: the last two of four words)
            // (written by halves so far, or cut off by the end of this view's part)
            if (jump_at(w + i, n - i, 0, &to) != 4 || (!text_of(to) && !hle_name(to))) return false;
            data = 4;
        }
        if (!word_ok(at + 4ull * i, w[i], data == 1 || data == 2)) return false;
    }
    for (int i = 0; i < n; i++) kernel_code_write(at + 4ull * i, w[i]);
    return true;
}

static void settle(void) {
    for (int i = 0; i < nchanged; i++) {
        bool on = false;
        for (uint64_t a = changed[i].lo; a < changed[i].hi && !on && !changed[i].why; a += 4)
            on = *(const uint32_t *)(uintptr_t)a != *original(a);
        if (on == changed[i].on) continue;
        Entry *e = entry_of(changed[i].f);
        GuestFn run = on ? code_at(changed[i].lo) : past_pad(changed[i].f);
        bool ok = e && run;
        if (ok) aim(e->code, run), ok = entry_set(e);
        if (!ok) {  // (codes[] is full: said once, and not tried again)
            if (e) aim(e->code, past_pad(changed[i].f));
            changed[i].why = run ? "its entry can't be patched" : "no room for more changed code";
            LOG("[mods] %llx goes on as it was: %s\n", (unsigned long long)changed[i].lo, changed[i].why);
            continue;
        }
        changed[i].on = on;
        LOG("[mods] %llx (%d instructions): %s\n", (unsigned long long)changed[i].lo, (int)((changed[i].hi - changed[i].lo) / 4),
            on ? "changed inside, interpreted from now on" : "as it was again");
    }
}

RT_ON_RESET(codehooks_reset) {
    int n = 0;
    for (int i = nentries; i-- > 0;) if (entries[i].in) entry_store((uint8_t *)(void *)entries[i].f, PAD), n++;
    for (int i = nswaps; i-- > 0;) hle_swap_impl(swaps[i].name, swaps[i].was);
    if (n || nswaps) LOG("[mods] reboot: %d entries and %d host functions restored\n", n, nswaps);
    nentries = nswaps = nchanged = ncodes = nkept = g_failed = 0;
    for (int i = 0; i < KEPT; i++)
        if (kept[i].page) kept[i].page = 0, free(kept[i].was);
    hooks_reset();
}

// A runtime feature's own hook (not a mod's: Pokémon Z-A's ultrawide view, hle/widescreen.c): the lifted function at
// guest addr runs `to` from now on (until a reboot, codehooks_reset); `to` runs the original through the returned
// body (the function past its pad). NULL: no lifted function there, or no entry pad (game code built before code mods).
static pthread_mutex_t hooks_lock = PTHREAD_MUTEX_INITIALIZER;  // (the thunks and entries[]: one writer at a time)

// With the body stored in *body before the function is patched: another thread may be in it by the next instruction,
// and `to` calls *body. False: not patched (*body NULL). A mod's hook on the same function stays, whichever came first:
// the runtime's own is under it, what the mod calls as the original. Two of the runtime's: the second calls the first.
static bool entry_body(uint64_t addr, GuestFn to, GuestFn *body, bool unhooked) {
    GuestFn f = dispatch_lookup(addr);
    pthread_mutex_lock(&hooks_lock);
    Entry *e = f ? entry_of(f) : NULL;
    if (e && unhooked && e->in) e = NULL;
    if (e) {
        GuestFn was = e->own;
        // (no code mod loaded: nothing will change the function inside, straight on)
        __atomic_store_n(body, was ? was : g_nmodules > 2 ? as_fn(e->code) : past_pad(f), __ATOMIC_SEQ_CST);
        e->own = to;
        if (!entry_set(e)) e->own = was, e = NULL;
    }
    if (!e) *body = NULL;
    pthread_mutex_unlock(&hooks_lock);
    return e != NULL;
}
GuestFn codehooks_entry(uint64_t addr, GuestFn to) {
    GuestFn body;
    return entry_body(addr, to, &body, false) ? body : NULL;
}
bool codehooks_entry_body(uint64_t addr, GuestFn to, GuestFn *body) { return entry_body(addr, to, body, false); }
// The same, but a function that is hooked already (a mod's hook) is left alone: false.
bool codehooks_entry_unhooked(uint64_t addr, GuestFn to, GuestFn *body) { return entry_body(addr, to, body, true); }

// Whether codehooks_entry_body can hook the function there: known before it is tried (an option's row and its files go by it)
bool codehooks_entry_ok(uint64_t addr) {
    const uint8_t *p = (const uint8_t *)(void *)dispatch_lookup(addr);
    return p && !((uintptr_t)p & 7) && (!memcmp(p, PAD, ENTRY_PAD) || p[0] == 0xE9);  // (0xE9: hooked)
}

static bool blank(uint64_t a) { return *original(a) == 0; }
bool codehooks_blank(uint64_t pc) {  // (dispatch.c) inside a code mod, and nothing but zeros was loaded there
    return mod_of(pc) >= 0 && blank(pc);
}
GuestFn codehooks_known(uint64_t pc) { return code_known(pc); }  // (dispatch.c, before it looks at what mods wrote since)
GuestFn codehooks_code_at(uint64_t pc) {  // (dispatch.c) what runs the code there, where no lifted function starts
    GuestFn f = code_known(pc);
    if (f) return f;
    pthread_mutex_lock(&hooks_lock);
    f = code_at(pc);
    uint64_t lo, hi;
    const char *why = f && *original(pc) && dispatch_span(pc, &lo, &hi) && lo != pc ? why_not(lo, hi, dispatch_lookup(lo)) : NULL;
    pthread_mutex_unlock(&hooks_lock);
    if (why) LOG("[mods] a jump into %llx, a function that shouldn't be interpreted: %s\n", (unsigned long long)pc, why);
    return f;
}
// (interp_run.c) A call that a mod wrote, not in place of another call, to its own code: a stub that saves and restores
// every register itself (exlaunch's exl_inline_hook_impl). The code around it goes on with all of them, and a lifted
// function gives back only those a callee has to (tools/localregs.py): the stub is interpreted too. NULL: any other call.
GuestFn codehooks_stub(uint64_t pc, uint64_t to) {
    const uint32_t was = *original(pc);
    if (*(const uint32_t *)(uintptr_t)pc == was || was >> 26 == 0x25 || (was & 0xFFFFFC1F) == 0xD63F0000) return NULL;
    return mod_of(to) >= 0 && !blank(to) ? codehooks_code_at(to) : NULL;
}
static const HookOps GAME_OPS = {identity, dispatch_lookup, mod_of, hle_name, hle_swap, patch_entry, override, rt_log, blank,
#if defined(__x86_64__)
                                 original, code_write, code_at, body
#endif
};

static bool g_again;  // (a hook that couldn't be put in: the next pass takes everything, a few times)
static void pass(const CodeAlias *al, int n) {  // (hooks_lock held)
    HookStats st;
    hooks_apply(al, n, &GAME_OPS, &st);
    settle();
    if (st.failed) g_failed++;
    g_again = st.failed && g_failed < 20;
    if (st.applied || st.mid || st.unknown || st.stubs || (st.failed && g_failed < 20) || st.removed || st.written)
        LOG("[mods] hooks: applied %d, words written %d, not applied %d, unknown target %d, trampolines %d, not patched %d, "
            "taken out %d (%d views)\n", st.applied, st.written, st.mid, st.unknown, st.stubs, st.failed, st.removed, n);
}

static void capture(void) {  // (hooks_lock held: any thread's svcUnmapProcessMemory, and codehooks_entry, one at a time)
    CodeAlias al[MAX_CODE_ALIAS];
    int n = kernel_code_aliases(al, MAX_CODE_ALIAS);
    uint64_t one, size;
    for (int i = 0; i < n; i++) plat_written_pages(al[i].dst, al[i].size, &one, 1, &size);  // (hooks_poll: from here on)
    pass(al, n);
}
void hooks_capture(void) {
    if (g_nmodules <= 2) return;
    pthread_mutex_lock(&hooks_lock);
    capture();
    pthread_mutex_unlock(&hooks_lock);
}
// The view at dst goes, what was written there taken first: under the lock, or a pass would read what comes there next
void hooks_unmap(uint64_t dst, void (*remove)(uint64_t dst)) {
    pthread_mutex_lock(&hooks_lock);
    if (g_nmodules > 2) capture();
    CodeAlias al[MAX_CODE_ALIAS];
    for (int i = kernel_code_aliases(al, MAX_CODE_ALIAS); i-- > 0;)
        if (al[i].dst == dst) { hooks_view_gone(&al[i], &GAME_OPS); break; }
    remove(dst);
    pthread_mutex_unlock(&hooks_lock);
}

// Ten times a second (objects.c, the game's present): only the pages written since, by the system's page write tracking.
// Without it (Linux before 6.7), a few MB each time.
void hooks_poll(void) {
    static uint64_t next, sweep;
    if (g_nmodules <= 2 || plat_now_ns() < next || pthread_mutex_trylock(&hooks_lock)) return;
    next = plat_now_ns() + 100000000;
    CodeAlias al[MAX_CODE_ALIAS], part[MAX_CODE_ALIAS];
    int n = kernel_code_aliases(al, MAX_CODE_ALIAS), np = 0;
    uint64_t total = 0, pages[64], page = 0;
    for (int i = 0; i < n; i++) total += al[i].size;
    if (total) sweep %= total;
    for (int i = 0; i < n; i++) {
        int k = plat_written_pages(al[i].dst, al[i].size, pages, 64, &page);
        uint64_t lo = 0, hi = al[i].size;
        if (k < 0) {
            uint64_t before = 0;
            for (int j = 0; j < i; j++) before += al[j].size;
            lo = sweep > before ? sweep - before : 0, hi = sweep + 0x400000 > before ? sweep + 0x400000 - before : 0;
        } else if (k < 64) {
            for (lo = ~0ull, hi = 0; k-- > 0;) {
                uint64_t o = pages[k] > al[i].dst ? pages[k] - al[i].dst : 0;
                if (o < lo) lo = o;
                if (o + page > hi) hi = o + page;
            }
        }
        if (hi > al[i].size) hi = al[i].size;
        if (lo >= hi) continue;
        // (a hook may cross into the page beside it; a mod's own code whole: its trampolines are found from the start)
        lo = lo > 0x1000 && mod_of(al[i].src) < 0 ? (lo - 0x1000) & ~0xFFFull : 0;
        hi = hi + 0x1000 < al[i].size && mod_of(al[i].src) < 0 ? hi + 0x1000 : al[i].size;
        part[np++] = (CodeAlias){al[i].dst + lo, al[i].src + lo, hi - lo};
    }
    if (page == 0) sweep += 0x400000;
    if (np) pass(g_again ? al : part, g_again ? n : np);
    pthread_mutex_unlock(&hooks_lock);
}

// (the dispatch miss inside a code mod, before its FATAL: what the mod wrote there, for a stub hooks_apply didn't match)
void hooks_explain(uint64_t pc) {
    CodeAlias al[MAX_CODE_ALIAS];
    int n = kernel_code_aliases(al, MAX_CODE_ALIAS);
    for (int i = 0; i < n; i++) {
        if (pc < al[i].src || pc + 64 > al[i].src + al[i].size) continue;
        const uint32_t *w = (const uint32_t *)(uintptr_t)(al[i].dst + (pc - al[i].src));
        LOG("[mods] %llx as written (view %llx): %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x\n",
            (unsigned long long)pc, (unsigned long long)al[i].dst, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], w[8], w[9],
            w[10], w[11]);
    }
}
