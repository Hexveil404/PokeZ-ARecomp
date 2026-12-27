// F1 > HUD width: which way the pieces of the HUD go (runtime/hle/hud_groups.h), with rectangles read from Pokémon Z-A's own
// screens (the 16:9 screen is -1..1, y up). The touching pieces of a layout must get one answer.
#include <stdio.h>
#include "hle/hud_groups.h"

static int bad;
typedef struct { HudPiece p; int across, up; } Case;  // (up: up / down; ANY: not seen, either will do)
#define ANY 9
static void run(const char *name, const Case *c, int n) {
    HudPiece p[64];
    for (int i = 0; i < n; i++) p[i] = c[i].p;
    hud_layout(p, n);
    for (int i = 0; i < n; i++)
        if ((c[i].across != ANY && p[i].side[0] != c[i].across) || (c[i].up != ANY && p[i].side[1] != c[i].up))
            printf("%s, piece %d: %d %d, not %d %d\n", name, i, p[i].side[0], p[i].side[1], c[i].across, c[i].up), bad++;
}
#define RUN(name, ...) do { const Case c[] = {__VA_ARGS__}; run(name, c, (int)(sizeof c / sizeof c[0])); } while (0)
#define PIECE(m, cut, x0, y0, x1, y1, across, up) {{{x0, y0}, {x1, y1}, m, cut, {0, 0}}, across, up}
#define PANE(...) PIECE(0, false, __VA_ARGS__)
#define TEXT(x, y, across, up) PIECE(0, false, x, y, x, y, across, up)
#define WORLD(m, ...) PIECE(m, false, __VA_ARGS__)  // (with the mark of a place in the world in m directions)
#define CUT(m, ...) PIECE(m, true, __VA_ARGS__)     // (with a mask)
// a row of a battle's log at the height y: dark panel, red panel, icon, text, edge
#define ROW(y) PANE(0.404f, y, 1.0f, (y) + 0.156f, 1, 0), PANE(0.404f, y, 0.617f, (y) + 0.156f, 1, 0), \
    CUT(0, 0.415f, (y) + 0.019f, 0.481f, (y) + 0.137f, 1, 0), TEXT(0.492f, (y) + 0.078f, 1, 0), PANE(0.398f, y, 0.41f, (y) + 0.156f, 1, 0)

