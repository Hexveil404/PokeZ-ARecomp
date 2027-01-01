// Guest address -> recompiled function lookup, and host (HLE) function registry.
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <string.h>
#include <unistd.h>

#include "codemods.h"
#include "gamelib.h"
#include "hle.h"
#include "game_addresses.h"

typedef struct { const uint64_t *addrs; const GuestFn *fns; uint64_t count, lo, hi; } FnTable;
static FnTable tables[2 + CODE_MODS];  // main, sdk, code mods' (dispatch_add_table; runtime/codemods.h)
static int ntables;

// HLE stubs live at fake addresses HLE_BASE + 16*i
#define MAX_HLE 4096
typedef struct { const char *name; HostFn fn; } HleSlot;
static HleSlot hle_slots[MAX_HLE];
static int hle_count;

// Overrides of recompiled guest functions (by address)
#define MAX_OVERRIDE 2048
static struct { uint64_t addr; HostFn fn; const char *name; } overrides[MAX_OVERRIDE];
static _Atomic unsigned g_dcache_gen;  // (bumped by hle_override: every thread's dispatch cache is dropped - rt_dispatch)
static int override_count;

// Host implementations registered by name (runtime/hle/*.c fill this via HLE_FUNC)
typedef struct { const char *name; HostFn fn; } HleImpl;
#ifdef __APPLE__
extern const HleImpl __start_hle_impls[] __asm__("section$start$__DATA$__hle_impls");
extern const HleImpl __stop_hle_impls[] __asm__("section$end$__DATA$__hle_impls");
#elif defined(__linux__)
extern const HleImpl __start_hle_impls[], __stop_hle_impls[];  // (ELF: defined by the linker)
#else
// PE/COFF: the linker sorts .hle$a < .hle$m (entries, hle.h) < .hle$z by the text after '$'.
__attribute__((section(".hle$a"), used)) static const HleImpl __start_hle_impls[1];
__attribute__((section(".hle$z"), used)) static const HleImpl __stop_hle_impls[1];
#endif

HostFn hle_lookup_impl(const char *name) {
    const char *skip = getenv("LARECOMP_HLE_SKIP");  // debugging: disable HLE for names containing this
    if (skip && strstr(name, skip)) return NULL;
    const HleImpl *start = __start_hle_impls, *stop = __stop_hle_impls;
    __asm__("" : "+r"(start), "+r"(stop));  // separate objects: keep the compiler from reasoning about them
    for (const HleImpl *p = start; p < stop; p++)
        if (p->name && !strcmp(p->name, name)) return p->fn;
    return NULL;
}

static void hle_unimplemented(Cpu *c);

uint64_t hle_register(const char *name, HostFn fn) {
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;  // (guest threads register too, while others call: dispatch_slow)
    pthread_mutex_lock(&lock);
    int i = 0;
    while (i < hle_count && strcmp(hle_slots[i].name, name)) i++;
    if (i == hle_count) {
        if (hle_count == MAX_HLE) FATAL("too many HLE stubs\n");
        hle_slots[i].name = strdup(name);
        hle_slots[i].fn = fn;
        __atomic_store_n(&hle_count, i + 1, __ATOMIC_RELEASE);  // (the slot filled first)
    }
    pthread_mutex_unlock(&lock);
    return HLE_BASE + 16ull * i;
}

// (diagnostics) the host function behind an HLE stub address, NULL if pc isn't one
const char *hle_name_at(uint64_t pc) {
    if (pc < HLE_BASE || pc >= HLE_BASE + HLE_SIZE) return NULL;
    int i = (int)((pc - HLE_BASE) / 16);
    return i < hle_count ? hle_slots[i].name : NULL;
}

// A host-implemented function's slot runs fn from now on (a code mod hooked it: runtime/hle/codehooks_rt.c): the
// function it ran before, NULL if no slot has that name. (Its HLE path isn't cached: the next call sees it.)
HostFn hle_swap_impl(const char *name, HostFn fn) {
    for (int i = 0; i < hle_count; i++)
        if (!strcmp(hle_slots[i].name, name)) { HostFn was = hle_slots[i].fn; hle_slots[i].fn = fn; return was; }
    return NULL;
}

void hle_override(uint64_t addr, HostFn fn, const char *name) {
    if (override_count == MAX_OVERRIDE) FATAL("too many overrides\n");
    overrides[override_count].addr = addr;
    overrides[override_count].fn = fn;
    overrides[override_count].name = name;
    override_count++;
    atomic_fetch_add(&g_dcache_gen, 1);  // (every thread drops what it cached: rt_dispatch)
}

static __thread uint64_t unimpl_pc;
static int unimpl_counts[MAX_HLE];
static void hle_unimplemented(Cpu *c) {
    int i = (int)((unimpl_pc - HLE_BASE) / 16);
    if (unimpl_counts[i]++ < 3)
        LOG("[hle] UNIMPLEMENTED %s (x0=%llx x1=%llx lr=%llx) -> returning 0\n", hle_slots[i].name, (unsigned long long)c->x[0],
            (unsigned long long)c->x[1], (unsigned long long)c->x[30]);
    c->x[0] = 0;
}

uint64_t guest_sym(const char *name) {
    // small cache: callers pass string literals, so pointer identity is a good key
    static struct { const char *name; uint64_t addr; } cache[64];
    static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&m);
    for (int i = 0; i < 64 && cache[i].name; i++)
        if (cache[i].name == name) { uint64_t a = cache[i].addr; pthread_mutex_unlock(&m); return a; }
    pthread_mutex_unlock(&m);
    uint64_t a = loader_find_symbol(name);
    if (!a) FATAL("guest symbol %s not found\n", name);
    pthread_mutex_lock(&m);
    for (int i = 0; i < 64; i++) if (!cache[i].name) { cache[i].name = name; cache[i].addr = a; break; }
    pthread_mutex_unlock(&m);
    return a;
}

static uint64_t hle_next = HLE_HEAP;
RT_ON_RESET(hle_heap_reset) { hle_next = HLE_HEAP; }  // (guest memory, wiped by the reboot)
RT_ON_RESET(hle_override_reset) { override_count = 0; }  // (code mods' trampolines only: they hook again each boot)

