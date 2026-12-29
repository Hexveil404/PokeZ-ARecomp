// F1 > HUD width: pieces of the HUD that belong together get one answer (layouts.c). Pure code, no game or renderer state:
// tools/test_hud_groups.c calls it directly.
// A panel, its icon and its text are separate draws, and only a text's origin is known, not its size. Judged one by one, a
// panel that just reached past a limit went out while its text just short of it stayed: the first row of a battle's log at 4:3.
// So the pieces of one layout that touch are a group, and the group's bounds decide. All of a layout's pieces are known at
// once, and nothing is kept from frame to frame: a group that stays where it is can't change its answer, whatever else is
// drawn, and in whatever order. (Without the layouts, a piece comes alone: hud_alone, and hud_row for a row of them.)
#ifndef HUD_GROUPS_H
#define HUD_GROUPS_H
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

#define HUD_PIECES 1024  // (of one layout; those past it are judged by themselves)
#define HUD_GAP 0.05f    // (of a half-screen: 48 pixels across, 27 up and down at 1920x1080)
#define HUD_LARGE 1.2f   // (a shade behind half the HUD ties nothing together)
#define HUD_OUT 0.6f     // how far out a group must reach to go with that side, across: a sign in the middle with parts to
                         // its left and right (a wild Pokémon that sees the player: to 0.53) stays whole
#define HUD_OUT_V 0.44f  // the same up and down: a battle's log, 0.43 to -0.2 with a varying number of rows, stays in the middle

// (-1..1, y up; a text: its origin, lo = hi; marks: in how many directions it keeps the mark of a place in the world, 0 to 2;
// cut: drawn with a second image, which may cut it: a zone on the minimap is far larger than what shows of it)
typedef struct {
    float lo[2], hi[2];
    int marks;
    bool cut;
    int side[2];  // the answer, across and up / down: -1 / 1 goes with the left (lower) / right (upper) side, 0 stays in the middle
    bool world;   // (and because its group stands at a place in the world)
} HudPiece;

// (far enough out, and its middle clearly on that side: one that spans the screen stays, a list that grows towards the middle
// keeps its side)
static int hud_side_of(float lo, float hi, int axis) {
    float out = axis ? HUD_OUT_V : HUD_OUT, middle = (lo + hi) / 2;
    return lo < -out && middle <= -0.15f ? -1 : hi > out && middle >= 0.15f ? 1 : 0;
}
// The side of a piece by itself, when what belongs to it isn't known: from 0.4 on, or parts of a panel that begins further out
// would stay behind (a text: its origin; a mark in both directions: at a place in the world)
static int hud_alone(const HudPiece *p, int axis) {
    float lo = p->lo[axis], hi = p->hi[axis], origin = (lo + hi) / 2;
    if (p->marks == 2) return 0;
    if (hi - lo > 2 || (p->lo[0] == p->hi[0] && p->lo[1] == p->hi[1])) return origin < -0.4f ? -1 : origin > 0.4f ? 1 : 0;
    return lo < -0.4f && hi <= 0.1f ? -1 : hi > 0.4f && lo >= -0.1f ? 1 : 0;
}
// The same, for what would stay in the middle: a row along the lower edge that starts at a side goes with that side as a whole.
// Photo mode's button help runs from the right edge past the middle, and piece by piece it was torn apart, buttons here and
// their names there (21:9). Only pieces that follow each other without a gap from the screen's edge on, as the last frame's
// lay: the pieces come one at a time, so a row is known only once it is drawn.
#define HUD_ROW_Y -0.8f
#define HUD_ROW_GAP 0.03f
typedef struct { uint64_t frame; int n; float x[96][2], left, right; } HudRow;  // (left, right: how far the rows at the two edges reach)
static int hud_row_order(const void *a, const void *b) { float x = *(const float *)a, y = *(const float *)b; return x < y ? -1 : x > y; }
static int hud_row(HudRow *row, const HudPiece *p, uint64_t frame) {
    float lo = p->lo[0], hi = p->hi[0];
    if (hi <= lo || p->marks == 2 || p->hi[1] >= HUD_ROW_Y || p->lo[1] <= -1.1f || hi - lo >= 0.6f) return 0;
    if (row->frame != frame) {
        int n = row->n;
        row->left = -2, row->right = 2;
        qsort(row->x, (size_t)n, sizeof row->x[0], hud_row_order);  // (by their left edge)
        for (int i = 0; i < n;) {
            float a = row->x[i][0], b = row->x[i][1];
            for (i++; i < n && row->x[i][0] < b + HUD_ROW_GAP; i++) b = fmaxf(b, row->x[i][1]);
            if (a < -0.9f && b < 0.9f) row->left = b;
            if (b > 0.9f && a > -0.9f) row->right = a;
        }
        row->frame = frame, row->n = 0;
    }
    if (lo < 1 && hi > -1 && row->n < (int)(sizeof row->x / sizeof row->x[0]))  // (not one that waits outside the screen)
        row->x[row->n][0] = lo, row->x[row->n++][1] = hi;
    return hi <= row->left + 0.001f ? -1 : lo >= row->right - 0.001f ? 1 : 0;
}
static bool hud_touch(const HudPiece *a, const HudPiece *b) {
    for (int k = 0; k < 2; k++) if (a->lo[k] > b->hi[k] + HUD_GAP || b->lo[k] > a->hi[k] + HUD_GAP) return false;
    return true;
}
static bool hud_ties(const HudPiece *p) {  // (not one that waits outside the screen, and not a shade)
    for (int k = 0; k < 2; k++) if (p->hi[k] - p->lo[k] > HUD_LARGE || p->hi[k] < -1 || p->lo[k] > 1) return false;
    return true;
}
static int hud_root(int *g, int i) { while (g[i] != i) i = g[i] = g[g[i]]; return i; }

