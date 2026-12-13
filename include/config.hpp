#pragma once

#include <reshade.hpp>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace su {

inline constexpr const char *kConfigSection = "SCREENSHOTS_UNCHAINED";

enum class ExportFormat : int {
    PngSdr8 = 0,
    PngSdr16 = 1,
    PngHdr16 = 2,
    ExrHdr16 = 3,
    JxlSdr8 = 4,
    JxlHdr = 5,
    JxlSdr16 = 6,
    JxlSdr12 = 7,
};

enum class SdrCopyFormat : int {
    Off = 0,
    Png = 1,
    Jxl = 2,
};

enum class SdrCopyDepth : int {
    Bits8 = 0,
    Bits16 = 1,
    Bits12 = 2,
};

enum class ExrCompression : int {
    Piz = 0,
    Zip = 1,
    Pxr24 = 2,
};

enum class JxlQuality : int {
    Lossless = 0, // d = 0
    Balanced = 1, // d = 0.25
    Compact = 2,  // d = 0.5
};

enum class ExrPrimaries : int {
    Rec709 = 0,
    Rec2020 = 1,
    AcesCg = 2,
};

enum class ViewfinderMode : int {
    Normal = 0,
    ElZone = 1,
    Zebra = 2,
    Gamut = 3,
};

enum class ToneCurve : int {
    Bt2390 = 0,
    AgX = 1,
    Neutral = 2,
};

enum class SwapchainUpgradeMode : int {
    Auto10Bit = 0,
    ForceFp16 = 1,
    Off = 2,
};

enum class CaptureAltMode : int {
    Off = 0,
    Any = 1,
    Left = 2,
    Right = 3,
};

enum class SourceColorKind {
    Srgb = 0,
    ScRgb = 1,
    Hdr10Pq = 2,
};

enum class OutputDirMode : int {
    Default = 0,
    CustomRelative = 1,
    CustomAbsolute = 2,
};

struct ReShadeKeyBinding {
    uint32_t vk = 0;
    bool ctrl = false;
    bool shift = false;
    bool alt = false;
};

struct DepthLinearizationParams {
    bool upside_down = false;
    bool reversed = true;
    bool mirrored = false;
    bool logarithmic = false;
    float multiplier = 1.0f;
    float far_plane = 1000.0f;
    float x_scale = 1.0f;
    float y_scale = 1.0f;
    float x_offset = 0.0f;
    float y_offset = 0.0f;
    float x_pixel_offset = 0.0f;
    float y_pixel_offset = 0.0f;
};

struct HotSettings {
    ExportFormat export_format = ExportFormat::PngHdr16;
    ExportFormat sdr_export_format = ExportFormat::PngSdr16;
    ExrCompression exr_compression = ExrCompression::Piz;
    JxlQuality jxl_quality = JxlQuality::Balanced;
    ExrPrimaries exr_primaries = ExrPrimaries::Rec2020;
    bool include_depth = false;
    SdrCopyFormat sdr_copy_format = SdrCopyFormat::Png;
    bool sdr_copy_auto = true;
    SdrCopyDepth sdr_copy_depth = SdrCopyDepth::Bits8;
    int capture_vk = 0x2C; // VK_SNAPSHOT
    bool capture_ctrl = false;
    bool capture_shift = false;
    CaptureAltMode capture_alt_mode = CaptureAltMode::Right;

    ViewfinderMode viewfinder_mode = ViewfinderMode::Normal;
    ToneCurve tone_curve = ToneCurve::Neutral;
    float exposure_ev = 0.0f;
    float paper_white_nits = 203.0f;

    SwapchainUpgradeMode swapchain_upgrade = SwapchainUpgradeMode::Auto10Bit;
    bool borderless_fullscreen = true;
    float reported_peak_nits = 1000.0f;
    float reported_min_nits = 0.005f;
    float reported_max_fall = 250.0f;
    bool early_load_opt_out = false;

    bool spoof_dxgi = true;
    bool spoof_nvapi = true;
    bool hide_nvapi = false;
    bool sync_reshade_screenshot = false;
    bool separate_window = false;
    bool debug_bypass_viewfinder = false;
};

struct Settings : HotSettings {
    std::string output_dir_utf8;
};

Settings default_settings();
HotSettings get_hot_settings();
Settings get_settings_snapshot();
void update_live_settings(const Settings &s);
void apply_settings(const Settings &s, reshade::api::effect_runtime *runtime = nullptr);
void load_settings(reshade::api::effect_runtime *runtime = nullptr);
void ensure_settings_loaded(reshade::api::effect_runtime *runtime = nullptr);
void reset_settings(reshade::api::effect_runtime *runtime = nullptr);

