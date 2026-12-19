// SPDX-License-Identifier: GPL-3.0-or-later
#include "extras/dlssg.h"
#include "extras/hudless.h"
#include "extras/output_pass.h"
#include "nxrt/log.h"
#include "nxrt/motion_trace.h"
#include <atomic>
#if defined(NXRT_DLSSG)
#include <windows.h>
#include "../../../third_party/nvidia_streamline/include/sl.h"
#include "../../../third_party/nvidia_streamline/include/sl_dlss_g.h"
#include "../../../third_party/nvidia_streamline/include/sl_reflex.h"

namespace nxrt::extras::dlssg {
namespace {
struct Generation {
    PFun_slGetNewFrameToken *token{};
    PFun_slSetTagForFrame *tag{};
    PFun_slPCLSetMarker *mark{};
    PFun_slReflexSleep *sleep{};
    PFun_slReflexSetOptions *reflex{};
    PFun_slDLSSGSetOptions *options{};
    PFun_slDLSSGGetState *query{};
    std::atomic<bool> supported{false};
    std::atomic<bool> gameplay{false};
    std::atomic<uint32_t> prepared{0};
    uint32_t rendering{}, evaluated{}, captured{};
    HudlessCopy hudless{"DLSS-G scene"};
    int generated{};
    bool on{};
    unsigned samples{}, presented{}, capture_samples{}, hud_snapshots{};
};
Generation &state() {
    static Generation g;
    return g;
}
const sl::ViewportHandle viewport(0u);
sl::FrameToken *frame(uint32_t id) {
    sl::FrameToken *t{};
    return id && state().token(t, &id) == sl::Result::eOk ? t : nullptr;
}
void marker(sl::PCLMarker m, uint32_t id) {
    if (auto *t = frame(id))
        state().mark(m, *t);
}
void mode(bool on) {
    auto &s = state();
    if (s.on == on)
        return;
    sl::DLSSGOptions opt{};
    opt.mode = on ? sl::DLSSGMode::eOn : sl::DLSSGMode::eOff;
    opt.numFramesToGenerate = s.generated;
    // Keep the model resident across a loading frame without valid scene inputs.
    opt.flags = sl::DLSSGFlags::eRetainResourcesWhenOff;
    auto rc = s.options(viewport, opt);
    if (rc != sl::Result::eOk) {
        NXLOG_E("dlssg", "slDLSSGSetOptions(%d) failed (%d)", int(on), int(rc));
        return;
    }
    s.on = on;
    s.samples = s.presented = 0;
    NXLOG_I("dlssg", "%dx generation %s", multiplier(), on ? "on" : "off");
}
} // namespace
bool initialize(gfx::Device &dev) {
    auto &s = state();
    if (s.supported.load())
        return true;
    if (!settings().upscale.frame_generation)
        return false;
    auto dll = GetModuleHandleW(L"sl.interposer.dll");
    if (!dll)
        return false;
    auto supported = reinterpret_cast<PFun_slIsFeatureSupported *>(GetProcAddress(dll, "slIsFeatureSupported"));
    auto get = reinterpret_cast<PFun_slGetFeatureFunction *>(GetProcAddress(dll, "slGetFeatureFunction"));
    sl::AdapterInfo ai;
    ai.vkPhysicalDevice = reinterpret_cast<void *>(dev.physical());
    if (!get || !supported || supported(sl::kFeatureDLSS_G, ai) != sl::Result::eOk)
        return false;
    auto load = [&](sl::Feature feature, const char *name, auto &ptr) {
        return get(feature, name, reinterpret_cast<void *&>(ptr)) == sl::Result::eOk && ptr;
    };
    s.token = reinterpret_cast<PFun_slGetNewFrameToken *>(GetProcAddress(dll, "slGetNewFrameToken"));
    s.tag = reinterpret_cast<PFun_slSetTagForFrame *>(GetProcAddress(dll, "slSetTagForFrame"));
    if (!s.token || !s.tag || !load(sl::kFeaturePCL, "slPCLSetMarker", s.mark) ||
        !load(sl::kFeatureReflex, "slReflexSetOptions", s.reflex) || !load(sl::kFeatureReflex, "slReflexSleep", s.sleep) ||
        !load(sl::kFeatureDLSS_G, "slDLSSGSetOptions", s.options) || !load(sl::kFeatureDLSS_G, "slDLSSGGetState", s.query))
        return false;
    // Basic DLSS-G support covers 2x. Only request extra frames after checking the driver's limit.
    s.generated = settings().upscale.frame_generation;
    if (s.generated > 1) {
        sl::DLSSGState caps{};
        const auto rc = s.query(viewport, caps, nullptr);
        if (rc != sl::Result::eOk || caps.numFramesToGenerateMax < unsigned(s.generated)) {
            NXLOG_W("dlssg", "3x unavailable (result %d, maximum %u), using 2x", int(rc), caps.numFramesToGenerateMax);
            s.generated = 1;
        }
    }
    sl::ReflexOptions ro;
    ro.mode = sl::ReflexMode::eLowLatency;
    if (s.reflex(ro) != sl::Result::eOk)
        return false;
    s.supported = true;
    NXLOG_I("dlssg", "Streamline Reflex and %dx DLSS Frame Generation ready", multiplier());
    return true;
}
bool ready() { return state().supported.load(); }
int multiplier() { return ready() ? 1 + state().generated : 1; }
void gameplay(bool active) { state().gameplay = active; }
void simulation(uint32_t id) {
    if (auto *t = frame(id)) {
        state().sleep(*t);
        state().mark(sl::PCLMarker::eSimulationStart, *t);
        if (motion::active()) {
            motion::simulation(id);
            motion::record(id, "sim");
        }
    }
}
void input(uint32_t id) { marker(sl::PCLMarker::eControllerInputSample, id); }
void submit(uint32_t id) {
    state().rendering = id;
    state().evaluated = 0;
    state().captured = 0;
    marker(sl::PCLMarker::eSimulationEnd, id);
    marker(sl::PCLMarker::eRenderSubmitStart, id);
}
uint32_t render_id() { return state().rendering; }
void scene(uint32_t id) { state().evaluated = id; }
bool needs_capture() {
    auto &s = state();
    return s.supported && s.evaluated && s.evaluated == s.rendering && s.captured != s.evaluated;
}
void capture(gfx::Device &dev, VkCommandBuffer cmd, VkImage src, VkFormat fmt, VkExtent3D extent) {
    auto &s = state();
    if (s.hudless.capture(dev, cmd, src, fmt, extent))
        s.captured = s.evaluated;
}
void prepare(gfx::Device &dev, VkCommandBuffer cmd, VkImage src, VkFormat fmt, VkExtent2D extent, const OutputParams &params, bool repeat) {
    auto &s = state();
    s.prepared = 0;
    if (!s.gameplay || repeat || !s.rendering || s.evaluated != s.rendering || !settings().upscale.frame_generation)
        return;
    // A frame without a recognized HUD draw can use the presented scene. A snapshot from a different target or frame cannot.
    const gfx::Image *h = s.hudless.record(dev, cmd, src, fmt, extent, params, s.captured == s.rendering);
    if (!h)
        return;
    if (s.hudless.last_from_copy())
        ++s.hud_snapshots;
    if (++s.capture_samples == 600) {
        NXLOG_I("dlssg", "pre-HUD snapshots matched %u of 600 gameplay frames", s.hud_snapshots);
        s.capture_samples = s.hud_snapshots = 0;
    }
    const auto usage = s.hudless.usage();
    sl::Resource color(sl::ResourceType::eTex2d, reinterpret_cast<void *>(h->image), nullptr,
                       reinterpret_cast<void *>(h->view), VK_IMAGE_LAYOUT_GENERAL);
    color.width = extent.width;
    color.height = extent.height;
    color.nativeFormat = fmt;
    color.usage = usage;
    color.mipLevels = color.arrayLayers = 1;
    sl::Extent region{0, 0, extent.width, extent.height};
    sl::ResourceTag tags[] = {
        {&color, sl::kBufferTypeHUDLessColor, sl::ResourceLifecycle::eValidUntilPresent, &region},
        {nullptr, sl::kBufferTypeBackbuffer, sl::ResourceLifecycle::eValidUntilPresent, &region},
    };
    if (auto *t = frame(s.rendering); t && s.tag(*t, viewport, tags, 2, reinterpret_cast<sl::CommandBuffer *>(cmd)) == sl::Result::eOk)
        s.prepared = s.rendering;
}
void before_present(uint32_t id) {
    marker(sl::PCLMarker::eRenderSubmitEnd, id);
    mode(id && id == state().prepared.exchange(0));
    marker(sl::PCLMarker::ePresentStart, id);
}
void after_present(uint32_t id) {
    auto &s = state();
    marker(sl::PCLMarker::ePresentEnd, id);
    if (!s.on) {
        if (motion::active()) motion::record(id, "present fg=0");
        return;
    }
    sl::DLSSGState result{};
    auto rc = s.query(viewport, result, nullptr);
    if (motion::active())
        motion::record(id, "present fg=%d count=%u status=%u rc=%d", multiplier(), result.numFramesActuallyPresented, unsigned(result.status), int(rc));
    if (rc != sl::Result::eOk || result.status != sl::DLSSGStatus::eOk) {
        NXLOG_W("dlssg", "frame generation state %d status 0x%x", int(rc), unsigned(result.status));
        mode(false);
        return;
    }
    s.presented += result.numFramesActuallyPresented;
    if (++s.samples == 120) {
        NXLOG_I("dlssg", "120 application presents, %u frames actually presented (%dx target %d)", s.presented, multiplier(), 120 * multiplier());
        s.samples = s.presented = 0;
    }
}
void reset_swapchain() {
    if (ready()) {
        mode(false);
        state().prepared = 0;
    }
}
void release_images(gfx::Device &dev) {
    auto &s = state();
    if (!ready())
        return;
    reset_swapchain();
    s.hudless.release(dev);
    s.supported = false;
}
} // namespace nxrt::extras::dlssg
#else
namespace nxrt::extras::dlssg {
bool initialize(gfx::Device &) { return false; }
bool ready() { return false; }
int multiplier() { return 1; }
void gameplay(bool) {}
void simulation(uint32_t) {}
void input(uint32_t) {}
void submit(uint32_t) {}
uint32_t render_id() { return 0; }
void scene(uint32_t) {}
bool needs_capture() { return false; }
void capture(gfx::Device &, VkCommandBuffer, VkImage, VkFormat, VkExtent3D) {}
void prepare(gfx::Device &, VkCommandBuffer, VkImage, VkFormat, VkExtent2D, const OutputParams &, bool) {}
void before_present(uint32_t) {}
void after_present(uint32_t) {}
void reset_swapchain() {}
void release_images(gfx::Device &) {}
} // namespace nxrt::extras::dlssg
#endif
