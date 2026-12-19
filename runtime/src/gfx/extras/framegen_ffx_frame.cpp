// SPDX-License-Identifier: GPL-3.0-or-later
// AMD FSR 3.1 frame generation, the frames (framegen_ffx.h; the API and the swapchain are framegen_ffx.cpp). Each gameplay frame with a camera:
//   temporal pass    the prepare dispatch: depth, motion vectors (camera motion, from depth) and the camera, with this frame's id
//   first 2D draw    a copy of the picture before the HUD (hudless.h)
//   present pass     the HUD-less image at the swapchain's size and format, then a ticket for the frame
//   present          the context is configured with the ticket (its frame id and HUD-less image); AMD's swapchain generates the frame between
//                    this one and the last (frameGenerationCallback) and takes the HUD from the rendered frames, so the HUD is not interpolated
// Any other frame (menus, loading, the F1 menu) is configured with generation off and presented as it is.
#include "extras/framegen_ffx.h"

#if defined(NXRT_FFX_FG)
#include "extras/framegen_ffx_internal.h"
#include "extras/ffx_vk.h"
#include "extras/output_pass.h"
#include "nxrt/log.h"

namespace nxrt::extras::fsrfg {
namespace {

State& g = state();

ffxReturnCode_t generation_callback(ffxDispatchDescFrameGeneration* p, void*) { return g.dispatch(&g.ctx, &p->header); }

void fail(const char* what, ffxReturnCode_t r) {
    NXLOG_E(kTag, "%s failed (%u): frames are presented as they are for the rest of the session", what, r);
    g.failed.store(true, std::memory_order_relaxed);
}

// AMD's order: generation is switched off on the swapchain (it presents the back buffer only), its queued presents finish, then the context goes.
void destroy_context() {
    if (!g.ctx) return;
    if (g.live && g.sc_ctx) {
        ffxConfigureDescFrameGeneration c = {};
        c.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
        c.swapChain = g.live;
        c.frameGenerationEnabled = false;
        c.frameID = g.frames;
        const ffxReturnCode_t cr = g.configure(&g.ctx, &c.header);
        ffxDispatchDescFrameGenerationSwapChainWaitForPresentsVK w = {};
        w.header.type = FFX_API_DISPATCH_DESC_TYPE_FGSWAPCHAIN_WAIT_FOR_PRESENTS_VK;
        const ffxReturnCode_t wr = g.dispatch(&g.sc_ctx, &w.header);
        NXLOG_I(kTag, "before the context goes: generation off (%u), queued presents waited for (%u)", cr, wr);
    }
    g.dev->wait_idle();
    const ffxReturnCode_t r = g.destroy_ctx(&g.ctx, nullptr);
    NXLOG_I(kTag, "frame generation context destroyed (%u)", r);
    g.ctx = nullptr;
}

bool hdr_swapchain() { return g.format == VK_FORMAT_A2B10G10R10_UNORM_PACK32 || g.format == VK_FORMAT_R16G16B16A16_SFLOAT; }

bool make_context(VkExtent2D render, bool inverted) {
    if (ffx_surface_format(g.format) == FFX_API_SURFACE_FORMAT_UNKNOWN) {
        NXLOG_E(kTag, "the swapchain's format %d has no FidelityFX name: frames are presented as they are", static_cast<int>(g.format));
        return false;
    }
    ffxCreateBackendVKDesc be = {};
    be.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK;
    be.deviceContext.vkDevice = g.dev->device();
    be.deviceContext.vkPhysicalDevice = g.dev->physical();
    be.deviceContext.vkDeviceProcAddr = ffx_device_proc;
    ffxCreateContextDescFrameGenerationVersion ver = {};
    ver.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION;
    ver.header.pNext = &be.header;
    ver.version = FFX_FRAMEGENERATION_VERSION;
    ffxCreateContextDescFrameGeneration cd = {};
    cd.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
    cd.header.pNext = &ver.header;
    cd.flags = static_cast<uint32_t>(FFX_FRAMEGENERATION_ENABLE_ASYNC_WORKLOAD_SUPPORT);
    if (inverted) cd.flags |= static_cast<uint32_t>(FFX_FRAMEGENERATION_ENABLE_DEPTH_INVERTED);
    if (hdr_swapchain()) cd.flags |= static_cast<uint32_t>(FFX_FRAMEGENERATION_ENABLE_HIGH_DYNAMIC_RANGE);
    cd.displaySize = {g.extent.width, g.extent.height};
    cd.maxRenderSize = {render.width, render.height};
    cd.backBufferFormat = ffx_surface_format(g.format);
    NXLOG_I(kTag, "making the frame generation context: display %ux%u, render %ux%u, back buffer format %u, flags %#x", g.extent.width, g.extent.height,
            render.width, render.height, cd.backBufferFormat, cd.flags);
    const ffxReturnCode_t r = g.create_ctx(&g.ctx, &cd.header, nullptr);
    if (r != FFX_API_RETURN_OK) {
        NXLOG_E(kTag, "ffxCreateContext (frame generation) failed (%u): frames are presented as they are", r);
        g.ctx = nullptr;
        return false;
    }
    g.render = render;
    g.depth_inverted = inverted;
    NXLOG_I(kTag, "frame generation context made (%s depth)", inverted ? "reversed" : "forward");
    return true;
}

}  // namespace

void prepare(VkCommandBuffer cb, const TemporalFrame& f) {
    g.prepared = g.captured = false;     // a new frame (the last one's present pass may not have run)
    if (!ready() || !g.gameplay.load(std::memory_order_relaxed)) return;
    if (g.ctx && (f.render.width > g.render.width || f.render.height > g.render.height || f.depth_inverted != g.depth_inverted)) {
        NXLOG_I(kTag, "render size %ux%u or depth convention changed: the context is made again", f.render.width, f.render.height);
        destroy_context();
    }
    if (!g.ctx && !make_context(f.render, f.depth_inverted)) {
        g.failed.store(true, std::memory_order_relaxed);
        return;
    }
    ffxDispatchDescFrameGenerationPrepareV2 d = {};
    d.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
    d.frameID = g.frames + 1;            // the id this frame gets at take_ticket
    d.commandList = cb;
    d.renderSize = {f.render.width, f.render.height};
    d.jitterOffset = {f.jitter_px[0], f.jitter_px[1]};
    d.motionVectorScale = {f.mv_scale[0], f.mv_scale[1]};
    d.frameTimeDelta = f.frame_ms;
    d.reset = f.reset;
    d.cameraNear = f.near_z;
    d.cameraFar = f.far_z;
    d.cameraFovAngleVertical = f.fov_y;
    d.viewSpaceToMetersFactor = 1.0f;
    d.depth = ffx_resource(f.depth.image, f.depth.format, f.depth.width, f.depth.height, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS, FFX_API_RESOURCE_USAGE_UAV);
    d.motionVectors = ffx_resource(f.motion.image, f.motion.format, f.motion.width, f.motion.height, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS,
                                   FFX_API_RESOURCE_USAGE_UAV);
    for (int i = 0; i < 3; ++i) {
        d.cameraPosition[i] = f.cam_pos[i];
        d.cameraUp[i] = f.cam_up[i];
        d.cameraRight[i] = f.cam_right[i];
        d.cameraForward[i] = f.cam_fwd[i];
    }
    static bool first = true;
    if (first) {
        first = false;
        NXLOG_I(kTag, "first prepare: frame %llu, render %ux%u, depth %ux%u fmt %d, motion %ux%u fmt %d scale %.1f %.1f, near %.3f far %.1f fov %.3f",
                static_cast<unsigned long long>(d.frameID), f.render.width, f.render.height, f.depth.width, f.depth.height, static_cast<int>(f.depth.format),
                f.motion.width, f.motion.height, static_cast<int>(f.motion.format), static_cast<double>(f.mv_scale[0]), static_cast<double>(f.mv_scale[1]),
                static_cast<double>(f.near_z), static_cast<double>(f.far_z), static_cast<double>(f.fov_y));
    }
    const ffxReturnCode_t r = g.dispatch(&g.ctx, &d.header);
    if (r != FFX_API_RETURN_OK) {
        fail("ffxDispatch (frame generation prepare)", r);
        return;
    }
    g.prepared = true;
}

bool needs_capture() { return ready() && g.prepared && !g.captured; }

void capture(gfx::Device& dev, VkCommandBuffer cmd, VkImage src, VkFormat fmt, VkExtent3D extent) {
    if (g.hudless.capture(dev, cmd, src, fmt, extent)) g.captured = true;
}

void present_inputs(gfx::Device& dev, VkCommandBuffer cmd, VkImage src, VkFormat fmt, VkExtent2D extent, const OutputParams& params, bool repeat) {
    g.building = {};
    const bool want = ready() && g.prepared && !repeat && g.gameplay.load(std::memory_order_relaxed);
    if (want && (fmt != g.format || extent.width != g.extent.width || extent.height != g.extent.height)) {
        static bool told = false;
        if (!told) {
            told = true;
            NXLOG_W(kTag, "the present target is %ux%u format %d, the swapchain %ux%u format %d: this frame is presented as it is", extent.width,
                    extent.height, static_cast<int>(fmt), g.extent.width, g.extent.height, static_cast<int>(g.format));
        }
    } else if (want) {
        // a frame whose 2D draw was not recognised uses the presented picture: the HUD is then interpolated with the scene (counted below)
        if (const gfx::Image* h = g.hudless.record(dev, cmd, src, fmt, extent, params, g.captured)) {
            g.building.generate = true;
            g.building.hudless = ffx_resource(h->image, h->format, h->extent.width, h->extent.height, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS,
                                              FFX_API_RESOURCE_USAGE_READ_ONLY);
            if (!g.hudless.last_from_copy()) g.skipped.fetch_add(1, std::memory_order_relaxed);
        }
    }
    g.prepared = false;
    g.captured = false;
}

uint64_t take_ticket() {
    if (!ready()) return 0;
    Ticket t = g.building;
    g.building = {};
    t.number = ++g.next_ticket;
    t.frame_id = ++g.frames;
    g.tickets[t.number % kTickets] = t;
    return t.number;
}

void before_present(uint64_t ticket) {
    lock_held(true);
    if (!ticket || !g.ctx || g.failed.load(std::memory_order_relaxed)) return;
    const Ticket& t = g.tickets[ticket % kTickets];
    if (t.number != ticket) {
        NXLOG_W(kTag, "ticket %llu was overwritten before its present: presented without generation", static_cast<unsigned long long>(ticket));
        return;
    }
    ffxConfigureDescFrameGeneration c = {};
    c.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
    c.swapChain = g.live;
    c.presentCallback = nullptr;                 // AMD's swapchain copies the frame to its image itself; the HUD is in the frame already
    c.frameGenerationCallback = generation_callback;
    c.frameGenerationEnabled = t.generate;
    c.allowAsyncWorkloads = true;
    if (t.generate) c.HUDLessColor = t.hudless;
    c.generationRect = {0, 0, static_cast<int32_t>(g.extent.width), static_cast<int32_t>(g.extent.height)};
    c.frameID = t.frame_id;
    const ffxReturnCode_t r = g.configure(&g.ctx, &c.header);
    if (r != FFX_API_RETURN_OK) {
        fail("ffxConfigure (frame generation)", r);
        return;
    }
    const uint64_t n = g.configured.fetch_add(1, std::memory_order_relaxed) + 1;
    const uint64_t gen = t.generate ? g.generated.fetch_add(1, std::memory_order_relaxed) + 1 : g.generated.load(std::memory_order_relaxed);
    if (t.generate && gen == 1) NXLOG_I(kTag, "frame generation on: frame %llu is the first with a generated frame before it", static_cast<unsigned long long>(t.frame_id));
    if (n % 600 == 0) {
        uint64_t shown = 0;
        const bool counted = present_count(&shown);
        NXLOG_I(kTag, "600 presents configured: %llu with generation so far, %llu used the picture with its HUD (no 2D draw recognised), %s %llu",
                static_cast<unsigned long long>(gen), static_cast<unsigned long long>(g.skipped.load(std::memory_order_relaxed)),
                counted ? "frames shown since the swapchain was made" : "no present count", static_cast<unsigned long long>(shown));
    }
}

void after_present() { lock_held(false); }

void frame_destroy() {
    destroy_context();
    if (g.dev) g.hudless.release(*g.dev);
    g.prepared = g.captured = false;
    g.building = {};
}

}  // namespace nxrt::extras::fsrfg
#endif
