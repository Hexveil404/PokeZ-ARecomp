// Control remapping: tables runtime/hle/input.c reads on every input event (so a change applies at once), the
// capture used by the "click a binding, then press" UI, and their larecomp.ini lines. See runtime/input_bind.h.
#include <SDL3/SDL.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "../input_bind.h"
#include "../settings.h"

_Static_assert(PADB_LTRIGGER == SDL_GAMEPAD_BUTTON_COUNT, "trigger pseudo-buttons follow SDL's buttons");

// Defaults: Nintendo layout by position (east = A, south = B, north = X, west = Y), triggers = ZL / ZR;
// keyboard WASD left stick, arrows d-pad, K/J/L/I = A/B/X/Y, Q/E = L/R, 1/3 = ZL/ZR, Enter / Backspace = Plus /
// Minus, F / numpad 0 = stick clicks, numpad 8/5/4/6 right stick.
#define DEF_PAD { \
    SDL_GAMEPAD_BUTTON_EAST, SDL_GAMEPAD_BUTTON_SOUTH, SDL_GAMEPAD_BUTTON_NORTH, SDL_GAMEPAD_BUTTON_WEST, \
    SDL_GAMEPAD_BUTTON_LEFT_STICK, SDL_GAMEPAD_BUTTON_RIGHT_STICK, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, \
    SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, PADB_LTRIGGER, PADB_RTRIGGER, SDL_GAMEPAD_BUTTON_START, SDL_GAMEPAD_BUTTON_BACK, \
    SDL_GAMEPAD_BUTTON_DPAD_LEFT, SDL_GAMEPAD_BUTTON_DPAD_UP, SDL_GAMEPAD_BUTTON_DPAD_RIGHT, SDL_GAMEPAD_BUTTON_DPAD_DOWN}
#define DEF_KEY { \
    SDL_SCANCODE_K, SDL_SCANCODE_J, SDL_SCANCODE_L, SDL_SCANCODE_I, SDL_SCANCODE_F, SDL_SCANCODE_KP_0, \
    SDL_SCANCODE_Q, SDL_SCANCODE_E, SDL_SCANCODE_1, SDL_SCANCODE_3, SDL_SCANCODE_RETURN, SDL_SCANCODE_BACKSPACE, \
    SDL_SCANCODE_LEFT, SDL_SCANCODE_UP, SDL_SCANCODE_RIGHT, SDL_SCANCODE_DOWN, \
    SDL_SCANCODE_W, SDL_SCANCODE_S, SDL_SCANCODE_A, SDL_SCANCODE_D, SDL_SCANCODE_KP_8, SDL_SCANCODE_KP_5, \
    SDL_SCANCODE_KP_4, SDL_SCANCODE_KP_6}
static const int16_t k_def_pad[BIND_PAD_COUNT] = DEF_PAD, k_def_key[BIND_KEY_COUNT] = DEF_KEY;
int16_t g_bind_pad[BIND_PAD_COUNT] = DEF_PAD, g_bind_key[BIND_KEY_COUNT] = DEF_KEY;
// mouse: left ZR (Pokémon Z-A throws the ball), right ZL (aims / locks on)
#define DEF_MOUSE {BIND_ZR, BIND_ZL, -1, -1, -1}
static const int16_t k_def_mouse[MOUSEB_COUNT] = DEF_MOUSE;
int16_t g_bind_mouse[MOUSEB_COUNT] = DEF_MOUSE;
static const char *const k_mouse_ini[MOUSEB_COUNT] = {"left", "right", "middle", "x1", "x2"};
static const char *const k_mouse_names[MOUSEB_COUNT] = {"Left button", "Right button", "Middle button", "Back side button", "Forward side button"};

