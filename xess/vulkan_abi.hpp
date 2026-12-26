#pragma once
#include "host.hpp"

#include <volk.h>
#include <vulkan/vk_layer.h>

// Vulkan for the Windows DLLs: every command once more with Microsoft's calling convention.
namespace sotr {
// Where the DLLs' calls go from now on. Call it before a DLL first asks, and again once the device
// exists. Inside a layer pass the functions of the next one below: never the loader's own, which would
// lead back into the layer. `loaderData` is what the loader gave the layer, null in a plain program.
// shortcut: one device at a time, keep a table per device if the game ever makes two.
void bindVulkan(VkInstance, VkDevice, PFN_vkGetInstanceProcAddr, PFN_vkGetDeviceProcAddr,
                PFN_vkSetDeviceLoaderData loaderData = nullptr);

// The two functions that the DLLs take from vulkan-1.dll, for host::provide().
std::span<const host::Export> vulkanExports();
} // namespace sotr
