// NVIDIA Reflex (F1 > NVIDIA Reflex, the reflex setting) through VK_NV_low_latency2: reflex.c.
// How a frame of the game goes (traced): its frame thread runs the frame clock, reads the controller and moves the world;
// its render thread waits for that, submits the command lists and presents. The frame thread goes on to the next frame
// once the lists are submitted, so before the present has returned. A frame gets its id at the frame clock, and the
// submission ties the id to the present that follows; what was read from the controller after a frame clock is in that
// very present (checked with the camera stick: read after present 2999 began, picture 3000 turned).
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <vulkan/vulkan.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---- the device and its swapchain (device.c, the thread that presents)
void vk_rfx_device(uint32_t revision);  // the device is up; VK_NV_low_latency2's revision, 0: not enabled
enum { RFX_READY, RFX_NOT_NVIDIA, RFX_DX12, RFX_OLD_DRIVER };
int vk_rfx_state(void);                 // whether it can work here, or why not (menu.mm)
bool vk_rfx_stale(void);                // the swapchain was made for the other choice (off / on): it needs a new one
const void *vk_rfx_swapchain_next(VkSwapchainLatencyCreateInfoNV *own, const void *next);  // its create info's pNext
void vk_rfx_attach(VkSwapchainKHR sc);  // made: calls may name it from now on
void vk_rfx_detach(void);               // about to be destroyed: returns once no call names it any more
void vk_rfx_lock(void);                 // around vkAcquireNextImageKHR and vkQueuePresentKHR: the sleep request names
void vk_rfx_unlock(void);               // the swapchain too, from the game's thread
void vk_rfx_present_start(uint64_t id); // (the recorder) right before and after vkQueuePresentKHR; id 0: not the game's
void vk_rfx_present_end(uint64_t id);
// Frame generation (fg_present.c): the recorder calls the two above when it hands the game's frame over; these are around
// each real present, made frames too, on a queue the driver is told about
void vk_rfx_present_queue(VkQueue q);
void vk_rfx_late_present_start(uint64_t id);
void vk_rfx_late_present_end(uint64_t id);
void vk_rfx_quit(void);                 // no driver call after this (backend_quit)

// ---- the game's frame (framepace.c, input.c, objects.c, exec.c)
// (new_frame, frame_start, submitted, paced and the ids work with AMD Anti-Lag 2 on as well: vk_antilag.h)
bool vk_rfx_on(void);                   // on, and the swapchain is made for it
bool vk_rfx_new_frame(void);            // at the frame clock: this tick starts a frame (not one more tick of a loading screen's)
void vk_rfx_frame_start(bool paced);    // ... then: waits as the driver says; paced: the cap's wait was made here too
uint64_t vk_rfx_tick(void);             // the id of the frame the game makes now
void vk_rfx_input(void);                // the game reads the controller
void vk_rfx_submitted(void);            // the game's render thread hands over the frame's command lists,
bool vk_rfx_paced(void);                // ... and presents: the frame had the cap's wait at its start
void vk_rfx_render_start(void);         // our render thread starts on the lists
uint64_t vk_rfx_frame_id_now(void);     // the id of the frame our render thread is at
uint64_t vk_rfx_input_at(uint64_t id);  // when the game read the controller for it (plat_now_ns; 0: not known)
uint64_t vk_rfx_frame_id(uint64_t frame);  // the id of the game's present number `frame` (0: none)

#ifdef __cplusplus
}
#endif