const char *bind_mouse_name(int mb) { return mb >= 0 && mb < MOUSEB_COUNT ? k_mouse_names[mb] : "?"; }
int bind_mouse_from_sdl(int b) {
    switch (b) {
    case SDL_BUTTON_LEFT: return MOUSEB_LEFT;
    case SDL_BUTTON_RIGHT: return MOUSEB_RIGHT;
    case SDL_BUTTON_MIDDLE: return MOUSEB_MIDDLE;
    case SDL_BUTTON_X1: return MOUSEB_X1;
    case SDL_BUTTON_X2: return MOUSEB_X2;
    default: return -1;
    }
}
void bind_mouse_reset(void) { memcpy(g_bind_mouse, k_def_mouse, sizeof g_bind_mouse); }
int bind_mouse_default(int mb) { return mb >= 0 && mb < MOUSEB_COUNT ? k_def_mouse[mb] : -1; }
bool bind_mouse_is_default(void) { return !memcmp(g_bind_mouse, k_def_mouse, sizeof g_bind_mouse); }

static const char *const k_ini[BIND_KEY_COUNT] = {
    "a", "b", "x", "y", "lstick", "rstick", "l", "r", "zl", "zr", "plus", "minus", "left", "up", "right", "down",
    "ls_up", "ls_down", "ls_left", "ls_right", "rs_up", "rs_down", "rs_left", "rs_right",
};
static const char *const k_names[BIND_KEY_COUNT] = {
    "A", "B", "X", "Y", "Left stick press", "Right stick press", "L", "R", "ZL", "ZR", "Plus", "Minus",
    "D-pad Left", "D-pad Up", "D-pad Right", "D-pad Down", "Left stick Up", "Left stick Down", "Left stick Left",
    "Left stick Right", "Right stick Up", "Right stick Down", "Right stick Left", "Right stick Right",
};
// controller buttons by position (larecomp.ini)
static const char *const k_pad_ini[PADB_HOST_COUNT] = {
    "south", "east", "west", "north", "back", "guide", "start", "lstick", "rstick", "lshoulder", "rshoulder",
    "dpad_up", "dpad_down", "dpad_left", "dpad_right", "misc1", "rpaddle1", "lpaddle1", "rpaddle2", "lpaddle2",
    "touchpad", "misc2", "misc3", "misc4", "misc5", "misc6", "ltrigger", "rtrigger",
};

int bind_slot_from_name(const char *name) {
    for (int i = 0; i < BIND_KEY_COUNT; i++) if (!strcmp(name, k_ini[i])) return i;
    return -1;
}
int bind_pad_from_name(const char *name) {
    for (int i = 0; i < PADB_HOST_COUNT; i++) if (!strcmp(name, k_pad_ini[i])) return i;
    return -1;
}

const char *bind_input_name(int slot) { return slot >= 0 && slot < BIND_KEY_COUNT ? k_names[slot] : "?"; }

// fam: 0 Nintendo, 1 Xbox (and pads SDL labels like one), 2 PlayStation
const char *bind_pad_label(int host, int fam) {
    static const char *const nin[PADB_HOST_COUNT] = {
        "B", "A", "Y", "X", "Minus", "Home", "Plus", "Left stick press", "Right stick press", "L", "R",
        "D-pad Up", "D-pad Down", "D-pad Left", "D-pad Right", "Capture", "Right paddle 1", "Left paddle 1",
        "Right paddle 2", "Left paddle 2", "Touchpad", "Misc 2", "Misc 3", "Misc 4", "Misc 5", "Misc 6", "ZL", "ZR",
    };
    static const char *const xb[PADB_HOST_COUNT] = {
        "A", "B", "X", "Y", "View", "Xbox", "Menu", "LS (press)", "RS (press)", "LB", "RB",
        "D-pad Up", "D-pad Down", "D-pad Left", "D-pad Right", "Share", "Paddle P1", "Paddle P3",
        "Paddle P2", "Paddle P4", "Touchpad", "Misc 2", "Misc 3", "Misc 4", "Misc 5", "Misc 6", "LT", "RT",
    };
    static const char *const ps[PADB_HOST_COUNT] = {
        "Cross", "Circle", "Square", "Triangle", "Create", "PS", "Options", "L3", "R3", "L1", "R1",
        "D-pad Up", "D-pad Down", "D-pad Left", "D-pad Right", "Mute", "Right back button", "Left back button",
        "Right Fn", "Left Fn", "Touchpad", "Misc 2", "Misc 3", "Misc 4", "Misc 5", "Misc 6", "L2", "R2",
    };
    if (host < 0 || host >= PADB_HOST_COUNT) return "(none)";
    return fam == 1 ? xb[host] : fam == 2 ? ps[host] : nin[host];
}