// A host-implemented function's own address in the game's / the SDK's code, called by a code mod through a pointer
// (loader.c loader_ro_modules: what they look up through rtld), runs its slot - the host's code, or the mod hook that
// took the slot - as an import's call does, not the lifted code. Never cached (as the slots): a hook may swap it.
#define MAX_ALIAS 512
static struct { uint64_t addr; int slot; } aliases[MAX_ALIAS];
static int alias_count;
RT_ON_RESET(hle_alias_reset) { alias_count = 0; }
void hle_alias(uint64_t addr, uint64_t stub) {
    if (alias_count == MAX_ALIAS || stub < HLE_BASE || stub >= HLE_BASE + HLE_SIZE) return;
    aliases[alias_count].addr = addr;
    aliases[alias_count++].slot = (int)((stub - HLE_BASE) / 16);
    atomic_fetch_add(&g_dcache_gen, 1);
}

void *hle_alloc(uint64_t size) {
    static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&m);
    uint64_t a = hle_next;
    hle_next += (size + 63) & ~63ull;
    if (hle_next > HLE_HEAP + HLE_HEAP_SIZE) FATAL("HLE heap exhausted\n");
    pthread_mutex_unlock(&m);
    plat_commit(a, size);
    memset((void *)a, 0, size);
    return (void *)a;
}

void dispatch_init(void) {  // (after gamelib_load)
    const GameLibTables *g = gamelib_tables();
    uint64_t nm = *g->main_count, ns = *g->sdk_count;
    tables[0] = (FnTable){g->main_addrs, g->main_fns, nm, g->main_addrs[0], g->main_addrs[nm - 1]};
    tables[1] = (FnTable){g->sdk_addrs, g->sdk_fns, ns, g->sdk_addrs[0], g->sdk_addrs[ns - 1]};
    ntables = 2;  // (a reboot: the code mods add theirs again, runtime/codemods.c)
}

bool dispatch_add_table(const uint64_t *addrs, const GuestFn *fns, uint64_t count) {
    if (ntables == (int)(sizeof tables / sizeof *tables) || !count) return false;
    tables[ntables++] = (FnTable){addrs, fns, count, addrs[0], addrs[count - 1]};
    return true;
}

GuestFn dispatch_lookup(uint64_t addr) {
    for (int t = 0; t < ntables; t++) {
        FnTable *ft = &tables[t];
        if (addr < ft->lo || addr > ft->hi) continue;
        uint64_t lo = 0, hi = ft->count;
        while (lo < hi) {
            uint64_t mid = (lo + hi) / 2;
            if (ft->addrs[mid] < addr) lo = mid + 1;
            else hi = mid;
        }
        if (lo < ft->count && ft->addrs[lo] == addr) return ft->fns[lo];
    }
    return NULL;
}

// The function around pc (the last start up to it, and the next one or the end of its module's code)
bool dispatch_span(uint64_t pc, uint64_t *lo, uint64_t *hi) {
    for (int m = 0; m < g_nmodules; m++) {
        uint64_t text = g_modules[m].base + g_modules[m].text_off, end = text + g_modules[m].text_size;
        if (pc < text || pc >= end) continue;
        for (int t = 0; t < ntables; t++) {
            FnTable *ft = &tables[t];
            if (ft->lo < text || ft->lo > pc) continue;
            uint64_t a = 0, b = ft->count;  // (the first start past pc)
            while (a < b) {
                uint64_t mid = (a + b) / 2;
                if (ft->addrs[mid] <= pc) a = mid + 1;
                else b = mid;
            }
            *lo = ft->addrs[a - 1], *hi = a < ft->count ? ft->addrs[a] : end;
            return true;
        }
    }
    return false;
}

// Small direct-mapped cache in front of the binary search
#define DCACHE 4096
// (the address's higher bits mixed in: with the low ones alone, functions 16 KB apart shared a slot and took turns)
#define DCACHE_SLOT(pc) ((unsigned)((pc) >> 2 ^ (pc) >> 14) & (DCACHE - 1))
// An override installed after a function's first call (the clock's channel getter, framepace.c: found from the game's
// own frame loop, long after its first use) was never seen by a thread that had it cached. hle_override bumps the
// generation, and a thread whose cache is older empties it at its next dispatch (one load of a line nothing writes
// while playing).
// (one struct: rt_dispatch finds the thread's storage once)
static __thread struct {
    unsigned gen;  // (g_dcache_gen: with the overrides, above)
    struct { uint64_t addr; GuestFn fn; } e[DCACHE];
} dcache;

// Guest setjmp sites of this thread (cpu.h RtJmp): one per guest jmp_buf. A site whose function has returned is never
// told to us, so the table fills with dead ones; it used to replace them in turn, the oldest first - and the oldest is
// the outermost try, still live: #342 (2.0.2, after 20 and 48 min) was f_70017ad8c0's try 3.4 KB under the top of the
// main thread's stack, replaced after 32 other jmp_bufs, and the game's longjmp back to it found nothing: "no function
// at 70017ad904" (its setjmp's return). Now a dead site goes first: one of the same stack (its Cpu: each fiber has its
// own, runtime/hle/fiber.c - kept beside the table, cpu.h's RtJmp is in the game code's id) deeper than where this
// setjmp is called from. All live: the deepest of this stack (the most recent, the likeliest to end soon), never the
// outermost. A longjmp also drops the sites under the one it goes to. "[setjmp]" logs a live site replaced (the next
// crash of this kind would say so).
#define NJMP 64
static __thread RtJmp jmps[NJMP];
static __thread Cpu *jmp_cpu[NJMP];
static __thread unsigned jmp_next;
RtJmp *rt_setjmp_site(Cpu *c, uint64_t ret) {
    RtJmp *j = NULL;
    for (int i = 0; i < NJMP && !j; i++) if (jmps[i].buf == c->x[0]) j = &jmps[i];
    for (int i = 0; i < NJMP && !j; i++)  // free, or dead: its frame has returned (deeper than this one, same stack)
        if (!jmps[i].buf || (jmp_cpu[i] == c && jmps[i].sp < c->sp)) j = &jmps[i];
    if (!j) {
        int deep = -1;
        for (int i = 0; i < NJMP; i++)
            if (jmp_cpu[i] == c && (deep < 0 || jmps[i].sp < jmps[deep].sp)) deep = i;
        j = deep >= 0 ? &jmps[deep] : &jmps[jmp_next++ % NJMP];
        static int nlog;
        if (nlog++ < 5)
            LOG("[setjmp] %d live sites on this thread: replaced the one for %llx (sp %llx)\n", NJMP,
                (unsigned long long)j->ret, (unsigned long long)j->sp);
    }
    jmp_cpu[j - jmps] = c;
    j->buf = c->x[0], j->ret = ret, j->sp = c->sp;
    return j;
}

