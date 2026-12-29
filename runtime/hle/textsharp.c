// Sharp text above 1080 lines: the game's letters drawn at twice the size it makes them.
//
// Pokémon Z-A draws its text from two glyph caches (nn::font::TextureCache, compiled into the game), each a linear
// 2048x2048 R8 texture the CPU writes into: TextureCache::RegisterGlyph sets the size (24 to 116 px, for a 1920x1080
// screen), gets the glyph's coverage bitmap from nn::fontll::ScalableFontEngine (in the SDK module: its calls reach us
// by name) and copies it into a cell. At 4K every letter is that bitmap, stretched 2x.
// Here each cache has a second picture of ours, k times as large, with the same cells (Cache.px); the renderer
// (runtime/nvn/vulkan/textures.c text_upload) draws the cache's texture from it. The game's memory, metrics, cells and
// texture coordinates stay as they are.
//   - A new letter first goes in as the game made it, enlarged: what the screen showed before. (ReleasesGlyph: by then
//     RegisterGlyph has linked the glyph's node into its page and filled its cell.)
//   - Then it is rendered at k times the size, after the game's own font update of the frame, for BUDGET_NS a frame
//     over all caches: a page of new letters took 5 to 18 ms in one frame when they were all made at once. The update
//     (two functions called through their vtables only, FN_FRAME) is the one place that uses a cache's first engine.
//     A letter whose cell went to another one before its turn is left out.
//   - Outlined fonts: two bitmaps, the letter with its outline and the outline alone, stored as first - second / 2. The
//     outline's width is in pixels whatever the letter's size: k times as wide in ours.
//   - k follows the picture's height (output_scale_size: the window, F1 > Output resolution): 2 above 1080 lines, else 1 =
//     nothing of this. When it changes, every letter in the caches goes in enlarged again and gets its turn.
// Everything here is where Pokémon Z-A 2.0.2 has it: another build, or one whose code differs (CODE_HASH), draws its
// letters as before. So does the Metal renderer. LARECOMP_SHARP_TEXT=0: off, 1 to 4: that k at any size.
// LARECOMP_LOG_SHARP_TEXT=1: what the letters cost.
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../game_addresses.h"
#include "../hle.h"
#include "../nvn/output_scale.h"

uint64_t loader_find_symbol(const char *name);
void guest_call(Cpu *c, uint64_t addr);  // (the game's and the SDK's own functions)
uint64_t SDL_GetTicksNS(void);
uint64_t renderer_present_count(void);
extern bool vk_sharp_text(void) __attribute__((weak));  // (vulkan/textures.c: this renderer can draw from ours)

#define SFE "_ZN2nn6fontll18ScalableFontEngine"
static void sdk(Cpu *c, const char *sym, uint64_t *at) {
    if (!*at) *at = loader_find_symbol(sym);
    if (!*at) FATAL("textsharp: no SDK implementation of %s\n", sym);
    uint64_t lr = c->x[30];
    guest_call(c, *at);
    c->x[30] = lr;
}
#define CALL(sym) do { static uint64_t at_; sdk(c, SFE sym, &at_); } while (0)
#define U64(a) (*(volatile uint64_t *)(uintptr_t)(a))
#define U32(a) (*(volatile uint32_t *)(uintptr_t)(a))
#define U16(a) (*(volatile uint16_t *)(uintptr_t)(a))
#define S16(a) (*(volatile int16_t *)(uintptr_t)(a))
#define U8(a) (*(volatile uint8_t *)(uintptr_t)(a))

// ---- the game's side, as on 2.0.2 (offsets in main)
enum { FN_REGISTER = 0x261f990, FN_FACE = 0x261f0c4, FN_CLASS_OF = 0x2620e98, FN_CLASS_H = 0x2620f18, FN_UPDATE = 0x1b4041c };
static const uint64_t FN_FRAME[2] = {0x1283340, 0x128ee10};  // (the font owners' update, each manager's)
static const uint64_t CODE[][2] = {{FN_REGISTER, 0x26201b4}, {FN_FACE, 0x261f160}, {FN_CLASS_OF, 0x2620f24}, {FN_UPDATE, 0x1b40480},
                                   {0x1283340, 0x12833ec}, {0x128ee10, 0x128ee8c}};