const char *bind_key_label(int sc) {
    if (sc <= 0 || sc >= SDL_SCANCODE_COUNT) return "(none)";
    const char *n = SDL_GetScancodeName((SDL_Scancode)sc);
    return n && *n ? n : "(unnamed key)";
}

int bind_label_family(void) {
    extern int input_open_family(void);  // runtime/hle/input.c (the game's open pad, or LARECOMP_PAD_TYPE)
    int f = input_open_family();
    if (f >= 0) return f;
    int n = 0, t = 0;  // start screen: input.c hasn't opened a pad yet
    SDL_JoystickID *ids = SDL_GetGamepads(&n);
    if (ids && n > 0) t = SDL_GetGamepadTypeForID(ids[0]);
    bool any = ids && n > 0;
    SDL_free(ids);
    return any ? input_family_of_type(t) : 0;
}

// Before the game has a pad of its own (what a start prepares for the bindings): a Nintendo controller's layout only
// with no other kind connected
int bind_boot_family(void) {
    int n = 0, fam = -1;
    SDL_JoystickID *ids = SDL_GetGamepads(&n);
    for (int i = 0; ids && i < n && fam <= 0; i++) fam = input_bind_family_of(ids[i]);
    SDL_free(ids);
    return fam;
}

// What "Auto" button icons stand for right now (PROMPTS_*, never AUTO), by the same rule runtime/hle/pl.c
// pl_prompt_set uses at boot: a Steam Deck (unless a PlayStation pad is on it) its own; no controller the keyboard's;
// else the controller's family. (The menus' "Auto (...)" names this.)
int bind_prompts_auto(void) {
    extern int settings_on_steam_deck(void);  // runtime/settings.c
    bool pad = SDL_HasGamepad();
    int fam = pad ? bind_label_family() : 0;
    if (settings_on_steam_deck() && fam != 2) return PROMPTS_STEAMDECK;
    if (!pad) return PROMPTS_KEYBOARD;
    return fam == 1 ? PROMPTS_XBOX : fam == 2 ? PROMPTS_PLAYSTATION : PROMPTS_NINTENDO;
}

static void result(int kind, int dev, int slot, int other);

// Switch controllers and Joy-Cons (family 0, by SDL's type: also through Steam Input) have their letters where the
// Switch's are. The bindings are shared by all controllers, so with the Xbox letters in them (a first start sets those)
// such a pad had A and B, X and Y swapped against what is printed on it. So while A/B/X/Y are one of the two presets,
// Nintendo controllers have a choice of their own: the Nintendo positions, or the Xbox letters when they were chosen for
// one on the Controls page (larecomp.ini: bind_pad_nintendo = xbox). Any other bindings of the four go for every
// controller. fam: input_bind_family's, -1 without a pad.
static const int16_t k_face[2][4] = {
    {SDL_GAMEPAD_BUTTON_EAST, SDL_GAMEPAD_BUTTON_SOUTH, SDL_GAMEPAD_BUTTON_NORTH, SDL_GAMEPAD_BUTTON_WEST},   // positions
    {SDL_GAMEPAD_BUTTON_SOUTH, SDL_GAMEPAD_BUTTON_EAST, SDL_GAMEPAD_BUTTON_WEST, SDL_GAMEPAD_BUTTON_NORTH}};  // letters
