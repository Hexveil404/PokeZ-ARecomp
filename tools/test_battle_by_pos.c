// "Battle moves by position" (#224): A / B / X / Y go by position while ZL is held for a move, not while ZL and ZR
// are held to throw a ball - there the Switch's B (cancel) must stay on the button bound to it. And in the story fight
// whose moves need no ZL (#459), while the game waits for one. The real input.c, host buttons set as a test script does
// (host_test), no controller touched; the real move_page.c on a small made-up program with the three script functions.
#include <SDL3/SDL.h>
static void input_reset(void);
static void input_load_user_mappings(void);
static bool input_user_blocked(const SDL_Event *e);
static bool input_plus_held(void);
static const char *input_plus_name(void);
static int input_pad_family(void);
static void input_handle_event(const SDL_Event *e);
static void input_frame(uint64_t frame);
static uint64_t input_buttons_now(void);
#include "../runtime/hle.h"
#include "../runtime/ipc.h"
#undef HLE_FUNC
#define HLE_FUNC(sym, fn) static void fn(Cpu *c)
#undef RT_ON_RESET
#define RT_ON_RESET(fn) static void fn(void)
#undef SERVICE
#define SERVICE(name, fn) static void fn(Service *s, IpcReq *req, IpcResp *resp)
#include "../runtime/hle/input.c"
#include "../runtime/hle/move_page.c"
#include "../runtime/services/hid_set.c"
#undef NDEBUG
#include <assert.h>

bool menu_is_open(void) { return false; }
Settings g_settings;
KEvent *kernel_create_event_pair(uint32_t *w, uint32_t *r) { abort(); }
KSharedMem *kernel_create_shared_memory(uint64_t size, void (*on_map)(KSharedMem *), uint32_t *handle) { abort(); }
Service *service_new(const char *n, ServiceHandler h, void *state) { abort(); }
void ipc_return_object(IpcResp *r, Service *s) { abort(); }
int game_in_play(void) { abort(); }
int cheats_link_health(int *max) { abort(); }
int bind_label_family(void) { abort(); }
int16_t g_bind_pad[BIND_PAD_COUNT], g_bind_key[BIND_KEY_COUNT];  // (A on the bottom button, as by default)
int16_t g_bind_mouse[MOUSEB_COUNT];  // (ZA Recomp's mouse buttons and menus: unused here)
int bind_mouse_from_sdl(int b) { return -1; }
int bind_pad_host(int slot, int fam) { return g_bind_pad[slot]; }  // (by the kind of controller: tools/test_pad_layout.c)
bool bind_pad_nintendo_apart(void) { return false; }
// the defaults: by position (the Switch's A on the right, B at the bottom); the player's bindings here: by letter
int bind_pad_default(int slot) {
    return slot == BIND_A ? SDL_GAMEPAD_BUTTON_EAST : slot == BIND_B ? SDL_GAMEPAD_BUTTON_SOUTH
         : slot == BIND_X ? SDL_GAMEPAD_BUTTON_NORTH : slot == BIND_Y ? SDL_GAMEPAD_BUTTON_WEST : g_bind_pad[slot];
}
bool menu_input_captured(void) { return false; }
bool menu_cursor_needed(void) { return false; }
bool ui_pad_pointer_active(void) { return false; }  // (runtime/ui/pad_nav.mm)
bool mouse_cam_takes(void) { return false; }  // (runtime/hle/mouse_cam.c: the mouse is the right stick)
bool bugrec_active(void) { return false; }
int settings_on_steam_deck(void) { return 0; }  // (a Steam Deck: trackpads aren't keyboard and mouse, #398)
void bugrec_mark(void) { abort(); }

static uint64_t game(uint32_t host) {  // the Switch buttons the game gets for these host buttons
    test_pad = host;
    recompute_pad();
    return pad_buttons;
}

// The rules without the story fight, written out once more: what every other place of the game must keep getting
static uint64_t ref_bits(uint32_t host, int h, bool by_pos) {
    uint64_t b = 0;
    for (int i = 0; i < BIND_PAD_COUNT; i++)
        if ((by_pos && i <= BIND_Y ? bind_pad_default(i) : g_bind_pad[i]) == h && (host >> h & 1)) b |= 1ull << i;
    return b;
}
static bool ref_by_pos(uint32_t host) {
    int zl = g_bind_pad[BIND_ZL], zr = g_bind_pad[BIND_ZR];
    return g_settings.battle_abxy_position && zl >= 0 && (host >> zl & 1) && !(zr >= 0 && (host >> zr & 1));
}
static uint64_t ref(uint32_t host) {
    uint64_t b = 0;
    for (int h = 0; h < PADB_HOST_COUNT; h++) b |= ref_bits(host, h, ref_by_pos(host));
    return b;
}

