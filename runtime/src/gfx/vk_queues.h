// SPDX-License-Identifier: GPL-3.0-or-later
// The queues the device is made with (vk_device.cpp): the game's (queue 0 of its family, always), the keep-alive's compute queue ([gfx]
// gpu_keepalive, extras/gpu_keepalive.h) and the three AMD's frame-generation swapchain asks for (extras/framegen_ffx.h). Each extra queue is one
// nobody else uses. Without the two options the device has exactly the one queue it always had.
#pragma once
#include <volk.h>

#include <cstdint>
#include <vector>

namespace nxrt::gfx {

struct QueueSlot {
    uint32_t family = UINT32_MAX, index = 0;
    bool ok() const { return family != UINT32_MAX; }
};

struct QueuePlan {
    std::vector<VkDeviceQueueCreateInfo> infos;   // for VkDeviceCreateInfo; pQueuePriorities point into the plan (keep it alive)
    QueueSlot keepalive;                          // !ok(): not asked for, or no compute-only family
    QueueSlot fg_async_compute, fg_present, fg_acquire;
    bool framegen = false;                        // all three frame-generation queues were found
    std::vector<uint32_t> counts;                 // queues per family
    std::vector<std::vector<float>> prios;        // per family
};

// keepalive: a queue on a compute-only family other than the game's. framegen: async compute (a compute family, one that does not draw when the
// GPU has it), present (a family that presents to `surface`, the game's first) and acquire (any queue left).
QueuePlan plan_queues(VkPhysicalDevice pd, VkSurfaceKHR surface, uint32_t game_family, bool keepalive, bool framegen);

}  // namespace nxrt::gfx
