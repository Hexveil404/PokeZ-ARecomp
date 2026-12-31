// A block of video memory in reserve (mem_spare.c)
#pragma once
#include "vk.h"

void vk_mem_spare_functions(VmaVulkanFunctions *vf, bool budget);  // before vmaCreateAllocator: VMA's memory comes through here (budget: VK_EXT_memory_budget is on)
void vk_mem_spare_ballast(void);                      // after it (test)
void vk_mem_spare_frame(uint64_t draws);              // once a present