// A controller button as an event, and what the game's next poll gets (fill_state: held, and presses it missed)
static void press(int b, bool down) {
    SDL_Event e = {.gbutton = {.type = down ? SDL_EVENT_GAMEPAD_BUTTON_DOWN : SDL_EVENT_GAMEPAD_BUTTON_UP,
                               .which = TEST_DEVICE, .button = (Uint8)b, .down = down}};
    test_pad = down ? test_pad | 1u << b : test_pad & ~(1u << b);
    input_handle_event(&e);
}
static uint64_t poll(void) {
    uint64_t held = key_buttons | pad_buttons;
    atomic_fetch_and(&press_unseen, ~held);
    return held | atomic_exchange(&tap_buttons, 0);
}
static uint64_t tap(int b) { press(b, true); uint64_t v = poll(); press(b, false); assert(!poll()); return v; }
static uint64_t quick_tap(int b) { press(b, true); press(b, false); uint64_t v = poll(); assert(!poll()); return v; }  // (between two polls)

// A program with the three script functions, in main's layout: names in the read-only part, {name, function} in the data
static struct { uint32_t text[64]; char ro[256]; uint64_t data[32]; } prog;
Module g_modules[6];
int g_nmodules, g_game_is_la;
static HostFn hook[3];
static int hooks, begun, closed, asked;
static uint8_t answer;  // (what the script's question returns: 0x01 false, 0x11 true)
static uint64_t lua_stack[8], lua_state[8];
static void fake_begin(Cpu *c) { begun++; }
static void fake_chosen(Cpu *c) { asked++; ((uint8_t *)lua_stack)[8] = answer; lua_state[2] = (uint64_t)(uintptr_t)(lua_stack + 2); }
static void fake_close(Cpu *c) { closed++; }
GuestFn dispatch_lookup(uint64_t a) {
    int i = (int)((a - (uint64_t)(uintptr_t)prog.text) / 4);
    return i == 8 ? fake_begin : i == 16 ? fake_chosen : i == 24 ? fake_close : NULL;
}
void hle_override(uint64_t a, HostFn fn, const char *name) {
    hook[(int)((a - (uint64_t)(uintptr_t)prog.text) / 4) / 8 - 1] = fn, hooks++;
}
static void make_program(int copies) {  // (copies: how often the last function's pair is there)
    memset(&prog, 0, sizeof prog);
    static const char *const n[3] = {"f3FB846EA", "f2AD78B02", "fECBB9320"};
    Module *m = &g_modules[0];
    m->base = (uint64_t)(uintptr_t)&prog, m->text_off = 0, m->text_size = sizeof prog.text;
    m->ro_off = offsetof(__typeof__(prog), ro), m->ro_size = sizeof prog.ro;
    m->data_off = offsetof(__typeof__(prog), data), m->data_size = sizeof prog.data;
    g_nmodules = 1;
    int at = 4;
    for (int i = 0; i < 3; i++) {
        strcpy(prog.ro + 20 + 40 * i, n[i]);
        for (int k = 0; k < (i == 2 ? copies : 1); k++, at += 2)
            prog.data[at] = (uint64_t)(uintptr_t)(prog.ro + 20 + 40 * i), prog.data[at + 1] = (uint64_t)(uintptr_t)(prog.text + 8 * (i + 1));
    }
    prog.data[1] = (uint64_t)(uintptr_t)(prog.ro + 20);  // (the name somewhere else, no function after it: not a pair)
    move_page_reset();
    hooks = 0;
}
static void script(int i) {  // the story script calls its function i: 0 the choice begins, 1 chosen?, 2 the page closes
    static Cpu c;
    c.x[0] = (uint64_t)(uintptr_t)lua_state;
    hook[i](&c);
}

