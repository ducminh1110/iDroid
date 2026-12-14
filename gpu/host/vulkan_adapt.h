// SPDX-License-Identifier: GPL-3.0-or-later
// The Vulkan 1.3 adapter of libidroid_vulkan.so (vulkan_adapt.c).
#pragma once

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan.h>

// The vkGetInstanceProcAddr to hand the runtime: the adapter's, over `next`, where
// IDROID_VULKAN_ADAPT is set; else `next` itself.
PFN_vkGetInstanceProcAddr vulkan_adapt(PFN_vkGetInstanceProcAddr next);