// Pokemon Z-A, main 8A1C86C437394B69 (2.0.0; 2.0.2 below): two start-up steps that the game only reaches through pointers, on different
// threads. f_7000ac2a2c stores a delegate in the object at 0x7006109cc0 (+0xc0), but silently does nothing if that object
// isn't ready yet (its flag at +0x140); f_7000bbb0dc then calls the delegate (f_7000bbb174) without checking it. So a step
// that came too early ends much later in "no function at 0 (lr=7000bbb1ac)": #101 #111, both on a slow first start, both
// gone on the next one. Here the object is ready ~0.7 s before the store, and a store 3 s late only delays the call.
// Skipping the empty delegate is no way out (the game then stays on an empty screen for good), so each step waits for
// what it needs, within reason. The "[boot]" lines tell which case a report was. LARECOMP_BOOT_DELEGATE_WAIT=0: no waits.
// LARECOMP_TEST_OBJECT_LATE=<ms>: the object seems not ready at the first step for that long (with no waits: the crash).
// The same two steps on 2.0.2 (main B1F12FD919EAE86A): #157's "accessing 0" at lr 7000bb9d9c is f_7000bb9d64+0x38, the
// twin of 2.0.0's f_7000bbb174+0x38. Found by matching the functions (immediates masked: 20 of 20 / 19 of 20 words)
// and the object's adrp+add in both the store and the call - the code around them is the same, so are the offsets.
// #220 (2.0.0, i9-13900KF + RTX 4090): the call came first and the store never came in 30 s - the main thread was the
// one waiting, and the store evidently needs it to go on, so the wait itself held the store back; after it, the same
// "no function at 0" (and, killed during the wait, "PLAY does nothing"). So the call waits only a little
// (LARECOMP_BOOT_DELEGATE_WAIT_MS, default 2000: a store that is merely late, as #101 #111), then runs its step
// without the delegate - everything else it starts goes on - and the delegate's own call (f_7000bbb174 / f_7000bb9d64,
// the step's last call: + 0x98, the same in both builds) waits for the store and is made by the store's thread right
// after it stores. LARECOMP_BOOT_DELEGATE_DEFER=0: the old 30 s wait. LARECOMP_TEST_STORE_LATE=<ms> (test): the store
// waits that long before storing, so the call comes first.
// 1.0.0 (main 7222E13ECF6ADB32) has the same race: #276 crashed at "host pc 0", lr 7000480c50 = f_7000480c18+0x38 with
// x0 = 7005f0f5c0 (the object + 0xc0). The store is f_7000a3e9bc (the twin of 2.0.0's f_7000ac2a2c, line for line:
// object 0x7005f0f500, ready flag +0x140, delegate +0xc0) and the step is f_7000480b9c, which ends in a tail call of
// the delegate's call f_7000480c18 (+0x7c here: 1.0.0's step makes one call less). Both reached only through pointers.
typedef struct { uint8_t id[8]; uint64_t obj, set, use, call; } BootDelegate;  // (call: the delegate's call, from use)
static const BootDelegate boot_delegates[] = {
    {{0x72, 0x22, 0xE1, 0x3E, 0xCF, 0x6A, 0xDB, 0x32}, 0x7005f0f500ull, 0x7000a3e9bcull, 0x7000480b9cull, 0x7c},  // 1.0.0
    {{0x8A, 0x1C, 0x86, 0xC4, 0x37, 0x39, 0x4B, 0x69}, 0x7006109cc0ull, 0x7000ac2a2cull, 0x7000bbb0dcull, 0x98},  // 2.0.0
    {{0xB1, 0xF1, 0x2F, 0xD9, 0x19, 0xEA, 0xE8, 0x6A}, 0x700610ecc0ull, 0x7000ac321cull, 0x7000bb9cccull, 0x98},  // 2.0.2
};
static const BootDelegate *g_bd;  // (this game's entry: boot_delegate_build)
// (a step call that went on without its delegate: running it, or its delegate's call waiting for the store)
enum { BD_NONE, BD_RUNNING, BD_DEFERRED };
static int g_bd_state;
static pthread_mutex_t g_bd_lock = PTHREAD_MUTEX_INITIALIZER;
#define BOOT_DELEGATE_OBJ (g_bd->obj)
#define BOOT_DELEGATE_SET (g_bd->set)
#define BOOT_DELEGATE_USE (g_bd->use)
#define BOOT_DELEGATE_CALL (g_bd->use + g_bd->call)
#define BOOT_OBJ_READY ((volatile uint32_t *)(uintptr_t)(BOOT_DELEGATE_OBJ + 0x140))
#define BOOT_OBJ_DONE ((volatile uint8_t *)(uintptr_t)(BOOT_DELEGATE_OBJ + 0x100))
#define BOOT_OBJ_FN ((volatile uint64_t *)(uintptr_t)(BOOT_DELEGATE_OBJ + 0xc0 + 0x20))
static bool boot_delegate_build(void) {
    if (g_game_is_la) return false;
    if (!g_bd)
        for (size_t i = 0; i < sizeof boot_delegates / sizeof *boot_delegates; i++)
            if (!memcmp(g_main_build_id, boot_delegates[i].id, 8)) g_bd = &boot_delegates[i];
    return g_bd != NULL;
}
static bool boot_wait_on(void) {
    const char *e = getenv("LARECOMP_BOOT_DELEGATE_WAIT");
    return !(e && !atoi(e));
}
static void boot_wait(const char *what, volatile uint32_t *r32, volatile uint64_t *r64, uint64_t max_ns) {
    uint64_t t0 = plat_now_ns();
    while (!(r32 ? *r32 != 0 : *r64 != 0) && plat_now_ns() - t0 < max_ns) plat_sleep_until_ns(plat_now_ns() + 1000000);
    LOG("[boot] %s %s after %.0f ms\n", what, (r32 ? *r32 != 0 : *r64 != 0) ? "came" : "still missing", (double)(plat_now_ns() - t0) / 1e6);
}
static void *boot_object_back(void *arg) {
    plat_sleep_until_ns(plat_now_ns() + (uint64_t)(uintptr_t)arg * 1000000);
    *BOOT_OBJ_READY = 1;
    return NULL;
}
static void boot_delegate_set(Cpu *c) {
    const char *late = getenv("LARECOMP_TEST_OBJECT_LATE");
    static bool tested;
    if (late && !tested) {
        tested = true, *BOOT_OBJ_READY = 0;
        pthread_t t;
        pthread_create(&t, NULL, boot_object_back, (void *)(uintptr_t)atoll(late));
        pthread_detach(t);
    }
    LOG("[boot] step store: object ready %u, delegate %llx\n", *BOOT_OBJ_READY, (unsigned long long)*BOOT_OBJ_FN);
    if (getenv("LARECOMP_TEST_NULL_GETTER")) {  // (test, #274: the listed getter called with no object, here, once)
        extern bool rt_null_getter_test(Cpu *c);
        rt_null_getter_test(c);
    }
    if (!*BOOT_OBJ_READY && boot_wait_on()) boot_wait("the object", BOOT_OBJ_READY, NULL, 30000000000ull);
    const char *sl = getenv("LARECOMP_TEST_STORE_LATE");
    if (sl) plat_sleep_until_ns(plat_now_ns() + (uint64_t)atoll(sl) * 1000000);
    dispatch_lookup(BOOT_DELEGATE_SET)(c);
    // (a call that went on without the delegate: its delegate's call is made here, now that it is stored)
    pthread_mutex_lock(&g_bd_lock);
    bool run = g_bd_state == BD_DEFERRED && *BOOT_OBJ_FN;
    if (run) g_bd_state = BD_NONE;
    pthread_mutex_unlock(&g_bd_lock);
    if (run) {
        uint64_t ret = c->x[0];  // (the store's own result, 1)
        LOG("[boot] the delegate stored after its step: called now, on the storing thread\n");
        c->x[0] = BOOT_DELEGATE_OBJ;
        dispatch_lookup(BOOT_DELEGATE_CALL)(c);
        c->x[0] = ret;
    }
}
static void boot_delegate_use(Cpu *c) {
    LOG("[boot] step call: object ready %u, delegate %llx, done %u\n", *BOOT_OBJ_READY, (unsigned long long)*BOOT_OBJ_FN, *BOOT_OBJ_DONE);
    const char *df = getenv("LARECOMP_BOOT_DELEGATE_DEFER"), *wm = getenv("LARECOMP_BOOT_DELEGATE_WAIT_MS");
    bool defer = !(df && !atoi(df)) && dispatch_lookup(BOOT_DELEGATE_CALL);
    uint64_t wait_ns = defer ? (uint64_t)(wm ? atoll(wm) : 2000) * 1000000 : 30000000000ull;
    if (!*BOOT_OBJ_DONE && !*BOOT_OBJ_FN && boot_wait_on()) boot_wait("the delegate", NULL, BOOT_OBJ_FN, wait_ns);
    // (LARECOMP_TEST_DELEGATE_LATE=1, test: the delegate reads as not stored here - the step without it, then its call)
    bool pretend = getenv("LARECOMP_TEST_DELEGATE_LATE") != NULL;
    pthread_mutex_lock(&g_bd_lock);
    bool later = defer && !*BOOT_OBJ_DONE && (!*BOOT_OBJ_FN || pretend);
    if (later) g_bd_state = BD_RUNNING;
    pthread_mutex_unlock(&g_bd_lock);
    if (!later) { dispatch_lookup(BOOT_DELEGATE_USE)(c); return; }
    // the step without its delegate's call: that call returns at once while the object reads "done"
    LOG("[boot] the delegate isn't stored yet: the step goes on, its call waits for the store (#220)\n");
    *BOOT_OBJ_DONE = 1;
    dispatch_lookup(BOOT_DELEGATE_USE)(c);
    *BOOT_OBJ_DONE = 0;
    pthread_mutex_lock(&g_bd_lock);
    bool now = *BOOT_OBJ_FN != 0;  // (stored while the step ran: called here)
    g_bd_state = now ? BD_NONE : BD_DEFERRED;
    pthread_mutex_unlock(&g_bd_lock);
    if (now) {
        LOG("[boot] the delegate was stored during the step: called now\n");
        c->x[0] = BOOT_DELEGATE_OBJ;
        dispatch_lookup(BOOT_DELEGATE_CALL)(c);
    }
}

