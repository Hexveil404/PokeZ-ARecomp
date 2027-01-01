// Code mods' hooks from their writes (codehooks.h): the logic, on the runtime through HookOps (codehooks_rt.c the
// game's; local-tests/codehooks_test.c fakes). What was written is found by comparing each view (kernel.h CodeAlias)
// with the code as it was loaded (HookOps.original), so every pass starts from the original.
#include "codehooks.h"

#include <string.h>

#define LDR_X16_8 0x58000050u  // ldr x16, #8
#define LDR_X17_8 0x58000051u  // ldr x17, #8 (exlaunch)
#define BR_X16 0xd61f0200u
#define BR_X17 0xd61f0220u
#define NOP 0xd503201fu

static int far_jump(const uint32_t *w, int n, uint64_t *dest) {
    if (n < 4 || !((w[0] == LDR_X17_8 && w[1] == BR_X17) || (w[0] == LDR_X16_8 && w[1] == BR_X16))) return 0;
    *dest = (uint64_t)w[2] | (uint64_t)w[3] << 32;
    return 4;
}

int jump_at(const uint32_t *w, int nwords, uint64_t addr, uint64_t *dest) {
    if (nwords >= 1 && (w[0] & 0xFC000000u) == 0x14000000u) {  // b imm26
        int64_t imm = w[0] & 0x3FFFFFF;
        if (imm & 0x2000000) imm -= 0x4000000;
        *dest = addr + (uint64_t)(imm * 4);
        return 1;
    }
    return far_jump(w, nwords, dest);
}

int hook_decode(const uint32_t *old_w, const uint32_t *new_w, int nwords, uint64_t site, uint64_t *target) {
    (void)old_w;
    if (nwords >= 5 && new_w[0] == NOP && far_jump(new_w + 1, nwords - 1, target)) return 5;
    return jump_at(new_w, nwords, site, target);
}

// ---- what's in so far
typedef struct { uint64_t site; int words, mod; GuestFn target, orig; uint64_t view; } Hook;  // (view: the one it was seen in)
static Hook hooks[1024];  // (Lumiose Online 1.8 and two debug menus: 174)
static int nhooks;
static uint64_t stubs[1024], mid_told[2048];
static int nstubs, ntold;
// Hooks whose target isn't there yet, tried again at every pass: the view the branch was written through may be gone by then
typedef struct { uint64_t site, tgt, view; int words; } Waiting;
static Waiting waiting[1024];
static int nwaiting;

void hooks_reset(void) { nhooks = nstubs = ntold = nwaiting = 0; }

static bool in_hook(uint64_t at) {
    for (int i = 0; i < nhooks; i++)
        if (at - hooks[i].site < 4ull * hooks[i].words) return true;
    return false;
}
static Hook *hook_of(uint64_t site, int mod) {
    for (int i = 0; i < nhooks; i++)
        if (hooks[i].site == site && hooks[i].mod == mod) return &hooks[i];
    return NULL;
}
static Hook *last_hook_at(uint64_t site) {
    for (int i = nhooks - 1; i >= 0; i--)
        if (hooks[i].site == site) return &hooks[i];
    return NULL;
}
// (a view is known by how far it lies from its code: a pass may be given only the written part of it)
static uint64_t view_id(const CodeAlias *a) { return a->dst - a->src; }
static GuestFn body_of(GuestFn f, const HookOps *ops) {
    return ops->body ? ops->body(f) : (GuestFn)(void *)((const char *)(const void *)f + ENTRY_PAD);
}

// A view's words as they were loaded: the one at k, and those after it in its 4 KB page
static const uint32_t *was_at(const CodeAlias *a, int k, const HookOps *ops) {
    uint64_t at = a->src + 4ull * k;
    return ops->original ? ops->original(ops->guest(at)) : (const uint32_t *)(uintptr_t)at;
}
static bool as_loaded(const CodeAlias *a, uint64_t k, int n, const HookOps *ops) {
    const uint32_t *now = (const uint32_t *)(uintptr_t)a->dst;
    for (int i = 0; i < n; i++)
        if (now[k + i] != *was_at(a, (int)(k + i), ops)) return false;
    return true;
}
// k starts a 4 KB page nobody changed, in the view or in the code it shows (most of the 60 MB: one compare each)
static bool page_untouched(const CodeAlias *a, int k, int words, const HookOps *ops) {
    uint64_t at = a->src + 4ull * k;
    return !(at & 0xFFF) && k + 1024 <= words && was_at(a, k, ops) == (const uint32_t *)(uintptr_t)at &&
           !memcmp((const uint32_t *)(uintptr_t)a->dst + k, (const void *)(uintptr_t)at, 0x1000);
}
static bool told_once(uint64_t site) {  // (a pass runs at every unmap: each case logged once)
    for (int j = 0; j < ntold; j++)
        if (mid_told[j] == site) return true;
    if (ntold == (int)(sizeof mid_told / sizeof *mid_told)) return true;
    mid_told[ntold++] = site;
    return false;
}