bool ensure_early_load_configured(const std::string &addon_filename, bool enable);
bool is_early_load_auto_configured();
bool is_addon_listed_in_early_load_array(const char *buf, size_t len, const std::string &addon_filename);
std::string pack_reshade_config_array(const std::vector<std::string> &items);
bool is_addon_listed_in_early_load_ini(const std::string &addon_filename);
std::string get_self_addon_filename();
bool parse_reshade_key_binding(const char *buf, size_t len, ReShadeKeyBinding &out);
bool read_reshade_screenshot_key(reshade::api::effect_runtime *rt, ReShadeKeyBinding &out);
bool read_reshade_overlay_key(reshade::api::effect_runtime *rt, ReShadeKeyBinding &out, bool &out_force_modifiers);
DepthLinearizationParams read_reshade_depth_params(reshade::api::effect_runtime *rt);

std::string normalize_output_dir_input(const std::string &raw);
OutputDirMode classify_output_dir_mode(const Settings &s);
std::filesystem::path get_process_exe_path();
std::filesystem::path resolve_output_dir(const Settings &s);

inline std::string path_to_utf8(const std::filesystem::path &p) {
    const std::u8string u8 = p.u8string();
    return std::string(reinterpret_cast<const char *>(u8.data()), u8.size());
}

bool is_forbidden_capture_vk(int vk) noexcept;

inline bool is_hdr_export_format(ExportFormat f) {
    return f == ExportFormat::PngHdr16 ||
           f == ExportFormat::JxlHdr ||
           f == ExportFormat::ExrHdr16;
}

inline bool is_sdr_export_format(ExportFormat f) {
    return !is_hdr_export_format(f);
}

inline bool is_high_bit_depth_format(reshade::api::format f) {
    return f == reshade::api::format::r10g10b10a2_unorm ||
           f == reshade::api::format::b10g10r10a2_unorm ||
           f == reshade::api::format::r16g16b16a16_float;
}

inline ExportFormat resolve_effective_export_format(
    const HotSettings &s,
    bool is_hdr_source,
    reshade::api::format back_format) {
    if (is_hdr_source) {
        return (s.export_format == ExportFormat::JxlSdr16)
            ? ExportFormat::JxlSdr12
            : s.export_format;
    }
    ExportFormat f = is_sdr_export_format(s.sdr_export_format)
        ? s.sdr_export_format
        : ExportFormat::PngSdr16;
    if (f == ExportFormat::JxlSdr16) {
        f = ExportFormat::JxlSdr12;
    }
    if (!is_high_bit_depth_format(back_format)) {
        if (f == ExportFormat::PngSdr16) {
            f = ExportFormat::PngSdr8;
        } else if (f == ExportFormat::JxlSdr12) {
            f = ExportFormat::JxlSdr8;
        }
    }
    return f;
}

inline SdrCopyDepth resolve_effective_sdr_copy_depth(
    const HotSettings &s,
    SdrCopyFormat effective_copy_format) {
    if (s.sdr_copy_depth == SdrCopyDepth::Bits8) {
        return SdrCopyDepth::Bits8;
    }
    return (effective_copy_format == SdrCopyFormat::Jxl)
        ? SdrCopyDepth::Bits12
        : SdrCopyDepth::Bits16;
}

inline SdrCopyFormat resolve_effective_sdr_copy_format(
    const HotSettings &s,
    bool is_hdr_source,
    bool native_hdr_display) {
    if (!is_hdr_source) {
        return SdrCopyFormat::Off;
    }
    if (s.sdr_copy_auto) {
        return native_hdr_display ? SdrCopyFormat::Off : SdrCopyFormat::Png;
    }
    return s.sdr_copy_format;
}

inline float compute_effective_reported_peak_nits(
    const HotSettings &s,
    bool native_hdr_display,
    float real_display_peak_nits) {
    if (native_hdr_display) {
        return (real_display_peak_nits >= 400.0f && real_display_peak_nits <= 10000.0f)
            ? std::round(real_display_peak_nits)
            : 1000.0f;
    }
    return std::isfinite(s.reported_peak_nits)
        ? std::clamp(s.reported_peak_nits, 400.0f, 10000.0f)
        : 1000.0f;
}

} // namespace su