// The same kind of start-up race elsewhere: a step reached only through a pointer that reads a global object without
// checking its ready flag - when the flag is 0 the game's own code picks address 0 + field, a sure crash. #271 (2.0.2,
// a first start with 158 s of shader preparation): f_7002c209d8+0x14c reads [0x700610db00 + 0xd0] behind the flag at
// +0x100 and crashed "accessing 0xd0" right after the boot delegate's store. It is a set-up step of the language selection
// (a first start, no save yet), and a job that a later frame starts makes the object (f_700065fc88).
// So the step must not wait here: the main thread waits for the step's job, no frame ends, and the object can't come (#557:
// 30 s, then the same crash, at every start). The step returns "done" (its w0) and its caller (f_7000fdb940) calls it again
// each frame until it says so; its own first lines say "not done" too when something is missing. That is the answer here until
// the flag is set. LARECOMP_BOOT_READY_WAIT=0: the step runs at once. LARECOMP_TEST_READY_LATE=<n> (test): its first n calls come too early.
// 2.0.0 keeps the wait (up to 30 s; then the step runs as before): its caller wasn't looked at.
typedef struct { uint8_t id[8]; uint64_t fn, flag; bool again; } ReadyWait;  // again: its caller calls it until it is done
static const ReadyWait ready_waits[] = {
    {{0x8A, 0x1C, 0x86, 0xC4, 0x37, 0x39, 0x4B, 0x69}, 0x7002c1e578ull, 0x7006108b00ull + 0x100, false},  // 2.0.0 (its twin)
    {{0xB1, 0xF1, 0x2F, 0xD9, 0x19, 0xEA, 0xE8, 0x6A}, 0x7002c209d8ull, 0x700610db00ull + 0x100, true},  // 2.0.2
};
static const ReadyWait *g_rw;
static int g_rw_known;  // (0 not looked up yet, 1 this build has one, -1 none)
static bool ready_wait_build(void) {
    if (!g_rw_known) {
        g_rw_known = -1;
        if (!g_game_is_la)
            for (size_t i = 0; i < sizeof ready_waits / sizeof *ready_waits; i++)
                if (!memcmp(g_main_build_id, ready_waits[i].id, 8)) g_rw = &ready_waits[i], g_rw_known = 1;
    }
    return g_rw_known > 0;
}
static void ready_wait_step(Cpu *c) {
    volatile uint32_t *flag = (volatile uint32_t *)(uintptr_t)g_rw->flag;
    static _Atomic int seen;
    static _Atomic uint64_t since, said;  // (when the step first came too early; the log's last line about it)
    const char *e = getenv("LARECOMP_BOOT_READY_WAIT");
    static _Atomic int late = -1;
    if (late < 0) late = getenv("LARECOMP_TEST_READY_LATE") ? atoi(getenv("LARECOMP_TEST_READY_LATE")) : 0;
    const bool early = !*flag || late > 0;
    if (late > 0) late--;
    if (!seen++) LOG("[boot] step %llx: its object ready %u\n", (unsigned long long)g_rw->fn, *flag);
    if (early && boot_wait_on() && !(e && !atoi(e))) {
        const unsigned long long fn = g_rw->fn, object = g_rw->flag - 0x100;
        if (!g_rw->again) {
            LOG("[boot] step %llx before its object (%llx) is ready: waiting for it (#271)\n", fn, object);
            boot_wait("the object", flag, NULL, 30000000000ull);
        } else {
            uint64_t now = plat_now_ns(), none = 0;
            if (atomic_compare_exchange_strong(&since, &none, now)) {
                said = now;
                LOG("[boot] step %llx before its object (%llx) is ready: put off until it is (#271 #557)\n", fn, object);
            } else if (now - said > 30000000000ull) {
                said = now;
                LOG("[boot] step %llx: its object (%llx) still missing after %.0f s\n", fn, object, (double)(now - since) / 1e9);
            }
            c->x[0] = 0;  // ("not done yet")
            return;
        }
    }
    uint64_t t0 = atomic_exchange(&since, 0);
    if (t0) LOG("[boot] the object came after %.0f ms\n", (double)(plat_now_ns() - t0) / 1e6);
    dispatch_lookup(g_rw->fn)(c);
}