#define CODE_HASH 0x396836c093b959dfull  // (FNV-1a over those functions' instructions)
#define TC_IN_OWNER 0x2e5f8  // the TextureCache in its owner
enum { TC_ENGINE = 8, TC_W = 0x28, TC_H = 0x2c, TC_PAGES = 0x80, PAGE_BYTES = 0x18, PAGE_CLASS = 0x14, TC_NPAGES = 0x1880, TC_FACE = 0x1ba8,
       TC_CLASS_OF = 0x1be0, TC_CLASS_H = 0x1be8, TC_OUTLINE = 0x1c00 /* a u8 per font: its outline's width */, TC_MEM = 0x1e98, TC_MEM_OFF = 0x1ea0 };
// a glyph's node (its page's list goes through +0x10)
enum { N_LINK = 0x10, N_CODE = 0x30, N_FACE = 0x34, N_SIZE = 0x36, N_X = 0x40, N_Y = 0x42, N_W = 0x44, N_H = 0x46 };
// the engine's FS_GLYPHMAP: x of the first column, y of the first row (0: the one on the baseline, up), 8 bits a pixel
enum { G_X = 0xc, G_Y = 0xe, G_W = 0x1c, G_H = 0x1e, G_BITS = 0x28 };

#define BUDGET_NS 1000000
#define TILE 64  // (the changed parts, in the game's texels)
typedef struct { uint32_t code; uint16_t face, size, x, y; int16_t lx, ly, lh; bool measured; } Letter;
typedef struct {
    uint64_t cache, engine, mem;  // (cache 0: a free slot)
    int w, h, k;
    uint8_t *px;                  // k*w x k*h, rows as in the game's memory (the last one is the cache's first)
    uint32_t dirty[32], used[32]; // tiles changed since the renderer took them / ever written
    struct { uint64_t map; uint32_t code; int16_t lx, ly, lh; } cur;  // the glyph RegisterGlyph is at
    Letter *q;                    // letters still to be made at k times the size
    int q0, qn, qcap;
} Cache;
static Cache g_c[8];
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;  // slots, k, px, dirty, used
static _Atomic int g_off = 1;     // (0 once the game's code is known)
static GuestFn g_frame_orig[2];
static _Thread_local uint32_t t_scale;  // the size last set on this thread (16.16)

static struct { uint64_t frame, spent, est, n, worst, enlarge, enlarge_worst, t0; int failed, gone; } st;

static int verbose(void) { return ENV("LARECOMP_LOG_SHARP_TEXT") && atoi(ENV("LARECOMP_LOG_SHARP_TEXT")); }

static int wanted_k(void) {
    const char *e = ENV("LARECOMP_SHARP_TEXT");
    if (g_off) return 1;
    if (e && *e) { int k = atoi(e); return k < 1 ? 1 : k > 4 ? 4 : k; }
    double w, h;
    output_scale_size(&w, &h);
    return h > 1080.5 ? 2 : 1;
}

void textsharp_off(const char *why) {
    if (!atomic_exchange(&g_off, 1)) LOG("[text] letters at the game's size from now on: %s\n", why);
}

static uint8_t *lo_row(const Cache *a, int y) { return (uint8_t *)(uintptr_t)a->mem + (size_t)(a->h - 1 - y) * (size_t)a->w; }
static uint8_t *hi_row(const Cache *a, int y) { return a->px + (size_t)(a->h * a->k - 1 - y) * (size_t)(a->w * a->k); }

