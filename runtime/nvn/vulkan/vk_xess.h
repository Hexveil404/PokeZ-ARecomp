// Intel XeSS upscaling (xess.c) for exec.c's temporal anti-aliasing: Windows, with Intel's libxess.dll next to
// lasrecomp.exe (Intel's file, not ours to ship) and a GPU whose driver has what its shaders need. For now only a test
// switch turns it on: LARECOMP_XESS=1 (=2: only the device is made ready for it, nothing else changes).
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <vulkan/vulkan.h>
#include "vk_fsr2.h"  // (VkFsr2Frame: the same inputs)

// The device should be made ready for it: the switch is set and the file is there
bool vk_xess_wanted(void);
// Turns on what XeSS needs and this GPU has, before the device is made. f: the features asked for (its chain gets one more
// structure), f13: the Vulkan 1.3 ones in that chain (NULL on Vulkan 1.2). The extension it needs is the caller's to add
void vk_xess_features(VkPhysicalDevice phys, VkPhysicalDeviceFeatures2 *f, VkPhysicalDeviceVulkan13Features *f13);
// After the device is made from ci: loads the library and asks it what it needs; anything not on: not available (logged)
void vk_xess_init(VkInstance inst, VkPhysicalDevice phys, VkDevice dev, const VkDeviceCreateInfo *ci);
// XeSS resolves the scene: chosen, its context is up and it hasn't stopped after errors
bool vk_xess_available(void);
// Once a frame, on the thread that records: makes the context when it is due
void vk_xess_frame(void);
void vk_xess_destroy(VkDevice dev);  // (its context and images; vk_xess_frame makes them again)
// Records XeSS into cmd (a command buffer the caller records itself); false: not done (logged)
bool vk_xess_record(VkCommandBuffer cmd, const VkFsr2Frame *f);