// Mystery Gift diagnostics: once the game goes online for it (misc.c nifm_online), every main-module function first
// reached through a pointer (a cache miss here) is written to logs/mystery_gift_trace.log with its caller - the steps
// of the game's connection sequence, in order. Off otherwise; at most 20000 lines.
volatile int g_mg_trace;  // (misc.c: set when the connection is first reported)
static FILE *g_mg_f;
static int g_mg_lines;
static void mg_open(void) { if (!g_mg_f) g_mg_f = fopen("logs/mystery_gift_trace.log", "w"); }
void mg_calls_mark(const char *what);  // (fnprof.c)
void mg_trace_mark(const char *what) {  // (bcat.c, misc.c: what the services saw, between the calls)
    if (!g_mg_trace) return;
    mg_calls_mark(what);
    mg_open();
    if (g_mg_f) { fprintf(g_mg_f, "---- %s\n", what); fflush(g_mg_f); }
}
static void mg_trace(Cpu *c, uint64_t pc) {
    static uint64_t seen[1 << 15][2];
    if (!g_nmodules || pc < g_modules[0].base || pc >= g_modules[0].base + g_modules[0].size || g_mg_lines >= 60000) return;
    uint64_t lr = c->x[30];
    unsigned h = (unsigned)(((pc >> 2) ^ (lr * 0x9E3779B1u)) * 2654435761u) & ((1 << 15) - 1);
    for (unsigned i = 0; i < 64; i++, h = (h + 1) & ((1 << 15) - 1)) {
        if (seen[h][0] == pc && seen[h][1] == lr) return;
        if (!seen[h][0]) { seen[h][0] = pc, seen[h][1] = lr; break; }
    }
    mg_open();
    if (!g_mg_f) return;
    uint64_t b = g_modules[0].base, e = b + g_modules[0].size;
    fprintf(g_mg_f, "main+%llx <- %s%llx  x0=%llx x1=%llx\n", (unsigned long long)(pc - b), lr >= b && lr < e ? "main+" : "",
            (unsigned long long)(lr >= b && lr < e ? lr - b : lr), (unsigned long long)c->x[0], (unsigned long long)c->x[1]);
    if (++g_mg_lines % 64 == 0) fflush(g_mg_f);
}

__attribute__((noinline)) static GuestFn dispatch_slow(Cpu *c) {
    uint64_t pc = c->pc;
    if (g_mg_trace) mg_trace(c, pc);
    if (boot_delegate_build() && pc == BOOT_DELEGATE_SET) return boot_delegate_set;
    if (boot_delegate_build() && pc == BOOT_DELEGATE_USE) return boot_delegate_use;
    if (ready_wait_build() && pc == g_rw->fn) return ready_wait_step;
    if (pc >= HLE_BASE && pc < HLE_BASE + HLE_SIZE) {
        rt_unwind_point();  // (HLE calls aren't cached below, so every one passes here: a reboot's safe point)
        int i = (int)((pc - HLE_BASE) / 16);
        if (i < hle_count) {
            if (hle_slots[i].fn) return hle_slots[i].fn;
            unimpl_pc = pc;
            return hle_unimplemented;
        }
    }
    for (int i = 0; i < override_count; i++)
        if (overrides[i].addr == pc) return overrides[i].fn;
    for (int i = 0; i < alias_count; i++) {
        if (aliases[i].addr != pc) continue;
        // (a code mod's call only - the host's own wrappers call the SDK's code at its address, heaps.c: the lifted
        // code for them, uncached, so the next mod call still finds the alias)
        for (int m = 2; m < g_nmodules; m++)
            if (c->x[30] >= g_modules[m].base && c->x[30] < g_modules[m].base + g_modules[m].size)
                return hle_slots[aliases[i].slot].fn;
        GuestFn f = dispatch_lookup(pc);
        if (f) return f;
        break;
    }
    GuestFn f = dispatch_lookup(pc);
    // (a code mod's pool, zeros as it was loaded - its trampolines come later, through a view - may be lifted as an
    // all-zero function, udf #0: taken for a miss)
    extern bool codehooks_blank(uint64_t pc);  // (hle/codehooks_rt.c)
    bool blank = f && g_nmodules > 2 && codehooks_blank(pc);
    if (!f || blank) {
        for (int i = 0; i < NJMP; i++)  // a guest longjmp returning to its setjmp
            if (jmps[i].buf && jmps[i].ret == pc && jmps[i].sp == c->sp) {
                for (int k = 0; k < NJMP; k++)  // (the sites it jumps past are dead: deeper on this stack)
                    if (jmp_cpu[k] == c && jmps[k].buf && jmps[k].sp < c->sp) jmps[k].buf = 0;
                longjmp(jmps[i].host, 1);
            }
        for (int i = 0; i < NJMP; i++)  // (a setjmp's return without its site: say which part didn't match)
            if (jmps[i].buf && jmps[i].ret == pc)
                LOG("[setjmp] a site for %llx: sp %llx, this jump's %llx, %s\n", (unsigned long long)pc,
                    (unsigned long long)jmps[i].sp, (unsigned long long)c->sp, jmp_cpu[i] == c ? "same stack" : "another stack");
        if (g_nmodules > 2) {  // a code mod's trampoline written after the last hook pass, through a view it keeps mapped
            extern void hooks_capture(void);  // (exlaunch's pool: Lumiose Online's first "call the original")
            // code a mod wrote, or a jump into the middle of a function (an inline hook's way back): interpreted
            extern GuestFn codehooks_code_at(uint64_t pc), codehooks_known(uint64_t pc);
            if (!(f = codehooks_known(pc))) {
                hooks_capture();
                for (int i = 0; i < override_count; i++)
                    if (overrides[i].addr == pc) return overrides[i].fn;
                f = codehooks_code_at(pc);
            }
            if (f) {
                unsigned h = DCACHE_SLOT(pc);
                dcache.e[h].addr = pc;
                dcache.e[h].fn = f;
                return f;
            }
            extern void hooks_explain(uint64_t pc);
            hooks_explain(pc);
        }
        uint64_t off;
        const char *s = loader_symbol_at(c->x[30], &off);
#ifdef _WIN32
        LOG("no function at %llx: where every thread is:\n", pc);
        plat_dump_threads();
#endif
        FATAL("no function at %llx (lr=%llx %s+%llx)\n", (unsigned long long)pc, (unsigned long long)c->x[30], s ? s : "?", (unsigned long long)off);
    }
    if (g_mg_trace && g_nmodules && pc >= g_modules[0].base && pc < g_modules[0].base + g_modules[0].size)
        return f;  // (tracing: main's calls stay uncached, so every caller -> callee pair passes mg_trace)
    unsigned h = DCACHE_SLOT(pc);
    dcache.e[h].addr = pc;
    dcache.e[h].fn = f;
    return f;
}