static void mark(Cache *a, int x, int y, int w, int h) {  // (a cell, in the game's texels)
    int r0 = (a->h - y - h) / TILE, r1 = (a->h - 1 - y) / TILE;  // (rows of tiles in memory order)
    for (int r = r0 < 0 ? 0 : r0; r <= r1 && r < 32; r++)
        for (int i = x / TILE; i <= (x + w - 1) / TILE && i < 32; i++) a->dirty[r] |= 1u << i, a->used[r] |= 1u << i;
}

// A letter's cell: false when a part of it is outside the cache
static bool cell_of(const Cache *a, uint64_t n, uint64_t head, int *x, int *y, int *w, int *h) {
    *x = U16(n + N_X), *y = U16(n + N_Y), *w = U16(n + N_W) + 2, *h = 1 << (U8(head + PAGE_CLASS) & 15);
    return *x + *w <= a->w && *y + *h <= a->h && U16(n + N_H) <= *h;
}

// The game's bitmap, enlarged as the screen did it (linear), into the cell. (g_lock held)
static inline __attribute__((always_inline)) void enlarge_by(Cache *a, uint64_t n, uint64_t head, const int k) {
    int x, y, w, h, rows = U16(n + N_H);
    if (!cell_of(a, n, head, &x, &y, &w, &h)) return;
    uint16_t line[2][4 * 1024 + 8];
    if (w > 1024) return;
    memset(line, 0, sizeof line[0] * 2);
    for (int r = -1; r < rows; r++) {  // (between the game's rows r and r + 1)
        uint16_t *up = line[(r + 1) & 1], *dn = line[r & 1];
        if (r + 1 < rows) {
            const uint8_t *s = lo_row(a, y + r + 1);
            for (int i = 0; i < w; i++) {
                int v = s[x + i], l = i ? s[x + i - 1] : 0, q = i + 1 < w ? s[x + i + 1] : 0;
                for (int j = 0; j < k; j++) {
                    int f = 2 * j + 1 - k;  // (-k..k: how far to the next one, in halves of ours)
                    up[i * k + j] = (uint16_t)((v * (2 * k - abs(f)) + (f < 0 ? l : q) * abs(f)) * 128 / (2 * k));
                }
            }
        } else memset(up, 0, (size_t)(w * k) * 2);
        for (int j = 0; j < k; j++) {
            int hy = (y + r) * k + k / 2 + j, f = 2 * j + 1 - (k & 1);  // (of 2k: from row r to r + 1)
            if (hy < y * k || hy >= (y + rows) * k) continue;
            uint8_t *d = hi_row(a, hy) + x * k;
            for (int i = 0; i < w * k; i++) d[i] = (uint8_t)((dn[i] * (2 * k - f) + up[i] * f) / (256 * k));
        }
    }
    for (int hy = (y + rows) * k; hy < (y + h) * k; hy++) memset(hi_row(a, hy) + x * k, 0, (size_t)(w * k));
    mark(a, x, y, w, h);
}
static void enlarge(Cache *a, uint64_t n, uint64_t head) {
    if (a->k == 2) enlarge_by(a, n, head, 2); else enlarge_by(a, n, head, a->k);  // (2: no divisions)
}

static void later(Cache *a, Letter l) {
    if (a->qn == a->qcap) {
        int cap = a->qcap ? a->qcap * 2 : 256;
        Letter *q = realloc(a->q, (size_t)cap * sizeof *q);
        if (!q) return;  // (it stays enlarged)
        a->q = q, a->qcap = cap;
    }
    a->q[a->qn++] = l;
}

// A glyph's node in the cache's pages (each page's newest first); 0: it has no cell (any more)
static uint64_t node_of(const Cache *a, uint32_t code, uint32_t face, uint32_t size, uint64_t *page) {
    uint32_t np = U32(a->cache + TC_NPAGES);
    for (uint32_t p = 0; p < np && p < 256; p++) {
        uint64_t head = a->cache + TC_PAGES + (uint64_t)p * PAGE_BYTES, q = U64(head);
        for (int i = 0; q != head && i < 4096; i++, q = U64(q)) {
            uint64_t n = q - N_LINK;
            if (U32(n + N_CODE) != code || U16(n + N_FACE) != face || U16(n + N_SIZE) != size) continue;
            *page = head;
            return n;
        }
    }
    return 0;
}

