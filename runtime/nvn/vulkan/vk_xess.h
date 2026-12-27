// XeSS (Xe Super Sampling) for the Vulkan backend.
// Intel's upscaler, loaded at run time from libxess.dll next to the executable (xess.c); on other systems and
// without the DLL it is simply unavailable (the same frame as FSR / DLAA: vk_fsr2.h VkFsr2Frame).
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <vulkan/vulkan.h>
#include "vk_fsr2.h"   // VkFsr2Frame (the same frame layout as FSR 3 / 4)

#ifdef __cplusplus
extern "C" {
#endif

// libxess.dll loaded and its core symbols resolved (tried again when F1 opens)
bool vk_xess_available(void);

// Off after a failed context / frame, until the size or quality changes or F1 opens (a note under the option says so)
bool vk_xess_stopped(void);

// Re-attempt to load the DLLs and give a stopped context another chance (F1 opened)
void vk_xess_look_again(void);

// Records one XeSS frame into cmd (a command buffer the caller records itself): false if not done (logged)
bool vk_xess_record(VkCommandBuffer cmd, const VkFsr2Frame *f);

// Destroys the XeSS context (device idle first); the DLL stays loaded and the device handles are kept
void vk_xess_destroy(VkDevice dev);

// The Vulkan objects XeSS runs on (device.c create_device, once; kept across vk_xess_destroy)
void vk_xess_set_device(VkInstance instance, VkPhysicalDevice phys, VkDevice dev, VkQueue queue);

#ifdef __cplusplus
}
#endif
