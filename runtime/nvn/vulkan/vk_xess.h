// XeSS (Xe Super Sampling) for the Vulkan backend.
// The implementation dynamically loads libxess.dll on Windows (xess.c).
// Non-Windows build returns safe defaults.

#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <vulkan/vulkan.h>
#include "vk_fsr2.h"   // VkFsr2Frame (same frame layout as FSR3/4)

#ifdef __cplusplus
extern "C" {
#endif

// Returns true if libxess.dll was loaded and core symbols resolved.
bool vk_xess_available(void);

// Re-attempt to load the DLLs (e.g. when the user opens the settings menu).
void vk_xess_look_again(void);

// Record one XeSS frame into cmd.
// f has the same layout as for vk_fsr3_record.
// Returns >= 0 on success (number of command-buffer records), -1 on error.
int vk_xess_record(VkCommandBuffer cmd, const VkFsr2Frame *f);

// Destroy the XeSS context and unload the library.
void vk_xess_destroy(void);

// Internal helper used by xess.c to set the Vulkan device before record.
// (Not part of the public API; called from device/exec setup once integrated.)
void vk_xess_set_device(VkInstance instance, VkPhysicalDevice phys, VkDevice dev, VkQueue queue);

#ifdef __cplusplus
}
#endif