// A cache miss / an HLE call: looked up, then tail-called. Kept out of rt_dispatch so the cached path needs no stack
// frame: with the lookup inlined, every guest indirect call saved and restored registers on the way through (it was
// 17% of the game thread's samples in Mabe on an M-series Mac, with the macOS TLS call).
__attribute__((noinline)) static void dispatch_miss(Cpu *c) {
    GuestFn f = dispatch_slow(c);
    __attribute__((musttail)) return f(c);
}

// The cache is older than the last override: emptied. (Out of rt_dispatch for the same reason as dispatch_miss: with
// the memset inside, every call saved and restored three registers)
__attribute__((noinline, cold)) static void dispatch_stale(Cpu *c) {
    memset(dcache.e, 0, sizeof dcache.e);
    dcache.gen = atomic_load_explicit(&g_dcache_gen, memory_order_relaxed);
    __attribute__((musttail)) return rt_dispatch(c);
}

// Always tail-calls, so chains of indirect jumps don't grow the host stack.
void rt_dispatch(Cpu *c) {
    __typeof__(dcache) *d = &dcache;
    if (__builtin_expect(atomic_load_explicit(&g_dcache_gen, memory_order_relaxed) != d->gen, 0))
        __attribute__((musttail)) return dispatch_stale(c);
    unsigned h = DCACHE_SLOT(c->pc);
    if (__builtin_expect(d->e[h].addr == c->pc, 1)) {
        GuestFn f = d->e[h].fn;
        __attribute__((musttail)) return f(c);
    }
    __attribute__((musttail)) return dispatch_miss(c);
}

void guest_call(Cpu *c, uint64_t addr) {
    uint64_t lr = c->x[30];
    c->x[30] = 0;
    c->pc = addr;
    rt_dispatch(c);
    c->x[30] = lr;
}

// Host pc -> recompiled guest function containing it ("f_<addr>"), for hosts without symbol lookup.
static int cmp_host(const void *a, const void *b) {
    uint64_t x = ((const uint64_t *)a)[0], y = ((const uint64_t *)b)[0];
    return x < y ? -1 : x > y;
}
const char *rt_host_fn_name(uint64_t pc, uint64_t *offset) {
    static uint64_t (*byhost)[2];  // {host address, guest address}, sorted by host address
    static uint64_t n;
    static __thread char name[32];
    if (!byhost) {
        uint64_t total = 0, k = 0;
        for (int t = 0; t < ntables; t++) total += tables[t].count;
        uint64_t (*v)[2] = malloc(total * sizeof *v);
        if (!v) return NULL;
        for (int t = 0; t < ntables; t++)
            for (uint64_t i = 0; i < tables[t].count; i++) {
                v[k][0] = (uint64_t)(uintptr_t)tables[t].fns[i];
                v[k++][1] = tables[t].addrs[i];
            }
        qsort(v, k, sizeof *v, cmp_host);
        n = k;
        byhost = v;
    }
    uint64_t lo = 0, hi = n;  // last entry with host address <= pc
    while (lo < hi) {
        uint64_t mid = (lo + hi) / 2;
        if (byhost[mid][0] <= pc) lo = mid + 1;
        else hi = mid;
    }
    if (!lo || pc - byhost[lo - 1][0] > 0x100000) return NULL;
    snprintf(name, sizeof name, "f_%llx", (unsigned long long)byhost[lo - 1][1]);
    if (offset) *offset = pc - byhost[lo - 1][0];
    return name;
}

static const char *host_sym(uint64_t pc, uint64_t *offset) {
    // (game functions first: they live in lasgame.dll, which the OS lookup can only name as a whole)
    const char *s = rt_host_fn_name(pc, offset);
    return s ? s : plat_symbol(pc, offset);
}

