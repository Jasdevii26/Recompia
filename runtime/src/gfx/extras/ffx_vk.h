// SPDX-License-Identifier: GPL-3.0-or-later
// The Vulkan side of the FidelityFX API, for its two users: temporal_ffx.cpp (FSR 3.1 upscaling) and framegen_ffx_frame.cpp (FSR 3.1 frame
// generation): an image as the API names it, and the device's function lookup the API's Vulkan backend is given.
// Include after the API headers (temporal_ffx_api.h or framegen_ffx_internal.h).
#pragma once
#include <volk.h>

#include <cstdint>
#include <string>

namespace nxrt::extras {

inline uint32_t ffx_surface_format(VkFormat f) {
    switch (f) {
        case VK_FORMAT_R16G16B16A16_SFLOAT: return FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT;
        case VK_FORMAT_R16G16_SFLOAT: return FFX_API_SURFACE_FORMAT_R16G16_FLOAT;
        case VK_FORMAT_R32_SFLOAT: return FFX_API_SURFACE_FORMAT_R32_FLOAT;
        case VK_FORMAT_B8G8R8A8_UNORM: return FFX_API_SURFACE_FORMAT_B8G8R8A8_UNORM;
        case VK_FORMAT_B8G8R8A8_SRGB: return FFX_API_SURFACE_FORMAT_B8G8R8A8_SRGB;
        case VK_FORMAT_R8G8B8A8_UNORM: return FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM;
        case VK_FORMAT_R8G8B8A8_SRGB: return FFX_API_SURFACE_FORMAT_R8G8B8A8_SRGB;
        case VK_FORMAT_A2B10G10R10_UNORM_PACK32: return FFX_API_SURFACE_FORMAT_R10G10B10A2_UNORM;
        default: return FFX_API_SURFACE_FORMAT_UNKNOWN;
    }
}

inline FfxApiResource ffx_resource(VkImage image, VkFormat format, uint32_t width, uint32_t height, uint32_t state, uint32_t usage) {
    FfxApiResource r = {};
    r.resource = reinterpret_cast<void*>(image);
    r.state = state;
    r.description.type = FFX_API_RESOURCE_TYPE_TEXTURE2D;
    r.description.format = ffx_surface_format(format);
    r.description.width = width;
    r.description.height = height;
    r.description.depth = 1;
    r.description.mipCount = 1;
    r.description.flags = FFX_API_RESOURCE_FLAGS_NONE;
    r.description.usage = usage;
    return r;
}

// The FidelityFX Vulkan backend asks for some functions by their extension name (vkGetBufferMemoryRequirements2KHR); the runtime's
// Vulkan 1.3 device has them as core functions without enabling those extensions, where the extension name returns null.
inline VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL ffx_device_proc(VkDevice d, const char* name) {
    if (PFN_vkVoidFunction f = vkGetDeviceProcAddr(d, name)) return f;
    const std::string n = name;
    return n.size() > 3 && n.compare(n.size() - 3, 3, "KHR") == 0 ? vkGetDeviceProcAddr(d, n.substr(0, n.size() - 3).c_str()) : nullptr;
}

}  // namespace nxrt::extras
