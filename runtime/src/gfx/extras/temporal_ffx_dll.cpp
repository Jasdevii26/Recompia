// SPDX-License-Identifier: GPL-3.0-or-later
// Windows: the FidelityFX API from the SDK's signed Vulkan DLLs, loaded at run time: the FSR SDK v2.4.0 pair
// amd_fidelityfx_loader_vk.dll + amd_fidelityfx_upscaler_vk.dll (MIT, signed), or the v1.1.4 amd_fidelityfx_vk.dll; [upscale] fsr_dll names
// one explicitly, otherwise upscalers\fsr3\ (the release package) or the executable's folder is searched.
#include <windows.h>

#include <string>

#include "extras/ffx_dll.h"
#include "extras/temporal_ffx_api.h"
#include "nxrt/extras.h"
#include "nxrt/log.h"

namespace nxrt::extras {
namespace {

constexpr const char* kTag = "fsr3";

}  // namespace

bool ffx_api_present() { return !ffx_find_dll().empty(); }

bool ffx_api_load(FfxApi* api) {
    const std::wstring path = ffx_find_dll();
    if (path.empty()) {
        NXLOG_W(kTag, "no FidelityFX DLL: put amd_fidelityfx_loader_vk.dll and amd_fidelityfx_upscaler_vk.dll (FSR SDK v2.4.0, signedbin) in "
                      "upscalers\\fsr3 next to the executable, or name one in [upscale] fsr_dll");
        return false;
    }
    const HMODULE mod = LoadLibraryW(path.c_str());
    if (!mod) {
        NXLOG_E(kTag, "LoadLibrary failed (error %lu)", GetLastError());
        return false;
    }
    api->create = reinterpret_cast<PfnFfxCreateContext>(GetProcAddress(mod, "ffxCreateContext"));
    api->destroy = reinterpret_cast<PfnFfxDestroyContext>(GetProcAddress(mod, "ffxDestroyContext"));
    api->query = reinterpret_cast<PfnFfxQuery>(GetProcAddress(mod, "ffxQuery"));
    api->dispatch = reinterpret_cast<PfnFfxDispatch>(GetProcAddress(mod, "ffxDispatch"));
    if (!api->create || !api->destroy || !api->query || !api->dispatch) {
        NXLOG_E(kTag, "the DLL does not export the FidelityFX API");
        return false;
    }
    NXLOG_I(kTag, "FidelityFX API loaded from %s", ffx_path_utf8(path).c_str());
    return true;
}

}  // namespace nxrt::extras
