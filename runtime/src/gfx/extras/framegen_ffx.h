// SPDX-License-Identifier: GPL-3.0-or-later
// AMD FSR 3.1 frame generation through the FidelityFX API (Windows, the signed DLLs: framegen_ffx.cpp for the swapchain, framegen_ffx_frame.cpp
// for the frames; every other build gets the stubs at the end of framegen_ffx.cpp). It runs with [upscale] frame_generation on and a temporal
// mode that is not DLSS or DLAA (those use DLSS Frame Generation, dlssg.h): the temporal pass (temporal.h) makes the depth, motion vectors and
// camera it needs.
//
// One frame is generated between two of the game's, from the 3D picture only: the HUD is taken from the real frames, by the difference between
// the presented picture and the same picture before the HUD (hudless.h). What it needs that the engine does not have of its own:
//   a swapchain made by the FidelityFX API, which presents the generated frames (the renderer uses its calls, swapchain_fns.h);
//   three more queues (the device makes them when wanted() is true at start-up, gfx.h Device::framegen_queues);
//   amd_fidelityfx_framegeneration_vk.dll next to the loader the upscaler uses (upscalers\fsr3): the package does not carry it.
// Anything that fails falls back to the game's own frames and is logged; nothing is retried in the same session.
#pragma once
#include <cstdint>

#include "nxrt/gfx.h"
#include "extras/temporal.h"
#include "swapchain_fns.h"

namespace nxrt::extras {
struct OutputParams;
namespace fsrfg {

// Asked once before the device is made (the answer does not change in a session): [upscale] frame_generation is on, the mode is a temporal one
// that is not DLSS / DLAA, and the loader and the frame-generation DLL are found. The device then makes the queues.
bool wanted();
// The swapchain calls for the renderer, or null (not wanted, the queues or the DLL's entry points are missing). The first swapchain AMD's code
// cannot make falls back to Vulkan's for the rest of the session: the table then forwards to Vulkan.
const gfx::SwapchainFns* swapchain(gfx::Device& dev);
bool ready();          // AMD's swapchain is in use and nothing has failed
int multiplier();      // 2 while ready, else 1 (FSR 3.1 generates one frame)
void gameplay(bool active);   // play mode: false in the F1 menu, minimised, or with no game picture (generation pauses)

// The temporal pass, after its inputs are made (TemporalFrame in GENERAL layout): records the prepare dispatch (depth, motion vectors, camera).
void prepare(VkCommandBuffer cb, const TemporalFrame& f);
// The frame's first blended 2D draw into a presented texture (nvn_replay_ui.cpp): the picture before the HUD is copied.
bool needs_capture();
void capture(gfx::Device& dev, VkCommandBuffer cmd, VkImage src, VkFormat fmt, VkExtent3D extent);
// The present pass (nvn_present.cpp), before the picture is drawn into the swapchain image: the HUD-less image of this frame.
void present_inputs(gfx::Device& dev, VkCommandBuffer cmd, VkImage src, VkFormat fmt, VkExtent2D extent, const OutputParams& params, bool repeat);
// The renderer, as it hands the frame to its submit job: this frame's ticket (0: no frame generation this frame). Then, right before the
// present call of that frame, under the queue lock: configures frame generation for it.
uint64_t take_ticket();
void before_present(uint64_t ticket);
void after_present();
// The presents since the swapchain was made, generated frames included (what the screen shows); false: not running. For the frame counter.
bool present_count(uint64_t* count);

}  // namespace fsrfg
}  // namespace nxrt::extras