static Cache *slot_of(uint64_t cache) {
    for (int i = 0; cache && i < 8; i++) if (g_c[i].cache == cache) return &g_c[i];
    return NULL;
}

// The cache of an owner, ready for this frame: known, and its picture of the size wanted now
static Cache *ready(uint64_t cache) {
    uint64_t base = g_modules[0].base, engine = U64(cache + TC_ENGINE);
    int w = (int)U32(cache + TC_W), h = (int)U32(cache + TC_H), k = wanted_k();
    if (!engine || U64(cache + TC_CLASS_OF) != base + FN_CLASS_OF || U64(cache + TC_CLASS_H) != base + FN_CLASS_H ||
        !U64(cache + TC_MEM)) return NULL;  // (not made yet: its memory comes last)
    if (w < 256 || w > 2048 || h < 256 || h > 2048 || w % TILE || h % TILE) return NULL;
    Cache *a = slot_of(cache);
    if (a && a->engine == engine && a->k == k) return a;
    if (!a && k == 1) return NULL;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; !a && i < 8; i++) if (!g_c[i].cache) a = &g_c[i];
    if (a) {
        // (its memory: an NVNmemoryPool's, whose first word names our NvnPool, storage first)
        uint64_t obj = U64(U64(cache + TC_MEM)), mem = U64(U64(obj)) + U64(cache + TC_MEM_OFF);
        free(a->px);
        a->cache = cache, a->engine = engine, a->mem = mem, a->w = w, a->h = h, a->k = k, a->px = NULL, a->q0 = a->qn = 0;
        memset(a->dirty, 0, sizeof a->dirty), memset(a->used, 0, sizeof a->used), memset(&a->cur, 0, sizeof a->cur);
        if (k > 1 && !(a->px = calloc((size_t)(w * k), (size_t)(h * k)))) a->k = 1, textsharp_off("no memory");
        int n = 0;
        for (uint32_t p = 0; a->px && p < U32(cache + TC_NPAGES) && p < 256; p++) {  // (the letters it has already)
            uint64_t head = cache + TC_PAGES + (uint64_t)p * PAGE_BYTES, q = U64(head);
            for (int i = 0; q != head && i < 4096; i++, q = U64(q), n++) {
                uint64_t g = q - N_LINK;
                enlarge(a, g, head);
                if (U16(g + N_W)) later(a, (Letter){U32(g + N_CODE), U16(g + N_FACE), U16(g + N_SIZE), U16(g + N_X), U16(g + N_Y), 0, 0, 0, false});
            }
        }
        LOG("[text] glyph cache %llx (%dx%d): letters at %dx, %d there already\n", (unsigned long long)cache, w, h, a->k, n);
    }
    pthread_mutex_unlock(&g_lock);
    return a;
}

// ---- a letter at k times the size, into its cell
static uint64_t glyph(Cpu *c, uint64_t engine, uint32_t code) {
    c->x[0] = engine, c->x[1] = code, c->x[2] = 8;  // (8 bits a pixel, as RegisterGlyph asks)
    CALL("15AcquireGlyphmapEjt");
    return c->x[0];
}
static void size_to(Cpu *c, uint64_t engine, uint32_t s) {
    c->x[0] = engine, c->x[1] = s, c->x[2] = 0, c->x[3] = 0, c->x[4] = s;
    CALL("8SetScaleEiiii");
}
static void set(Cpu *c, uint64_t engine, bool outline, uint32_t v) {
    c->x[0] = engine, c->x[1] = v;
    if (outline) CALL("15SetOutlineWidthEt"); else CALL("8SetFlagsENS1_5FlagsE");
}
static void give_back(Cpu *c, uint64_t engine, uint64_t g) {
    if (!g) return;
    c->x[0] = engine, c->x[1] = g;
    CALL("13ReleasesGlyphEPv");
}
static inline int texel(uint64_t g, int x, int y) {
    int w = S16(g + G_W), h = S16(g + G_H);
    return x >= 0 && y >= 0 && x < w && y < h ? U8(g + G_BITS + (uint64_t)(y * w + x)) : 0;
}