static void dump_words(const char *what, uint64_t at, int words) {
    for (int i = 0; i < words; i += 4) {
        uint64_t w[4];
        if (!plat_peek(at + (uint64_t)i * 8, w, sizeof w)) return;
        fprintf(stderr, "[mem] %s%s%llx: %016llx %016llx %016llx %016llx\n", i ? "" : what, i ? "  " : " ",
                (unsigned long long)at + (unsigned long long)i * 8, (unsigned long long)w[0], (unsigned long long)w[1],
                (unsigned long long)w[2], (unsigned long long)w[3]);
    }
}
// The game's callers (its frame pointers), its object (x0) and what the object's pointers lead to: with a damaged
// object the values in it are the only trace of who wrote them.
static void dump_guest(const Cpu *c) {
    uint64_t fp = c->x[29], pair[2], w[32];
    fprintf(stderr, "guest callers: %llx", (unsigned long long)c->x[30]);
    for (int i = 0; i < 24 && fp && !(fp & 7) && plat_peek(fp, pair, sizeof pair) && pair[1]; i++) {
        fprintf(stderr, " %llx", (unsigned long long)pair[1]);
        if (pair[0] <= fp) break;
        fp = pair[0];
    }
    fprintf(stderr, "\n");
    if (!plat_peek(c->x[0], w, sizeof w)) return;
    dump_words("x0", c->x[0], 32);
    for (int i = 0; i < 32; i++) {
        char name[16];
        snprintf(name, sizeof name, "[x0+%x]", i * 8);
        if (w[i] >= 0x7000000000ull && w[i] < 0x8000000000ull && !(w[i] & 7)) dump_words(name, w[i], 12);
    }
}

void rt_fatal_trace(void) {
    fprintf(stderr, "host backtrace (guest functions are f_<addr>):\n");
    plat_print_backtrace();
    Cpu *c = kernel_current_cpu();
    if (c) {
        fprintf(stderr, "guest: sp=%llx lr=%llx\n", (unsigned long long)c->sp, (unsigned long long)c->x[30]);
        for (int i = 0; i < 31; i += 4)
            fprintf(stderr, "  x%-2d %016llx  x%-2d %016llx  x%-2d %016llx  x%-2d %016llx\n", i, (unsigned long long)c->x[i], i + 1,
                    (unsigned long long)c->x[i + 1], i + 2, (unsigned long long)c->x[i + 2], i + 3, (unsigned long long)c->x[i + 3]);
        dump_guest(c);
        // (#359: the data these point into, where it was read from - a mod's file, or the game's own)
        extern void fs_log_origins(const char *prefix, const uint64_t *x, uint64_t sp);
        fs_log_origins("[origin]", c->x, c->sp);
    }
    plat_fatal_notice();
    // our crash handler also catches SIGABRT: without this abort() re-entered it forever (a 5 GB log)
    signal(SIGABRT, SIG_DFL);
    abort();
}

void rt_udf(Cpu *c, uint64_t pc) {
    (void)c;
    FATAL("undefined instruction / trap at %llx\n", (unsigned long long)pc);
}

void rt_brk(Cpu *c, uint32_t imm, uint64_t pc) {
    (void)c;
    rt_stopped_at(pc);
    FATAL("brk #%u at %llx\n", imm, (unsigned long long)pc);
}

// ---- crash reporting

// Debug data watchpoint: the page is protected; accesses in [lo, hi) are attributed to the host
// function (f_<guest addr>) doing them, then the page is reopened until the next re-arm.
uint64_t g_watch_lo, g_watch_hi;
uint64_t g_fault_lr;  // (the platform's handler: the faulting thread's link register, for the watch log)
int g_watch_write;  // (set by the platform's fault handler: 1 = a write)
static uint64_t watch_page;
static void *watch_thread(void *a) {
    (void)a;
    int r = plat_protect(watch_page, PLAT_PAGE, PLAT_PROT_NONE);
    fprintf(stderr, "[watch] page %llx protect -> %d\n", (unsigned long long)watch_page, r);
    extern volatile int g_watch_stop;
    while (!g_watch_stop) { plat_protect(watch_page, PLAT_PAGE, PLAT_PROT_NONE); usleep(100); }
    plat_protect(watch_page, PLAT_PAGE, PLAT_PROT_RW);
    fprintf(stderr, "[watch] page %llx released\n", (unsigned long long)watch_page);
    return NULL;
}
volatile int g_watch_stop;  // (set by the watcher's client: the watch ends, the page opens for good)
const char *rt_host_sym(uint64_t pc, uint64_t *off) { return host_sym(pc, off); }  // (the renderer's fault log)
void watch_arm(void) {
    if (!g_watch_lo) {  // (debug) LARECOMP_WATCH_ADDR=<lo>,<hi> (hex): who touches [lo, hi) - one page watched
        const char *e = getenv("LARECOMP_WATCH_ADDR");
        if (e) { g_watch_lo = strtoull(e, (char **)&e, 16); if (*e == ',') g_watch_hi = strtoull(e + 1, NULL, 16); }
    }
    if (!g_watch_lo || watch_page) return;
    watch_page = g_watch_lo & ~(PLAT_PAGE - 1);
    pthread_t t;
    pthread_create(&t, NULL, watch_thread, NULL);
}

// The renderer's write watch on storage buffers (the Vulkan backend's renderer_watch_fault, exec.c; the Metal one's,
// renderer.m): registered by the backend when it arms pages, called first for every fault on any thread. A plain
// pointer, not a weak symbol: an undefined weak function reference doesn't link on Mach-O.
static bool (*g_watch_hook)(uint64_t fa);
void rt_fault_watch_hook(bool (*hook)(uint64_t fa)) { g_watch_hook = hook; }
bool rt_fault_watch(uint64_t fa, uint64_t pc) {
    if (g_watch_hook && g_watch_hook(fa)) return true;
    if (!watch_page || fa < watch_page || fa >= watch_page + PLAT_PAGE) return false;
    if (fa >= g_watch_lo && fa < g_watch_hi) {
        uint64_t lr = g_fault_lr;
        static int hits;  // (LARECOMP_WATCH_ADDR) each (frame, caller) once with its offset, the first 4000
        extern uint64_t renderer_present_count(void);
        static uint64_t last_frame, last_pc;
        uint64_t fr = renderer_present_count();
        if (getenv("LARECOMP_WATCH_ADDR") && (fr != last_frame || pc != last_pc) && hits++ < 4000) {
            last_frame = fr, last_pc = pc;
            uint64_t lo = 0;
            const char *ls = host_sym(lr, &lo);
            fprintf(stderr, "[watch] frame %llu +%#llx pc %s lr %s+%llx\n", (unsigned long long)fr,
                    (unsigned long long)(fa - g_watch_lo), host_sym(pc, NULL) ? host_sym(pc, NULL) : "?", ls ? ls : "?", (unsigned long long)lo);
        }
        static char seen[64][48];
        static int nseen;
        const char *nm = host_sym(pc, NULL);
        if (!nm) nm = "?";
        char key[48];  // (each function + offset once)
        snprintf(key, sizeof key, "%.34s+%llx%c", nm, (unsigned long long)(fa - g_watch_lo), g_watch_write ? 'w' : 'r');
        bool found = false;
        for (int i = 0; i < nseen; i++) found |= !strcmp(seen[i], key);
        if (!found && nseen < 64) {
            snprintf(seen[nseen++], 48, "%s", key);
            fprintf(stderr, "[watch] %s +%#llx by %s (host pc %llx)\n", g_watch_write ? "write" : "read ", (unsigned long long)fa - g_watch_lo, nm, (unsigned long long)pc);
        }
    }
    plat_protect(watch_page, PLAT_PAGE, PLAT_PROT_RW);
    return true;
}

