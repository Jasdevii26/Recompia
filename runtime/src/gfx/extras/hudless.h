// SPDX-License-Identifier: GPL-3.0-or-later
// The frame-generation backends' picture without the HUD (dlssg.cpp: DLSS Frame Generation; framegen_ffx_frame.cpp: FSR 3.1 frame generation).
// Both generate frames from the 3D picture only and take the HUD from the real frames, so each needs the presented picture as it was before
// the game drew its 2D on it, at the swapchain's size and format.
//   capture  at the frame's first blended 2D draw into a presented texture (nvn_replay_ui.cpp): a copy of that texture, before the HUD
//   record   at the present (nvn_present.cpp): the output pass draws the copy into the HUD-less image the way it draws the picture into the
//            swapchain image (scale, letterbox, HDR, colour), so the two differ only by the HUD. A frame with no copy of this target (no 2D draw
//            was recognised) draws the presented picture itself.
// Render thread only. Each backend owns one.
#pragma once
#include "nxrt/gfx.h"
#include "extras/output_pass.h"

namespace nxrt::extras {

class HudlessCopy {
public:
    // `name`: the debug name of the images. `ring`: HUD-less images used in turn (1 to kMaxRing), for a consumer that reads one after the
    // present that made it has returned (a frame-generation swapchain that works on its own queues).
    static constexpr uint32_t kMaxRing = 4;
    explicit HudlessCopy(const char* name, uint32_t ring = 1) : name_(name), ring_(ring < 1 ? 1 : ring > kMaxRing ? kMaxRing : ring) {}
    // The copy of src (TRANSFER_SRC_OPTIMAL, left so) before the 2D is drawn on it.
    bool capture(gfx::Device& dev, VkCommandBuffer cmd, VkImage src, VkFormat fmt, VkExtent3D extent);
    // The HUD-less image of this present (GENERAL layout after the call), drawn from the copy when `copy_is_current` (the caller's frame
    // bookkeeping says capture ran for this frame) and the copy is of `presented`, else from params.src. Null: it could not be made.
    const gfx::Image* record(gfx::Device& dev, VkCommandBuffer cmd, VkImage presented, VkFormat fmt, VkExtent2D extent, const OutputParams& params,
                             bool copy_is_current);
    // The last record drew from a copy (not the presented picture with its HUD).
    bool last_from_copy() const { return from_copy_; }
    VkImageUsageFlags usage() const { return kUsage; }
    void release(gfx::Device& dev);

private:
    static constexpr VkImageUsageFlags kUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    bool ensure(gfx::Device& dev, gfx::Image& image, VkFormat format, VkExtent3D extent, VkImageUsageFlags usage);
    const char* name_;
    const uint32_t ring_;
    uint32_t next_ = 0;
    gfx::Image pre_ui_{}, hudless_[kMaxRing]{};
    VkImage source_ = VK_NULL_HANDLE;
    OutputPass output_;
    bool from_copy_ = false;
};

}  // namespace nxrt::extras