static _Atomic bool nintendo_letters;  // (bind_pad_nintendo = xbox)
// The preset the other controllers had when one of the four was rebound on a Nintendo controller, for every controller:
// theirs again once it has a preset again (bind_pad_others = xbox / nintendo). -1: none to go back to
static _Atomic int others_preset = -1;
static int face_preset(void) {  // which of the two g_bind_pad has; -1: neither
    for (int p = 0; p < 2; p++)
        if (!memcmp(g_bind_pad, k_face[p], sizeof k_face[p])) return p;
    return -1;
}
bool bind_pad_nintendo_apart(void) { const int p = face_preset(); return p >= 0 && p != nintendo_letters; }
int bind_pad_host(int slot, int fam) {
    return fam == 0 && slot <= BIND_Y && bind_pad_nintendo_apart() ? k_face[nintendo_letters][slot] : g_bind_pad[slot];
}

// (fam: the controller the page shows. A Nintendo one leaves the other controllers' Xbox letters alone)
void bind_reset(int dev, int fam) {
    if (dev == BIND_DEV_PAD) {
        const int others = fam != 0 ? 0 : face_preset() >= 0 ? face_preset() : others_preset;
        memcpy(g_bind_pad, k_def_pad, sizeof g_bind_pad);
        if (others == 1) memcpy(g_bind_pad, k_face[1], sizeof k_face[1]);
        nintendo_letters = false, others_preset = -1;
    } else memcpy(g_bind_key, k_def_key, sizeof g_bind_key);
    LOG("[input] %s bindings reset to the defaults\n", dev == BIND_DEV_PAD ? "controller" : "keyboard");
    result(5, dev, -1, -1);
}

// Face-button presets (F1 > Controls, a controller): Nintendo positions (A east, B south, X north, Y west: the
// defaults, right for pads printed like the Switch's - an 8BitDo on XInput) or Xbox letters (A south, B east, X west, Y
// north: the letters printed on an Xbox pad). Only the four face buttons change, #178. For a Nintendo controller (fam 0)
// it is its own choice, and the others keep theirs - unless the four were bound to something else for every controller.
void bind_pad_face_preset(bool xbox_letters, int fam) {
    if (fam == 0) {
        nintendo_letters = xbox_letters;
        if (face_preset() >= 0) {
            LOG("[input] Nintendo controllers' face buttons: %s\n", xbox_letters ? "Xbox letters (A south)" : "Nintendo positions (A east)");
            result(5, BIND_DEV_PAD, -1, -1);
            return;
        }
        if (others_preset >= 0) xbox_letters = others_preset;  // (the shared four: what the others had)
    }
    others_preset = -1;
    const int16_t *f = k_face[xbox_letters];
    int face_of[PADB_HOST_COUNT];  // (a face button on another slot moves to where the preset's took it from: no doubles)
    for (int h = 0; h < PADB_HOST_COUNT; h++) face_of[h] = -1;
    for (int i = 0; i < 4; i++) face_of[f[i]] = i;
    int16_t old[4] = {g_bind_pad[BIND_A], g_bind_pad[BIND_B], g_bind_pad[BIND_X], g_bind_pad[BIND_Y]};
    for (int s = BIND_Y + 1; s < BIND_PAD_COUNT; s++)
        if (g_bind_pad[s] >= 0 && g_bind_pad[s] < PADB_HOST_COUNT && face_of[g_bind_pad[s]] >= 0) {
            int16_t free_btn = -1;  // (the old face binding no face slot keeps)
            for (int k = 0; k < 4 && free_btn < 0; k++) {
                bool kept = false;
                for (int j = 0; j < 4; j++) kept |= f[j] == old[k];
                bool taken = false;
                for (int t = BIND_Y + 1; t < BIND_PAD_COUNT; t++) taken |= t != s && g_bind_pad[t] == old[k];
                if (!kept && !taken) free_btn = old[k];
            }
            g_bind_pad[s] = free_btn;
        }
    for (int i = 0; i < 4; i++) g_bind_pad[BIND_A + i] = f[i];
    LOG("[input] controller face buttons: %s\n", xbox_letters ? "Xbox letters (A south)" : "Nintendo positions (A east)");
    result(5, BIND_DEV_PAD, -1, -1);
}