static void story_fight(void) {
    const int right = SDL_GAMEPAD_BUTTON_EAST, bottom = SDL_GAMEPAD_BUTTON_SOUTH, top = SDL_GAMEPAD_BUTTON_NORTH,
              left = SDL_GAMEPAD_BUTTON_WEST;
    const uint64_t A = 1ull << BIND_A, B = 1ull << BIND_B, X = 1ull << BIND_X, Y = 1ull << BIND_Y, ZL = 1ull << BIND_ZL,
                   ZR = 1ull << BIND_ZR;
    // the hooks: nothing looked for with the option off; a program without the functions, or with two: none set
    g_settings.battle_abxy_position = false;
    make_program(1); move_page_frame(); assert(!hooks);
    g_settings.battle_abxy_position = true;
    make_program(0); move_page_frame(); assert(!hooks);
    make_program(2); move_page_frame(); assert(!hooks);
    make_program(1); move_page_frame(); move_page_frame(); assert(hooks == 3);

    // before the choice, during it, after it
    assert(tap(right) == B && tap(bottom) == A && tap(top) == Y && tap(left) == X);  // (the player's bindings, by letter)
    script(0); assert(begun == 1);
    for (int i = 0; i < 2; i++) {
        assert(tap(right) == A && tap(bottom) == B && tap(top) == X && tap(left) == Y);  // (#459: where the game draws them)
        assert(quick_tap(right) == A && quick_tap(bottom) == B && quick_tap(top) == X && quick_tap(left) == Y);
        answer = 0x01; script(1);  // ("not yet")
    }
    test_pad = 1u << PADB_LTRIGGER; recompute_pad();  // (ZL held there: the same)
    press(right, true); assert(poll() == (ZL | A)); press(right, false); assert(poll() == ZL);
    test_pad = 1u << PADB_LTRIGGER | 1u << PADB_RTRIGGER; recompute_pad();  // (ZL + ZR held there: still by position)
    press(right, true); assert(poll() == (ZL | ZR | A)); press(right, false); assert(poll() == (ZL | ZR));
    test_pad = 0; recompute_pad(); input_reset();
    // the pick: the button held as the game takes it stays that button until released, then it's by letter again
    press(right, true); assert(poll() == A);
    answer = 0x11; script(1);
    recompute_pad(); assert(poll() == A);
    press(left, true); assert(poll() == (A | X)); press(left, false); assert(poll() == A);  // (a new press: by letter)
    press(right, false); assert(poll() == 0);
    assert(tap(right) == B && quick_tap(right) == B && tap(bottom) == A);
    // a button held as the choice begins stays what it was, and is by position from its next press
    press(bottom, true); assert(poll() == A);
    script(0); recompute_pad(); assert(poll() == A);
    press(right, true); assert(poll() == A); press(right, false); assert(poll() == A);  // (A already held, by letter)
    press(bottom, false); assert(poll() == 0);
    assert(tap(bottom) == B);
    // pressed and released across the end between two polls: one tap of the button it was, nothing else
    press(right, true); answer = 0x11; script(1); press(right, false); assert(poll() == A && poll() == 0);
    // ... across the beginning
    press(right, true); script(0); press(right, false); assert(poll() == B && poll() == 0);
    // the menu had its release: the next press is a new one
    press(right, true); poll(); script(2); assert(closed == 1);
    test_pad = 0; press(right, true); assert(poll() == B); press(right, false); assert(poll() == 0);
    // the page closed, or the game no longer asking for a second: by letter
    script(0); assert(tap(right) == A); script(2); assert(tap(right) == B);
    script(0); assert(tap(right) == A); SDL_Delay(1100); assert(tap(right) == B);
    answer = 0x01; script(1); assert(tap(right) == A);  // (it asks again: waiting still)
    // the keyboard keeps its keys
    g_bind_key[BIND_A] = SDL_SCANCODE_K, g_bind_key[BIND_B] = SDL_SCANCODE_J;
    script(0); test_keys[SDL_SCANCODE_J] = 1; recompute_keyboard(); assert(poll() == B);
    test_keys[SDL_SCANCODE_J] = 0; recompute_keyboard(); assert(poll() == 0);
    // a move also bound to a shoulder button: by position there as with ZL held; its other buttons keep working
    g_bind_pad[BIND_A] = SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, g_bind_pad[BIND_L] = SDL_GAMEPAD_BUTTON_LEFT_SHOULDER;
    script(0); assert(tap(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER) == 0 && tap(right) == A);
    assert(tap(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER) == 1ull << BIND_L);
    script(2); assert(tap(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER) == A && tap(right) == B);
    g_bind_pad[BIND_A] = SDL_GAMEPAD_BUTTON_SOUTH, g_bind_pad[BIND_L] = -1;
    // the option off: the player's bindings there too
    g_settings.battle_abxy_position = false;
    script(0); assert(tap(right) == B && tap(bottom) == A && tap(top) == Y && tap(left) == X);
    script(2);
}

