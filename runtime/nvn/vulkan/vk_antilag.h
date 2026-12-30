// AMD Anti-Lag 2 (F1 > AMD Anti-Lag 2, the anti_lag setting) through VK_AMD_anti_lag: antilag.c.
// The frame ids are Reflex's (reflex.c counts them while either of the two is on).
#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void vk_alag_device(bool enabled);      // the device is up; whether VK_AMD_anti_lag and its feature are enabled
enum { ALAG_READY, ALAG_NOT_AMD, ALAG_DX12, ALAG_OLD_DRIVER, ALAG_RESTART };  // (RESTART: Linux, may work from the next start on)
int vk_alag_state(void);                // whether it can work here, or why not (menu.mm)
bool vk_alag_on(void);                  // on, and no frames are being made
void vk_alag_frame_start(uint64_t id);  // every frame clock, before the controller is read; id 0: this tick starts no frame
void vk_alag_present(uint64_t id);      // (the recorder) right before the game's frame is presented
void vk_alag_quit(void);                // no driver call after this (backend_quit)

#ifdef __cplusplus
}
#endif