// What runs at a hooked site from now on: `to` through the entry pad, slot_to through the host function's slot.
static bool point_site(uint64_t site, GuestFn to, GuestFn slot_to, const HookOps *ops) {
    GuestFn f = ops->lifted(site);
    const char *hn = ops->hle_name(site);
    if (f && !ops->patch_entry(f, to)) return false;
    if (hn) ops->hle_swap(hn, slot_to);
    return true;
}

// Hooks taken out: the view a hook was seen in, still mapped, holds the original words there again (only that view -
// another one, a whole .text copy say, showing the original says nothing about writes made through others). The site
// runs what it ran before: the hook before it (another mod's), else the function. shortcut: only the last hook at a
// site (two mods on one function, the first taking its hook out: left in, logged); keep a chain if a mod needs it.
static void game_view_removed(const CodeAlias *a, const HookOps *ops, HookStats *st) {
    uint64_t g0 = ops->guest(a->src);
    for (int i = nhooks - 1; i >= 0; i--) {
        Hook *h = &hooks[i];
        if (h->view != view_id(a) || h->site < g0 || h->site + 4ull * h->words > g0 + a->size) continue;
        if (!as_loaded(a, (h->site - g0) / 4, h->words, ops)) continue;
        if (last_hook_at(h->site) != h) {
            if (!told_once(h->site))
                ops->log("[mods] hook %llx taken out by mod %d: left in (another mod hooked it after)\n",
                         (unsigned long long)h->site, h->mod);
            continue;
        }
        Hook *prev = NULL;
        for (int j = 0; j < i; j++)
            if (hooks[j].site == h->site) prev = &hooks[j];
        GuestFn f = ops->lifted(h->site);
        if (!point_site(h->site, prev ? prev->target : f ? body_of(f, ops) : NULL, h->orig, ops)) continue;
        ops->log("[mods] hook %llx taken out (mod %d)\n", (unsigned long long)h->site, h->mod);
        st->removed++;
        memmove(h, h + 1, (size_t)(nhooks - i - 1) * sizeof *h);
        nhooks--;
    }
    for (int i = nwaiting - 1; i >= 0; i--)
        if (waiting[i].view == view_id(a) && waiting[i].site >= g0 && waiting[i].site + 4ull * waiting[i].words <= g0 + a->size &&
            as_loaded(a, (waiting[i].site - g0) / 4, waiting[i].words, ops))
            waiting[i] = waiting[--nwaiting];
}

