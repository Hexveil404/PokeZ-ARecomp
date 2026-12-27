// Intel XeSS upscaling (xess.c) for exec.c's temporal anti-aliasing: Windows, with Intel's libxess.dll next to
// lasrecomp.exe (Intel's file, not ours to ship) and a GPU whose driver has what its shaders need, of any brand.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <vulkan/vulkan.h>
#include "vk_fsr2.h"  // (VkFsr2Frame: the same inputs)

#ifdef __cplusplus
extern "C" {
#endif

// LARECOMP_XESS=1: XeSS resolves the scene whatever the settings say (=0: never, and the device is made as without the file)
bool vk_xess_forced(void);

// ---- while the device is made (device.c), on the main thread. Without libxess.dll next to the program these do nothing:
// the device is the same as ever. With it, what XeSS is known to need is turned on where the GPU has it, so that choosing it
// in F1 works at once; chosen already, the library is loaded first and asked for its own lists.
void vk_xess_prepare(void);  // (before the instance)
void vk_xess_instance_exts(const char **ext, uint32_t *n, uint32_t cap);
void vk_xess_device_exts(VkInstance inst, VkPhysicalDevice phys, const VkExtensionProperties *have, uint32_t nh, const char **ext, uint32_t *n, uint32_t cap);
// f: the features asked for, f13: the Vulkan 1.3 ones in its chain (NULL on Vulkan 1.2)
void vk_xess_features(VkPhysicalDevice phys, VkPhysicalDeviceFeatures2 *f, VkPhysicalDeviceVulkan13Features *f13);
// The driver refused the device: true if there was something of a newer library's in it that isn't known here. It is out of
// the features now, and the device can be asked for again
bool vk_xess_refused(void);
void vk_xess_device(VkInstance inst, VkPhysicalDevice phys, VkDevice dev, const VkDeviceCreateInfo *ci);  // (made: what is on)

// ---- on the thread that records
enum { XESS_OFF, XESS_BUILDING, XESS_READY, XESS_FAILED };
int vk_xess_state(void);  // XESS_*. BUILDING: its shaders are compiled in the background; FAILED: until the settings change
// Once a frame: while it is chosen, loads the library, makes its context and has its shaders built
void vk_xess_frame(bool chosen);
void vk_xess_destroy(VkDevice dev);  // (its context and images; vk_xess_frame makes them again)
// Records XeSS into cmd (a command buffer the caller records itself); false: not done (logged). pct: the quality mode
// chosen (xess_rules.h). The motion image is f->mw x f->mh
bool vk_xess_record(VkCommandBuffer cmd, const VkFsr2Frame *f, int pct);

// ---- for F1: why it isn't running
enum { XESS_WHY_NONE, XESS_WHY_SYSTEM /* not Windows */, XESS_WHY_NEVER /* LARECOMP_XESS=0 */, XESS_WHY_DX12, XESS_WHY_FILE /* missing, damaged */,
       XESS_WHY_RUNTIME /* Microsoft's Visual C++ runtime missing or older than it needs */, XESS_WHY_LOAD, XESS_WHY_OLD /* the library */,
       XESS_WHY_D3D12 /* our D3D12Core.dll */, XESS_WHY_RESTART, XESS_WHY_CARD,
       XESS_WHY_UNKNOWN /* the library asks for something this program doesn't know */, XESS_WHY_START /* refused */, XESS_WHY_STOPPED /* after errors */ };
int vk_xess_why(int *code);   // XESS_WHY_*; code: Windows' or the library's error number (0: none)
void vk_xess_look_again(void);  // (F1 was opened: files that weren't right are looked at again)

#ifdef __cplusplus
}
#endif
