// The game's controller follows the gamepad in use (#455 / #456: a two-port adapter is two gamepads, the working
// controller in port 2), and Back + Start is the menu's alone (each of the two still reaches the game by itself).
// Two SDL virtual gamepads, real SDL events, the real input.c. Never touches a physical pad.
#include <SDL3/SDL.h>
static uint64_t clock_ns = 1000000000;  // (input.c's clock: a slow machine can't fail the test)
#define SDL_GetTicksNS() clock_ns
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
int bind_pad_default(int slot) { return g_bind_pad[slot]; }
int bind_pad_host(int slot, int fam) { return g_bind_pad[slot]; }  // (by the kind of controller: tools/test_pad_layout.c)
bool bind_pad_nintendo_apart(void) { return false; }
static bool menu_open;
bool menu_input_captured(void) { return menu_open; }
static uint64_t frames;
uint64_t renderer_present_count(void) { return frames; }
bool menu_cursor_needed(void) { return false; }
bool ui_pad_pointer_active(void) { return false; }  // (runtime/ui/pad_nav.mm)
bool mouse_cam_takes(void) { return false; }  // (runtime/hle/mouse_cam.c: the mouse is the right stick)
bool bugrec_active(void) { return false; }  // (bug-report recording: F8 marks only while recording)
int settings_on_steam_deck(void) { return 0; }  // (a Steam Deck: trackpads aren't keyboard and mouse, #398)
void bugrec_mark(void) { abort(); }

static SDL_JoystickID attach(const char *name) {
    SDL_VirtualJoystickDesc d;
    SDL_INIT_INTERFACE(&d);
    d.type = SDL_JOYSTICK_TYPE_GAMEPAD, d.naxes = 6, d.nbuttons = 15, d.axis_mask = 0x3f, d.button_mask = 0x7fff;
    d.name = name;
    SDL_JoystickID id = SDL_AttachVirtualJoystick(&d);
    assert(id && SDL_OpenJoystick(id));  // (open already, as the start screen leaves every controller)
    return id;
}
static uint64_t seen;  // (the buttons the game could have read between two events)
static void pump(void) {  // the event loop: every event to input.c, as ui_run does
    SDL_UpdateJoysticks();
    SDL_Event e;
    while (SDL_PollEvent(&e)) {
        static bool back, start;  // (as runtime/ui/menu.mm menu_handle_event: Back + Start, else the open menu takes them)
        if (e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN || e.type == SDL_EVENT_GAMEPAD_BUTTON_UP) {
            if (e.gbutton.button == SDL_GAMEPAD_BUTTON_BACK) back = e.gbutton.down;
            if (e.gbutton.button == SDL_GAMEPAD_BUTTON_START) start = e.gbutton.down;
            if (e.gbutton.down && back && start) { menu_open = !menu_open; input_reset(); continue; }
        }
        if (!menu_open) input_handle_event(&e);
        seen |= menu_open ? 0 : pad_given();
    }
}
static void wait_ms(int ms) { clock_ns += (uint64_t)ms * 1000000; }
static uint64_t game(void) {  // the buttons the game reads in a new frame
    frames++;
    uint64_t b = player_buttons();
    assert(player_buttons() == b);  // (it reads several times a frame)
    return menu_open ? 0 : b;
}
static void button(SDL_JoystickID id, int b, bool down) {
    SDL_Joystick *j = SDL_GetJoystickFromID(id);
    assert(j && SDL_SetJoystickVirtualButton(j, b, down));
    pump();
}
static void axis(SDL_JoystickID id, int a, int16_t v) {
    SDL_Joystick *j = SDL_GetJoystickFromID(id);
    assert(j && SDL_SetJoystickVirtualAxis(j, a, v));
    pump();
}
static uint64_t south(void) { return pad_bits(SDL_GAMEPAD_BUTTON_SOUTH); }