// A hook at site (a lifted function's start, or a host function's stand-in), w words, to tgt. False: no code at tgt - not
// yet, when the mod makes it while running: exlaunch writes an inline hook's thunk after the branch to it (into a pool of
// zeros the generator still made a function of - running that hit the zeros' udf)
static bool hook_in(uint64_t site, uint64_t tgt, int w, uint64_t view, const HookOps *ops, HookStats *st) {
    GuestFn f = ops->lifted(site);
    const char *hn = ops->hle_name(site);
    GuestFn to = ops->lifted(tgt);  // (blank only asked of a lifted address: inside a loaded module)
    if (to && ops->blank(tgt)) to = NULL;
    if (!to && ops->generated) to = ops->generated(tgt);  // (interpreted, once it is there)
    int mod = ops->mod_of(tgt);
    Hook *h = to ? hook_of(site, mod) : NULL;
    if (!to) {
        if (!told_once(site)) {
            st->unknown++;
            ops->log("[mods] hook at %llx -> %llx: no code there%s\n", (unsigned long long)site, (unsigned long long)tgt,
                     ops->generated ? " yet" : ", not applied");
        }
        return false;
    } else if (h && h->target == to) {
        h->view = view;  // (seen again: this view now holds it)
    } else if (h) {  // the mod moved its hook: the same original, another target
        if (last_hook_at(site) != h) {
            if (!told_once(site))
                ops->log("[mods] hook %llx moved by mod %d: left as it was (another mod hooked it after)\n",
                         (unsigned long long)site, mod);
        } else if (point_site(site, to, to, ops)) {
            h->target = to, h->words = w, h->view = view;
            st->applied++;
            ops->log("[mods] hook %llx moved -> %llx (mod %d)\n", (unsigned long long)site, (unsigned long long)tgt, mod);
        }
    } else if (nhooks < (int)(sizeof hooks / sizeof *hooks)) {
        // the original: the hook before it (a second mod on the same function), else the function itself -
        // a host-implemented SDK function's host code, not its lifted code (which for nvnBootstrapLoader is
        // the console's own NVN: the Debug Menu's hook called it and NvOsDrvOpen aborted)
        Hook *prev = last_hook_at(site);
        if (f && !ops->patch_entry(f, to)) {  // (no pad, no memory for a thunk: not recorded, tried again)
            st->failed++;
            if (!told_once(site))
                ops->log("[mods] hook %llx -> %llx: its function's entry couldn't be patched, not applied\n",
                         (unsigned long long)site, (unsigned long long)tgt);
        } else {
            GuestFn was_slot = hn ? ops->hle_swap(hn, to) : NULL;  // (the game's calls to it go through its slot)
            hooks[nhooks++] = (Hook){site, w, mod, to, prev ? prev->target : was_slot ? was_slot : body_of(f, ops), view};
            st->applied++;
            ops->log("[mods] hook %llx -> %llx (mod %d, %d words%s)\n", (unsigned long long)site,
                     (unsigned long long)tgt, mod, w, hn ? ", a host function's slot too" : "");
        }
    } else {
        st->failed++;
        if (!told_once(site))
            ops->log("[mods] hook %llx -> %llx: too many hooks, not applied\n", (unsigned long long)site, (unsigned long long)tgt);
    }
    return true;
}
static void forget(uint64_t site) {
    for (int i = nwaiting - 1; i >= 0; i--)
        if (waiting[i].site == site) waiting[i] = waiting[--nwaiting];
}
static void hooks_waiting(const HookOps *ops, HookStats *st) {
    for (int i = nwaiting - 1; i >= 0; i--) {
        Waiting w = waiting[i];
        if (!(ops->lifted(w.tgt) && !ops->blank(w.tgt)) && !ops->generated(w.tgt)) continue;
        if (hook_in(w.site, w.tgt, w.words, w.view, ops, st)) waiting[i] = waiting[--nwaiting];
    }
}

// the game's code: a branch written at a lifted function's start -> that function's pad jumps to the mod's callback
// (anything else: into the guest's memory, HookOps.write)
static void game_view(const CodeAlias *a, const HookOps *ops, HookStats *st) {
    const uint32_t *now = (const uint32_t *)(uintptr_t)a->dst, *mem = (const uint32_t *)(uintptr_t)a->src;
    uint64_t g0 = ops->guest(a->src);
    int words = (int)(a->size / 4);
    for (int k = 0; k < words; k++) {
        if (page_untouched(a, k, words, ops)) { k += 1023; continue; }
        const uint32_t *was = was_at(a, k, ops), old = *was;
        if (now[k] == old) {
            if (ops->write && mem[k] != now[k] && ops->write(g0 + 4ull * k, now + k, 1)) st->written++;  // (taken out)
            continue;
        }
        uint64_t site = g0 + 4ull * k, tgt;
        int w = hook_decode(was, now + k, words - k, site, &tgt);
        GuestFn f = w ? ops->lifted(site) : NULL;
        // (or a host function's stand-in address, no lifted code: what the loader resolves its symbol to - Lumiose
        // Online's far hooks on nn::nifm / nn::socket, one 16-byte slot each)
        const char *hn = w ? ops->hle_name(site) : NULL;
        if (f || hn) {
            forget(site);
            if (!hook_in(site, tgt, w, view_id(a), ops, st) && ops->generated && nwaiting < (int)(sizeof waiting / sizeof *waiting))
                waiting[nwaiting++] = (Waiting){site, tgt, view_id(a), w};
            k += w - 1;
            continue;
        }
        // (a part of a hook that is in already, cut off by the end of this view's part)
        if (ops->write && in_hook(site)) continue;
        int n = 1;  // the words written there: they go in together or not at all (half a far jump would go anywhere)
        while (k + n < words && now[k + n] != *was_at(a, k + n, ops) &&
               !(ops->write && (ops->lifted(site + 4ull * n) || ops->hle_name(site + 4ull * n)))) n++;
        if (ops->write && w > n) n = w;  // (a far jump whole, its address may not be there yet)
        const bool told = told_once(site);
        if (ops->write && !memcmp(mem + k, now + k, 4ull * n)) {  // (in since an earlier pass)
        } else if (ops->write && ops->write(site, now + k, n)) {
            st->written += n;
            if (!told) ops->log("[mods] write at %llx, %d words (%08x -> %08x)\n", (unsigned long long)site, n, old, now[k]);
        } else {
            if (!told || !ops->write) st->mid++;
            if (!told)
                ops->log("[mods] write at %llx (%08x -> %08x): mid-function or not a hook, not applied\n",
                         (unsigned long long)site, old, now[k]);
        }
        k += n - 1;
    }
}

