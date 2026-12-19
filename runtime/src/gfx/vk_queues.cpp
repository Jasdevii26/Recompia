// SPDX-License-Identifier: GPL-3.0-or-later
#include "vk_queues.h"

namespace nxrt::gfx {

QueuePlan plan_queues(VkPhysicalDevice pd, VkSurfaceKHR surface, uint32_t game_family, bool keepalive, bool framegen) {
    QueuePlan p;
    uint32_t nq = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, nullptr);
    std::vector<VkQueueFamilyProperties> qf(nq);
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qf.data());
    p.counts.assign(nq, 0);
    p.counts[game_family] = 1;
    auto take = [&](uint32_t f, QueueSlot* out) {
        if (p.counts[f] >= qf[f].queueCount) return false;
        out->family = f;
        out->index = p.counts[f]++;
        return true;
    };
    if (keepalive)
        for (uint32_t f = 0; f < nq && !p.keepalive.ok(); ++f)
            if (f != game_family && (qf[f].queueFlags & VK_QUEUE_COMPUTE_BIT) && !(qf[f].queueFlags & VK_QUEUE_GRAPHICS_BIT)) take(f, &p.keepalive);
    if (framegen) {
        const std::vector<uint32_t> before = p.counts;
        auto presents = [&](uint32_t f) {
            VkBool32 ok = VK_FALSE;
            return surface && vkGetPhysicalDeviceSurfaceSupportKHR(pd, f, surface, &ok) == VK_SUCCESS && ok == VK_TRUE;
        };
        bool got = false;
        for (uint32_t f = 0; f < nq && !got; ++f)
            if ((qf[f].queueFlags & VK_QUEUE_COMPUTE_BIT) && !(qf[f].queueFlags & VK_QUEUE_GRAPHICS_BIT)) got = take(f, &p.fg_async_compute);
        for (uint32_t f = 0; f < nq && !got; ++f)
            if (qf[f].queueFlags & VK_QUEUE_COMPUTE_BIT) got = take(f, &p.fg_async_compute);
        if (got) {
            got = presents(game_family) && take(game_family, &p.fg_present);
            for (uint32_t f = 0; f < nq && !got; ++f)
                if (presents(f)) got = take(f, &p.fg_present);
        }
        if (got) {
            got = take(game_family, &p.fg_acquire);
            for (uint32_t f = 0; f < nq && !got; ++f) got = take(f, &p.fg_acquire);
        }
        p.framegen = got;
        if (!got) {       // all three or none
            p.counts = before;
            p.fg_async_compute = p.fg_present = p.fg_acquire = QueueSlot{};
        }
    }
    // every queue at priority 1, but the keep-alive's at 0 (its work fills gaps beside the frame's)
    p.prios.resize(nq);
    for (uint32_t f = 0; f < nq; ++f) p.prios[f].assign(p.counts[f], 1.0f);
    if (p.keepalive.ok()) p.prios[p.keepalive.family][p.keepalive.index] = 0.0f;
    for (uint32_t f = 0; f < nq; ++f) {
        if (!p.counts[f]) continue;
        VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        qci.queueFamilyIndex = f;
        qci.queueCount = p.counts[f];
        qci.pQueuePriorities = p.prios[f].data();
        p.infos.push_back(qci);
    }
    return p;
}

}  // namespace nxrt::gfx