// A first start (no settings file yet) with a controller: A/B/X/Y go by the pad's own letters (the Xbox-letters preset
// above), as players expect - with the defaults (Nintendo positions) A and B were swapped against what's printed on an
// Xbox pad (#241). A Nintendo-labelled pad has the positions all the same (bind_pad_host), and the letters are there for
// another pad later. Only then: a player with a settings file keeps the layout they have played with, and the F1 presets
// switch it either way. Through the bindings, not at read time, so the button icons (made from the bindings) name the
// right buttons. Called on the start screen when a pad is there or arrives (runtime/ui/launcher.mm).
static bool first_start_done;  // (tools/test_first_start_pad.c clears it between its cases)
void bind_pad_first_start(void) {
    extern bool g_settings_fresh;
    if (first_start_done || !g_settings_fresh || !SDL_HasGamepad()) return;
    first_start_done = true;
    if (!bind_is_default(BIND_DEV_PAD, -1)) return;
    LOG("[input] first start with a controller: A/B/X/Y by its letters (F1 > Controls to change)\n");
    bind_pad_face_preset(true, -1);
    settings_save();
}

bool bind_pad_face_is(bool xbox_letters, int fam) {
    const int p = face_preset();
    return p >= 0 && (fam == 0 ? nintendo_letters : p) == xbox_letters;
}

bool bind_is_default(int dev, int fam) {
    for (int i = 0; i < (dev == BIND_DEV_PAD ? BIND_PAD_COUNT : BIND_KEY_COUNT); i++)
        if (!bind_is_default_slot(dev, i, fam)) return false;
    return true;
}

bool bind_is_default_slot(int dev, int slot, int fam) {
    return dev == BIND_DEV_PAD ? bind_pad_host(slot, fam) == k_def_pad[slot] : g_bind_key[slot] == k_def_key[slot];
}

int bind_prompt_host(int slot) {
    return slot >= 0 && slot < BIND_PAD_COUNT ? bind_pad_host(slot, input_bind_family()) : -1;
}
int bind_pad_default(int slot) { return slot >= 0 && slot < BIND_PAD_COUNT ? k_def_pad[slot] : -1; }

// ------------------------------------------------------------------ capture
static _Atomic int cap_dev = -1, cap_slot = -1, cap_fam = -1;
static _Atomic uint64_t cap_deadline;
static _Atomic int res_kind, res_dev, res_slot, res_other, res_serial;

static void result(int kind, int dev, int slot, int other) {
    res_kind = kind, res_dev = dev, res_slot = slot, res_other = other;
    res_serial++;
}

void bind_capture_begin(int dev, int slot, int fam) {
    if (slot < 0 || slot >= (dev == BIND_DEV_PAD ? BIND_PAD_COUNT : BIND_KEY_COUNT)) return;
    cap_deadline = SDL_GetTicks() + BIND_CAPTURE_MS;
    cap_slot = slot;
    cap_fam = fam;
    cap_dev = dev;
}

void bind_capture_cancel(void) {
    if (cap_dev < 0) return;
    result(3, cap_dev, cap_slot, -1);
    cap_dev = -1;
}

bool bind_capture_active(int *dev, int *slot, int *ms_left) {
    int d = cap_dev;
    if (d >= 0 && SDL_GetTicks() >= cap_deadline) { result(4, d, cap_slot, -1); cap_dev = d = -1; }
    if (dev) *dev = d;
    if (slot) *slot = d >= 0 ? cap_slot : -1;
    if (ms_left) *ms_left = d >= 0 ? (int)(cap_deadline - SDL_GetTicks()) : 0;
    return d >= 0;
}