static void menu_buttons(SDL_JoystickID id) {
    const int two[] = {SDL_GAMEPAD_BUTTON_BACK, SDL_GAMEPAD_BUTTON_START};
    for (int k = 0; k < 2; k++) {
        int first = two[k], second = two[!k];
        uint64_t mine = pad_bits(first);
        assert(mine && !game());
        // the two together, 60 ms apart: the menu opens and closes, the game gets nothing at any point
        for (int round = 0; round < 2; round++) {
            button(id, first, true), assert(!game());
            wait_ms(60), assert(!game());
            button(id, second, true), assert(menu_open == !round && !game());
            wait_ms(300), assert(!game());
            button(id, k ? first : second, false), assert(!game());
            button(id, k ? second : first, false), assert(!game());
            assert(!game());
        }
        // one alone, short: the game gets it once, as it is let go
        button(id, first, true), assert(!game());
        assert(input_buttons_now() == mine);  // (a movie's skip has it at once)
        wait_ms(50), button(id, first, false);
        assert(game() == mine && !game());
        // one alone, held: from 250 ms on, until it is let go
        button(id, first, true), assert(!game());
        wait_ms(300);
        assert(game() == mine && game() == mine);
        button(id, first, false), assert(!game() && !game());
    }
    // both in one report, the stick moving too: nothing in between either
    SDL_Joystick *j = SDL_GetJoystickFromID(id);
    for (int round = 0; round < 2; round++) {
        wait_ms(1000), seen = 0;
        SDL_SetJoystickVirtualAxis(j, SDL_GAMEPAD_AXIS_LEFTX, round ? 0 : 20000);
        for (int k = 0; k < 2; k++) SDL_SetJoystickVirtualButton(j, two[k], true);
        pump();
        assert(menu_open == !round && !seen && !game());
        for (int k = 0; k < 2; k++) SDL_SetJoystickVirtualButton(j, two[k], false);
        pump();
        assert(!seen && !game() && !game());
    }
    // a button held as the menu closes (the B that closes it) is nothing for the game, the next press of it is; the stick works
    button(id, two[0], true), button(id, two[1], true), button(id, two[0], false), button(id, two[1], false);
    assert(menu_open);
    button(id, SDL_GAMEPAD_BUTTON_SOUTH, true);
    menu_open = false, input_reset();
    axis(id, SDL_GAMEPAD_AXIS_LEFTX, 32767);
    assert(!game() && pad_lx == 32767);
    axis(id, SDL_GAMEPAD_AXIS_LEFTX, 0);
    button(id, SDL_GAMEPAD_BUTTON_SOUTH, false), assert(!game() && !game());
    button(id, SDL_GAMEPAD_BUTTON_SOUTH, true), assert(game() == south());
    button(id, SDL_GAMEPAD_BUTTON_SOUTH, false), assert(!game());
}