// #274 (2.0.2 + DLC, the first DLC mission's battle against Grisham, twice at the same point): the game crashed
// "accessing 0xc0" in f_70009e198c, a leaf that only copies 48 bytes (three vectors) from an object's +0xc0 into
// v0-v2. Its callers take the object from a handle (f_70002d2c78, then f_7000349b1c reads it) and some of them
// (0x7002968c58, 0x7002971074, 0x70009df558) never check the handle (f_7000349c3c) first: an object gone at that
// moment - thread timing, which is ours and not the Switch's - is a null object. A null-page read inside one of these
// getters (the table below, per build) gives the caller zeros instead, and the platform's handler returns to it
// (windows.c: one frame unwound). Logged the first times. LARECOMP_NULL_GETTER=0 off.
typedef struct { uint8_t id[8]; uint64_t fn; int nvec; } NullGetter;
static const NullGetter null_getters[] = {
    {{0x8A, 0x1C, 0x86, 0xC4, 0x37, 0x39, 0x4B, 0x69}, 0x70009e012cull, 3},  // 2.0.0 (the same body)
    {{0xB1, 0xF1, 0x2F, 0xD9, 0x19, 0xEA, 0xE8, 0x6A}, 0x70009e198cull, 3},  // 2.0.2
};
bool rt_null_getter_recover(uint64_t pc, uint64_t fa) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("LARECOMP_NULL_GETTER"); on = !(e && !atoi(e)); }
    if (!on || fa >= 0x10000 || g_game_is_la) return false;
    uint64_t off = 0, fn = 0;
    const char *nm = host_sym(pc, &off);
    if (!nm || sscanf(nm, "f_%llx", (unsigned long long *)&fn) != 1) return false;
    const NullGetter *g = NULL;
    for (size_t i = 0; i < sizeof null_getters / sizeof *null_getters; i++)
        if (null_getters[i].fn == fn && !memcmp(g_main_build_id, null_getters[i].id, 8)) g = &null_getters[i];
    Cpu *c = g ? kernel_current_cpu() : NULL;
    if (!c) return false;
    for (int i = 0; i < g->nvec; i++) c->v[i] = 0;
    static _Atomic int n;
    int k = ++n;
    if (k <= 10 || !(k & (k - 1)))
        LOG("[guard] f_%llx read an object that isn't there (accessing %#llx, guest lr %llx): zeros given back (%d so far, #274)\n",
            (unsigned long long)fn, (unsigned long long)fa, (unsigned long long)c->x[30], k);
    return true;
}

bool rt_null_getter_test(Cpu *c) {
    const NullGetter *g = NULL;
    for (size_t i = 0; i < sizeof null_getters / sizeof *null_getters; i++)
        if (!memcmp(g_main_build_id, null_getters[i].id, 8)) g = &null_getters[i];
    if (!g || !dispatch_lookup(g->fn)) return false;
    uint64_t x0 = c->x[0];
    __uint128_t v[3] = {c->v[0], c->v[1], c->v[2]};
    c->x[0] = 0, c->v[0] = c->v[1] = c->v[2] = ~(__uint128_t)0;
    dispatch_lookup(g->fn)(c);
    bool ok = !c->v[0] && !c->v[1] && !c->v[2];
    LOG("[guard] test: f_%llx called with no object came back, v0-v2 %s\n", (unsigned long long)g->fn, ok ? "zero" : "NOT zero");
    c->x[0] = x0, c->v[0] = v[0], c->v[1] = v[1], c->v[2] = v[2];
    return ok;
}

void rt_fault_report(const char *what, uint64_t fa, uint64_t pc, uint64_t lr) {
    rt_crash_fault(what, fa, pc);
    uint64_t po = 0, lo = 0;
    const char *ps = host_sym(pc, &po), *ls = host_sym(lr, &lo);
    fprintf(stderr, "\n*** %s accessing %#llx\n    host pc %llx (%s+%llx)\n    host lr %llx (%s)\n", what,
            (unsigned long long)fa, (unsigned long long)pc, ps ? ps : "?", (unsigned long long)po,
            (unsigned long long)lr, ls ? ls : "?");
    rt_fatal_trace();
}

void crash_handler_install(void) { plat_crash_handler_install(); }

// (debug) LARECOMP_WATCH_POLL=<hex addr>,<bytes, up to 64>: a thread reads that guest memory every 100 us and logs each
// change with where every thread is. No page protection, so the game can't notice (LARECOMP_WATCH_ADDR made it abort);
// the price is that the writer may have moved on by the time the dump comes.
static void *watch_poll(void *arg) {
    (void)arg;
    uint64_t addr = 0;
    unsigned len = 0;
    sscanf(getenv("LARECOMP_WATCH_POLL"), "%llx,%u", (unsigned long long *)&addr, &len);
    if (!addr || !len || len > 64) return NULL;
    uint8_t last[64], now[64];
    memcpy(last, (const void *)(uintptr_t)addr, len);
    uint64_t t0 = plat_now_ns();
    for (;;) {
        plat_sleep_until_ns(plat_now_ns() + 100000);
        memcpy(now, (const void *)(uintptr_t)addr, len);
        if (!memcmp(now, last, len)) continue;
        char hex[8 * 17 + 1];
        hex[0] = 0;
        for (unsigned i = 0; i + 8 <= len; i += 8) {
            uint64_t v;
            memcpy(&v, now + i, 8);
            snprintf(hex + strlen(hex), 18, "%llx ", (unsigned long long)v);
        }
        LOG("[watch] %llx changed at t=%.3f: %s\n", (unsigned long long)addr, (double)(plat_now_ns() - t0) / 1e9, hex);
        memcpy(last, now, len);
#ifdef _WIN32
        plat_dump_threads();
#endif
    }
    return NULL;
}
void rt_watch_poll_start(void) {
    if (!getenv("LARECOMP_WATCH_POLL")) return;
    pthread_t t;
    pthread_create(&t, NULL, watch_poll, NULL);
    pthread_detach(t);
}