static void sharpen(Cpu *c, Cache *a, Letter l) {
    uint64_t head, n = node_of(a, l.code, l.face, l.size, &head), e = a->engine;
    int x, y, w, h, k = a->k;
    if (!n || U16(n + N_X) != l.x || U16(n + N_Y) != l.y || !cell_of(a, n, head, &x, &y, &w, &h)) { st.gone++; return; }
    c->x[0] = a->cache, c->x[1] = l.face;
    guest_call(c, g_modules[0].base + FN_FACE);  // (the font with its weight and outline, as RegisterGlyph sets it)
    if (!l.measured) {
        size_to(c, e, (uint32_t)l.size << 16);
        uint64_t g = glyph(c, e, l.code);
        if (!g) { st.failed++; return; }
        l.lx = S16(g + G_X), l.ly = S16(g + G_Y), l.lh = S16(g + G_H);
        give_back(c, e, g);
    }
    uint32_t ow = U8(U64(a->cache + TC_OUTLINE) + l.face);
    size_to(c, e, (uint32_t)l.size * (uint32_t)k << 16);
    if (ow) set(c, e, true, ow * (uint32_t)k);
    uint64_t g = glyph(c, e, l.code), o = 0;
    if (g && ow) {
        set(c, e, false, 1);
        o = glyph(c, e, l.code);
        set(c, e, false, 2);
    }
    if (g && (o || !ow)) {
        // (the letter's origin and its baseline in the cell, in our pixels, then the bitmaps' corners from there)
        int ox = (1 - l.lx) * k, oy = (U16(n + N_H) - l.lh + l.ly + 1) * k;
        int gx = ox + S16(g + G_X), gy = oy - S16(g + G_Y) - 1, bx = o ? ox + S16(o + G_X) : 0, by = o ? oy - S16(o + G_Y) - 1 : 0;
        pthread_mutex_lock(&g_lock);
        for (int j = 0; j < h * k; j++) {
            uint8_t *d = hi_row(a, y * k + j) + x * k;
            for (int i = 0; i < w * k; i++) {
                int v = texel(g, i - gx, j - gy) - (o ? texel(o, i - bx, j - by) >> 1 : 0);
                d[i] = (uint8_t)(v < 0 ? 0 : v);
            }
        }
        mark(a, x, y, w, h);
        pthread_mutex_unlock(&g_lock);
    } else st.failed++;
    give_back(c, e, g);
    give_back(c, e, o);
    if (ow) set(c, e, true, ow);
}