// Everywhere else nothing changes: random bindings and presses, against the rules written out above
static void same_as_before(void) {
    int16_t keep[BIND_PAD_COUNT];
    memcpy(keep, g_bind_pad, sizeof keep);
    uint32_t r = 459;
#define RND(n) ((r = r * 1664525u + 1013904223u) >> 8) % (n)
    for (int round = 0; round < 3000; round++) {
        for (int i = 0; i < BIND_PAD_COUNT; i++) g_bind_pad[i] = (int16_t)(RND(PADB_HOST_COUNT + 1)) - 1;
        g_settings.battle_abxy_position = round & 1;
        test_pad = 0; recompute_pad(); input_reset();
        uint64_t unseen = 0, taps = 0;  // (press_unseen, tap_buttons by the same rules)
        bool by_pos = false;
        for (int k = 0; k < 60; k++) {
            int h = RND(4) ? SDL_GAMEPAD_BUTTON_SOUTH + RND(4) : RND(SDL_GAMEPAD_BUTTON_COUNT);
            if (round & 2 && !(RND(3)) && g_bind_pad[BIND_ZL] >= 0 && g_bind_pad[BIND_ZL] < SDL_GAMEPAD_BUTTON_COUNT) h = g_bind_pad[BIND_ZL];
            bool down = !(test_pad >> h & 1);
            uint64_t b = ref_bits(1u << h, h, by_pos);
            if (down) unseen |= b;
            else taps |= unseen & b, unseen &= ~b;
            press(h, down);
            by_pos = ref_by_pos(test_pad);
            assert(pad_buttons == ref(test_pad));
            if (RND(2)) {
                uint64_t held = ref(test_pad);
                unseen &= ~held;
                assert(poll() == (held | taps));
                taps = 0;
            }
        }
    }
    test_pad = 0; recompute_pad(); input_reset();
    memcpy(g_bind_pad, keep, sizeof keep);
}

int main(void) {
    for (int i = 0; i < BIND_PAD_COUNT; i++) g_bind_pad[i] = -1;
    g_bind_pad[BIND_A] = SDL_GAMEPAD_BUTTON_SOUTH, g_bind_pad[BIND_B] = SDL_GAMEPAD_BUTTON_EAST;  // (by letter: Xbox A = A)
    g_bind_pad[BIND_X] = SDL_GAMEPAD_BUTTON_WEST, g_bind_pad[BIND_Y] = SDL_GAMEPAD_BUTTON_NORTH;
    g_bind_pad[BIND_ZL] = PADB_LTRIGGER, g_bind_pad[BIND_ZR] = PADB_RTRIGGER;
    host_test = true;
    g_settings.battle_abxy_position = true;
    const uint32_t east = 1u << SDL_GAMEPAD_BUTTON_EAST, lt = 1u << PADB_LTRIGGER, rt = 1u << PADB_RTRIGGER;
    const uint64_t A = 1ull << BIND_A, B = 1ull << BIND_B, ZL = 1ull << BIND_ZL, ZR = 1ull << BIND_ZR;
    assert(game(east) == B);                 // (no trigger: the player's binding)
    assert(game(rt | east) == (ZR | B));     // (RT alone, the ball ready: B cancels)
    assert(game(lt | east) == (ZL | A));     // (LT alone, a battle's moves: by position, the right button is A)
    assert(game(lt | rt | east) == (ZL | ZR | B));  // (#224: aiming and the ball ready - B still cancels)
    g_settings.battle_abxy_position = false;
    assert(game(lt | east) == (ZL | B));     // (the option off: always the bindings)
    // ZL let go with the move's button still held: by letter again, as before
    g_settings.battle_abxy_position = true;
    assert(game(lt | east) == (ZL | A) && game(east) == B && game(0) == 0);
    same_as_before();
    story_fight();
    same_as_before();  // (after the fight too)
    printf("battle moves by position: ok\n");
    return 0;
}