int main(void) {
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    const char *off[] = {SDL_HINT_JOYSTICK_HIDAPI, SDL_HINT_JOYSTICK_IOKIT, SDL_HINT_JOYSTICK_MFI, SDL_HINT_JOYSTICK_RAWINPUT,
                         SDL_HINT_JOYSTICK_WGI, SDL_HINT_JOYSTICK_GAMEINPUT, SDL_HINT_JOYSTICK_DIRECTINPUT,
                         SDL_HINT_XINPUT_ENABLED};
    for (size_t i = 0; i < sizeof off / sizeof *off; i++) SDL_SetHint(off[i], "0");  // (physical controllers: left alone)
    assert(SDL_Init(SDL_INIT_GAMEPAD));
    for (int i = 0; i < BIND_PAD_COUNT; i++) g_bind_pad[i] = -1;
    g_bind_pad[BIND_A] = SDL_GAMEPAD_BUTTON_SOUTH;
    g_bind_pad[BIND_MINUS] = SDL_GAMEPAD_BUTTON_BACK, g_bind_pad[BIND_PLUS] = SDL_GAMEPAD_BUTTON_START;
    SDL_JoystickID p1 = attach("port 1 (virtual)"), p2 = attach("port 2 (virtual)");
    SDL_Event none = {0};
    input_handle_event(&none);  // (the first event: connected pads opened, the first one is the game's)
    pump();
    assert(input_active_pad() == p1);
    menu_buttons(p1);

    // held on port 2: the game's pad switches and the hold stays held (#456), not just a tap
    button(p2, SDL_GAMEPAD_BUTTON_SOUTH, true);
    assert(input_active_pad() == p2 && (pad_buttons & south()));
    pump(); pump();
    assert(pad_buttons & south());
    // port 2's stick moves Link (#455)
    axis(p2, SDL_GAMEPAD_AXIS_LEFTX, 32767);
    assert(pad_lx == 32767);
    axis(p2, SDL_GAMEPAD_AXIS_LEFTX, 0);
    button(p2, SDL_GAMEPAD_BUTTON_SOUTH, false);
    assert(!(pad_buttons & south()));

    // a noisy stick on port 1: drift doesn't take the pad, nor does a full push while port 2 is in use
    axis(p1, SDL_GAMEPAD_AXIS_LEFTX, 9000);
    assert(input_active_pad() == p2 && pad_lx == 0);
    button(p2, SDL_GAMEPAD_BUTTON_SOUTH, true);
    axis(p1, SDL_GAMEPAD_AXIS_LEFTX, 32767);
    assert(input_active_pad() == p2 && pad_lx == 0);
    button(p2, SDL_GAMEPAD_BUTTON_SOUTH, false);
    axis(p1, SDL_GAMEPAD_AXIS_LEFTX, 0);
    // a clear stick push on port 1 while port 2 rests does
    axis(p1, SDL_GAMEPAD_AXIS_LEFTY, -32768);
    assert(input_active_pad() == p1 && pad_ly > 32000);
    axis(p1, SDL_GAMEPAD_AXIS_LEFTY, 0);
    button(p2, SDL_GAMEPAD_BUTTON_SOUTH, true);
    assert(input_active_pad() == p2);
    button(p2, SDL_GAMEPAD_BUTTON_SOUTH, false);

    // the right stick's ends (#334): 0 at rest, full near the end, in between as it is
    axis(p2, SDL_GAMEPAD_AXIS_RIGHTX, 900), axis(p2, SDL_GAMEPAD_AXIS_RIGHTY, 600);
    assert(input_active_pad() == p2 && !pad_rx && !pad_ry);
    axis(p2, SDL_GAMEPAD_AXIS_RIGHTY, 0), axis(p2, SDL_GAMEPAD_AXIS_RIGHTX, 9000);
    assert(pad_rx == 9000 && !pad_ry);
    axis(p2, SDL_GAMEPAD_AXIS_RIGHTX, -30800);
    assert(pad_rx == -32767 && !pad_ry);
    // (no step on the way to full)
    for (int v = 9000, was = 9000; v <= 32767; v += 50, was = pad_rx) {
        axis(p2, SDL_GAMEPAD_AXIS_RIGHTX, (int16_t)v);
        assert(pad_rx >= was && pad_rx - was <= 100);
    }
    axis(p2, SDL_GAMEPAD_AXIS_RIGHTX, 0);
    assert(!pad_rx && !pad_ry);

    // the game's pad unplugged: the other one takes over
    assert(SDL_DetachVirtualJoystick(p2));
    pump();
    assert(input_active_pad() == p1);
    button(p1, SDL_GAMEPAD_BUTTON_SOUTH, true);
    assert(pad_buttons & south());
    button(p1, SDL_GAMEPAD_BUTTON_SOUTH, false);
    assert(SDL_DetachVirtualJoystick(p1));
    pump();
    assert(input_active_pad() == 0 && !pad_buttons);
    SDL_Quit();
    puts("PASS: press / stick on port 2 takes the game's pad and holds stay held; drift and in-use guard; unplug fallback; Back + Start; the right stick's ends");
    return 0;
}