static int hud_sure(const HudPiece *p) { return p->marks == 2 ? 2 : p->marks && !p->cut; }  // (that it is no chance: 2 is enough)

// The answers for the pieces of one layout, in the order drawn.
static void hud_layout(HudPiece *p, int n) {
    static _Thread_local int group[HUD_PIECES], marked[HUD_PIECES], count[HUD_PIECES], sure[HUD_PIECES];
    static _Thread_local bool ties[HUD_PIECES], held[HUD_PIECES];
    static _Thread_local float lo[HUD_PIECES][2], hi[HUD_PIECES][2];
    for (int i = HUD_PIECES; i < n; i++) for (int k = 0; k < 2; k++) p[i].side[k] = hud_alone(&p[i], k);
    if (n > HUD_PIECES) n = HUD_PIECES;
    bool all = true;  // (all of the layout has marks; and how sure that is, like sure[] of a group)
    int sum = 0;
    for (int i = 0; i < n; i++) group[i] = i, ties[i] = hud_ties(&p[i]), held[i] = false, all = all && p[i].marks, sum += hud_sure(&p[i]);
    for (int i = 0; i < n; i++)
        for (int j = 0; j < i && ties[i] && !p[i].cut; j++)
            if (ties[j] && !p[j].cut && hud_touch(&p[i], &p[j])) group[hud_root(group, i)] = hud_root(group, j);
    // a cut one: with the last before it that it lies on, or the first after it; one on nothing is a piece like the others
    for (int i = 0; i < n; i++) {
        if (!p[i].cut) continue;
        int on = -1;
        for (int j = i - 1; j >= 0 && on < 0; j--) if (!p[j].cut && ties[j] && hud_touch(&p[i], &p[j])) on = j;
        for (int j = i + 1; j < n && on < 0; j++) if (!p[j].cut && ties[j] && hud_touch(&p[i], &p[j])) on = j;
        if ((held[i] = on >= 0)) group[i] = hud_root(group, on);
        else for (int j = 0; j < i && ties[i]; j++) if (p[j].cut && !held[j] && ties[j] && hud_touch(&p[i], &p[j])) group[hud_root(group, i)] = hud_root(group, j);
    }
    for (int i = 0; i < n; i++) for (int k = 0; k < 2; k++) lo[i][k] = 9, hi[i][k] = -9, marked[i] = count[i] = sure[i] = 0;
    for (int i = 0; i < n; i++) {
        int g = group[i] = hud_root(group, i);
        if (held[i]) continue;
        count[g]++, marked[g] += p[i].marks > 0, sure[g] += hud_sure(&p[i]);
        for (int k = 0; k < 2; k++) lo[g][k] = fminf(lo[g][k], p[i].lo[k]), hi[g][k] = fmaxf(hi[g][k], p[i].hi[k]);
    }
    // Drawn at a place in the world: most of the group has the place's mark, and one of them in both directions or two in one (it
    // gets lost in a direction in which a piece is scaled); the same for a whole layout, whose parts needn't touch (the brackets
    // around a target). Else it is chance: an icon or a zone on the minimap, whose place can be anything, or the images of a
    // sign that grows.
    for (int i = 0; i < n; i++) {
        int g = group[i];
        bool world = marked[g] * 2 > count[g] && (sure[g] >= 2 || (all && sum >= 2));
        p[i].world = world;
        for (int k = 0; k < 2; k++) p[i].side[k] = world ? 0 : hud_side_of(lo[g][k], hi[g][k], k);
    }
}
#endif
