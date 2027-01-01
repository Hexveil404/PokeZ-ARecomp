// Controller buttons into our ImGui menus: see pad_nav.h.
#include "pad_nav.h"
#include <atomic>
#include <math.h>
#include <stdlib.h>
#include "input_bind.h"
#include "../settings.h"

static std::atomic<SDL_JoystickID> g_last_pad{0};

// Does the bottom button confirm on controller `which`? Game layout: where the game's A is bound to it - the
// button that confirms in the game confirms here (it was always the right one, also for those who play with A at the
// bottom). Controller convention (the default): Xbox / PlayStation / generic pads (#172).
static bool south_confirms(SDL_JoystickID which) {
    if (g_settings.menu_confirm == MENU_CONFIRM_CONTROLLER) return input_menu_family(which) != 0;
    // (A on neither of the two: the one the game's B is on goes back, the other confirms)
    const int fam = input_bind_family_of(which), a = bind_pad_host(BIND_A, fam), b = bind_pad_host(BIND_B, fam);
    return a == SDL_GAMEPAD_BUTTON_SOUTH || (a != SDL_GAMEPAD_BUTTON_EAST && b == SDL_GAMEPAD_BUTTON_EAST);
}

ImGuiKey ui_pad_key(SDL_JoystickID which, Uint8 button, bool down) {
    static ImGuiKey held[SDL_GAMEPAD_BUTTON_COUNT];  // (the layout can change while a button is held: its release)
    if (button >= SDL_GAMEPAD_BUTTON_COUNT) return ImGuiKey_None;
    if (!down) { ImGuiKey k = held[button]; held[button] = ImGuiKey_None; if (k != ImGuiKey_None) return k; }
    if (down) g_last_pad = which;
    bool sc = south_confirms(which);
    ImGuiKey k;
    switch (button) {
    case SDL_GAMEPAD_BUTTON_SOUTH: k = sc ? ImGuiKey_GamepadFaceDown : ImGuiKey_GamepadFaceRight; break;
    case SDL_GAMEPAD_BUTTON_EAST: k = sc ? ImGuiKey_GamepadFaceRight : ImGuiKey_GamepadFaceDown; break;
    case SDL_GAMEPAD_BUTTON_NORTH: k = ImGuiKey_GamepadFaceUp; break;
    case SDL_GAMEPAD_BUTTON_WEST: k = ImGuiKey_GamepadFaceLeft; break;
    case SDL_GAMEPAD_BUTTON_DPAD_UP: k = ImGuiKey_GamepadDpadUp; break;
    case SDL_GAMEPAD_BUTTON_DPAD_DOWN: k = ImGuiKey_GamepadDpadDown; break;
    case SDL_GAMEPAD_BUTTON_DPAD_LEFT: k = ImGuiKey_GamepadDpadLeft; break;
    case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: k = ImGuiKey_GamepadDpadRight; break;
    case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: k = ImGuiKey_GamepadL1; break;
    case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: k = ImGuiKey_GamepadR1; break;
    case SDL_GAMEPAD_BUTTON_START: k = ImGuiKey_GamepadStart; break;
    case SDL_GAMEPAD_BUTTON_BACK: k = ImGuiKey_GamepadBack; break;
    default: k = ImGuiKey_None; break;
    }
    if (down) held[button] = k;
    return k;
}

int ui_pad_family(void) { return input_menu_family(g_last_pad.load()) % 3; }
const char *ui_pad_confirm_label(void) {
    int f = ui_pad_family();
    return bind_pad_label(south_confirms(g_last_pad.load()) ? SDL_GAMEPAD_BUTTON_SOUTH : SDL_GAMEPAD_BUTTON_EAST, f);
}
const char *ui_pad_back_label(void) {
    int f = ui_pad_family();
    return bind_pad_label(south_confirms(g_last_pad.load()) ? SDL_GAMEPAD_BUTTON_EAST : SDL_GAMEPAD_BUTTON_SOUTH, f);
}
const char *ui_pad_start_label(void) { return bind_pad_label(SDL_GAMEPAD_BUTTON_START, ui_pad_family()); }

