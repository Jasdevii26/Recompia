// SPDX-License-Identifier: GPL-3.0-or-later
// AMD FSR 3.1 frame generation: the FidelityFX API and the swapchain AMD's code makes (framegen_ffx.h; the frames are framegen_ffx_frame.cpp).
// The loader and the effect DLLs are the upscaler's (ffx_dll.h): the v2.4.0 loader loads amd_fidelityfx_framegeneration_vk.dll from its folder.
//
// 0.10.3 shipped this and crashed at start on a Radeon 760M (Dittobyte#514): the DLL made the swapchain context but gave no replacement calls,
// and the fallback then handed AMD's swapchain handle (not a Vulkan swapchain) to vkDestroySwapchainKHR, inside the AMD driver. Here a handle
// of AMD's code only ever goes back to AMD's code, the game queue's submissions from AMD's threads take the queue lock (submit_game), and every
// step of the start is logged with its result.
#include "extras/framegen_ffx.h"

#include "nxrt/extras.h"
#include "nxrt/log.h"

#if defined(NXRT_FFX_FG)
#include <string>

#include "extras/ffx_dll.h"
#include "extras/framegen_ffx_internal.h"
#include "extras/ffx_vk.h"

namespace nxrt::extras::fsrfg {

State& state() {
    static State s;
    return s;
}

namespace {

State& g = state();

constexpr const wchar_t* kFrameGenDll = L"amd_fidelityfx_framegeneration_vk.dll";

// The present call runs under the device's queue lock (vk_renderer.cpp). AMD's swapchain submits to the game queue from inside that call and
// from its own threads; the latter take the lock here, the former must not take it again.
thread_local bool t_queue_locked = false;

VkResult submit_game(uint32_t count, const VkSubmitInfo* submits, VkFence fence) {
    if (t_queue_locked) return vkQueueSubmit(g.dev->queue(), count, submits, fence);
    std::lock_guard<std::mutex> lk(g.dev->queue_mutex());
    return vkQueueSubmit(g.dev->queue(), count, submits, fence);
}

void log_versions(uint64_t create_type, const char* what) {
    VkDeviceContext dc = {g.dev->device(), g.dev->physical(), ffx_device_proc};
    uint64_t n = 0;
    ffxQueryDescGetVersions q = {};
    q.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
    q.createDescType = create_type;
    q.device = &dc;
    q.outputCount = &n;
    const ffxReturnCode_t r = g.query(nullptr, &q.header);
    if (r != FFX_API_RETURN_OK || n == 0) {
        NXLOG_W(kTag, "%s: the DLL lists no version (query %u, count %llu)", what, r, static_cast<unsigned long long>(n));
        return;
    }
    if (n > 8) n = 8;
    uint64_t ids[8] = {};
    const char* names[8] = {};
    q.versionIds = ids;
    q.versionNames = names;
    g.query(nullptr, &q.header);
    for (uint64_t i = 0; i < n; ++i)
        NXLOG_I(kTag, "%s: version %llu of %llu: %s (id %#llx)%s", what, static_cast<unsigned long long>(i + 1), static_cast<unsigned long long>(n),
                names[i] ? names[i] : "?", static_cast<unsigned long long>(ids[i]), i == 0 ? " (the one used)" : "");
}

bool load_api() {
    const std::wstring path = ffx_find_dll();
    if (path.empty()) return false;
    g.mod = LoadLibraryW(path.c_str());
    if (!g.mod) {
        NXLOG_E(kTag, "LoadLibrary %s failed (error %lu)", ffx_path_utf8(path).c_str(), GetLastError());
        return false;
    }
    g.create_ctx = reinterpret_cast<PfnFfxCreateContext>(GetProcAddress(g.mod, "ffxCreateContext"));
    g.destroy_ctx = reinterpret_cast<PfnFfxDestroyContext>(GetProcAddress(g.mod, "ffxDestroyContext"));
    g.query = reinterpret_cast<PfnFfxQuery>(GetProcAddress(g.mod, "ffxQuery"));
    g.configure = reinterpret_cast<PfnFfxConfigure>(GetProcAddress(g.mod, "ffxConfigure"));
    g.dispatch = reinterpret_cast<PfnFfxDispatch>(GetProcAddress(g.mod, "ffxDispatch"));
    const bool ok = g.create_ctx && g.destroy_ctx && g.query && g.configure && g.dispatch;
    NXLOG_I(kTag, "FidelityFX API from %s: create %d destroy %d query %d configure %d dispatch %d", ffx_path_utf8(path).c_str(), g.create_ctx != nullptr,
            g.destroy_ctx != nullptr, g.query != nullptr, g.configure != nullptr, g.dispatch != nullptr);
    return ok;
}

bool have_fns() {
    return g.fns.pOutCreateSwapchainFFXAPI && g.fns.pOutDestroySwapchainFFXAPI && g.fns.pOutGetSwapchainImagesKHR && g.fns.pOutAcquireNextImageKHR &&
           g.fns.pOutQueuePresentKHR;
}

// Lets go of a swapchain context whose swapchain cannot be used. Its handle is AMD's object, not a Vulkan swapchain: it goes back through AMD's
// destroy call when the DLL gave one, and is otherwise left alone (never vkDestroySwapchainKHR: the 0.10.3 crash).
void abandon(VkSwapchainKHR sc, const VkAllocationCallbacks* alloc) {
    const PFN_vkDestroySwapchainFFXAPI destroy = g.fns.pOutDestroySwapchainFFXAPI;
    if (g.sc_ctx) {
        const ffxReturnCode_t r = g.destroy_ctx(&g.sc_ctx, nullptr);
        NXLOG_I(kTag, "swapchain context destroyed (%u)", r);
        g.sc_ctx = nullptr;
    }
    if (sc && destroy) {
        destroy(g.dev->device(), sc, alloc, reinterpret_cast<void*>(sc));
        NXLOG_I(kTag, "AMD's swapchain destroyed through its own call");
    } else if (sc) {
        NXLOG_W(kTag, "AMD's swapchain %p has no destroy call: left as it is (a Vulkan swapchain may not be made on the window while it lives)",
                reinterpret_cast<void*>(sc));
    }
    g.fns = {};
}

// AMD's code makes the swapchain with the game queue and the three the device made for it.
bool make(const VkSwapchainCreateInfoKHR* ci, const VkAllocationCallbacks* alloc, VkSwapchainKHR* out) {
    const gfx::Device::FrameGenQueues& q = g.dev->framegen_queues();
    ffxCreateContextDescFrameGenerationSwapChainVersionVK ver = {};
    ver.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_VERSION_VK;
    ver.version = FFX_FRAMEGENERATION_SWAPCHAIN_VK_VERSION;
    VkSwapchainKHR sc = VK_NULL_HANDLE;
    ffxCreateContextDescFrameGenerationSwapChainVK d = {};
    d.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FGSWAPCHAIN_VK;
    d.header.pNext = &ver.header;
    d.physicalDevice = g.dev->physical();
    d.device = g.dev->device();
    d.swapchain = &sc;
    d.allocator = nullptr;
    d.createInfo = *ci;
    d.createInfo.pNext = nullptr;               // the renderer's chained structs (low latency) are for a Vulkan swapchain
    d.createInfo.oldSwapchain = VK_NULL_HANDLE;
    d.gameQueue = {g.dev->queue(), g.dev->queue_family(), submit_game};
    d.asyncComputeQueue = {q.async_compute.queue, q.async_compute.family, nullptr};
    d.presentQueue = {q.present.queue, q.present.family, nullptr};
    d.imageAcquireQueue = {q.acquire.queue, q.acquire.family, nullptr};
    NXLOG_I(kTag, "making the frame generation swapchain: %ux%u, format %d, colour space %d, present mode %d, %u images", ci->imageExtent.width,
            ci->imageExtent.height, static_cast<int>(ci->imageFormat), static_cast<int>(ci->imageColorSpace), static_cast<int>(ci->presentMode),
            ci->minImageCount);
    const ffxReturnCode_t r = g.create_ctx(&g.sc_ctx, &d.header, nullptr);
    if (r != FFX_API_RETURN_OK) {
        NXLOG_E(kTag, "ffxCreateContext (frame generation swapchain) failed (%u), swapchain %p: no frame generation", r, reinterpret_cast<void*>(sc));
        g.sc_ctx = nullptr;
        return false;
    }
    NXLOG_I(kTag, "swapchain context made, swapchain %p", reinterpret_cast<void*>(sc));
    // the replacement calls, asked of the new context (the documented way), and of the global state when that gives nothing
    ffxContext* asks[2] = {&g.sc_ctx, nullptr};
    for (ffxContext* c : asks) {
        g.fns = {};
        g.fns.header.type = FFX_API_QUERY_DESC_TYPE_FGSWAPCHAIN_FUNCTIONS_VK;
        const ffxReturnCode_t qr = g.query(c, &g.fns.header);
        NXLOG_I(kTag, "swapchain calls asked of the %s: code %u, create %d destroy %d images %d acquire %d present %d hdr %d count %d",
                c ? "context" : "global state", qr, g.fns.pOutCreateSwapchainFFXAPI != nullptr, g.fns.pOutDestroySwapchainFFXAPI != nullptr,
                g.fns.pOutGetSwapchainImagesKHR != nullptr, g.fns.pOutAcquireNextImageKHR != nullptr, g.fns.pOutQueuePresentKHR != nullptr,
                g.fns.pOutSetHdrMetadataEXT != nullptr, g.fns.pOutGetLastPresentCountFFXAPI != nullptr);
        if (qr == FFX_API_RETURN_OK && have_fns()) break;
    }
    if (!have_fns()) {
        NXLOG_E(kTag, "the frame generation DLL gave no swapchain calls: no frame generation");
        abandon(sc, alloc);
        return false;
    }
    *out = sc;
    return true;
}

// Destroys the frames' context, the swapchain's, then the swapchain (AMD's order: the swapchain context goes before its swapchain).
void destroy_live(VkDevice device, const VkAllocationCallbacks* alloc) {
    frame_destroy();
    const VkSwapchainKHR sc = g.live;
    g.live = VK_NULL_HANDLE;
    if (g.sc_ctx) {
        g.destroy_ctx(&g.sc_ctx, nullptr);
        g.sc_ctx = nullptr;
    }
    g.fns.pOutDestroySwapchainFFXAPI(device, sc, alloc, reinterpret_cast<void*>(sc));   // pContext: the swapchain being destroyed
    NXLOG_I(kTag, "frame generation swapchain destroyed");
}

// A swapchain made again (a resize, a present mode) is made from scratch: the in-place call hands the old handle, which is not a Vulkan
// swapchain, to vkCreateSwapchainKHR, and a layer on the way (RivaTuner's) crashes on it.
VKAPI_ATTR VkResult VKAPI_CALL fg_create(VkDevice device, const VkSwapchainCreateInfoKHR* ci_in, const VkAllocationCallbacks* alloc, VkSwapchainKHR* out) {
    VkSwapchainCreateInfoKHR ci = *ci_in;
    if (!g.native) {
        g.retired = VK_NULL_HANDLE;
        if (g.live) {
            const VkSwapchainKHR was = g.live;
            g.dev->wait_idle();
            destroy_live(device, alloc);
            if (ci_in->oldSwapchain == was)
                g.retired = was;
            else
                NXLOG_W(kTag, "a swapchain is made while AMD's %p lives and is not named as the old one: it was destroyed first",
                        reinterpret_cast<void*>(was));
        }
        if (make(&ci, alloc, out)) {
            if (g.retired && *out == g.retired)
                NXLOG_I(kTag, "the new frame generation swapchain has the old one's handle %p: the renderer's destroy of the old one is skipped",
                        reinterpret_cast<void*>(*out));
            g.live = *out;
            g.extent = ci.imageExtent;
            g.format = ci.imageFormat;
            g.color_space = ci.imageColorSpace;
            NXLOG_I(kTag, "frame generation swapchain in use (%ux%u)", ci.imageExtent.width, ci.imageExtent.height);
            return VK_SUCCESS;
        }
        g.native = true;
        NXLOG_W(kTag, "falling back to a Vulkan swapchain: the game runs without frame generation this session");
    }
    if (ci.oldSwapchain && ci.oldSwapchain == g.live) ci.oldSwapchain = VK_NULL_HANDLE;   // never AMD's handle to Vulkan
    const VkResult r = vkCreateSwapchainKHR(device, &ci, alloc, out);
    if (r != VK_SUCCESS) NXLOG_E(kTag, "the Vulkan swapchain after the fallback failed (%d)", static_cast<int>(r));
    return r;
}

VKAPI_ATTR void VKAPI_CALL fg_destroy(VkDevice device, VkSwapchainKHR sc, const VkAllocationCallbacks* alloc) {
    if (!sc) return;
    if (g.retired && sc == g.retired) {   // the old swapchain of the last fg_create, destroyed there (its handle may equal the live one's)
        g.retired = VK_NULL_HANDLE;
        NXLOG_I(kTag, "the old swapchain %p was destroyed when the new one was made: nothing to do", reinterpret_cast<void*>(sc));
        return;
    }
    if (sc == g.live) {
        if (g.native) NXLOG_W(kTag, "AMD's swapchain outlived the fallback: destroyed now");
        destroy_live(device, alloc);
        return;
    }
    // AMD's swapchains are destroyed in fg_create when one is made again: the renderer's later destroy of the old handle has nothing to do.
    if (!g.native) return;
    vkDestroySwapchainKHR(device, sc, alloc);
}

// The first calls of each kind are logged before they run: a crash inside the DLL then shows which call it was.
void trace_first(const char* what) {
    static std::atomic<int> n{0};
    if (n.fetch_add(1) < 12) NXLOG_I(kTag, "call: %s", what);
}

bool amd(VkSwapchainKHR sc) { return sc && sc == g.live && !g.native; }

VKAPI_ATTR VkResult VKAPI_CALL fg_images(VkDevice d, VkSwapchainKHR sc, uint32_t* n, VkImage* imgs) {
    if (!amd(sc)) return vkGetSwapchainImagesKHR(d, sc, n, imgs);
    trace_first(imgs ? "get images" : "count images");
    return g.fns.pOutGetSwapchainImagesKHR(d, sc, n, imgs);
}
VKAPI_ATTR VkResult VKAPI_CALL fg_acquire(VkDevice d, VkSwapchainKHR sc, uint64_t timeout, VkSemaphore s, VkFence f, uint32_t* idx) {
    if (!amd(sc)) return vkAcquireNextImageKHR(d, sc, timeout, s, f, idx);
    trace_first("acquire");
    return g.fns.pOutAcquireNextImageKHR(d, sc, timeout, s, f, idx);
}
VKAPI_ATTR VkResult VKAPI_CALL fg_present(VkQueue q, const VkPresentInfoKHR* pi) {
    if (!pi || pi->swapchainCount != 1 || !amd(pi->pSwapchains[0])) return vkQueuePresentKHR(q, pi);
    trace_first("present");
    return g.fns.pOutQueuePresentKHR(q, pi);
}
VKAPI_ATTR void VKAPI_CALL fg_hdr_metadata(VkDevice d, uint32_t n, const VkSwapchainKHR* scs, const VkHdrMetadataEXT* md) {
    if (n != 1 || !amd(scs[0])) return vkSetHdrMetadataEXT(d, n, scs, md);
    if (g.fns.pOutSetHdrMetadataEXT) g.fns.pOutSetHdrMetadataEXT(d, n, scs, md);
}

}  // namespace

bool wanted() {
    static const bool w = [] {
        const UpscaleSettings& u = settings().upscale;
        const FrameGenKind kind = frame_generation_kind(u);
        if (kind != FrameGenKind::Fsr3) {
            if (u.frame_generation > 0)
                NXLOG_I(kTag, "frame generation is on; the upscaler is not FSR 3 or SGSR 2, so FSR 3 frame generation stays off%s",
                        kind == FrameGenKind::Dlss ? " (DLSS Frame Generation serves DLSS and DLAA)" : "");
            return false;
        }
        if (u.frame_generation > 1) NXLOG_I(kTag, "3x asked for: FSR 3 generates one frame per rendered frame, so it runs as 2x");
        const std::wstring loader = ffx_find_dll();
        const bool dll = !loader.empty() && ffx_effect_dll_exists(loader, kFrameGenDll);
        if (!dll) {
            NXLOG_W(kTag, "frame generation is on but %s: put amd_fidelityfx_framegeneration_vk.dll (AMD FSR SDK v2.4.0, signedbin) in the game's "
                          "upscalers\\fsr3 folder next to amd_fidelityfx_loader_vk.dll and restart",
                    loader.empty() ? "no FidelityFX loader was found" : "the frame generation DLL is missing");
            return false;
        }
        NXLOG_I(kTag, "FSR 3 frame generation wanted: loader %s", ffx_path_utf8(loader).c_str());
        return true;
    }();
    return w;
}

const gfx::SwapchainFns* swapchain(gfx::Device& dev) {
    if (!wanted()) return nullptr;
    if (!dev.framegen_queues().ok) {
        NXLOG_W(kTag, "the GPU does not have the queues frame generation needs: it stays off");
        return nullptr;
    }
    g.dev = &dev;
    if (!load_api()) {
        NXLOG_E(kTag, "the FidelityFX API could not be loaded: frame generation stays off");
        return nullptr;
    }
    log_versions(FFX_API_CREATE_CONTEXT_DESC_TYPE_FGSWAPCHAIN_VK, "frame generation swapchain");
    log_versions(FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION, "frame generation");
    g.table.create = fg_create;
    g.table.destroy = fg_destroy;
    g.table.images = fg_images;
    g.table.acquire = fg_acquire;
    g.table.present = fg_present;
    g.table.hdr_metadata = fg_hdr_metadata;
    g.table.replaced = true;
    return &g.table;
}

bool ready() { return g.live && !g.native && !g.failed.load(std::memory_order_relaxed); }
int multiplier() { return ready() ? 2 : 1; }
void gameplay(bool active) { g.gameplay.store(active, std::memory_order_relaxed); }

bool present_count(uint64_t* count) {
    if (!ready() || !g.fns.pOutGetLastPresentCountFFXAPI) return false;
    *count = g.fns.pOutGetLastPresentCountFFXAPI(g.live);
    return true;
}

void lock_held(bool held) { t_queue_locked = held; }

}  // namespace nxrt::extras::fsrfg

#else   // no FSR 3 frame generation in this build (not Windows, or NXRT_UPSCALER_FSR3 off)

namespace nxrt::extras::fsrfg {
bool wanted() { return false; }
const gfx::SwapchainFns* swapchain(gfx::Device&) { return nullptr; }
bool ready() { return false; }
int multiplier() { return 1; }
void gameplay(bool) {}
void prepare(VkCommandBuffer, const TemporalFrame&) {}
bool needs_capture() { return false; }
void capture(gfx::Device&, VkCommandBuffer, VkImage, VkFormat, VkExtent3D) {}
void present_inputs(gfx::Device&, VkCommandBuffer, VkImage, VkFormat, VkExtent2D, const OutputParams&, bool) {}
uint64_t take_ticket() { return 0; }
void before_present(uint64_t) {}
void after_present() {}
bool present_count(uint64_t*) { return false; }
}  // namespace nxrt::extras::fsrfg

#endif
