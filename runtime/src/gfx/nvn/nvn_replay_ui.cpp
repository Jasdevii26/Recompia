// SPDX-License-Identifier: GPL-3.0-or-later
// The game's 2D left out of the picture while code asks for it (nxrt/ui_layer.h, #572): the textures the game presents, and the draw rule.
// Render thread only (the replay and the present both run there).
#include "nvn_replay_internal.h"
#include "nxrt/ui_layer.h"
#include "extras/dlssg.h"
#include "extras/framegen_ffx.h"

#include <algorithm>
#include <string>
#include <vector>

namespace nxrt::nvn::be::gpu {

namespace {
// The last textures presented. The game presents its window textures in turn (two or three), so these are exactly those within a few
// frames. Held by reference so a slot never names a texture object that was freed and made again at the same address.
struct Presented {
    static constexpr size_t kSlots = 4;
    Ref<Texture> tex[kSlots];
    size_t next = 0;
};
Presented g_presented;
}  // namespace

void replay_note_presented(Texture* t) {
    if (!t) return;
    for (const Ref<Texture>& r : g_presented.tex)
        if (r.get() == t) return;
    g_presented.tex[g_presented.next++ % Presented::kSlots] = Ref<Texture>::share(t);
}

namespace replay {

// This draw's colour target 0 is one of the textures the game presents.
static bool into_presented() {
    if (S.ncolor == 0 || !S.color_tex[0]) return false;
    Texture* target = S.color_tex[0].get();
    for (const Ref<Texture>& r : g_presented.tex)
        if (shares_image(target, r.get())) return true;
    return false;
}

// The frame-generation backends' picture before the HUD (extras/hudless.h): DLSS Frame Generation or FSR 3 frame generation, whichever runs.
// Each distinct draw is logged once (at most 16 of each kind), so a tester log shows which draw the copy was taken before and whether a
// blended draw without vertex inputs (a HUD element drawn from a buffer, which the rule above does not count as 2D) reached the
// presented picture first: such a draw is then in the HUD-less copy, and frame generation moves it with the scene.
void log_capture_draw(bool taken, const ShaderInfo* vs) {
    static std::vector<std::string> seen;
    static int counts[2] = {};
    const ShaderInfo* fs = S.stage[kFragment];
    std::string key = std::string(taken ? "t " : "m ") + (vs ? vs->hash : "-") + " " + (fs ? fs->hash : "-");
    if (counts[taken] >= 16 || std::find(seen.begin(), seen.end(), key) != seen.end()) return;
    seen.push_back(key);
    ++counts[taken];
    if (taken)
        NXLOG_I("nvn.replay", "frame generation: HUD-less copy taken before draw vs %s fs %s (%u colour targets, blend mask %#x)",
                vs ? vs->hash.c_str() : "-", fs ? fs->hash.c_str() : "-", S.ncolor, static_cast<unsigned>(S.color.blend_enable_mask));
    else
        NXLOG_I("nvn.replay", "frame generation: blended draw into the presented picture before the HUD-less copy, not counted as 2D (no vertex "
                "inputs): vs %s fs %s; it stays in the copy and is interpolated with the scene", vs ? vs->hash.c_str() : "-", fs ? fs->hash.c_str() : "-");
}

void capture_before_ui(const ShaderInfo* vs) {
    const bool dlss = extras::dlssg::needs_capture(), fsr = extras::fsrfg::needs_capture();
    if ((!dlss && !fsr) || g_xfb.active || !into_presented()) return;
    if (!vs || vs->refl.vertex_inputs().empty()) {
        if (S.color.blend_enable_mask & 1) log_capture_draw(false, vs);
        return;
    }
    log_capture_draw(true, vs);
    auto* t = S.color_tex[0].get();
    end_pass_full_barrier();
    const auto old = tex_layout(t);
    tex_transition(t, *F, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    if (dlss) extras::dlssg::capture(device(), F->cb, tex_image(t), tex_present_format(t), tex_image_extent(t));
    if (fsr) extras::fsrfg::capture(device(), F->cb, tex_image(t), tex_present_format(t), tex_image_extent(t));
    tex_transition(t, *F, old);
}

bool ui_skip_draw(const ShaderInfo* vs) {
    if (!ui_layer::hidden()) return false;
    if (!vs || vs->refl.vertex_inputs().empty() || g_xfb.active) return false;
    return into_presented();
}

bool g_drew_2d = false;

void note_first_2d() {
    if ((S.color.blend_enable_mask & 1) && into_presented()) g_drew_2d = true;
}

void ui_shutdown() { g_presented = Presented(); }

}  // namespace replay
}  // namespace nxrt::nvn::be::gpu