// ---- the pointer (window's thread only)
static struct {
    SDL_Window *win;
    bool on, active;    // a menu is up; the stick moved the pointer since the last other button or stick
    SDL_JoystickID pad;
    float ev[2], x, y;  // the last events' values; where the pointer is, in the window's points
    float set_x, set_y; // ... and where it was put: somewhere else now, the mouse moved it
    uint64_t at;
} ptr;
static std::atomic<uint64_t> g_pointer_click;  // (its last click, SDL_GetTicks: read by the thread that draws)
bool ui_pad_pointer_clicked(void) { const uint64_t t = g_pointer_click.load(); return t && SDL_GetTicks() - t < 500; }
bool ui_pad_pointer_active(void) { return ptr.on && ptr.active; }

static void pointer_move(void) {
    const uint64_t now = SDL_GetTicksNS();
    const float dt = ptr.at && now - ptr.at < 50000000 ? (now - ptr.at) / 1e9f : 0.016f;
    if (ptr.at && now - ptr.at < 4000000) return;
    ptr.at = now;
    if (!ptr.on || !ptr.win) return;
    // (the stick itself, not only its last event: a binding being set takes events for itself, a release too)
    SDL_Gamepad *g = SDL_GetGamepadFromID(ptr.pad);
    float vx = g ? SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_RIGHTX) / 32767.0f : ptr.ev[0],
          vy = g ? SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_RIGHTY) / 32767.0f : ptr.ev[1];
    const float m = sqrtf(vx * vx + vy * vy), dead = 0.18f;
    if (m < dead) return;

    int w, h;
    if (!SDL_GetWindowSize(ptr.win, &w, &h) || !(SDL_GetWindowFlags(ptr.win) & SDL_WINDOW_INPUT_FOCUS)) return;
    // slow near the middle, for small buttons; all the way out: the window's height in 0.8 s
    const float t = fminf((m - dead) / (1 - dead), 1), step = (0.12f * t + 1.13f * t * t) * h * dt / m;
    float mx, my;
    SDL_GetMouseState(&mx, &my);
    if (!ptr.active || fabsf(mx - ptr.set_x) > 2 || fabsf(my - ptr.set_y) > 2) ptr.x = mx, ptr.y = my;
    ptr.x = fminf(fmaxf(ptr.x + vx * step, 0), w - 1.0f), ptr.y = fminf(fmaxf(ptr.y + vy * step, 0), h - 1.0f);
    ptr.active = true, ptr.set_x = ptr.x, ptr.set_y = ptr.y;
    SDL_WarpMouseInWindow(ptr.win, ptr.x, ptr.y);  // (the system's own pointer: its motion events come as a mouse's)
}

bool ui_pad_pointer_event(const SDL_Event *e) {
    if (e->type == SDL_EVENT_GAMEPAD_AXIS_MOTION && (e->gaxis.axis == SDL_GAMEPAD_AXIS_RIGHTX || e->gaxis.axis == SDL_GAMEPAD_AXIS_RIGHTY)) {
        if (e->gaxis.which != ptr.pad) {  // (another controller: once its stick is really moved, not for a resting one's drift)
            if (abs(e->gaxis.value) < 8000) return true;
            ptr.pad = e->gaxis.which, ptr.ev[0] = ptr.ev[1] = 0;
        }
        ptr.ev[e->gaxis.axis == SDL_GAMEPAD_AXIS_RIGHTY] = e->gaxis.value / 32767.0f;
        pointer_move();  // (events can come faster than the window's thread gets round to its loop)
        return true;
    }
    if (e->type == SDL_EVENT_GAMEPAD_AXIS_MOTION && abs(e->gaxis.value) > 12000) ptr.active = false;
    if (e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN) {
        if (e->gbutton.button != SDL_GAMEPAD_BUTTON_RIGHT_STICK) ptr.active = false;
        else if (ptr.active) g_pointer_click = SDL_GetTicks();
    }
    return false;
}
void ui_pad_pointer_tick(SDL_Window *win, bool on) {
    if (on && !ptr.on) ptr.active = false, ptr.ev[0] = ptr.ev[1] = 0;
    ptr.win = win, ptr.on = on;
    pointer_move();
}
