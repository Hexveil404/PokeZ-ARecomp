// Pokémon Z-A 2.0.2, F1 > Controls > Mouse > Direct camera (#335): the camera turns by an angle that goes only by how far
// the mouse was moved, at any speed and frame rate, as in games made for a mouse. Otherwise the mouse pushes the right
// stick (input.c mouse_stick): the camera turns no faster than the stick turns it, starts and stops with a delay, and
// slow moves do nothing or too much.
// Once a frame the game reads the stick into the camera's state (0xd36c74), and two cameras turn by it. The walking one
// (0x370e20, photo mode's too) changes yaw and pitch by the stick times its speed times the frame's time, plus a turn in
// radians left there for it (+0x158 / +0x15c), which it clears. The one that aims a ball (0xdf69c0, while its +0x158 is
// set) keeps its own yaw and pitch (+0x15c / +0x160). The mouse's way since the last frame is added there, so the limits
// up and down, the walls and all that follows stay the game's.
// While the game takes the stick away from the camera (+0x158 of the reading, 0) the mouse is not taken either. With a
// target held in focus (0x5db438) the stick picks the next one, and photo mode's view of the player reads the sticks in
// its own way (0xd372d0): there, on the map and in menus, the mouse pushes the stick as before.
#include "../hle.h"
#include "../game_addresses.h"
#include "../settings.h"
#include <math.h>
#include <stdatomic.h>
#include <string.h>

#define AT(type, a) (*(type *)(uintptr_t)(a))
#define RAD_PER_COUNT 0.00174533f  // (0.1 degrees at camera speed 1: near what the stick's way gives at usual speeds)
enum { ORBIT_TILT = 0x18e50b8, ORBIT_AT_LINE = 0x18e6694, ORBIT_AT_CURVE = 0x18e6760, ORBIT_ANGLE = 0x18e5de8, CAM_TURN = 0x370e20, CAM_AIM = 0xdf69c0, CAM_INPUT = 0xd36c74, CAM_STATE = 0xc7da0, PHOTO_STICK = 0xd372d0, FOCUS = 0x5db438 };

static GuestFn g_turn, g_aim, g_input, g_photo_stick, g_focus, g_tilt;  // (their bodies: codehooks_entry_body)
static bool g_tried;
static _Atomic bool g_focused;       // (a target is held)
static _Atomic uint64_t g_until;     // (ns) the mouse is the camera's until then
// One frame's way, from the reading of the stick to the two cameras after it: the camera's state, radians right and down
static uint64_t g_state;
static float g_way[2];
static bool g_turn_due, g_aim_due;
static bool g_photo;                 // (photo mode's view of the player: the sticks read its way, within cam_input)
static _Thread_local bool g_ours;    // (within cam_turn, with a turn from the mouse)
RT_ON_RESET(mouse_cam_reset) {
    g_turn = g_aim = g_input = g_photo_stick = g_focus = g_tilt = NULL, g_tried = false;
    g_focused = g_turn_due = g_aim_due = false, g_until = 0;
}

// The mouse is not the stick's now (input.c)
bool mouse_cam_takes(void) { return g_settings.mouse_direct && plat_now_ns() < g_until; }