// The managers' font update of the frame: the game's, then letters waiting for their turn. (No other code uses these
// caches' first engine: here nobody does.)
static void frame(Cpu *c, int which) {
    uint64_t cs[8], self = c->x[0];
    int n = 0;
    if (which == 0)
        for (uint64_t p = U64(self + 0x100), end = U64(self + 0x108); p < end && n < 8; p += 8) { if (U64(p)) cs[n++] = U64(p) + TC_IN_OWNER; }
    else
        for (uint64_t p = U64(self + 0x130); p && n < 8; p = U64(p)) if (U64(p + 0x30)) cs[n++] = U64(p + 0x30) + TC_IN_OWNER;
    Cache *a[8];
    for (int i = 0; i < n; i++) a[i] = ready(cs[i]);
    st.enlarge = 0;
    g_frame_orig[which](c);
    if (st.enlarge > st.enlarge_worst) st.enlarge_worst = st.enlarge;
    uint64_t f = renderer_present_count(), regs[31];
    if (f != st.frame) st.frame = f, st.spent = 0;
    st.spent += st.enlarge;
    bool any = false;
    memcpy(regs, c->x, sizeof regs);
    for (int i = 0; i < n; i++) {
        if (!a[i] || a[i]->k < 2) continue;
        while (a[i]->q0 < a[i]->qn && (!st.spent || st.spent + st.est < BUDGET_NS)) {
            uint64_t t0 = SDL_GetTicksNS();
            if (!st.t0) st.t0 = f;
            sharpen(c, a[i], a[i]->q[a[i]->q0++]);
            uint64_t t = SDL_GetTicksNS() - t0;
            st.spent += t ? t : 1, st.est = st.est ? (st.est * 7 + t) / 8 : t, st.n++;
        }
        if (st.spent > st.worst) st.worst = st.spent;
        if (a[i]->q0 == a[i]->qn) a[i]->q0 = a[i]->qn = 0;
        else any = true;
    }
    memcpy(c->x, regs, sizeof regs);
    if (!any && st.t0) {
        if (verbose())
            LOG("[text] frames %llu to %llu: %llu letters made sharp (%d left out, %d failed), at most %.2f ms in a frame, %.2f ms to put them in\n",
                (unsigned long long)st.t0, (unsigned long long)f, (unsigned long long)st.n, st.gone, st.failed, (double)st.worst / 1e6,
                (double)st.enlarge_worst / 1e6);
        st.t0 = st.n = st.worst = st.enlarge_worst = 0, st.gone = st.failed = 0;
    }
}
static void frame0(Cpu *c) { frame(c, 0); }
static void frame1(Cpu *c) { frame(c, 1); }

// ---- what the game asks of the engines
static bool g_tried;
HLE_FUNC(SFE "C1Ev", textsharp_engine_made) {  // (the caches are being made: the game's code is there, its update not run yet)
    if (!g_tried) {
        g_tried = true;
        static const uint8_t b202[8] = {0xB1, 0xF1, 0x2F, 0xD9, 0x19, 0xEA, 0xE8, 0x6A};
        const char *e = ENV("LARECOMP_SHARP_TEXT");
        const Module *m = &g_modules[0];
        uint64_t h = 0xcbf29ce484222325ull;
        bool same = !memcmp(g_main_build_id, b202, 8);
        for (size_t i = 0; same && i < sizeof CODE / sizeof *CODE; i++)
            for (uint64_t o = CODE[i][0]; o < CODE[i][1]; o += 4) h = (h ^ U32(m->base + o)) * 0x100000001B3ull;
        for (int i = 0; i < 2 && same && h == CODE_HASH; i++) same = (g_frame_orig[i] = dispatch_lookup(m->base + FN_FRAME[i])) != NULL;
        if (e && *e && !atoi(e)) LOG("[text] letters at the game's size (LARECOMP_SHARP_TEXT=0)\n");
        else if (!vk_sharp_text || !vk_sharp_text()) {}
        else if (!same || h != CODE_HASH) LOG("[text] letters at the game's size: not the game code this knows (2.0.2)\n");
        else {
            hle_override(m->base + FN_FRAME[0], frame0, "za_font_update0");
            hle_override(m->base + FN_FRAME[1], frame1, "za_font_update1");
            g_off = 0;
        }
    }
    CALL("C1Ev");
}

HLE_FUNC(SFE "8SetScaleEiiii", textsharp_scale) {
    t_scale = (uint32_t)c->x[1];
    CALL("8SetScaleEiiii");
}

// RegisterGlyph's cache (c->sp: its frame, which holds five pointers into it), NULL = somebody else's call
static Cache *caller(Cpu *c) {
    if (g_off) return NULL;
    uint64_t sp = c->sp, a = U64(sp + 8) - 0x1c50;
    if (U64(sp + 0x10) != a + 0x60 || U64(sp + 0x18) != a + 0x94 || U64(sp + 0x20) != a + 0x50 || U64(sp + 0x28) != a + 0x70) return NULL;
    Cache *k = slot_of(a);
    return k && k->k > 1 && k->engine == c->x[0] ? k : NULL;
}

