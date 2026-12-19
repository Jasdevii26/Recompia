// SPDX-License-Identifier: GPL-3.0-or-later
// Settings and runtime state of the display extras (include/nxrt/extras.h).
#include "nxrt/extras.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <mutex>

#include "nxrt/config.h"
#include "nxrt/host_device.h"
#include "nxrt/log.h"
#include "nxrt/platform_facts.h"
#include "nxrt/text.h"
#include "extras/hdr_math.h"
#include "extras/temporal.h"
#include "extras/win_display.h"

namespace nxrt::extras {
namespace {

using text::lower;

std::mutex g_mu;
Settings g_settings;
bool g_settings_set = false;
std::atomic<int> g_upscale_mode{-1};          // -1: not read yet
std::atomic<float> g_upscale_sharp{0.8f};
std::atomic<int> g_aa_mode{0};
std::atomic<int> g_scene_scale{100};
std::atomic<float> g_scene_fx{1.0f}, g_scene_fy{1.0f};   // scene_fraction
std::atomic<int> g_upscale_quality{static_cast<int>(UpscaleQuality::Quality)};
std::atomic<float> g_pic_contrast{1.0f}, g_pic_saturation{1.0f}, g_pic_black{0.0f}, g_pic_gamma{1.0f}, g_pic_brightness{1.0f};
std::atomic<bool> g_pic_active{false};

// The state is a handful of floats read by the render thread, the guest threads (hooks) and the UI. A seqlock keeps readers lock-free
// and consistent without a mutex on the hot path.
std::atomic<uint32_t> g_seq{0};
HdrState g_state;

// The modes this build has (upscale_mode_enabled), and on a low-memory phone no SGSR 2: there it showed its first frame and then fell
// back to no upscaling every frame, a known fault not yet found; the game layer turns SGSR on in its place (pkp_render_size.cpp).
UpscaleMode upscale_mode_here(UpscaleMode m) {
    m = upscale_mode_enabled(m);
    if (m != UpscaleMode::Sgsr2 || !low_memory_phone()) return m;
    static std::atomic<bool> told{false};
    if (!told.exchange(true)) NXLOG_I("extras", "upscale: SGSR 2 is not offered on the low-memory phone profile, so it runs as Off here (SGSR in its place)");
    return UpscaleMode::Off;
}

}  // namespace

bool low_memory_phone() { return host_is_phone() && config_get_int("gfx", "present_scale", 100) < 100; }

bool small_targets() {
    static const bool on = low_memory_phone() && config_get_bool("gfx", "small_targets", true);
    return on;
}

const char* output_kind_name(OutputKind k) {
    switch (k) {
        case OutputKind::Sdr8: return "sdr8";
        case OutputKind::Hdr10: return "hdr10";
        case OutputKind::ScRgb: return "scrgb";
    }
    return "?";
}

Settings settings_from_config() {
    Settings s;
    const std::string hm = lower(config_get_str("hdr", "mode", "auto"));
    s.hdr.mode = hm == "off" || hm == "0" || hm == "false" ? HdrMode::Off : hm == "on" || hm == "1" || hm == "true" ? HdrMode::On : hm == "native" ? HdrMode::Native : HdrMode::Auto;
    const std::string hf = lower(config_get_str("hdr", "format", "auto"));
    s.hdr.format = hf == "hdr10" ? HdrFormat::Hdr10 : hf == "scrgb" ? HdrFormat::ScRgb : HdrFormat::Auto;
    s.hdr.peak_nits = std::clamp(config_get_double("hdr", "peak_nits", 0.0), 0.0, 10000.0);
    if (s.hdr.peak_nits != 0 && s.hdr.peak_nits < 200) s.hdr.peak_nits = 200;
    s.hdr.paper_white_nits = std::clamp(config_get_double("hdr", "paper_white_nits", 0.0), 0.0, 500.0);
    if (s.hdr.paper_white_nits != 0 && s.hdr.paper_white_nits < 80) s.hdr.paper_white_nits = 80;
    s.hdr.highlight_boost = std::clamp(config_get_double("hdr", "highlight_boost", 1.0), 0.0, 2.0);

    const std::string um = lower(config_get_str("upscale", "mode", "off"));
    s.upscale.mode = um == "fsr1" || um == "spatial" ? UpscaleMode::Fsr1 : um == "fsr3" ? UpscaleMode::Fsr3 : um == "dlss" ? UpscaleMode::Dlss : um == "xess" ? UpscaleMode::Xess : um == "nis" ? UpscaleMode::Nis : um == "dlaa" ? UpscaleMode::Dlaa : um == "nearest" ? UpscaleMode::Nearest : um == "sgsr2" ? UpscaleMode::Sgsr2 : UpscaleMode::Off;
    s.upscale.mode = upscale_mode_here(s.upscale.mode);
    const std::string uq = lower(config_get_str("upscale", "quality", "quality"));
    s.upscale.quality = uq == "native" || uq == "nativeaa" || uq == "aa" ? UpscaleQuality::Native : uq == "balanced" ? UpscaleQuality::Balanced
                      : uq == "performance" ? UpscaleQuality::Performance : uq == "ultra_performance" || uq == "ultraperformance" ? UpscaleQuality::UltraPerformance
                      : uq == "custom" ? UpscaleQuality::Custom : UpscaleQuality::Quality;
    const std::string aa = lower(config_get_str("upscale", "aa", "off"));
    s.upscale.aa = aa == "smaa_low" ? AaMode::SmaaLow : aa == "smaa_medium" ? AaMode::SmaaMedium : aa == "smaa_high" ? AaMode::SmaaHigh : aa == "smaa_ultra" ? AaMode::SmaaUltra : AaMode::Off;
#if defined(__ANDROID__)
    constexpr double kSharpness = 1.0;   // phones: the small, dense screen takes the full sharpening
#else
    constexpr double kSharpness = 0.8;
#endif
    s.upscale.sharpness = std::clamp(config_get_double("upscale", "sharpness", kSharpness), 0.0, 1.0);
    s.upscale.scene_scale = static_cast<int>(std::clamp<int64_t>(config_get_int("upscale", "scene_scale", 100), 25, 100));
    s.upscale.fsr_dll = config_get_str("upscale", "fsr_dll", "");
    s.upscale.dlss_dll = config_get_str("upscale", "dlss_dll", "");

    const std::string lm = lower(config_get_str("latency", "mode", "off"));
    s.latency.mode = lm == "auto" ? LatencyMode::Auto : lm == "on" || lm == "1" || lm == "true" ? LatencyMode::On : lm == "boost" ? LatencyMode::Boost : LatencyMode::Off;
    s.latency.frames_ahead = static_cast<int>(std::clamp<int64_t>(config_get_int("latency", "frames_ahead", 1), -1, 3));
    s.latency.log_timings = config_get_bool("latency", "log_timings", false);

    // [picture]: a preset first, then any single key set next to it wins over the preset's value
    PictureSettings pic;
    picture_preset(lower(config_get_str("picture", "preset", "neutral")), &pic);
    pic.contrast = config_get_double("picture", "contrast", pic.contrast);
    pic.saturation = config_get_double("picture", "saturation", pic.saturation);
    pic.black = config_get_double("picture", "black", pic.black);
    pic.gamma = config_get_double("picture", "gamma", pic.gamma);
    pic.brightness = config_get_double("picture", "brightness", pic.brightness);
    s.picture = picture_clamped(pic);
    return s;
}

Settings settings() {
    std::lock_guard<std::mutex> lk(g_mu);
    if (!g_settings_set) {
        g_settings = settings_from_config();
        g_settings_set = true;
        g_upscale_mode.store(static_cast<int>(g_settings.upscale.mode));
        g_upscale_sharp.store(static_cast<float>(g_settings.upscale.sharpness));
        g_aa_mode.store(static_cast<int>(g_settings.upscale.aa));
        g_scene_scale.store(g_settings.upscale.scene_scale);
        g_upscale_quality.store(static_cast<int>(g_settings.upscale.quality));
        set_picture_live(g_settings.picture);
    }
    return g_settings;
}

void set_upscale_sharpness_live(float v) { g_upscale_sharp.store(std::clamp(v, 0.0f, 1.0f)); }
void set_scene_scale_live(int pct) { g_scene_scale.store(std::clamp(pct, 25, 100)); }

void set_settings(const Settings& in) {
    Settings s = in;
    s.upscale.mode = upscale_mode_here(s.upscale.mode);
    std::lock_guard<std::mutex> lk(g_mu);
    g_settings = s;
    g_settings_set = true;
    g_upscale_mode.store(static_cast<int>(s.upscale.mode));
    g_upscale_sharp.store(static_cast<float>(s.upscale.sharpness));
    g_aa_mode.store(static_cast<int>(s.upscale.aa));
    g_scene_scale.store(s.upscale.scene_scale);
    g_upscale_quality.store(static_cast<int>(s.upscale.quality));
    set_picture_live(s.picture);
}

PictureSettings picture_clamped(PictureSettings p) {
    p.contrast = std::clamp(p.contrast, 0.5, 1.5);
    p.saturation = std::clamp(p.saturation, 0.0, 2.0);
    p.black = std::clamp(p.black, -0.5, 0.25);
    p.gamma = std::clamp(p.gamma, 0.5, 2.0);
    p.brightness = std::clamp(p.brightness, 0.25, 1.0);
    return p;
}

void set_picture_live(const PictureSettings& in) {
    const PictureSettings p = picture_clamped(in);
    g_pic_contrast.store(static_cast<float>(p.contrast), std::memory_order_relaxed);
    g_pic_saturation.store(static_cast<float>(p.saturation), std::memory_order_relaxed);
    g_pic_black.store(static_cast<float>(p.black), std::memory_order_relaxed);
    g_pic_gamma.store(static_cast<float>(p.gamma), std::memory_order_relaxed);
    g_pic_brightness.store(static_cast<float>(p.brightness), std::memory_order_relaxed);
    g_pic_active.store(!p.neutral(), std::memory_order_release);
}

PictureLive picture_live() {
    upscale_mode();      // reads the settings once
    PictureLive l;
    l.active = g_pic_active.load(std::memory_order_acquire);
    if (!l.active) return l;
    l.contrast = g_pic_contrast.load(std::memory_order_relaxed);
    l.saturation = g_pic_saturation.load(std::memory_order_relaxed);
    l.black = g_pic_black.load(std::memory_order_relaxed);
    l.gamma = g_pic_gamma.load(std::memory_order_relaxed);
    l.brightness = g_pic_brightness.load(std::memory_order_relaxed);
    return l;
}

UpscaleMode upscale_mode() {
    int m = g_upscale_mode.load(std::memory_order_relaxed);
    if (m < 0) {
        settings();
        m = g_upscale_mode.load(std::memory_order_relaxed);
    }
    return static_cast<UpscaleMode>(m);
}

bool upscale_mode_available(UpscaleMode m) {
    switch (upscale_mode_enabled(m)) {
        case UpscaleMode::Off:
        case UpscaleMode::Fsr1:
        case UpscaleMode::Nearest: return true;
        case UpscaleMode::Fsr3: return temporal_ffx_available();
        case UpscaleMode::Dlss:
        case UpscaleMode::Dlaa: return temporal_dlss_available();
        case UpscaleMode::Sgsr2: return temporal_camera_block() != nullptr;   // plain Vulkan compute; needs the game's camera block
        default: return false;
    }
}

float upscale_sharpness() { return g_upscale_sharp.load(std::memory_order_relaxed); }

AaMode aa_mode() {
    upscale_mode();      // reads the settings once
    return static_cast<AaMode>(g_aa_mode.load(std::memory_order_relaxed));
}

int upscale_scene_scale() {
    upscale_mode();      // reads the settings once
    if (upscale_mode() == UpscaleMode::Dlaa) return 100;
    if (upscale_temporal() && upscale_mode() != UpscaleMode::Sgsr2) {   // SGSR 2 renders at the player's scene size (the phones' Resolution row)
        const int pct = quality_percent(upscale_quality());
        if (pct > 0) return pct;
    }
    const int w = scene_scale_watch(), p = w > 0 ? w : g_scene_scale.load(std::memory_order_relaxed), a = scene_scale_auto();
    return a > 0 ? std::min(a, p) : p;
}

int upscale_scene_scale_player() { return g_scene_scale.load(std::memory_order_relaxed); }

void scene_fraction_set(float fx, float fy) {
    g_scene_fx.store(fx > 0.0f && fx < 1.0f ? fx : 1.0f, std::memory_order_relaxed);
    g_scene_fy.store(fy > 0.0f && fy < 1.0f ? fy : 1.0f, std::memory_order_relaxed);
}

void scene_fraction(float* fx, float* fy) {
    *fx = g_scene_fx.load(std::memory_order_relaxed);
    *fy = g_scene_fy.load(std::memory_order_relaxed);
}

UpscaleQuality upscale_quality() {
    upscale_mode();
    return static_cast<UpscaleQuality>(g_upscale_quality.load(std::memory_order_relaxed));
}

bool upscale_temporal() {
    const UpscaleMode m = upscale_mode();
    return m == UpscaleMode::Fsr3 || m == UpscaleMode::Dlss || m == UpscaleMode::Dlaa || m == UpscaleMode::Sgsr2;
}

FrameGenKind frame_generation_kind(const UpscaleSettings& u) {
    if (u.frame_generation <= 0) return FrameGenKind::None;
    const UpscaleMode m = upscale_mode_enabled(u.mode);
    if (m == UpscaleMode::Dlss || m == UpscaleMode::Dlaa) return FrameGenKind::Dlss;
    if (m == UpscaleMode::Fsr3 || m == UpscaleMode::Sgsr2) return FrameGenKind::Fsr3;
    return FrameGenKind::None;
}

int frame_generation_multiplier(const UpscaleSettings& u) {
    switch (frame_generation_kind(u)) {
        case FrameGenKind::Dlss: return 1 + u.frame_generation;
        case FrameGenKind::Fsr3: return 2;
        default: return 1;
    }
}

int quality_percent(UpscaleQuality q) {
    switch (q) {
        case UpscaleQuality::Native: return 100;
        case UpscaleQuality::Quality: return 67;            // 1 / 1.5
        case UpscaleQuality::Balanced: return 59;           // 1 / 1.7
        case UpscaleQuality::Performance: return 50;        // 1 / 2
        case UpscaleQuality::UltraPerformance: return 33;   // 1 / 3
        case UpscaleQuality::Custom: return -1;
    }
    return -1;
}

HdrState hdr_state() {
    for (;;) {
        const uint32_t a = g_seq.load(std::memory_order_acquire);
        if (a & 1u) continue;
        const HdrState copy = g_state;
        std::atomic_thread_fence(std::memory_order_acquire);
        if (g_seq.load(std::memory_order_relaxed) == a) return copy;
    }
}

void hdr_set_state(const HdrState& s) {
    std::lock_guard<std::mutex> lk(g_mu);   // one writer at a time
    const uint32_t a = g_seq.load(std::memory_order_relaxed);
    g_seq.store(a + 1, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    g_state = s;
    g_seq.store(a + 2, std::memory_order_release);
}

bool hdr_controls_available() {
    if constexpr (facts::kOnAndroid) {
        DisplayHdrInfo display{};
        return query_display_hdr(nullptr, &display) && display.hdr_enabled;
    }
    return true;
}

int hdr_reported_peak_nits() {
    if constexpr (facts::kOnAndroid) {
        DisplayHdrInfo display{};
        if (query_display_hdr(nullptr, &display)) return static_cast<int>(display.max_nits);
    }
    return 0;
}

int hdr_auto_peak_nits(float reported) {
    return static_cast<int>(std::min((reported >= 200.0f ? reported : 1000.0f) * 2.0f, static_cast<float>(hdr_peak_limit_nits())));
}

int hdr_peak_limit_nits() { return facts::kOnAndroid ? 4000 : 10000; }

void hdr_preview_levels(const HdrSettings& hdr) {
    HdrState hs = hdr_state();
    if (!hs.scene_hdr) return;
    const float old_paper = hs.paper_white_nits, old_peak = hs.peak_nits;
    hdr_resolve_levels(hdr, hs.display_hdr, hs.display_peak_nits, hs.display_sdr_white_nits, &hs.paper_white_nits, &hs.peak_nits,
                       hs.mode == HdrMode::Native ? hs.game_standard_nits : 0.0f);
    hs.peak_ratio = hs.output == OutputKind::Sdr8 ? 1.0f : peak_ratio(hs.peak_nits, hs.paper_white_nits, static_cast<float>(hdr.highlight_boost));
    if (hs.paper_white_nits != old_paper || hs.peak_nits != old_peak) ++hs.metadata_serial;
    hdr_set_state(hs);
}

void hdr_refresh_levels() { hdr_preview_levels(settings().hdr); }

bool hdr_mode_native() { return hdr_state().mode == HdrMode::Native; }

namespace {
std::mutex g_note_mu;
std::string g_native_logged;

const char* output_format_name(OutputKind k) {
    return k == OutputKind::Hdr10 ? "A2B10G10R10" : k == OutputKind::ScRgb ? "R16G16B16A16_SFLOAT" : "B8G8R8A8 (SDR)";
}
const char* output_space_name(OutputKind k) {
    return k == OutputKind::Hdr10 ? "HDR10_ST2084" : k == OutputKind::ScRgb ? "EXTENDED_SRGB_LINEAR" : "SRGB_NONLINEAR";
}

// After a declaration: levels, a metadata resend, and the one decision line (again only when what it says changes).
void after_note() {
    hdr_refresh_levels();
    if (!hdr_mode_native()) return;
    const HdrState hs = hdr_state();
    char line[512];
    std::snprintf(line, sizeof line,
                  "HDR native: game path on (vi layer luminance standard %.0f, extended %.0f nits; NVN window colour space %d, content max %.0f), "
                  "format %s, colour space %s, peak %.0f nits, paper white %.0f nits",
                  hs.game_standard_nits, hs.game_extended_nits, hs.game_color_space, hs.game_max_cll, output_format_name(hs.output),
                  output_space_name(hs.output), hs.peak_nits, hs.paper_white_nits);
    if (hs.game_standard_nits <= 0 || hs.game_extended_nits <= 0) return;   // both layer ranges arrive back to back: one line for the pair
    if (g_native_logged == line) return;
    g_native_logged = line;
    NXLOG_I("hdr", "%s", line);
}
}  // namespace

void hdr_note_layer_luminance(bool extended, unsigned min_nits, unsigned max_nits) {
    std::lock_guard<std::mutex> lk(g_note_mu);
    HdrState hs = hdr_state();
    float& slot = extended ? hs.game_extended_nits : hs.game_standard_nits;
    const float v = static_cast<float>(max_nits);
    (void)min_nits;
    if (slot == v) return;
    slot = v;
    hs.metadata_serial++;
    hdr_set_state(hs);
    after_note();
}

void hdr_note_window_hdr(int color_space, const float* display, const float* content) {
    std::lock_guard<std::mutex> lk(g_note_mu);
    HdrState hs = hdr_state();
    if (color_space >= 0) hs.game_color_space = color_space;
    if (display) hs.game_display_max_nits = display[8];
    if (content) {
        hs.game_max_cll = content[0];
        hs.game_max_fall = content[1];
    }
    hs.metadata_serial++;
    hdr_set_state(hs);
    NXLOG_I("hdr", "NVN window HDR from the game: colour space %d, display max %.0f nits, content max CLL %.0f / FALL %.0f nits", hs.game_color_space,
            hs.game_display_max_nits, hs.game_max_cll, hs.game_max_fall);
    after_note();
}

void hdr_resolve_levels(const HdrSettings& s, bool display_hdr, float display_peak_nits, float display_sdr_white_nits, float* paper, float* peak, float native_standard_nits) {
    float pw = static_cast<float>(s.paper_white_nits);
    if (pw <= 0) {
        const float white = native_standard_nits >= 80.0f ? native_standard_nits : display_hdr ? display_sdr_white_nits : 0.0f;
        pw = white >= 80.0f ? std::clamp(white, 80.0f, 500.0f) : 203.0f;
    }
    float pk = static_cast<float>(s.peak_nits);
    if (pk <= 0) pk = display_peak_nits >= 200.0f ? std::min(display_peak_nits, 10000.0f) : 1000.0f;
    if constexpr (facts::kOnAndroid) {
        if (display_hdr) {
            pk = s.peak_nits <= 0 ? static_cast<float>(hdr_auto_peak_nits(display_peak_nits))
                                  : std::min(pk, static_cast<float>(hdr_peak_limit_nits()));
            pw = std::min(pw, pk);
        }
    }
    pk = std::max(pk, pw);
    if (paper) *paper = pw;
    if (peak) *peak = pk;
}

}  // namespace nxrt::extras
