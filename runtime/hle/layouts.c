// Pokémon Z-A: its 2D screens and its HUD are layouts (nn::ui2d). Each is recorded by one call of the library's
// Layout::Draw, so what belongs together is known there, and only there: to the renderer they are single quads. In a
// window that isn't 16:9 a layout says which of its groups go out to the sides with F1 > HUD width (hud_groups.h), what stands
// at a place in the world and what is a wipe: those go on past the 16:9 box, whatever the HUD width. The answer travels
// in the draw's record (CmdRec f[2], which a draw doesn't use).
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "../settings.h"
#include "../nvn/nvn.h"
#include "hud_groups.h"

extern volatile bool g_rec_note;  // cmdbuf.c: note what is recorded: the first since g_rec_first was cleared, and the last
extern _Thread_local CmdRec *g_rec_first, *g_rec_last;
extern bool widescreen_ui_piece(const float *u, uint64_t size, int images, HudPiece *p);  // widescreen.c
extern bool widescreen_boxed(void), widescreen_names(void);  // (the window isn't 16:9; and a layout's name is known to be at +0x30)

static GuestFn layout_draw_body;
static _Thread_local CmdRec **g_draw;  // (the layout's draws, and the same as pieces)
static _Thread_local HudPiece *g_piece;
static _Thread_local int g_cap;

// A wipe, by its layout's name: a layout of its own that hides the whole screen on the way to a menu, a battle or another
// place. (Not the title card's nor the rank-up's: they have letters near the screen's sides)
// And what is drawn over a place in the world: a prompt, or the pointer to a quest. For a place out of sight the game moves the
// pointer along an ellipse just inside the 16:9 screen, where it has no mark of a place left: taken for a piece of the HUD, it
// jumped out and back as it went around. All of it stays where the game puts it.
// And the story's paintings, which are shown whole (ui_panes.h).
// And the results after a Battle Zone's night: as the player gets a Challenger's Ticket, the see-through outlines of three plates
// (ui_half) grow from its middle to past the screen's edges, half a second in all. They were cut at the 16:9 box. (The plates'
// plain insides are zero wide in the game's file)
static uint32_t layout_kind(const Cpu *c) {
    static const struct { const char *name; uint32_t kind; } k[] = {
        {"transition_dim_", LAYOUT_WIPE}, {"transition_prebattle_", LAYOUT_WIPE}, {"transition_switch_", LAYOUT_WIPE}, {"field_action_help_", LAYOUT_WORLD}, {"onepicture_", LAYOUT_PAINTING},
        {"hud_ryl_result_", LAYOUT_PAST}};
    if (!widescreen_names() || !c->x[0]) return 0;
    const char *name = *(const char *const *)(uintptr_t)(c->x[0] + 0x30);
    for (size_t i = 0; name && i < sizeof k / sizeof *k; i++)
        if (!strncmp(name, k[i].name, strlen(k[i].name))) return k[i].kind;
    return 0;
}

static void layout_pieces(CmdRec *r, const CmdRec *last, uint32_t kind) {
    const float *u = NULL;
    uint64_t size = 0, shader = 0;
    int images = 0, n = 0;
    bool bound = false;  // (images were bound since the last draw)
    for (int left = 1 << 16; left && r; left--) {  // (the records in order, over the jumps to more command memory)
        if (r->op == CMD_JUMP) { r = (CmdRec *)(uintptr_t)r->x[0]; continue; }
        if (r->op == CMD_END || !r->size) return;
        if (r->op == CMD_BIND_UNIFORM_BUFFERS && r->x[0] == 0 && r->x[1] == 0 && r->x[2]) {
            uint64_t b[2];
            memcpy(b, r->extra, sizeof b);
            u = (const float *)(uintptr_t)b[0], size = b[1];
        } else if (r->op == CMD_BIND_PROGRAM && (!(r->x[1] & 0x3F) || (r->x[1] >> 1 & 1))) {
            // (another fragment shader: it binds the images it reads, before or after it. One without any binds none, and the
            // count of the pane before it would stay)
            const NvnProgram *p = (const NvnProgram *)(uintptr_t)r->x[0];
            uint64_t s = p && (p->stage_mask >> 1 & 1) ? p->stages[1].code_addr : 0;
            if (s != shader && !bound) images = 0;
            shader = s;
        } else if (r->op == CMD_BIND_TEXTURES && r->x[0] == 1) {
            if (r->x[1] == 0 || !bound) images = 0;
            bound = true;
            if ((int)(r->x[1] + r->x[2]) > images) images = (int)(r->x[1] + r->x[2]);
        } else if (r->op == CMD_DRAW_ELEMENTS || r->op == CMD_DRAW_ARRAYS) {
            bound = false;
            if (n == g_cap) {
                int cap = g_cap ? g_cap * 2 : 256;
                CmdRec **d = realloc(g_draw, (size_t)cap * sizeof *d);
                if (d) g_draw = d;
                HudPiece *p = d ? realloc(g_piece, (size_t)cap * sizeof *p) : NULL;
                if (!p) return;
                g_piece = p, g_cap = cap;
            }
            if (widescreen_ui_piece(u, size, images, &g_piece[n])) g_draw[n++] = r;
        }
        if (r == last) break;
        r = (CmdRec *)((uint8_t *)r + r->size);
    }
    if (!(kind & ~LAYOUT_PAST)) hud_layout(g_piece, n);  // (else its pieces aren't the HUD's: none goes to a side)
    for (int i = 0; i < n; i++) {
        uint32_t tag = LAYOUT_PIECE | (uint32_t)(g_piece[i].side[0] + 1) | (uint32_t)(g_piece[i].side[1] + 1) << 2 | (g_piece[i].world ? LAYOUT_WORLD : 0) | kind;
        memcpy(&g_draw[i]->f[2], &tag, 4);
    }
}

// This thread's, asked anew: the game's jobs run on fibers that may go on in another thread (fiber.c). Without the asm the
// compiler sees that the answer depends on nothing it knows of, and asks once.
__attribute__((noinline)) static CmdRec **rec_first(void) {
    __asm__ volatile("" ::: "memory");
    return &g_rec_first;
}

static void layout_draw(Cpu *c) {
    bool boxed = widescreen_boxed();
    if (g_rec_note != boxed) g_rec_note = boxed;
    if (!boxed) { layout_draw_body(c); return; }
    uint32_t kind = layout_kind(c);
    // (this thread's own: layouts are recorded by several at once. The list is still being recorded, so nothing reads it yet)
    CmdRec **first = rec_first(), *outer = *first;
    *first = NULL;
    layout_draw_body(c);
    if (rec_first() != first) return;  // (a job that went on in another thread: its pieces go by their own edges)
    if (*first) layout_pieces(*first, g_rec_last, kind);
    if (outer) *first = outer;  // (a layout within a layout)
}

RT_ON_RESET(layouts_reset) { layout_draw_body = NULL, g_rec_note = false; }
bool layouts_hook(uint64_t at) {  // (widescreen.c za_layout_hook; a mod's hook there stays)
    extern bool codehooks_entry_unhooked(uint64_t addr, GuestFn to, GuestFn *body);
    return at && codehooks_entry_unhooked(at, layout_draw, &layout_draw_body);
}