// Up and down the camera moves on a curve, its place on it from 0 to 1, and this turns an angle into the place it leads to.
// The game goes along the curve in steps of 1/3000 and stops at the last one within the angle: what is left over is lost
// in every frame, up to half of a slow move, and more of it at a higher frame rate. The mouse's angles go exactly.
static float orbit_angle(Cpu *c, uint64_t orbit, float place) {  // (the camera's angle there, the game's own functions)
    c->sp -= 0x60;
    uint64_t at = c->sp;
    c->x[0] = orbit, c->x[8] = at;
    c->v[0] = 0; memcpy(&c->v[0], &place, sizeof place);
    guest_call(c, g_modules[0].base + (AT(uint32_t, orbit + 0x158) ? ORBIT_AT_CURVE : ORBIT_AT_LINE));
    c->x[0] = at, c->x[1] = 1;
    c->v[0] = 0; memcpy(&c->v[0], &AT(float, orbit + 0x150), 4);
    guest_call(c, g_modules[0].base + ORBIT_ANGLE);
    c->sp += 0x60;
    float a; memcpy(&a, &c->v[0], sizeof a);
    return a;
}
static void orbit_tilt(Cpu *c) {  // x0: the orbit, s0: the angle, s1: the place now -> s0
    if (!g_ours) { g_tilt(c); return; }
    uint64_t orbit = c->x[0];
    float by, place; memcpy(&by, &c->v[0], sizeof by), memcpy(&place, &c->v[1], sizeof place);
    float from = orbit_angle(c, orbit, place), near = place, far = by > 0 ? 1 : 0;
    if (fabsf(orbit_angle(c, orbit, far) - from) <= fabsf(by)) near = far;  // (the limit)
    else for (int i = 0; i < 22; i++) {
        float mid = (near + far) / 2;
        if (fabsf(orbit_angle(c, orbit, mid) - from) <= fabsf(by)) near = mid; else far = mid;
    }
    c->v[0] = 0; memcpy(&c->v[0], &near, sizeof near);
}
static uint64_t camera_state(Cpu *c, uint64_t self) {
    c->x[0] = self;
    guest_call(c, g_modules[0].base + CAM_STATE);
    return c->x[0];
}
static void photo_stick(Cpu *c) { g_photo = true; g_photo_stick(c); }
static void cam_input(Cpu *c) {
    uint64_t self = c->x[0];
    g_photo = false;
    g_input(c);
    g_turn_due = g_aim_due = false;
    if (!g_settings.mouse_direct || g_focused || !AT(uint8_t, self + 0x158) || g_photo) { g_until = 0; return; }
    uint64_t x0 = c->x[0];
    g_state = camera_state(c, self);
    c->x[0] = x0;
    if (!g_state) return;
    extern void input_mouse_way(float *dx, float *dy);
    uint64_t now = plat_now_ns();
    float dx, dy, k = RAD_PER_COUNT * g_settings.mouse_sens;
    input_mouse_way(&dx, &dy);
    if (now >= g_until) dx = dy = 0;  // (the first time in 0.25 s, after loading or a menu: moved before the camera was back)
    g_way[0] = AT(uint8_t, self + 0x15c) ? -dx * k : dx * k, g_way[1] = AT(uint8_t, self + 0x15d) ? -dy * k : dy * k;  // (the game's invert options)
    g_until = now + 250000000;
    g_turn_due = g_aim_due = dx || dy;
}
static void cam_turn(Cpu *c) {
    uint64_t self = c->x[0], ctx = c->x[1];
    bool ours = g_turn_due && camera_state(c, self) == g_state;
    c->x[0] = self, c->x[1] = ctx;
    if (!ours) { g_turn(c); return; }
    g_turn_due = false;
    float *turn = &AT(float, self + 0x158), were[2] = {turn[0], turn[1]}, set[2] = {were[0] - g_way[0], were[1] + g_way[1]};
    memcpy(turn, set, sizeof set);
    AT(uint8_t, g_state + 0x24) = 1;  // (the camera is being turned: it doesn't go back behind the player)
    g_ours = true;
    g_turn(c);
    g_ours = false;
    if (!memcmp(set, turn, sizeof set)) memcpy(turn, were, sizeof were);  // (not taken: the game is turning it itself)
}
static void cam_aim(Cpu *c) {
    uint64_t self = c->x[0], ctx = c->x[1];
    bool ours = g_aim_due && AT(uint8_t, self + 0x158) && camera_state(c, self) == g_state;
    c->x[0] = self, c->x[1] = ctx;
    if (ours) {
        g_aim_due = false;
        AT(float, self + 0x15c) -= g_way[0], AT(float, self + 0x160) -= g_way[1];
    }
    g_aim(c);
}
static void focus(Cpu *c) {
    uint64_t result = c->x[1];
    g_focus(c);
    if ((g_focused = AT(uint8_t, result + 0xc2))) g_until = 0;
}
static const struct { uint32_t at, code[6]; } g_fn[6] = {
    {CAM_TURN, {0xd10703ff, 0x6d143bef, 0xf900cbfc, 0x6d1533ed, 0x6d162beb, 0x6d1723e9}},
    {CAM_AIM, {0xd10783ff, 0x6d143bef, 0x6d1533ed, 0x6d162beb, 0x6d1723e9, 0xa9187bfd}},
    {CAM_INPUT, {0xd104c3ff, 0xa90e7bfd, 0xf9007bfc, 0xa9105ff8, 0xa91157f6, 0xa9124ff4}},
    {ORBIT_TILT, {0x1e204022, 0x1e204001, 0xbd415000, 0x2a0103e2, 0xb9415801, 0x140006f5}},
    {PHOTO_STICK, {0xa9be7bfd, 0xa9014ff4, 0x910003fd, 0xaa0103f3, 0xaa0203e1, 0xaa0303f4}},
    {FOCUS, {0x6db923e9, 0xa9017bfd, 0x910043fd, 0xf90013fc, 0xa90367fa, 0xa9045ff8}}};
static bool supported(void) {  // (this game is known, its code as expected)
    extern bool effects_supported(void), codehooks_entry_ok(uint64_t addr);
    if (g_input) return true;
    if (!effects_supported()) return false;
    for (int i = 0; i < 6; i++)
        if (memcmp((const void *)(uintptr_t)(g_modules[0].base + g_fn[i].at), g_fn[i].code, sizeof g_fn[i].code) || !codehooks_entry_ok(g_modules[0].base + g_fn[i].at)) return false;
    return true;
}
bool mouse_cam_possible(void) { return !g_nmodules || supported(); }  // (F1: the row is greyed out otherwise)
// Each frame (runtime/hle/widescreen.c, the present): hooked the first time it is needed, until the next boot
void mouse_cam_frame(void) {
    if (g_tried || !g_settings.mouse_direct || !supported()) return;
    g_tried = true;
    extern bool codehooks_entry_body(uint64_t addr, GuestFn to, GuestFn *body);
    uint64_t base = g_modules[0].base;
    // (the reading of the stick last: nothing is taken from the mouse before the rest is there)
    bool ok = codehooks_entry_body(base + FOCUS, focus, &g_focus) && codehooks_entry_body(base + PHOTO_STICK, photo_stick, &g_photo_stick) &&
              codehooks_entry_body(base + ORBIT_TILT, orbit_tilt, &g_tilt) && codehooks_entry_body(base + CAM_TURN, cam_turn, &g_turn) &&
              codehooks_entry_body(base + CAM_AIM, cam_aim, &g_aim) && codehooks_entry_body(base + CAM_INPUT, cam_input, &g_input);
    LOG("[input] direct mouse camera: %s\n", ok ? "on" : "not hooked");
}