// a mod's own code: its trampolines ("call the original"), each a few instructions ending in a jump back to a hooked
// site past the words its hook took -> a call to the stub runs the original (the lifted function past its pad, or the
// hook before it)
static void mod_view(const CodeAlias *a, int mod, const HookOps *ops, HookStats *st) {
    const uint32_t *now = (const uint32_t *)(uintptr_t)a->dst;
    uint64_t g0 = ops->guest(a->src);
    int words = (int)(a->size / 4), start = -1, floor = 0;  // (floor: past the stub before)
    for (int k = 0; k < words; k++) {
        if (page_untouched(a, k, words, ops)) { k += 1023, start = -1; continue; }
        if (now[k] == *was_at(a, k, ops)) { start = -1; continue; }
        if (start < 0) start = k;
        uint64_t dest, at = g0 + 4ull * k;
        int w = jump_at(now + k, words - k, at, &dest);
        if (!w) continue;
        if (dest > at && dest <= at + 4 * 32) { k += w - 1; continue; }  // (a branch inside the stub: over a relocated
        // instruction's literal - exlaunch's `ldr x16, #8; b +12; .quad page` for a hooked adrp - not its end)
        for (int i = 0; i < nhooks; i++) {
            if (hooks[i].mod != mod || dest != hooks[i].site + 4ull * hooks[i].words) continue;
            // (it holds at least the words the hook replaced, relocated: those can equal the pool's zeros - a host
            // function's stand-in slot is zeros - so the stub may start before the first word that changed)
            int first = start < k - hooks[i].words ? start : k - hooks[i].words;
            uint64_t stub = g0 + 4ull * (first > floor ? first : floor);
            bool known = false;
            for (int j = 0; j < nstubs && !known; j++) known = stubs[j] == stub;
            if (!known && nstubs < (int)(sizeof stubs / sizeof *stubs)) {
                stubs[nstubs++] = stub;
                ops->override(stub, hooks[i].orig);
                st->stubs++;
            }
            break;
        }
        k += w - 1;
        start = -1;
        floor = k + 1;
    }
}

// A view is unmapped: the next one at its address is another, and shows the game's own words where a hook is in (the guest's
// memory keeps them, and exlaunch checks that a new view equals it): that hook isn't taken out. (So a mod can take one out
// only through a view it kept since, not through a new one.)
void hooks_view_gone(const CodeAlias *a, const HookOps *ops) {
    uint64_t g0 = ops->guest(a->src);
    for (int i = 0; i < nwaiting; i++)
        if (waiting[i].view == view_id(a) && waiting[i].site - g0 < a->size) waiting[i].view = 0;
    for (int i = 0; i < nhooks; i++)
        if (hooks[i].view == view_id(a) && hooks[i].site - g0 < a->size) hooks[i].view = 0;
}

// Code made where there was none, first of all (what a hook's branch goes to must be there by then): a mod's own pool
// of zeros - its trampolines, exlaunch's inline-hook thunks - and any gap between the game's functions
static void new_code(const CodeAlias *a, bool of_mod, const HookOps *ops, HookStats *st) {
    const uint32_t *now = (const uint32_t *)(uintptr_t)a->dst, *mem = (const uint32_t *)(uintptr_t)a->src;
    int words = (int)(a->size / 4);
    for (int k = 0; k < words; k++) {
        if (page_untouched(a, k, words, ops)) { k += 1023; continue; }
        if (now[k] != mem[k] && (of_mod || !*was_at(a, k, ops)) && ops->write(ops->guest(a->src) + 4ull * k, now + k, 1))
            st->written++;
    }
}

void hooks_apply(const CodeAlias *al, int n, const HookOps *ops, HookStats *st) {
    memset(st, 0, sizeof *st);
    for (int i = 0; i < n && ops->write; i++) new_code(&al[i], ops->mod_of(ops->guest(al[i].src)) >= 0, ops, st);
    if (nwaiting) hooks_waiting(ops, st);
    for (int i = 0; i < n; i++)
        if (ops->mod_of(ops->guest(al[i].src)) < 0) game_view_removed(&al[i], ops, st), game_view(&al[i], ops, st);
    for (int i = 0; i < n; i++) {
        int mod = ops->mod_of(ops->guest(al[i].src));
        if (mod >= 0) mod_view(&al[i], mod, ops, st);
    }
}
