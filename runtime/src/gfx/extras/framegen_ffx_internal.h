// SPDX-License-Identifier: GPL-3.0-or-later
// What the two files of the FSR 3.1 frame generation share (framegen_ffx.cpp: the API and the swapchain; framegen_ffx_frame.cpp: the frames).
// Windows only (NXRT_FFX_FG).
#pragma once
#include <windows.h>

#include <atomic>
#include <cstdint>

#include "extras/hudless.h"
#include "nxrt/gfx.h"
#include "swapchain_fns.h"

#include "../../../third_party/amd_ffx_api/api/include/ffx_api.h"
#include "../../../third_party/amd_ffx_api/api/include/ffx_api_types.h"
#include "../../../third_party/amd_ffx_api/api/include/vk/ffx_api_vk.h"
#include "../../../third_party/amd_ffx_api/framegeneration/include/ffx_framegeneration.h"
#include "../../../third_party/amd_ffx_api/framegeneration/include/vk/ffx_api_framegeneration_vk.h"

namespace nxrt::extras::fsrfg {

constexpr const char* kTag = "fsr3fg";
// HUD-less images in turn: AMD's swapchain reads one on its own queues after the present call that named it has returned, as many as frames
// in flight ([gfx] frames_in_flight is at most 3).
constexpr uint32_t kHudlessRing = 3;
constexpr uint32_t kTickets = 8;

// One frame on its way from the render thread (present_inputs, take_ticket) to its present (before_present, on the submit job's thread).
struct Ticket {
    uint64_t number = 0;            // the ticket itself (0: free)
    uint64_t frame_id = 0;          // FidelityFX's frame id: +1 per present since the context was made
    bool generate = false;          // a prepare dispatch and a HUD-less image were recorded for this frame
    FfxApiResource hudless = {};
};

struct State {
    gfx::Device* dev = nullptr;
    HMODULE mod = nullptr;
    PfnFfxCreateContext create_ctx = nullptr;
    PfnFfxDestroyContext destroy_ctx = nullptr;
    PfnFfxQuery query = nullptr;
    PfnFfxConfigure configure = nullptr;
    PfnFfxDispatch dispatch = nullptr;
    // the swapchain's context and its replacement calls; `native`: AMD's code could not make the first swapchain, everything forwards to Vulkan
    ffxContext sc_ctx = nullptr;
    ffxQueryDescSwapchainReplacementFunctionsVK fns = {};
    bool native = false;
    VkSwapchainKHR live = VK_NULL_HANDLE;       // the swapchain AMD's code made and has not been told to destroy
    // fg_create destroyed the renderer's old swapchain itself; the renderer's destroy of that old handle, which follows the create, is
    // then ignored. AMD's code can hand the new swapchain the old one's address, so the handle alone cannot tell them apart (crash
    // on start: the new swapchain was destroyed in place of the old one, then 0 images).
    VkSwapchainKHR retired = VK_NULL_HANDLE;
    VkExtent2D extent = {};
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkColorSpaceKHR color_space = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    gfx::SwapchainFns table;
    // the frame-generation context (made at the first frame with a camera: it needs the render size and the depth convention)
    ffxContext ctx = nullptr;
    VkExtent2D render = {};
    bool depth_inverted = false;
    std::atomic<bool> failed{false};            // a context or a call failed: frames are presented as they are for the rest of the session
    std::atomic<bool> gameplay{false};
    // render thread: the frame being built
    uint64_t frames = 0;                        // frame ids handed out (the frame being built gets frames + 1)
    bool prepared = false;                      // its prepare dispatch was recorded
    bool captured = false;                      // its HUD-less copy was taken
    Ticket building;                            // filled by present_inputs, handed out by take_ticket
    uint64_t next_ticket = 0;
    HudlessCopy hudless{"FSR 3 frame generation HUD-less", kHudlessRing};
    // the tickets in flight (render thread writes, the present reads; kTickets apart)
    Ticket tickets[kTickets];
    std::atomic<uint64_t> configured{0}, generated{0}, skipped{0};   // for the periodic log line
};

State& state();

// The frame side (framegen_ffx_frame.cpp), called by the swapchain side.
void frame_destroy();     // the context and the images go (before the swapchain does)
// The swapchain side, called by the frame side: this thread holds the device's queue lock (the present call), so AMD's submissions to the game
// queue from inside it do not take it again.
void lock_held(bool held);

}  // namespace nxrt::extras::fsrfg