int main(void) {
    // a battle's log, one to three rows: out in a wider window, in the middle of a taller one, wherever a new one pushes them
    for (float y = 0.2f; y <= 0.275f; y += 0.01f) {
        RUN("log, one row", ROW(y));
        RUN("log, three rows", ROW(y - 0.348f), ROW(y - 0.174f), ROW(y));
    }
    // the party's panel and level; its icon bounces. The word that comes up over the list grows past the middle: it stays on its side
    for (float d = 0; d < 0.03f; d += 0.005f)
        RUN("party", PANE(-1.71f, -1.302f, -0.171f, -0.302f, -1, -1), PANE(-0.91f, -0.693f - d, -0.779f, -0.459f - d, -1, -1),
            PANE(-0.827f, -0.737f, -0.457f, -0.419f, -1, -1), TEXT(-0.71f, -0.494f, -1, -1));
    for (float x = -0.3f; x <= 0.4f; x += 0.05f)
        RUN("switch", PANE(-1, -0.95f, -0.45f, -0.6f, -1, -1), PANE(-0.6f, -1, x, -0.4f, -1, -1));
    RUN("run hint", PANE(-1, -0.383f, -0.883f, -0.328f, -1, -1), PANE(-0.992f, -0.448f, -0.888f, -0.263f, -1, -1), PANE(-0.91f, -0.376f, -0.888f, -0.335f, -1, -1));
    // a battle's message and its "go on" arrow, before a shade
    RUN("message", PANE(-1, -1, 1, -0.296f, 0, -1), PANE(-0.499f, -0.924f, 0.505f, -0.576f, 0, -1), TEXT(-0.438f, -0.674f, 0, -1), PANE(0.458f, -0.902f, 0.498f, -0.844f, 0, -1));
    // the big "VS" at a battle's start: the V is two panes, the S a third, and the small one over them; growing. And with masks, on nothing
    for (float k = 0.7f; k < 1.5f; k += 0.1f)
        for (int m = 0; m < 2; m++)
            RUN("VS", PIECE(0, m, -0.433f * k, -0.327f * k, -0.223f * k, 0.239f * k, 0, 0), PIECE(0, m, -0.223f * k, -0.327f * k, -0.013f * k, 0.239f * k, 0, 0),
                PIECE(0, m, 0.035f * k, -0.345f * k, 0.568f * k, 0.256f * k, 0, 0), PIECE(0, m, -0.263f * k, -0.365f * k, 0.263f * k, 0.269f * k, 0, 0));
    // at a place in the world: a move's name over the target, some pieces with half of the mark; the brackets around it, scaled; a
    // panel that comes up while a pointer without a mark is there too
    RUN("name", WORLD(1, 0.38f, 0.42f, 0.42f, 0.47f, 0, 0), WORLD(2, 0.17f, 0.42f, 0.536f, 0.56f, 0, 0), WORLD(1, 0.41f, 0.51f, 0.41f, 0.51f, 0, 0));
    RUN("brackets", WORLD(1, 0.18f, -0.178f, 0.233f, 0.093f, 0, 0), WORLD(1, 0.432f, -0.678f, 0.485f, -0.453f, 0, 0));
    RUN("prompt", WORLD(1, 0.45f, -0.6f, 0.75f, -0.5f, 0, 0), WORLD(1, 0.47f, -0.58f, 0.5f, -0.52f, 0, 0), PANE(-0.95f, 0.7f, -0.87f, 0.85f, -1, 1));
    // the minimap: its ring, the map (far bigger than the screen, cut by the round mask; its middle anywhere), zones that reach past
    // the middle of the screen and hang together, and icons; their places look like the mark by chance, all at once
    for (int m = 0; m < 2; m++)
        for (float x = -0.4f; x <= 0.4f; x += 0.1f)
            RUN("minimap", PANE(-0.969f, 0.389f, -0.656f, 0.944f, -1, 1), CUT(0, x - 2.67f, x - 4.7f, x + 2.67f, x + 4.7f, -1, 1), PANE(-0.95f, 0.422f, -0.675f, 0.911f, -1, 1),
                CUT(m, -0.7f, 0.5f, -0.3f, 0.9f, -1, 1), CUT(m, -0.32f, 0.515f, 0.22f, 0.996f, ANY, ANY), CUT(m, -0.95f, 0.3f, 0.3f, 0.8f, -1, 1),
                WORLD(m, -0.81f, 0.84f, -0.76f, 0.93f, -1, 1), WORLD(m, -0.812f, 0.842f, -0.762f, 0.932f, -1, 1), TEXT(-0.815f, 0.92f, -1, 1));
    // photo mode's button help: a row from the right edge past the middle, and the dials at the left and right edge
    RUN("photo mode", PANE(-0.24f, -1.01f, -0.05f, -0.82f, 1, -1), TEXT(-0.02f, -0.91f, 1, -1), PANE(0, -1.01f, 0.4f, -0.82f, 1, -1), PANE(0.42f, -1.01f, 0.98f, -0.82f, 1, -1),
        PANE(-0.97f, -0.3f, -0.9f, 0.3f, -1, 0), PANE(0.88f, -0.3f, 0.97f, 0.3f, 1, 0));
    // the sign over a wild Pokémon that sees the player: its two arrows fly apart, the eye between them; then it shrinks, only its
    // masked images are left, and their common height looks like the mark by chance
    for (float d = 0; d < 0.12f; d += 0.01f)
        RUN("warning", PANE(-0.403f - d, 0.376f, -0.14f - d, 0.909f, 0, 1), PANE(0.14f + d, 0.376f, 0.403f + d, 0.909f, 0, 1),
            CUT(0, -0.179f, 0.509f, 0.029f, 0.776f, 0, 1), CUT(0, 0.029f, 0.509f, 0.179f, 0.776f, 0, 1), CUT(0, -0.066f, 0.583f, 0.066f, 0.702f, 0, 1));
    RUN("warning, small", CUT(1, -0.141f, 0.746f, 0.091f, 0.835f, 0, 1), CUT(1, 0.091f, 0.746f, 0.141f, 0.835f, 0, 1), CUT(1, -0.022f, 0.764f, 0.022f, 0.817f, 0, 1));
    // The order in which the pieces are drawn doesn't matter (a cut one follows what it lies on).
    {
        const Case c[] = {ROW(0.27f), ROW(0.096f)};
        HudPiece p[10];
        for (int turn = 0; turn < 10; turn++) {
            for (int i = 0; i < 10; i++) p[i] = c[(i * 3 + turn) % 10].p;
            hud_layout(p, 10);
            for (int i = 0; i < 10; i++) if (p[i].side[0] != 1 || p[i].side[1]) printf("order %d, piece %d: %d %d\n", turn, i, p[i].side[0], p[i].side[1]), bad++;
        }
    }
    // more pieces than there is room for: those past it by themselves, no write past the end
    static HudPiece many[HUD_PIECES + 100];
    for (int i = 0; i < HUD_PIECES + 100; i++) many[i] = (HudPiece){{0.8f, 0.8f}, {0.9f, 0.9f}, 0, i % 3 == 0, {0, 0}};
    hud_layout(many, HUD_PIECES + 100);
    for (int i = 0; i < HUD_PIECES + 100; i++) if (many[i].side[0] != 1 || many[i].side[1] != 1) printf("many, piece %d\n", i), bad++;
    hud_layout(many, 0);
    printf(bad ? "%d wrong\n" : "HUD groups: all as expected\n", bad);
    return bad != 0;
}