int bind_last_result(int *dev, int *slot, int *other, int *serial) {
    if (dev) *dev = res_dev;
    if (slot) *slot = res_slot;
    if (other) *other = res_other;
    if (serial) *serial = res_serial;
    return res_kind;
}

// Bind `host` to `slot`; an input already on `host` takes the slot's old binding (swap). On a Nintendo controller A/B/X/Y
// start from what it has; changed there, they are changed for every controller, until they are one of the presets again.
static void assign(int dev, int slot, int host) {
    const bool nin = dev == BIND_DEV_PAD && cap_fam == 0;
    const int n = dev == BIND_DEV_PAD ? BIND_PAD_COUNT : BIND_KEY_COUNT, had = face_preset();
    int16_t *bound = dev == BIND_DEV_PAD ? g_bind_pad : g_bind_key, t[BIND_KEY_COUNT], face[4];
    memcpy(t, bound, n * sizeof *t);
    if (nin && bind_pad_nintendo_apart()) memcpy(t, k_face[nintendo_letters], sizeof k_face[0]);
    memcpy(face, t, sizeof face);
    int other = -1;
    for (int i = 0; i < n; i++)
        if (i != slot && t[i] == host) { other = i; t[i] = t[slot]; }
    t[slot] = (int16_t)host;
    const int moved = other >= 0 ? t[other] : 0;
    if (dev == BIND_DEV_PAD && !memcmp(face, t, sizeof face)) memcpy(t, g_bind_pad, sizeof face);  // (not touched: as they were)
    else if (dev == BIND_DEV_PAD) {
        if (!nin) others_preset = -1;
        else if (had >= 0) others_preset = had;
        for (int p = 0; nin && p < 2; p++) {
            if (memcmp(t, k_face[p], sizeof k_face[p])) continue;
            nintendo_letters = p;  // (bound by hand to one of the two: that one, for it alone)
            if (others_preset >= 0) memcpy(t, k_face[others_preset], sizeof k_face[0]);
            others_preset = -1;
            break;
        }
    }
    memcpy(bound, t, n * sizeof *t);
    LOG("[input] %s %s -> %s%s%s%s\n", dev == BIND_DEV_PAD ? "controller" : "keyboard", k_names[slot],
        dev == BIND_DEV_PAD ? k_pad_ini[host] : bind_key_label(host), other >= 0 ? " (swapped with " : "",
        other >= 0 ? k_names[other] : "", other >= 0 ? ")" : "");
    if (other >= 0) LOG("[input]   %s -> %s\n", k_names[other], dev == BIND_DEV_PAD ? k_pad_ini[moved] : bind_key_label(moved));
    result(other >= 0 ? 2 : 1, dev, slot, other);
}

bool bind_capture_event(const SDL_Event *e) {
    int dev = cap_dev;
    if (dev < 0) return false;
    switch (e->type) {
    case SDL_EVENT_KEY_DOWN:
        if (e->key.repeat) return true;
        if (e->key.scancode == SDL_SCANCODE_ESCAPE) { bind_capture_cancel(); return true; }
        // F1 (menu), F8 (bug mark), F9 (frame dump), F10 (screenshot), F11 (fullscreen) stay the overlay's; a controller
        // capture ignores keys
        if (dev != BIND_DEV_KEY || e->key.scancode == SDL_SCANCODE_F1 || e->key.scancode == SDL_SCANCODE_F8 ||
            e->key.scancode == SDL_SCANCODE_F9 ||
            e->key.scancode == SDL_SCANCODE_F10 || e->key.scancode == SDL_SCANCODE_F11 ||
            e->key.scancode >= SDL_SCANCODE_COUNT) return true;
        cap_dev = -1;
        assign(dev, cap_slot, e->key.scancode);
        return true;
    case SDL_EVENT_KEY_UP: case SDL_EVENT_TEXT_INPUT:
        return true;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
        // Home / Guide opens the menu; a keyboard capture ignores the controller (it times out, or Esc)
        if (dev != BIND_DEV_PAD || e->gbutton.button == SDL_GAMEPAD_BUTTON_GUIDE || e->gbutton.button >= SDL_GAMEPAD_BUTTON_COUNT) return true;
        cap_dev = -1;
        assign(dev, cap_slot, e->gbutton.button);
        return true;
    case SDL_EVENT_GAMEPAD_BUTTON_UP:
        return true;
    case SDL_EVENT_GAMEPAD_AXIS_MOTION:
        if (dev == BIND_DEV_PAD && e->gaxis.value > 16000 &&
            (e->gaxis.axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER || e->gaxis.axis == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER)) {
            cap_dev = -1;
            assign(dev, cap_slot, e->gaxis.axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER ? PADB_LTRIGGER : PADB_RTRIGGER);
        }
        return true;  // (sticks: no menu movement while waiting)
    default:
        return false;
    }
}

