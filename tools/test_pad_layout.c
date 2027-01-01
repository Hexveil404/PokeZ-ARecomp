// A/B/X/Y go by the letters on the controller in use: an Xbox pad's bottom button is the Switch's A, and a Switch
// controller's (Pro, Joy-Cons, Switch 2's) is its B, with both connected and the same settings file. SDL virtual
// gamepads, real SDL events, the real input.c and bindings.c (on the command line). Never touches a physical pad.
#include <SDL3/SDL.h>
static void input_reset(void);  // (static: what isn't used here needs no stand-ins)
static void input_play(void);
static void input_load_user_mappings(void);
static bool input_user_blocked(const SDL_Event *e);
static bool input_plus_held(void);
static const char *input_plus_name(void);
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

Settings g_settings;
bool g_settings_fresh;
void settings_save(void) {}
void rt_launcher_log(const char *fmt, ...) { (void)fmt; }
bool menu_is_open(void) { return false; }
bool menu_input_captured(void) { return false; }
bool menu_cursor_needed(void) { return false; }
bool ui_pad_pointer_active(void) { return false; }
bool mouse_cam_takes(void) { return false; }
bool bugrec_active(void) { return false; }
void bugrec_mark(void) { abort(); }
int settings_on_steam_deck(void) { return 0; }
uint64_t renderer_present_count(void) { return 0; }
KEvent *kernel_create_event_pair(uint32_t *w, uint32_t *r) { abort(); }
KSharedMem *kernel_create_shared_memory(uint64_t size, void (*on_map)(KSharedMem *), uint32_t *handle) { abort(); }
Service *service_new(const char *n, ServiceHandler h, void *state) { abort(); }
void ipc_return_object(IpcResp *r, Service *s) { abort(); }
int game_in_play(void) { abort(); }
int cheats_link_health(int *max) { abort(); }

enum { A = 1 << BIND_A, B = 1 << BIND_B, X = 1 << BIND_X, Y = 1 << BIND_Y, L = 1 << BIND_L };
enum { SOUTH = SDL_GAMEPAD_BUTTON_SOUTH, EAST = SDL_GAMEPAD_BUTTON_EAST, WEST = SDL_GAMEPAD_BUTTON_WEST,
       NORTH = SDL_GAMEPAD_BUTTON_NORTH, LB = SDL_GAMEPAD_BUTTON_LEFT_SHOULDER };

static SDL_JoystickID attach(uint16_t vendor, uint16_t product) {
    SDL_VirtualJoystickDesc d;
    SDL_INIT_INTERFACE(&d);
    d.type = SDL_JOYSTICK_TYPE_GAMEPAD, d.naxes = 6, d.nbuttons = 15, d.axis_mask = 0x3f, d.button_mask = 0x7fff;
    d.vendor_id = vendor, d.product_id = product, d.name = "virtual";
    SDL_JoystickID id = SDL_AttachVirtualJoystick(&d);
    assert(id);
    return id;
}
static void pump(void) {
    SDL_UpdateJoysticks();
    SDL_Event e;
    while (SDL_PollEvent(&e)) input_handle_event(&e);
}
static uint64_t press(SDL_JoystickID id, int button) {  // what the game gets for it
    SDL_Joystick *j = SDL_GetJoystickFromID(id);
    assert(j && SDL_SetJoystickVirtualButton(j, button, true));
    pump();
    uint64_t b = pad_buttons;
    assert(SDL_SetJoystickVirtualButton(j, button, false));
    pump();
    assert(!pad_buttons);
    return b;
}
static bool letters(SDL_JoystickID id) { return press(id, SOUTH) == A && press(id, EAST) == B && press(id, WEST) == X && press(id, NORTH) == Y; }
static bool positions(SDL_JoystickID id) { return press(id, SOUTH) == B && press(id, EAST) == A && press(id, WEST) == Y && press(id, NORTH) == X; }

static char saved[2000];
static void save(void) {
    FILE *f = tmpfile();
    assert(f);
    bind_settings_save(f);
    rewind(f);
    saved[fread(saved, 1, sizeof saved - 1, f)] = 0;
    fclose(f);
}
static void load(void) {  // (a new start: the defaults, then the file)
    bind_reset(BIND_DEV_PAD, -1);
    char text[2000], *at = NULL;
    strcpy(text, saved);
    for (char *l = strtok_r(text, "\n", &at); l; l = strtok_r(NULL, "\n", &at)) {
        char key[40], val[40];
        if (sscanf(l, "%39s = %39s", key, val) == 2) bind_settings_load(key, val);
    }
}
static void capture(int slot, int button, int fam) {  // the Controls page with that kind of controller as the device
    SDL_Event e = {.gbutton = {.type = SDL_EVENT_GAMEPAD_BUTTON_DOWN, .button = (Uint8)button, .down = true}};
    bind_capture_begin(BIND_DEV_PAD, slot, fam);
    assert(bind_capture_event(&e));
}

