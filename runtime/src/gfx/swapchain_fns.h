// SPDX-License-Identifier: GPL-3.0-or-later
// The calls the renderer makes on its swapchain (vk_renderer.cpp), as a table. They are the Vulkan ones; an extra that replaces the swapchain
// (AMD's frame-generation swapchain, extras/framegen_ffx.h) hands the renderer its own set with the same signatures, so the renderer has one
// swapchain path and no knowledge of who made the swapchain.
#pragma once
#include "nxrt/gfx.h"

namespace nxrt::gfx {

// Vulkan's own, read through volk at the call (volk's pointers are filled when the device is loaded, after a table may have been made).
namespace swapchain_vk {
inline VKAPI_ATTR VkResult VKAPI_CALL create(VkDevice d, const VkSwapchainCreateInfoKHR* ci, const VkAllocationCallbacks* a, VkSwapchainKHR* sc) {
    return vkCreateSwapchainKHR(d, ci, a, sc);
}
inline VKAPI_ATTR void VKAPI_CALL destroy(VkDevice d, VkSwapchainKHR sc, const VkAllocationCallbacks* a) { vkDestroySwapchainKHR(d, sc, a); }
inline VKAPI_ATTR VkResult VKAPI_CALL images(VkDevice d, VkSwapchainKHR sc, uint32_t* n, VkImage* im) { return vkGetSwapchainImagesKHR(d, sc, n, im); }
inline VKAPI_ATTR VkResult VKAPI_CALL acquire(VkDevice d, VkSwapchainKHR sc, uint64_t t, VkSemaphore s, VkFence f, uint32_t* i) {
    return vkAcquireNextImageKHR(d, sc, t, s, f, i);
}
inline VKAPI_ATTR VkResult VKAPI_CALL present(VkQueue q, const VkPresentInfoKHR* pi) { return vkQueuePresentKHR(q, pi); }
inline VKAPI_ATTR void VKAPI_CALL hdr_metadata(VkDevice d, uint32_t n, const VkSwapchainKHR* sc, const VkHdrMetadataEXT* md) {
    vkSetHdrMetadataEXT(d, n, sc, md);
}
}  // namespace swapchain_vk

struct SwapchainFns {
    PFN_vkCreateSwapchainKHR create = swapchain_vk::create;
    PFN_vkDestroySwapchainKHR destroy = swapchain_vk::destroy;
    PFN_vkGetSwapchainImagesKHR images = swapchain_vk::images;
    PFN_vkAcquireNextImageKHR acquire = swapchain_vk::acquire;
    PFN_vkQueuePresentKHR present = swapchain_vk::present;
    PFN_vkSetHdrMetadataEXT hdr_metadata = swapchain_vk::hdr_metadata;
    bool replaced = false;    // not Vulkan's own: no present ids, no present wait, no pNext of the renderer's on the create info
};

}  // namespace nxrt::gfx