HLE_FUNC(SFE "15AcquireGlyphmapEjt", textsharp_acquire) {
    Cache *a = caller(c);
    uint32_t code = (uint32_t)c->x[1];
    CALL("15AcquireGlyphmapEjt");
    uint64_t g = c->x[0];
    if (a && g && !a->cur.map) {  // (an outline asked for after it: the same letter)
        a->cur.map = g, a->cur.code = code;
        a->cur.lx = S16(g + G_X), a->cur.ly = S16(g + G_Y), a->cur.lh = S16(g + G_H);
    }
}

HLE_FUNC(SFE "13ReleasesGlyphEPv", textsharp_release) {
    Cache *a = caller(c);
    if (a && a->cur.map == c->x[1]) {
        uint64_t t0 = SDL_GetTicksNS(), head;
        uint32_t face = U32(a->cache + TC_FACE), size = t_scale >> 16;
        uint64_t n = node_of(a, a->cur.code, face, size, &head);
        if (n) {  // (0: the cache was full)
            pthread_mutex_lock(&g_lock);
            enlarge(a, n, head);
            pthread_mutex_unlock(&g_lock);
            if (U16(n + N_W)) later(a, (Letter){a->cur.code, (uint16_t)face, (uint16_t)size, U16(n + N_X), U16(n + N_Y), a->cur.lx, a->cur.ly, a->cur.lh, true});
        }
        a->cur.map = 0;
        st.enlarge += SDL_GetTicksNS() - t0;
    }
    CALL("13ReleasesGlyphEPv");
}

static void forget(Cache *a) {
    pthread_mutex_lock(&g_lock);
    free(a->px);
    free(a->q);
    memset(a, 0, sizeof *a);
    pthread_mutex_unlock(&g_lock);
}
void textsharp_engine_gone(uint64_t engine) {  // (fontswap.c: an engine started again or finished)
    for (int i = 0; i < 8; i++) if (g_c[i].cache && g_c[i].engine == engine) forget(&g_c[i]);
}
RT_ON_RESET(textsharp_reset) {  // (the caches were in guest memory, and the overrides are gone too)
    for (int i = 0; i < 8; i++) forget(&g_c[i]);
    memset(&st, 0, sizeof st);
    g_off = 1, g_tried = false;
}

// ---- the renderer's side (runtime/nvn/vulkan/textures.c text_upload, render thread)
// k of a glyph cache's texture, and nothing changes until textsharp_end; 0: draw the game's (textsharp_end not called)
int textsharp_begin(uint64_t addr, uint32_t w, uint32_t h, void **cache) {
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < 8; i++)
        if (g_c[i].px && !g_off && g_c[i].mem == addr && (uint32_t)g_c[i].w == w && (uint32_t)g_c[i].h == h) { *cache = &g_c[i]; return g_c[i].k; }
    pthread_mutex_unlock(&g_lock);
    return 0;
}
// The parts changed since the last time (all: everything ever written, for a new image): put(ctx, x, y, w, h, first
// texel, texels per row), whole tiles
void textsharp_take(void *cache, bool all, void (*put)(void *, int, int, int, int, const uint8_t *, int), void *ctx) {
    Cache *a = cache;
    int t = TILE * a->k, W = a->w * a->k;
    for (int r = 0; r < a->h / TILE; r++) {
        uint32_t m = all ? a->used[r] : a->dirty[r];
        a->dirty[r] = 0;
        for (int i = 0; i < a->w / TILE; i++) {
            int n = 0;
            while (i + n < a->w / TILE && m >> (i + n) & 1) n++;
            if (n) put(ctx, i * t, r * t, n * t, t, a->px + (size_t)(r * t) * (size_t)W + i * t, W);
            i += n;
        }
    }
}
void textsharp_end(void) { pthread_mutex_unlock(&g_lock); }
