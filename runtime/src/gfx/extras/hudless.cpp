// SPDX-License-Identifier: GPL-3.0-or-later
#include "extras/hudless.h"

namespace nxrt::extras {
namespace {

void barrier(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    b.srcStageMask = b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    b.srcAccessMask = b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.oldLayout = from;
    b.newLayout = to;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dep.imageMemoryBarrierCount = 1;
    dep.pImageMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cmd, &dep);
}

}  // namespace

bool HudlessCopy::ensure(gfx::Device& dev, gfx::Image& image, VkFormat format, VkExtent3D extent, VkImageUsageFlags usage) {
    if (image && image.format == format && image.extent.width == extent.width && image.extent.height == extent.height) return true;
    if (image) {
        dev.wait_idle();
        dev.destroy_image(image);
    }
    gfx::ImageDesc desc{};
    desc.width = extent.width;
    desc.height = extent.height;
    desc.format = format;
    desc.usage = usage;
    desc.name = name_;
    return dev.create_image(desc, &image) == VK_SUCCESS;
}

bool HudlessCopy::capture(gfx::Device& dev, VkCommandBuffer cmd, VkImage src, VkFormat fmt, VkExtent3D extent) {
    if (!ensure(dev, pre_ui_, fmt, extent, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT)) return false;
    barrier(cmd, pre_ui_.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageCopy copy{};
    copy.srcSubresource = copy.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.extent = extent;
    vkCmdCopyImage(cmd, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, pre_ui_.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    barrier(cmd, pre_ui_.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    source_ = src;
    return true;
}

const gfx::Image* HudlessCopy::record(gfx::Device& dev, VkCommandBuffer cmd, VkImage presented, VkFormat fmt, VkExtent2D extent,
                                      const OutputParams& params, bool copy_is_current) {
    const bool copy = copy_is_current && pre_ui_ && source_ == presented;
    from_copy_ = false;
    if (!output_.initialised() && !output_.init(dev)) return nullptr;
    gfx::Image& out = hudless_[next_];
    if (!ensure(dev, out, fmt, {extent.width, extent.height, 1}, kUsage)) return nullptr;
    next_ = (next_ + 1) % ring_;
    OutputParams p = params;
    // A snapshot from a different target cannot stand in for this one; without one the presented picture is used as it is.
    if (copy) p.src = pre_ui_.view;
    from_copy_ = copy;
    barrier(cmd, out.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    output_.record(cmd, out.view, fmt, extent, p);
    barrier(cmd, out.image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
    return &out;
}

void HudlessCopy::release(gfx::Device& dev) {
    dev.wait_idle();
    output_.shutdown();
    for (gfx::Image& h : hudless_)
        if (h) dev.destroy_image(h);
    next_ = 0;
    if (pre_ui_) dev.destroy_image(pre_ui_);
    from_copy_ = false;
    source_ = VK_NULL_HANDLE;
}

}  // namespace nxrt::extras