int main(void) {
#ifdef _WIN32
    _set_error_mode(_OUT_TO_STDERR);  // (a failed check: text, not a window)
#endif
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    const char *off[] = {SDL_HINT_JOYSTICK_HIDAPI, SDL_HINT_JOYSTICK_IOKIT, SDL_HINT_JOYSTICK_MFI, SDL_HINT_JOYSTICK_RAWINPUT,
                         SDL_HINT_JOYSTICK_WGI, SDL_HINT_JOYSTICK_GAMEINPUT, SDL_HINT_JOYSTICK_DIRECTINPUT,
                         SDL_HINT_XINPUT_ENABLED};
    for (size_t i = 0; i < sizeof off / sizeof *off; i++) SDL_SetHint(off[i], "0");  // (physical controllers: left alone)
    assert(SDL_Init(SDL_INIT_GAMEPAD));
    assert(input_bind_family() == -1 && input_bind_family_of(0) == -1);

    // a first start with a Switch controller, an Xbox pad comes later
    assert(bind_boot_family() == -1);
    SDL_JoystickID nin = attach(0x057e, 0x2009);
    assert(bind_boot_family() == 0);
    g_settings_fresh = true;
    bind_pad_first_start();
    assert(bind_is_default(BIND_DEV_PAD, 0) && bind_pad_face_is(false, 0) && bind_pad_face_is(true, 1));
    pump();
    assert(positions(nin));
    SDL_JoystickID xbox = attach(0x045e, 0x0b12), ps = attach(0x054c, 0x0ce6);
    pump();
    for (int i = 0; i < 2; i++) assert(letters(xbox) && positions(nin) && letters(ps));  // (each as it is picked up)
    assert(input_bind_family_of(nin) == 0 && input_bind_family_of(xbox) == 1);
    save(), load();
    assert(!strstr(saved, "nintendo") && letters(xbox) && positions(nin));

    // the Xbox pad connected first: the button icons go by the one played with all the same
    SDL_DetachVirtualJoystick(nin);
    nin = attach(0x057e, 0x2009);
    pump();
    assert(positions(nin) && bind_label_family() == 0 && bind_prompt_host(BIND_A) == EAST);
    assert(letters(xbox) && bind_label_family() == 1 && bind_prompt_host(BIND_A) == SOUTH);
    assert(letters(ps) && bind_label_family() == 2);

    // the other Switch controllers
    static const uint16_t more[] = {0x2006, 0x2007, 0x2008, 0x2066, 0x2067, 0x2068, 0x2069};
    for (size_t i = 0; i < sizeof more / sizeof *more; i++) {
        SDL_JoystickID id = attach(0x057e, more[i]);
        pump();
        if (!positions(id)) printf("057e:%04x isn't taken for a Switch controller\n", more[i]), exit(1);
        SDL_DetachVirtualJoystick(id);
        pump();
    }

    // the Xbox letters chosen for the Switch controller, kept over a start; its positions again: the others stay
    bind_pad_face_preset(true, 0);
    assert(letters(nin) && letters(xbox) && bind_pad_face_is(true, 0) && !bind_pad_nintendo_apart());
    save(), load();
    assert(letters(nin) && letters(xbox));
    bind_pad_face_preset(false, 0);
    assert(positions(nin) && letters(xbox));
    // the others on the positions: the same there, and back
    bind_pad_face_preset(false, 1);
    assert(positions(nin) && positions(xbox) && positions(ps));
    save();
    assert(!*saved);  // (as a settings file from before the first start set the letters)
    load();
    assert(positions(nin) && positions(xbox));
    bind_pad_face_preset(true, 0);
    assert(letters(nin) && positions(xbox) && bind_pad_face_is(true, 0) && bind_pad_face_is(false, 1));
    save(), load();
    assert(letters(nin) && positions(xbox));
    bind_pad_face_preset(false, 0);
    assert(positions(nin) && positions(xbox));
    bind_pad_face_preset(true, 1);
    assert(positions(nin) && letters(xbox));

    // the Xbox letters bound to it one by one, and the same button pressed again
    capture(BIND_A, EAST, 0);
    assert(positions(nin) && letters(xbox));
    capture(BIND_A, SOUTH, 0);
    assert(press(nin, SOUTH) == A && press(nin, EAST) == B && press(nin, NORTH) == X && press(nin, WEST) == Y);
    capture(BIND_X, WEST, 0);
    assert(letters(nin) && letters(xbox));
    save(), load();
    assert(letters(nin) && letters(xbox));
    bind_pad_face_preset(false, 0);
    assert(positions(nin) && letters(xbox));

    // an adapter that calls itself a Switch controller: the letters of the icons chosen for it
    g_settings.prompts = PROMPTS_PLAYSTATION;
    assert(letters(nin) && letters(xbox) && input_bind_family_of(nin) == 2 && bind_label_family() == 1);
    g_settings.prompts = PROMPTS_NINTENDO;
    assert(positions(nin) && letters(xbox));
    g_settings.prompts = PROMPTS_AUTO;
    // what a start prepares: the Switch's layout only without another kind connected
    assert(bind_boot_family() > 0);

    // another button rebound on the Switch controller: A/B/X/Y stay apart
    capture(BIND_L, SDL_GAMEPAD_BUTTON_LEFT_STICK, 0);
    assert(press(nin, SDL_GAMEPAD_BUTTON_LEFT_STICK) == L && press(xbox, SDL_GAMEPAD_BUTTON_LEFT_STICK) == L);
    assert(positions(nin) && letters(xbox));
    // the defaults again, from its side: the Xbox pad's letters stay
    bind_reset(BIND_DEV_PAD, 0);
    assert(press(nin, LB) == L && positions(nin) && letters(xbox));
    // one of the four rebound on it: from what it had, and for every controller, as any binding
    capture(BIND_A, LB, 0);
    assert(press(nin, LB) == A && press(nin, EAST) == L && press(nin, SOUTH) == B && press(nin, NORTH) == X);
    assert(press(xbox, LB) == A && press(xbox, EAST) == L && press(xbox, SOUTH) == B);
    save(), load();
    assert(press(nin, LB) == A && press(nin, SOUTH) == B);
    // undone on it, by hand or with the defaults: the others have their letters again, also after a start
    capture(BIND_A, EAST, 0);
    assert(positions(nin) && letters(xbox) && press(nin, LB) == L && !strstr((save(), saved), "others"));
    capture(BIND_A, LB, 0);
    save(), load();
    bind_reset(BIND_DEV_PAD, 0);
    assert(positions(nin) && letters(xbox) && press(nin, LB) == L);
    capture(BIND_L, SOUTH, 0);  // (through the other button)
    assert(press(nin, LB) == B && press(xbox, LB) == B && press(xbox, SOUTH) == L);
    capture(BIND_L, LB, 0);
    assert(positions(nin) && letters(xbox) && press(xbox, LB) == L);
    capture(BIND_A, SOUTH, 0);
    bind_pad_face_preset(true, 0);
    assert(letters(nin) && letters(xbox));
    bind_pad_face_preset(false, 1);
    capture(BIND_A, SOUTH, 0), capture(BIND_A, EAST, 0);  // (from its letters: X and Y stay as they were)
    assert(press(nin, SOUTH) == B && press(nin, EAST) == A && press(nin, WEST) == X && press(xbox, WEST) == X);
    bind_pad_face_preset(true, 0);
    assert(letters(nin) && positions(xbox));
    bind_pad_face_preset(false, 0);
    // one rebound on another controller is for all of them, with nothing to go back to
    capture(BIND_A, LB, 1);
    assert(press(nin, LB) == A && press(xbox, LB) == A && !strstr((save(), saved), "others"));
    bind_reset(BIND_DEV_PAD, 0);
    assert(positions(nin) && positions(xbox));
    bind_pad_face_preset(true, 1);
    bind_reset(BIND_DEV_PAD, 1);
    assert(positions(nin) && positions(xbox));

    // the start screen, back from the game: the controller played with is unplugged while a button and a stick are held on
    // another, whose letting go the start screen sees alone
    bind_pad_face_preset(true, 1);
    assert(letters(xbox));
    SDL_Joystick *j = SDL_GetJoystickFromID(nin);
    SDL_DetachVirtualJoystick(ps), pump();
    for (int held = 1; held >= 0; held--) {
        assert(SDL_SetJoystickVirtualButton(j, SOUTH, held) && SDL_SetJoystickVirtualAxis(j, SDL_GAMEPAD_AXIS_LEFTX, held ? 32767 : 0));
        SDL_UpdateJoysticks(), SDL_FlushEvents(SDL_EVENT_GAMEPAD_AXIS_MOTION, SDL_EVENT_GAMEPAD_BUTTON_UP);
        if (!held) break;
        SDL_DetachVirtualJoystick(xbox), pump();
        assert(pad_buttons == B && pad_lx > 30000 && input_bind_family() == 0);  // (the other one took over)
    }
    input_play();
    assert(!pad_buttons && !pad_lx && positions(nin));
    // held as Play is pressed: not the game's until it is let go, and a trigger pressed again counts at once
    assert(SDL_SetJoystickVirtualButton(j, SOUTH, true) && SDL_SetJoystickVirtualAxis(j, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, 32767));
    SDL_UpdateJoysticks(), SDL_FlushEvents(SDL_EVENT_GAMEPAD_AXIS_MOTION, SDL_EVENT_GAMEPAD_BUTTON_UP);
    input_play();
    assert(!pad_buttons);
    for (int down = 0; down < 2; down++) {
        assert(SDL_SetJoystickVirtualAxis(j, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, down ? 32767 : -32768));
        SDL_UpdateJoysticks();
    }
    pump();
    assert(pad_buttons == 1 << BIND_ZL);
    assert(SDL_SetJoystickVirtualButton(j, SOUTH, false) && SDL_SetJoystickVirtualAxis(j, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, -32768));
    pump();
    assert(!pad_buttons && positions(nin));
    SDL_DetachVirtualJoystick(nin), pump();
    assert(input_bind_family() == -1);
    SDL_Quit();
    puts("PASS: letters on Xbox and PlayStation pads, positions on Switch controllers, side by side; chosen layouts, rebinds and resets kept");
    return 0;
}