// ------------------------------------------------------------------ larecomp.ini
bool bind_settings_load(const char *key, const char *val) {
    if (!strncmp(key, "bind_mouse_", 11)) {  // bind_mouse_left = zr / none
        for (int m = 0; m < MOUSEB_COUNT; m++)
            if (!strcmp(key + 11, k_mouse_ini[m])) g_bind_mouse[m] = (int16_t)(strcmp(val, "none") ? bind_slot_from_name(val) : -1);
        for (int m = 0; m < MOUSEB_COUNT; m++)
            if (g_bind_mouse[m] >= BIND_PAD_COUNT) g_bind_mouse[m] = -1;  // (buttons only: not a stick direction)
        return true;
    }
    bool pad = !strncmp(key, "bind_pad_", 9), kb = !strncmp(key, "bind_key_", 9);
    if (!pad && !kb) return false;
    if (!strcmp(key, "bind_pad_nintendo")) { nintendo_letters = !strcmp(val, "xbox"); return true; }
    if (!strcmp(key, "bind_pad_others")) { others_preset = !strcmp(val, "xbox"); return true; }
    for (int i = 0; i < (pad ? BIND_PAD_COUNT : BIND_KEY_COUNT); i++) {
        if (strcmp(key + 9, k_ini[i])) continue;
        if (pad) {
            for (int h = 0; h < PADB_HOST_COUNT; h++)
                if (!strcmp(val, k_pad_ini[h])) g_bind_pad[i] = (int16_t)h;
        } else {
            SDL_Scancode sc = strcmp(val, "none") ? SDL_GetScancodeFromName(val) : SDL_SCANCODE_UNKNOWN;
            if (sc != SDL_SCANCODE_UNKNOWN || !strcmp(val, "none")) g_bind_key[i] = (int16_t)sc;
        }
    }
    return true;
}

void bind_settings_save(FILE *f) {
    for (int i = 0; i < BIND_PAD_COUNT; i++)
        if (g_bind_pad[i] != k_def_pad[i] && g_bind_pad[i] >= 0 && g_bind_pad[i] < PADB_HOST_COUNT)
            fprintf(f, "bind_pad_%s = %s\n", k_ini[i], k_pad_ini[g_bind_pad[i]]);
    if (nintendo_letters) fprintf(f, "bind_pad_nintendo = xbox\n");
    if (others_preset >= 0) fprintf(f, "bind_pad_others = %s\n", others_preset ? "xbox" : "nintendo");
    for (int i = 0; i < BIND_KEY_COUNT; i++)
        if (g_bind_key[i] != k_def_key[i])
            fprintf(f, "bind_key_%s = %s\n", k_ini[i], g_bind_key[i] ? SDL_GetScancodeName((SDL_Scancode)g_bind_key[i]) : "none");
    for (int m = 0; m < MOUSEB_COUNT; m++)
        if (g_bind_mouse[m] != k_def_mouse[m])
            fprintf(f, "bind_mouse_%s = %s\n", k_mouse_ini[m], g_bind_mouse[m] >= 0 ? k_ini[g_bind_mouse[m]] : "none");
}
