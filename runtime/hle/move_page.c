// Pokémon Z-A, "Battle moves by position" (#459): when the game waits for a move without ZL held.
//
// Near the end of the story one fight is played as the Pokémon itself. Its moves don't come from the battle's HUD (ZL
// held, then A / B / X / Y) but from a page of its own (btl_app_waza_last) with four buttons, UI_SP_1 / UI_DECIDE /
// UI_CANCEL / UI_SP_2 = X / A / B / Y, drawn top / right / bottom / left. Nothing asks for ZL there, so the option left
// the player's bindings on. The story script (event_ik.blua) runs it with functions of its own:
//   f3FB846EA(n)  the choice begins          f2AD78B02()  asked in a loop until true: has a move been chosen?
//   fECBB9320()   the page closes
// From the first until the second says true (or the third) the game waits for a move, and only then: input_move_wait
// (runtime/hle/input.c). Of the 2.0.2 scripts only this event's three choices use them. The functions are found by
// name in the program's own list of script functions ({name, function} pairs), the same in 1.0.0 and 2.0.2; not found
// or found twice: nothing hooked, the option goes by ZL alone. Looked for once per boot, with the option on.
#include <stdatomic.h>
#include <string.h>
#include "../hle.h"
#include "../settings.h"

void input_move_wait(bool on);  // runtime/hle/input.c

static GuestFn begin_fn, chosen_fn, close_fn;
static bool tried;
static _Atomic bool waiting;
static void wait_set(bool on) {
    input_move_wait(on);  // (every time: it runs out a second after the last call)
    if (atomic_exchange(&waiting, on) != on) LOG("[input] a move without ZL: %s\n", on ? "the game waits for it" : "done");
}
RT_ON_RESET(move_page_reset) { tried = false; begin_fn = chosen_fn = close_fn = NULL; waiting = false; input_move_wait(false); }

static void begin_hook(Cpu *c) { begin_fn(c); wait_set(true); }
static void close_hook(Cpu *c) { wait_set(false); close_fn(c); }
static void chosen_hook(Cpu *c) {
    uint64_t lua = c->x[0];
    chosen_fn(c);
    // (its answer is on top of the script's stack: lua_State.top at +0x10, 16-byte values, the type at +8 - 0x01 false,
    // 0x11 true)
    uint64_t top = *(const uint64_t *)(uintptr_t)(lua + 0x10);
    wait_set(*(const uint8_t *)(uintptr_t)(top - 8) == 0x01);
}

// The script functions `name`, from the {name, function} pairs in main's data: each must be there exactly once
static bool find(const char *const *name, uint64_t *fn, int n) {
    const Module *m = &g_modules[0];
    const char *ro = (const char *)(uintptr_t)(m->base + m->ro_off);
    uint64_t str[3] = {0};
    for (uint64_t i = 0; i + 16 < m->ro_size; i++)
        if (!ro[i] && ro[i + 1] == 'f')
            for (int k = 0; k < n; k++)
                if (!strcmp(ro + i + 1, name[k])) {
                    if (str[k]) return false;
                    str[k] = (uint64_t)(uintptr_t)(ro + i + 1);
                }
    const uint64_t *d = (const uint64_t *)(uintptr_t)(m->base + m->data_off);
    uint64_t text = m->base + m->text_off;
    for (uint64_t i = 0; i + 1 < m->data_size / 8; i++)
        for (int k = 0; k < n; k++)
            if (str[k] && d[i] == str[k] && d[i + 1] >= text && d[i + 1] < text + m->text_size) {
                if (fn[k]) return false;
                fn[k] = d[i + 1];
            }
    for (int k = 0; k < n; k++) if (!fn[k]) return false;
    return true;
}

void move_page_frame(void) {  // each presented frame
    if (tried || g_game_is_la || !g_settings.battle_abxy_position || !g_nmodules) return;
    tried = true;
    static const char *const name[3] = {"f3FB846EA", "f2AD78B02", "fECBB9320"};
    uint64_t fn[3] = {0};
    if (!find(name, fn, 3) || !(begin_fn = dispatch_lookup(fn[0])) || !(chosen_fn = dispatch_lookup(fn[1])) ||
        !(close_fn = dispatch_lookup(fn[2]))) {
        LOG("[input] battle moves by position: with ZL held only (this game version's story fight not recognised)\n");
        return;
    }
    hle_override(fn[0], begin_hook, "za_move_wait_begin");
    hle_override(fn[1], chosen_hook, "za_move_wait_chosen");
    hle_override(fn[2], close_hook, "za_move_wait_close");
    LOG("[input] battle moves by position: also in the story fight without ZL (%llx %llx %llx)\n", (unsigned long long)fn[0],
        (unsigned long long)fn[1], (unsigned long long)fn[2]);
}
