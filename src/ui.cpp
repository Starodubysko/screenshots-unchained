#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>

#include <imgui.h>
#include <reshade.hpp>

#include "ui.hpp"
#include "capture.hpp"
#include "config.hpp"
#include "depth_capture.hpp"
#include "display_hooks.hpp"
#include "hotkey_input.hpp"
#include "su_version.h"
#include "swapchain_upgrade.hpp"
#include "viewfinder.hpp"

#include <algorithm>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>

namespace su {

namespace {

enum class UiContext : size_t {
    Tab = 0,
    Addons = 1,
};

struct UiInstanceState {
    std::string dir_buf;
    std::string dir_synced;
    bool dir_dirty = false;
    bool dir_was_active = false;
    std::string open_dir_error;
    std::string early_load_error;
    bool confirm_reset = false;
    std::chrono::steady_clock::time_point confirm_reset_time{};
    bool has_copied_diag = false;
    std::chrono::steady_clock::time_point copied_diag_time{};
};

int input_text_string_resize_cb(ImGuiInputTextCallbackData *data) {
    if (data->EventFlag == ImGuiInputTextFlags_CallbackResize) {
        auto *str = static_cast<std::string *>(data->UserData);
        str->resize(static_cast<size_t>(data->BufTextLen));
        data->Buf = str->data();
    }
    return 0;
}

struct UiFrameContext {
    UiContext ctx = UiContext::Tab;
    reshade::api::effect_runtime *runtime = nullptr;
    UiInstanceState *inst = nullptr;
    Settings s;
    ViewfinderTelemetry vf;
    HookTelemetry hk;
    CaptureTelemetry cap;
    SwapchainUpgradeState upg;
    reshade::api::device_api api = static_cast<reshade::api::device_api>(0);
    bool is_d3d11 = false;
    bool is_d3d12 = false;
    bool is_d3d11_or_12 = false;
    bool is_dxgi = false;
    bool is_hdr = false;
    bool is_high_bit = false;
    bool vf_active = false;
    SdrCopyFormat eff_sdr_copy = SdrCopyFormat::Off;
    bool sdr_output_enabled = false;
    bool uses_tonemap = false;
    const char *stage_tag = "Passthrough";
    float item_w = 0.0f;
    bool changed = false;
    bool live_changed = false;
    bool aborted_reset = false;
};

struct DepthProbeCache {
    reshade::api::effect_runtime *runtime = nullptr;
    DepthProbeInfo info{};
    std::chrono::steady_clock::time_point last_probe{};
    bool valid = false;
};

UiInstanceState g_ui[2];
ImGuiID g_listening_id = 0;
int g_listen_frame = 0;
bool g_listen_snap_was_down = false;
bool g_listen_ignore_snap_release = false;
ImGuiID g_win_key_blocked_id = 0;
ImGuiID g_reset_lock_id = 0;
int g_reset_lock_frame = 0;
bool g_sdr_last_high_bit = true;
DepthProbeCache g_depth_probe_cache;
bool g_overlay_open = false;
reshade::api::effect_runtime *g_overlay_runtime = nullptr;

void clear_hotkey_listen_state() {
    g_listening_id = 0;
    g_listen_snap_was_down = false;
    g_listen_ignore_snap_release = false;
    g_win_key_blocked_id = 0;
}

void reset_overlay_ui_state() {
    clear_hotkey_listen_state();
    g_reset_lock_id = 0;
    g_depth_probe_cache = DepthProbeCache{};
    for (auto &inst : g_ui) {
        inst.confirm_reset = false;
        inst.dir_was_active = false;
        inst.dir_buf[0] = '\0';
        inst.dir_synced.clear();
    }
    g_overlay_open = false;
    g_overlay_runtime = nullptr;
    on_overlay_closed_hotkeys();
}

DepthProbeInfo probe_depth_status_cached(reshade::api::effect_runtime *runtime) {
    constexpr auto kDepthProbeInterval = std::chrono::milliseconds(250);
    const auto now = std::chrono::steady_clock::now();
    if (g_depth_probe_cache.valid &&
        g_depth_probe_cache.runtime == runtime &&
        (now - g_depth_probe_cache.last_probe) < kDepthProbeInterval) {
        return g_depth_probe_cache.info;
    }
    const DepthProbeInfo info = probe_depth_status(runtime);
    if (info.status != DepthCaptureStatus::Off) {
        g_depth_probe_cache.runtime = runtime;
        g_depth_probe_cache.info = info;
        g_depth_probe_cache.last_probe = now;
        g_depth_probe_cache.valid = true;
    } else {
        g_depth_probe_cache.valid = false;
    }
    return info;
}

bool is_swapchain_upgrade_skipped(const SwapchainUpgradeState &upg) {
    return upg.skip_reason != SwapchainSkipReason::None &&
           upg.skip_reason != SwapchainSkipReason::NonD3D11 &&
           upg.skip_reason != SwapchainSkipReason::ModeOff &&
           upg.skip_reason != SwapchainSkipReason::Not8Bit;
}

bool is_overlay_open_for(reshade::api::effect_runtime *runtime) {
    return g_overlay_open && (g_overlay_runtime == nullptr || runtime == nullptr || g_overlay_runtime == runtime);
}

float ui_scale() {
    const float font_px = ImGui::GetFontSize();
    return (font_px > 1.0f) ? (font_px / 16.0f) : 1.0f;
}

float color_luma(const ImVec4 &c) {
    return 0.2126f * c.x + 0.7152f * c.y + 0.0722f * c.z;
}

bool is_light_theme() {
    return color_luma(ImGui::GetStyleColorVec4(ImGuiCol_WindowBg)) > 0.5f;
}

ImVec4 error_text_color() {
    return is_light_theme() ? ImVec4(0.76f, 0.14f, 0.14f, 1.0f) : ImVec4(0.95f, 0.42f, 0.42f, 1.0f);
}

ImVec4 warning_text_color() {
    return is_light_theme() ? ImVec4(0.68f, 0.38f, 0.04f, 1.0f) : ImVec4(0.96f, 0.74f, 0.28f, 1.0f);
}

ImVec4 blend_over_bg(const ImVec4 &fg, const ImVec4 &bg) {
    const float a = std::clamp(fg.w, 0.0f, 1.0f);
    return ImVec4(fg.x * a + bg.x * (1.0f - a), fg.y * a + bg.y * (1.0f - a), fg.z * a + bg.z * (1.0f - a), 1.0f);
}

ImVec4 contrast_text_for(const ImVec4 &surface) {
    const ImVec4 effective = blend_over_bg(surface, ImGui::GetStyleColorVec4(ImGuiCol_WindowBg));
    return (color_luma(effective) > 0.55f) ? ImVec4(0.08f, 0.09f, 0.11f, 1.0f) : ImVec4(0.97f, 0.98f, 0.99f, 1.0f);
}

void text_colored_wrapped(const ImVec4 &color, const char *text) {
    ImGui::PushStyleColor(ImGuiCol_Text, color);
    ImGui::TextWrapped("%s", text);
    ImGui::PopStyleColor();
}

void text_disabled_wrapped(const char *fmt, ...) {
    char buf[512];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    text_colored_wrapped(ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled), buf);
}

template <typename E, size_t N>
const char *enum_label(E value, const char *const (&names)[N]) noexcept {
    const auto idx = static_cast<size_t>(value);
    return (idx < N) ? names[idx] : "Unknown";
}

const char *format_label(reshade::api::format f) {
    using F = reshade::api::format;
    switch (f) {
    case F::r16g16b16a16_float:   return "RGBA16F";
    case F::r10g10b10a2_unorm:    return "RGB10A2";
    case F::b10g10r10a2_unorm:    return "BGR10A2";
    case F::r8g8b8a8_unorm:       return "RGBA8";
    case F::r8g8b8a8_unorm_srgb:  return "RGBA8 sRGB";
    case F::r8g8b8a8_typeless:    return "RGBA8 Typeless";
    case F::b8g8r8a8_unorm:       return "BGRA8";
    case F::b8g8r8a8_unorm_srgb:  return "BGRA8 sRGB";
    case F::b8g8r8a8_typeless:    return "BGRA8 Typeless";
    case F::r8g8b8x8_unorm:       return "RGBX8";
    case F::r8g8b8x8_unorm_srgb:  return "RGBX8 sRGB";
    case F::b8g8r8x8_unorm:       return "BGRX8";
    case F::b8g8r8x8_unorm_srgb:  return "BGRX8 sRGB";
    case F::unknown:              return "Unknown";
    default:                      return "Other";
    }
}

const char *cs_label(reshade::api::color_space cs) {
    using C = reshade::api::color_space;
    switch (cs) {
    case C::hdr10_pq:  return "HDR10";
    case C::hdr10_hlg: return "HLG";
    case C::scrgb:     return "scRGB";
    case C::srgb:      return "SDR";
    default:           return "Unknown";
    }
}

const char *api_label(reshade::api::device_api api) {
    using A = reshade::api::device_api;
    switch (api) {
    case A::d3d12:  return "D3D12";
    case A::d3d11:  return "D3D11";
    case A::d3d10:  return "D3D10";
    case A::d3d9:   return "D3D9";
    case A::opengl: return "OpenGL";
    case A::vulkan: return "Vulkan";
    default:        return "Unknown";
    }
}

const char *export_format_label(ExportFormat f) {
    static constexpr const char *kNames[] = {"PngSdr8", "PngSdr16", "PngHdr16", "ExrHdr16", "JxlSdr8", "JxlHdr", "JxlSdr12"};
    return enum_label(f, kNames);
}

const char *sdr_copy_format_label(SdrCopyFormat f) {
    static constexpr const char *kNames[] = {"Off", "PNG", "JXL"};
    return enum_label(f, kNames);
}

const char *sdr_copy_depth_label(SdrCopyDepth d) {
    static constexpr const char *kNames[] = {"8-bit", "16-bit", "12-bit"};
    return enum_label(d, kNames);
}

const char *jxl_quality_label(JxlQuality q) {
    static constexpr const char *kNames[] = {"Lossless", "Balanced", "Compact"};
    return enum_label(q, kNames);
}

const char *exr_compression_label(ExrCompression c) {
    static constexpr const char *kNames[] = {"PIZ", "ZIP", "PXR24"};
    return enum_label(c, kNames);
}

const char *exr_primaries_label(ExrPrimaries p) {
    static constexpr const char *kNames[] = {"Rec.709", "Rec.2020", "ACEScg"};
    return enum_label(p, kNames);
}

const char *viewfinder_mode_label(ViewfinderMode m) {
    static constexpr const char *kNames[] = {"Normal", "ELZone", "Zebra", "Gamut"};
    return enum_label(m, kNames);
}

const char *tone_curve_label(ToneCurve c) {
    static constexpr const char *kNames[] = {"Neutral", "BT.2446A", "AgX"};
    return enum_label(c, kNames);
}

const char *swapchain_upgrade_label(SwapchainUpgradeMode m) {
    static constexpr const char *kNames[] = {"Auto10Bit", "ForceFp16", "Off"};
    return enum_label(m, kNames);
}

const char *output_dir_mode_label(OutputDirMode m) {
    static constexpr const char *kNames[] = {"Default", "Custom-Relative", "Custom-Absolute"};
    return enum_label(m, kNames);
}

const char *depth_unavailable_message(DepthCaptureStatus status) noexcept {
    switch (status) {
    case DepthCaptureStatus::EffectsOff:
        return "Depth will not save: effects are off. Turn effects on or set [DEPTH] DepthCopyBeforeClears=1 in ReShade.ini";
    case DepthCaptureStatus::MsaaUnsupported:
        return "Depth will not save: MSAA depth unsupported. Turn off MSAA in-game.";
    case DepthCaptureStatus::NoDepthSrv:
        return "Depth will not save: no depth buffer found. Check Generic Depth in ReShade's Add-ons tab.";
    case DepthCaptureStatus::UnsupportedApi:
        return "Depth will not save: requires DirectX 11 or 12.";
    default:
        return "Depth will not save: depth buffer unavailable.";
    }
}

std::string format_fg_flags(uint32_t fg_flags, uint32_t hooked_vtables) {
    std::string out;
    auto append = [&](uint32_t bit, const char *name) {
        if ((fg_flags & bit) == 0u) {
            return;
        }
        if (!out.empty()) {
            out += ", ";
        }
        out += name;
    };
    append(kFgDlss, "DLSS-FG");
    append(kFgFsr3, "FSR3-FG");
    append(kFgXess, "XeSS-FG");
    append(kFgMfgUnlock, "MfgUnlock");
    if (out.empty()) {
        out = "None";
    }
    char suffix[48];
    std::snprintf(suffix, sizeof(suffix), " (%u vtable%s)",
                  hooked_vtables, hooked_vtables == 1u ? "" : "s");
    out += suffix;
    return out;
}

bool slider_dblclick_reset() {
    return ImGui::IsItemHovered() &&
           ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) &&
           !ImGui::GetIO().KeyCtrl;
}

bool slider_rclick_reset() {
    return ImGui::IsItemClicked(ImGuiMouseButton_Right);
}

bool begin_slider_reset_lock(const char *label) {
    const ImGuiID id = ImGui::GetID(label);
    const bool locked = (g_reset_lock_id != 0 && g_reset_lock_id == id);
    if (locked) {
        ImGui::PushStyleVar(ImGuiStyleVar_DisabledAlpha, 1.0f);
        ImGui::BeginDisabled(true);
    }
    return locked;
}

void finish_slider_reset_lock(
    bool locked,
    ImGuiID item_id,
    bool moved,
    bool deactivated,
    float &val,
    float default_val,
    bool &changed,
    bool &live_changed) {
    const bool lmb_down = ImGui::IsMouseDown(ImGuiMouseButton_Left);
    if (locked) {
        ImGui::EndDisabled();
        ImGui::PopStyleVar();
        val = default_val;
        g_reset_lock_frame = ImGui::GetFrameCount();
        if (!lmb_down) {
            g_reset_lock_id = 0;
        }
        return;
    }
    if (slider_rclick_reset()) {
        val = default_val;
        changed = true;
        return;
    }
    if (slider_dblclick_reset()) {
        g_reset_lock_id = item_id;
        g_reset_lock_frame = ImGui::GetFrameCount();
        val = default_val;
        changed = true;
        return;
    }
    if (moved) {
        live_changed = true;
    }
    if (deactivated) {
        changed = true;
    }
}

void format_ev_thirds(int thirds, char *buf, size_t buf_size) {
    if (thirds == 0) {
        std::snprintf(buf, buf_size, "0 EV");
        return;
    }
    const char sign = (thirds < 0) ? '-' : '+';
    const int abs_t = std::abs(thirds);
    const int whole = abs_t / 3;
    const int rem = abs_t % 3;
    if (rem == 0) {
        std::snprintf(buf, buf_size, "%c%d EV", sign, whole);
    } else if (whole == 0) {
        std::snprintf(buf, buf_size, "%c%d/3 EV", sign, rem);
    } else {
        std::snprintf(buf, buf_size, "%c%d %d/3 EV", sign, whole, rem);
    }
}

bool draw_ev_slider(const char *label, float &val, bool &out_deactivated) {
    int thirds = static_cast<int>(std::clamp(std::lround(val * 3.0f), -12L, 12L));
    char fmt_buf[32];
    format_ev_thirds(thirds, fmt_buf, sizeof(fmt_buf));
    const bool moved = ImGui::SliderInt(
        label, &thirds, -12, 12, fmt_buf,
        ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_NoInput);
    out_deactivated = ImGui::IsItemDeactivatedAfterEdit();
    if (!moved) {
        return false;
    }
    val = (thirds == 0) ? 0.0f : (static_cast<float>(thirds) / 3.0f);
    return true;
}

bool is_disallowed_hotkey_vk(int vk) {
    return is_forbidden_capture_vk(vk) ||
           vk == VK_CAPITAL || vk == VK_NUMLOCK || vk == VK_SCROLL || vk == VK_PAUSE;
}

struct HotkeyBinding {
    int *vk = nullptr;
    bool *ctrl = nullptr;
    bool *shift = nullptr;
    CaptureAltMode *alt_mode = nullptr;
    int reset_vk = 0;
    CaptureAltMode reset_alt_mode = CaptureAltMode::Off;
    bool allow_clear = false;
};

bool apply_hotkey_binding(const HotkeyBinding &t, int vk, bool ctrl, bool shift, CaptureAltMode alt) {
    const bool diff = (*t.vk != vk) || (*t.ctrl != ctrl) || (*t.shift != shift) || (*t.alt_mode != alt);
    *t.vk = vk;
    *t.ctrl = ctrl;
    *t.shift = shift;
    *t.alt_mode = alt;
    return diff;
}

bool is_win_modifier_down(const ModifierState &mods) {
    return mods.win || ImGui::IsKeyDown(ImGuiKey_LeftSuper) || ImGui::IsKeyDown(ImGuiKey_RightSuper);
}

bool draw_hotkey_button(
    const HotkeyBinding &target,
    reshade::api::effect_runtime *rt,
    float width,
    const char *widget_id) {
    bool changed = false;
    const int frame = ImGui::GetFrameCount();
    const ImGuiID id = ImGui::GetID(widget_id);
    if (g_listening_id == id && (frame > g_listen_frame + 1 || ImGui::GetIO().WantTextInput)) {
        clear_hotkey_listen_state();
        set_hotkey_listening(false);
    }
    const bool is_listening = (g_listening_id == id);

    std::string text;
    if (is_listening) {
        const ModifierState live_mods = sample_hotkey_modifiers(rt);
        const std::string live_prefix = !is_win_modifier_down(live_mods)
            ? format_hotkey_modifiers(live_mods.ctrl, live_mods.shift, live_mods.alt_mode)
            : std::string();
        text = live_prefix.empty()
            ? (target.allow_clear ? "Press a key (Del clears, Esc cancels)" : "Press a key or combo (Esc to cancel)")
            : (live_prefix + "...");
    } else {
        text = format_hotkey(*target.vk, *target.ctrl, *target.shift, *target.alt_mode);
    }
    const std::string btn = text + widget_id;

    ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(is_listening ? ImGuiCol_FrameBgActive : ImGuiCol_FrameBg));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImGui::GetStyleColorVec4(is_listening ? ImGuiCol_FrameBgActive : ImGuiCol_FrameBgHovered));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImGui::GetStyleColorVec4(ImGuiCol_FrameBgActive));
    bool just_started = false;
    if (ImGui::Button(btn.c_str(), ImVec2(width, 0.0f))) {
        if (is_listening) {
            clear_hotkey_listen_state();
            set_hotkey_listening(false);
        } else {
            g_listening_id = id;
            just_started = true;
            g_listen_snap_was_down = raw_async_key_down(VK_SNAPSHOT);
            g_listen_ignore_snap_release = g_listen_snap_was_down;
            g_win_key_blocked_id = 0;
            set_hotkey_listening(true, static_cast<uint32_t>(frame));
        }
    }
    ImGui::PopStyleColor(3);
    if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) {
        const bool had_change = apply_hotkey_binding(target, target.reset_vk, false, false, target.reset_alt_mode);
        if (g_listening_id == id) {
            clear_hotkey_listen_state();
            set_hotkey_listening(false);
        }
        if (had_change) {
            notify_hotkey_rebound(target.reset_vk == VK_SNAPSHOT && raw_async_key_down(VK_SNAPSHOT));
            invalidate_reshade_hotkey_cache();
        }
        return had_change;
    }
    if (g_listening_id == id) {
        g_listen_frame = frame;
        set_hotkey_listening(true, static_cast<uint32_t>(frame));
    }

    if (g_listening_id == id && !just_started && rt != nullptr) {
        // Windows omits key-down messages for Print Screen; poll its physical rising edge directly.
        const bool snap_down = raw_async_key_down(VK_SNAPSHOT);
        const bool snap_rising = snap_down && !g_listen_snap_was_down;
        g_listen_snap_was_down = snap_down;
        if (snap_rising) {
            g_listen_ignore_snap_release = false;
        }

        if (rt->is_key_pressed(VK_ESCAPE) || ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
            notify_hotkey_esc_canceled();
            clear_hotkey_listen_state();
            return false;
        }
        if (target.allow_clear &&
            (rt->is_key_pressed(VK_DELETE) || ImGui::IsKeyPressed(ImGuiKey_Delete, false) ||
             rt->is_key_pressed(VK_BACK) || ImGui::IsKeyPressed(ImGuiKey_Backspace, false))) {
            const bool had_change = apply_hotkey_binding(target, 0, false, false, CaptureAltMode::Off);
            notify_hotkey_rebound(false);
            invalidate_reshade_hotkey_cache();
            clear_hotkey_listen_state();
            return had_change;
        }

        int pressed_vk = 0;
        if ((snap_rising && is_runtime_window_foreground(rt)) ||
            rt->is_key_pressed(VK_SNAPSHOT) ||
            (!g_listen_ignore_snap_release && rt->is_key_released(VK_SNAPSHOT)) ||
            ImGui::IsKeyPressed(ImGuiKey_PrintScreen, false)) {
            pressed_vk = VK_SNAPSHOT;
        } else {
            if (!snap_down && g_listen_ignore_snap_release && rt->is_key_released(VK_SNAPSHOT)) {
                g_listen_ignore_snap_release = false;
            }
            for (int vk = 0x08; vk < 0xFF; ++vk) {
                if (!is_disallowed_hotkey_vk(vk) && rt->is_key_pressed(vk)) {
                    pressed_vk = vk;
                    break;
                }
            }
        }
        if (pressed_vk != 0) {
            const ModifierState mods = sample_hotkey_modifiers(rt);
            if (is_win_modifier_down(mods)) {
                g_win_key_blocked_id = id;
            } else {
                apply_hotkey_binding(target, pressed_vk, mods.ctrl, mods.shift, mods.alt_mode);
                notify_hotkey_rebound(pressed_vk == VK_SNAPSHOT);
                invalidate_reshade_hotkey_cache();
                clear_hotkey_listen_state();
                changed = true;
            }
        }
    }
    return changed;
}

bool draw_capture_cta(const char *id, float width) {
    const float h = ImGui::GetFrameHeight() * 1.35f;
    const ImVec4 btn_act = ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive);
    const ImVec4 btn_hov = ImGui::GetStyleColorVec4(ImGuiCol_ButtonHovered);
    const ImVec4 base(btn_act.x, btn_act.y, btn_act.z, 1.0f);
    const ImVec4 hov(
        base.x + (btn_hov.x - base.x) * 0.35f,
        base.y + (btn_hov.y - base.y) * 0.35f,
        base.z + (btn_hov.z - base.z) * 0.35f,
        1.0f);
    const ImVec4 pressed(base.x * 0.88f, base.y * 0.88f, base.z * 0.88f, 1.0f);
    const ImVec4 text = contrast_text_for(base);
    ImGui::PushStyleColor(ImGuiCol_Button, base);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, hov);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, pressed);
    ImGui::PushStyleColor(ImGuiCol_Text, text);
    const bool clicked = ImGui::Button(id, ImVec2(width, h));
    ImGui::PopStyleColor(4);
    return clicked;
}

void tooltip(const char *text, bool hovered = ImGui::IsItemHovered()) {
    if (hovered && ImGui::BeginTooltip()) {
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 44.0f);
        ImGui::TextUnformatted(text);
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
}

bool draw_segmented(
    const char *label,
    int &value,
    const char *const *items,
    int count,
    const char *id_prefix,
    bool *out_hovered = nullptr) {
    bool changed = false;
    bool hovered = false;
    const float total_w = ImGui::CalcItemWidth();
    float spacing = ImGui::GetStyle().ItemInnerSpacing.x;
    float pad_x = ImGui::GetStyle().FramePadding.x;

    float max_label_w = 0.0f;
    for (int i = 0; i < count; ++i) {
        max_label_w = std::max(max_label_w, ImGui::CalcTextSize(items[i]).x);
    }
    float btn_w = (total_w - spacing * static_cast<float>(count - 1)) / static_cast<float>(count);
    const bool tight = (btn_w < max_label_w + pad_x * 2.0f);
    if (tight) {
        spacing = std::min(spacing, 2.0f * ui_scale());
        btn_w = std::max(1.0f, (total_w - spacing * static_cast<float>(count - 1)) / static_cast<float>(count));
        pad_x = std::max(2.0f * ui_scale(), std::floor((btn_w - max_label_w) * 0.5f));
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(pad_x, ImGui::GetStyle().FramePadding.y));
    }

    const ImVec4 frame_bg = ImGui::GetStyleColorVec4(ImGuiCol_FrameBg);
    const ImVec4 frame_hov = ImGui::GetStyleColorVec4(ImGuiCol_FrameBgHovered);
    const ImVec4 frame_act = ImGui::GetStyleColorVec4(ImGuiCol_FrameBgActive);
    const ImVec4 text_base = ImGui::GetStyleColorVec4(ImGuiCol_Text);
    const ImVec4 unsel_text(text_base.x, text_base.y, text_base.z, text_base.w * 0.85f);

    const ImVec4 btn_raw = ImGui::GetStyleColorVec4(ImGuiCol_Button);
    const ImVec4 btn_hov_raw = ImGui::GetStyleColorVec4(ImGuiCol_ButtonHovered);
    const ImVec4 btn_act_raw = ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive);
    ImVec4 sel_base = btn_raw, sel_hov = btn_hov_raw, sel_act = btn_act_raw;
    const float btn_chroma = std::max(btn_raw.x, std::max(btn_raw.y, btn_raw.z)) -
                             std::min(btn_raw.x, std::min(btn_raw.y, btn_raw.z));
    if (is_light_theme() && btn_chroma > 0.20f) {
        auto lerp_opaque = [](const ImVec4 &a, const ImVec4 &b, float t) {
            return ImVec4(a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t, 1.0f);
        };
        sel_base = lerp_opaque(btn_raw, btn_act_raw, 0.55f);
        sel_hov = lerp_opaque(btn_raw, btn_act_raw, 0.75f);
        sel_act = ImVec4(btn_act_raw.x, btn_act_raw.y, btn_act_raw.z, 1.0f);
    } else {
        sel_base.w = std::max(sel_base.w, 0.85f);
        sel_hov.w = std::max(sel_hov.w, 0.90f);
        sel_act.w = std::max(sel_act.w, 0.95f);
    }
    const ImVec4 sel_text = contrast_text_for(sel_base);

    for (int i = 0; i < count; ++i) {
        if (i > 0) {
            ImGui::SameLine(0.0f, spacing);
        }
        const bool selected = (value == i);
        ImGui::PushStyleColor(ImGuiCol_Button, selected ? sel_base : frame_bg);
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, selected ? sel_hov : frame_hov);
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, selected ? sel_act : frame_act);
        ImGui::PushStyleColor(ImGuiCol_Text, selected ? sel_text : unsel_text);
        char btn_id[96];
        std::snprintf(btn_id, sizeof(btn_id), "%s##%s_%d", items[i], id_prefix, i);
        if (ImGui::Button(btn_id, ImVec2(btn_w, 0.0f)) && !selected) {
            value = i;
            changed = true;
        }
        hovered |= ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled);
        ImGui::PopStyleColor(4);
    }

    if (tight) {
        ImGui::PopStyleVar();
    }

    ImGui::SameLine(0.0f, ImGui::GetStyle().ItemInnerSpacing.x);
    ImGui::TextUnformatted(label);
    hovered |= ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled);
    if (out_hovered != nullptr) {
        *out_hovered = hovered;
    }
    return changed;
}

template <typename E, size_t N>
bool draw_enum_segmented(
    const char *label,
    E &val,
    const char *const (&items)[N],
    const char *id_prefix,
    const char *tip) {
    int idx = std::clamp(static_cast<int>(val), 0, static_cast<int>(N) - 1);
    bool hovered = false;
    const bool changed = draw_segmented(label, idx, items, static_cast<int>(N), id_prefix, &hovered);
    if (changed) {
        val = static_cast<E>(idx);
    }
    tooltip(tip, hovered);
    return changed;
}

bool draw_jxl_quality_selector(Settings &s) {
    static constexpr const char *kItems[] = {"Lossless", "Balanced", "Compact"};
    return draw_enum_segmented(
        "JXL Quality", s.jxl_quality, kItems, "su_jxlq",
        "Lossless saves exact pixels.\n"
        "Balanced (default) matches lossless by eye at a fraction of PNG size.\n"
        "Compact saves the smallest files.");
}

bool draw_exr_compression_selector(Settings &s) {
    static constexpr const char *kItems[] = {"PIZ", "ZIP", "PXR24"};
    return draw_enum_segmented(
        "Compression", s.exr_compression, kItems, "su_comp",
        "PIZ (default) is lossless and suits detailed or grainy scenes.\n"
        "ZIP is lossless and suits smooth gradients.\n"
        "PXR24 keeps RGB lossless and saves the smallest files with Depth Map.");
}

void draw_el_zone_legend() {
    struct Band { const char *label; float r, g, b; };
    static constexpr Band kBands[] = {
        {"<-6", 0.00f, 0.00f, 0.00f}, {"-6", 0.26f, 0.05f, 0.45f}, {"-5", 0.48f, 0.14f, 0.72f},
        {"-4",  0.05f, 0.22f, 0.75f}, {"-3", 0.05f, 0.65f, 0.90f}, {"-2", 0.08f, 0.50f, 0.18f},
        {"-1",  0.38f, 0.80f, 0.25f}, {"0",  0.46f, 0.46f, 0.46f}, {"+1", 0.96f, 0.94f, 0.35f},
        {"+2",  0.98f, 0.78f, 0.10f}, {"+3", 0.96f, 0.44f, 0.08f}, {"+4", 0.88f, 0.12f, 0.10f},
        {"+5",  0.85f, 0.15f, 0.65f}, {"+6", 0.98f, 0.58f, 0.82f}, {">+6", 1.00f, 1.00f, 1.00f},
    };
    const float sc = ui_scale();
    const float swatch_sz = std::round(10.0f * sc);
    text_disabled_wrapped("EL Zone (EV vs 18%% gray):");
    const float max_x = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
    for (int i = 0; i < IM_ARRAYSIZE(kBands); ++i) {
        const auto &b = kBands[i];
        const float item_w = swatch_sz + ImGui::CalcTextSize(b.label).x + 10.0f * sc;
        if (i > 0 && ImGui::GetItemRectMax().x + item_w < max_x) {
            ImGui::SameLine(0.0f, 6.0f * sc);
        }
        char swatch_id[32];
        std::snprintf(swatch_id, sizeof(swatch_id), "##su_elz_%d", i);
        ImGui::ColorButton(swatch_id, ImVec4(b.r, b.g, b.b, 1.0f), ImGuiColorEditFlags_NoTooltip, ImVec2(swatch_sz, swatch_sz));
        ImGui::SameLine(0.0f, 3.0f * sc);
        ImGui::TextUnformatted(b.label);
    }
}

void draw_banner(
    bool warning,
    const char *id_suffix,
    const char *text,
    const char *btn_label = nullptr,
    bool *out_clicked = nullptr) {
    if (out_clicked != nullptr) {
        *out_clicked = false;
    }
    const bool light = is_light_theme();
    const ImVec4 win_bg = ImGui::GetStyleColorVec4(ImGuiCol_WindowBg);
    const ImVec4 tint = warning
        ? (light ? ImVec4(0.86f, 0.56f, 0.10f, 1.0f) : ImVec4(0.85f, 0.58f, 0.16f, 1.0f))
        : (light ? ImVec4(0.18f, 0.48f, 0.82f, 1.0f) : ImVec4(0.28f, 0.58f, 0.88f, 1.0f));
    const float fill_a = light ? 0.16f : 0.36f;
    const ImVec4 bg(
        win_bg.x * (1.0f - fill_a) + tint.x * fill_a,
        win_bg.y * (1.0f - fill_a) + tint.y * fill_a,
        win_bg.z * (1.0f - fill_a) + tint.z * fill_a,
        0.95f);
    const ImVec4 border(tint.x, tint.y, tint.z, light ? 0.72f : 0.80f);

    ImGui::PushStyleColor(ImGuiCol_ChildBg, bg);
    ImGui::PushStyleColor(ImGuiCol_Border, border);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 3.0f * ui_scale());
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8.0f * ui_scale(), 5.0f * ui_scale()));
    char cid[64];
    std::snprintf(cid, sizeof(cid), "##su_bnr_%s", id_suffix);
    if (ImGui::BeginChild(cid, ImVec2(-FLT_MIN, 0.0f),
                          ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_Borders)) {
        if (btn_label != nullptr && out_clicked != nullptr) {
            const char *hash = std::strstr(btn_label, "##");
            const ImVec2 label_sz = (hash != nullptr)
                ? ImGui::CalcTextSize(btn_label, hash)
                : ImGui::CalcTextSize(btn_label);
            const float btn_w = label_sz.x + ImGui::GetStyle().FramePadding.x * 2.0f;
            char tid[64];
            std::snprintf(tid, sizeof(tid), "##su_btbl_%s", id_suffix);
            if (ImGui::BeginTable(tid, 2, ImGuiTableFlags_SizingStretchProp)) {
                ImGui::TableSetupColumn("Msg", ImGuiTableColumnFlags_WidthStretch, 1.0f);
                ImGui::TableSetupColumn("Act", ImGuiTableColumnFlags_WidthFixed, btn_w);
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextWrapped("%s", text);
                ImGui::TableNextColumn();
                if (ImGui::Button(btn_label, ImVec2(btn_w, 0.0f))) {
                    *out_clicked = true;
                }
                ImGui::EndTable();
            }
        } else {
            ImGui::TextWrapped("%s", text);
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(2);
    ImGui::Spacing();
}

std::string format_win32_error_utf8(int err_code) {
    if (err_code == 0) {
        return {};
    }
    wchar_t *msg_w = nullptr;
    const DWORD flags = FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS;
    const DWORD wlen = FormatMessageW(
        flags, nullptr, static_cast<DWORD>(err_code), 0,
        reinterpret_cast<LPWSTR>(&msg_w), 0, nullptr);
    std::string out;
    if (wlen > 0 && msg_w != nullptr) {
        DWORD trimmed = wlen;
        while (trimmed > 0 && (msg_w[trimmed - 1] == L'\r' || msg_w[trimmed - 1] == L'\n' || msg_w[trimmed - 1] == L' ')) {
            --trimmed;
        }
        if (trimmed > 0) {
            const int u8_len = WideCharToMultiByte(
                CP_UTF8, 0, msg_w, static_cast<int>(trimmed), nullptr, 0, nullptr, nullptr);
            if (u8_len > 0) {
                out.resize(static_cast<size_t>(u8_len));
                WideCharToMultiByte(
                    CP_UTF8, 0, msg_w, static_cast<int>(trimmed), out.data(), u8_len, nullptr, nullptr);
            }
        }
    }
    if (msg_w != nullptr) {
        LocalFree(msg_w);
    }
    if (out.empty()) {
        out = "error " + std::to_string(err_code);
    }
    return out;
}

bool open_output_folder(const Settings &s, std::string &out_err) {
    out_err.clear();
    std::filesystem::path dir = resolve_output_dir(s);
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) {
        out_err = "Could not create folder: " + format_win32_error_utf8(ec.value());
        return false;
    }
    ec.clear();
    if (!std::filesystem::is_directory(dir, ec) && dir.has_parent_path()) {
        dir = dir.parent_path();
    }
    ec.clear();
    if (!std::filesystem::is_directory(dir, ec)) {
        out_err = "Output folder not found or unreachable.";
        return false;
    }
    const INT_PTR res = reinterpret_cast<INT_PTR>(
        ShellExecuteW(nullptr, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL));
    if (res <= 32) {
        out_err = "Could not open output folder in File Explorer.";
        return false;
    }
    return true;
}

void append_line(std::string &out, const char *fmt, ...) {
    char line[512];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(line, sizeof(line), fmt, args);
    va_end(args);
    out += line;
    out += '\n';
}

std::string build_diagnostics_text(
    const UiFrameContext &fc,
    const std::string &hooks_str,
    const char *nvapi_str) {
    const Settings &s = fc.s;
    const ViewfinderTelemetry &vf = fc.vf;
    const HookTelemetry &hk = fc.hk;
    const CaptureTelemetry &cap = fc.cap;
    const SwapchainUpgradeState &upg = fc.upg;

    const double scratch_mb = static_cast<double>(vf.scratch_vram_bytes) / (1024.0 * 1024.0);
    const double staging_mb = static_cast<double>(cap.staging_vram_bytes) / (1024.0 * 1024.0);
    const float peak = (hk.real_display_peak_nits > 0.0f) ? hk.real_display_peak_nits : 0.0f;
    const std::string fg = format_fg_flags(hk.fg_flags, hk.hooked_vtable_count);

    std::string out;
    out.reserve(1536);
    append_line(out, "Screenshots Unchained v%s | ReShade %u.%u.%u (API v%d)",
                SU_VERSION_STR, hk.reshade_ver_major, hk.reshade_ver_minor, hk.reshade_ver_patch, RESHADE_API_VERSION);
    append_line(out, "OS: Windows %u.%u.%u.%u | GPUVendor: %s (0x%04X) | HybridOptimus: %s | Adapters: %u | Monitors: %u",
                hk.os_major, hk.os_minor, hk.os_build, hk.os_ubr,
                hk.gpu_vendor_label ? hk.gpu_vendor_label : "Unknown", hk.gpu_vendor_id,
                hk.hybrid_optimus ? "Yes" : "No", hk.adapter_count, hk.monitor_count);
    append_line(out, "API: %s | Res: %ux%u | BackBuffer: %s (raw=%s, samples=%u, usage=0x%X) | CS: %s (raw=%s) | Stage: %s",
                api_label(fc.api), vf.width, vf.height, format_label(vf.back_format), format_label(vf.back_raw_format),
                vf.back_samples, vf.back_usage, cs_label(vf.reshade_cs), cs_label(vf.swapchain_raw_cs), fc.stage_tag);
    append_line(out, "Swapchain: Buffers=%u SwapEffect=%u Flags=0x%X Samples=%u Windowed=%s | Devices: init=%u destroy=%u",
                hk.sc_buffer_count, hk.sc_swap_effect, hk.sc_flags, hk.sc_sample_count,
                hk.sc_windowed ? "Yes" : "No", hk.device_init_count, hk.device_destroy_count);
    append_line(out, "EarlyLoad: %s (OptOut=%s, AutoReg=%s) | NativeHDR: %s | Monitor: %.0f nits (%u-bit)",
                hk.loaded_from_dllmain ? "Active" : "Off", s.early_load_opt_out ? "Yes" : "No",
                is_early_load_auto_configured() ? "Yes" : "No", hk.native_hdr_display ? "Yes" : "No",
                peak, hk.real_display_bpc);
    append_line(out, "Signal: %s | WindowsOutput: %s | NVAPI: %s (Avail=%s)",
                hk.game_color_space == -1 ? cs_label(vf.reshade_cs) : dxgi_color_space_label(hk.game_color_space),
                fc.is_dxgi ? dxgi_color_space_label(hk.actual_dwm_label) : "N/A",
                nvapi_str, hk.nvapi_available ? "Yes" : "No");
    const char *fs_diag_label = hk.emulate_fullscreen_active
        ? (hk.emulate_fullscreen_passive ? "BorderlessPassive" : "BorderlessEmulation")
        : (hk.emulate_fullscreen_flip_guarded ? "Windowed(FlipGuard)" :
           (hk.emulate_fullscreen_loop_blocked ? "Native(LoopGuard)" : "Native"));
    append_line(out, "Hooks: %s (DcSet=%s) | FrameGen: %s | Fullscreen: %s | LastMhError: %d",
                hooks_str.c_str(), hk.dc_set_hooked ? "Yes" : "No", fg.c_str(), fs_diag_label, hk.last_mh_error);
    append_line(out, "Queries: DXGI=%u Optimus=%u DCv1=%u DCv2=%u DCSetBlocked=%u | SetCS: calls=%u fail=%u lastHR=0x%08X",
                hk.getdesc1_calls, hk.optimus_output_fallbacks, hk.dc_v1_calls, hk.dc_v2_calls, hk.dc_set_blocked,
                hk.set_cs_calls, hk.set_cs_failures, static_cast<uint32_t>(hk.last_set_cs_hr));
    append_line(out, "SwapUpgrade: Upgraded=%s (sRGB_RTV=%s, OrigFmt=%s, Skip=%s, Rewrites: RTV=%u SRV=%u, Resizes=%u) | Setting=%s",
                upg.upgraded ? "Yes" : "No", upg.srgb_rtv_seen ? "Yes" : "No", format_label(upg.original_format),
                swapchain_skip_reason_label(upg.skip_reason), upg.rtv_rewrites, upg.srv_rewrites, upg.resize_count,
                swapchain_upgrade_label(s.swapchain_upgrade));
    append_line(out, "Viewfinder: Shader=%s Exec=%s InitErr=%s BlueNoise=%s RTVs=%u Reinits=%u OverlayPatch=%d",
                viewfinder_shader_path_label(vf.active_shader_path), viewfinder_exec_path_label(vf.exec_hook_path),
                viewfinder_init_error_label(vf.gpu_init_error), vf.blue_noise_loaded ? "Yes" : "No",
                vf.cached_rtv_count, vf.gpu_reinit_count, vf.overlay_patch_mode);
    const char *preview_suffix = (hk.native_hdr_display && fc.is_hdr)
        ? ((vf.native_hdr_preview && vf.active) ? " Preview=On" : " Preview=Off")
        : "";
    append_line(out, "ToneMap: Mode=%s Curve=%s EV=%.2f White=%.0f Peak=%.0f Bypass=%s%s",
                viewfinder_mode_label(s.viewfinder_mode), tone_curve_label(s.tone_curve),
                s.exposure_ev, s.paper_white_nits, s.reported_peak_nits,
                s.debug_bypass_viewfinder ? "On" : "Off", preview_suffix);
    const ExportFormat eff_fmt = resolve_effective_export_format(s, fc.is_hdr, vf.back_format);
    append_line(out, "Format: HDR=%s SDR=%s Active=%s Copy=%s(auto=%s, depth=%s) JxlQ=%s Exr=%s/%s Depth=%s",
                export_format_label(s.export_format), export_format_label(s.sdr_export_format),
                export_format_label(eff_fmt), sdr_copy_format_label(s.sdr_copy_format),
                s.sdr_copy_auto ? "Yes" : "No",
                sdr_copy_depth_label(resolve_effective_sdr_copy_depth(s, fc.eff_sdr_copy)),
                jxl_quality_label(s.jxl_quality), exr_compression_label(s.exr_compression),
                exr_primaries_label(s.exr_primaries), s.include_depth ? "On" : "Off");
    append_line(out, "Config: OutputDirMode=%s | SyncReShadeKey=%s | VRAM: vf=%.1fMB staging=%.1fMB inFlight=%u queued=%u",
                output_dir_mode_label(classify_output_dir_mode(s)), s.sync_reshade_screenshot ? "On" : "Off",
                scratch_mb, staging_mb, cap.in_flight_slots, cap.queue_depth);
    char depth_z_buf[48];
    if (cap.last_wrote_depth_z || cap.last_depth_status == DepthCaptureStatus::Off) {
        std::snprintf(depth_z_buf, sizeof(depth_z_buf), "%s", cap.last_wrote_depth_z ? "Yes" : "Off");
    } else {
        std::snprintf(depth_z_buf, sizeof(depth_z_buf), "No(%s)", depth_capture_status_label(cap.last_depth_status));
    }
    append_line(out, "LastCapture: Outcome=%s Stage=%s OsErr=%u Res=%ux%u DxgiFmt=%u Msaa=%s Fence=%s Depth=%s Encode=%.1fms Bytes=%llu Totals(ok=%u fail=%u drop=%u)",
                capture_outcome_label(cap.last_outcome), capture_error_stage_label(cap.last_error_stage),
                cap.last_os_error, cap.last_width, cap.last_height, cap.last_dxgi_format,
                cap.last_used_msaa_resolve ? "Yes" : "No", cap.last_used_fence ? "Yes" : "No",
                depth_z_buf, cap.last_encode_ms, static_cast<unsigned long long>(cap.last_primary_bytes),
                cap.captures_ok, cap.captures_failed, cap.captures_dropped);
    return out;
}

void draw_status_and_banners(UiFrameContext &fc) {
    char ev_suffix[40] = {};
    if (fc.uses_tonemap && std::fabs(fc.s.exposure_ev) >= 0.01f) {
        char ev_buf[32];
        const int thirds = static_cast<int>(std::clamp(std::lround(fc.s.exposure_ev * 3.0f), -12L, 12L));
        format_ev_thirds(thirds, ev_buf, sizeof(ev_buf));
        std::snprintf(ev_suffix, sizeof(ev_suffix), "  |  %s", ev_buf);
    }
    ImGui::TextWrapped("%s  |  %ux%u  |  %s  |  %s%s",
                       cs_label(fc.vf.reshade_cs), fc.vf.width, fc.vf.height,
                       format_label(fc.vf.back_format), fc.stage_tag, ev_suffix);

    const std::string status = get_last_capture_status();
    const size_t queue_cnt = fc.cap.queue_depth;
    if (!status.empty()) {
        text_disabled_wrapped("%s", status.c_str());
    } else if (queue_cnt > 0) {
        text_disabled_wrapped("Encoding %zu screenshot%s...", queue_cnt, queue_cnt == 1 ? "" : "s");
    }

    if (fc.s.debug_bypass_viewfinder) {
        bool restore_vf = false;
        draw_banner(true, "bypass",
                    "Viewfinder bypass is on. Screen shows the raw signal.",
                    "Restore##su_dis_bypass", &restore_vf);
        if (restore_vf) {
            fc.s.debug_bypass_viewfinder = false;
            fc.changed = true;
        }
    }

    if (fc.api != static_cast<reshade::api::device_api>(0) && !fc.is_d3d11_or_12) {
        char api_msg[192];
        std::snprintf(api_msg, sizeof(api_msg),
                      "%s: HDR spoofing and 8-bit upgrade require DirectX 11 or 12. Screenshot capture works normally.",
                      api_label(fc.api));
        draw_banner(false, "api", api_msg);
    } else if (fc.is_d3d11_or_12 && !fc.hk.loaded_from_dllmain && !fc.is_hdr) {
        const bool upgrade_pending =
            fc.is_d3d11 &&
            fc.s.swapchain_upgrade != SwapchainUpgradeMode::Off &&
            !fc.vf.swapchain_upgraded &&
            !fc.is_high_bit &&
            !is_swapchain_upgrade_skipped(fc.upg);
        if (is_early_load_auto_configured()) {
            draw_banner(false, "early_ok",
                        upgrade_pending
                            ? "First-time setup saved to ReShade.ini. Restart the game if HDR stays locked in display settings or to activate 8-bit upgrade."
                            : "First-time setup saved to ReShade.ini. Restart the game if HDR stays locked in display settings.");
        } else if (!fc.s.early_load_opt_out) {
            bool enable_early = false;
            draw_banner(true, "early_off",
                        upgrade_pending
                            ? "Early startup hook is off in ReShade.ini. Enable it and restart if HDR stays locked or to activate 8-bit upgrade."
                            : "Early startup hook is off in ReShade.ini. Enable it and restart if HDR stays locked in display settings.",
                        "Enable##su_en_early", &enable_early);
            if (enable_early) {
                fc.inst->early_load_error.clear();
                const std::string self_name = get_self_addon_filename();
                ensure_early_load_configured(self_name, true);
                if (self_name.empty() || !is_early_load_auto_configured()) {
                    fc.inst->early_load_error = "Could not write to ReShade.ini. Check folder permissions or add " +
                        (self_name.empty() ? std::string("screenshots_unchained.addon64") : self_name) +
                        " to [ADDON] LoadFromDllMain.";
                }
            }
            if (!fc.inst->early_load_error.empty()) {
                text_colored_wrapped(error_text_color(), fc.inst->early_load_error.c_str());
            }
        }
    }
}

void draw_capture_section(UiFrameContext &fc) {
    if (draw_capture_cta("Capture##su_cap_btn", -FLT_MIN)) {
        request_capture();
    }
    ImGui::Spacing();

    fc.item_w = ImGui::CalcItemWidth();
    const ImGuiID cap_hk_id = ImGui::GetID("##su_hk");
    const HotkeyBinding cap_binding{
        &fc.s.capture_vk, &fc.s.capture_ctrl, &fc.s.capture_shift, &fc.s.capture_alt_mode,
        VK_SNAPSHOT, CaptureAltMode::Right, false};
    fc.changed |= draw_hotkey_button(cap_binding, fc.runtime, fc.item_w, "##su_hk");
    bool hk_hovered = ImGui::IsItemHovered();
    ImGui::SameLine();
    ImGui::TextUnformatted("Shortcut");
    hk_hovered |= ImGui::IsItemHovered();
    tooltip("Click, then press a key with optional Ctrl, Shift or Alt.\n"
            "Press Esc to cancel or right-click to reset.", hk_hovered);

    if (g_listening_id == cap_hk_id && g_win_key_blocked_id == cap_hk_id) {
        text_disabled_wrapped("Windows-key shortcuts are reserved by Windows. Press another key, Esc to cancel or right-click to reset.");
    }
    if (hotkey_conflicts_with_reshade_overlay(fc.runtime, fc.s)) {
        text_disabled_wrapped("Matches ReShade's Overlay key and also toggles the overlay.");
    }
    if (hotkey_matches_reshade_screenshot(fc.runtime, fc.s)) {
        text_disabled_wrapped("Matches ReShade's Screenshot key and saves both screenshots.");
    } else if (fc.s.capture_vk == VK_SNAPSHOT && !fc.s.capture_ctrl && !fc.s.capture_shift &&
               fc.s.capture_alt_mode == CaptureAltMode::Off) {
        text_disabled_wrapped("Print Screen alone may trigger Windows Snipping Tool.");
    }
}

void draw_format_section(UiFrameContext &fc) {
    Settings &s = fc.s;
    if (fc.is_hdr) {
        const bool jxl_hdr_10bit =
            ((fc.vf.back_format == reshade::api::format::r10g10b10a2_unorm ||
              fc.vf.back_format == reshade::api::format::b10g10r10a2_unorm) &&
             fc.vf.reshade_cs == reshade::api::color_space::hdr10_pq);
        const char *const export_items[] = {
            "PNG (16-bit HDR PQ)",
            jxl_hdr_10bit ? "JXL (10-bit HDR PQ)" : "JXL (16-bit HDR PQ)",
            "OpenEXR (16-bit HDR Linear)",
            "PNG (8-bit SDR)", "PNG (16-bit SDR)", "JXL (8-bit SDR)", "JXL (12-bit SDR)",
        };
        static constexpr ExportFormat kExportMap[] = {
            ExportFormat::PngHdr16, ExportFormat::JxlHdr, ExportFormat::ExrHdr16,
            ExportFormat::PngSdr8, ExportFormat::PngSdr16, ExportFormat::JxlSdr8, ExportFormat::JxlSdr12,
        };
        int fmt_idx = 0;
        for (int i = 0; i < IM_ARRAYSIZE(kExportMap); ++i) {
            if (kExportMap[i] == s.export_format) { fmt_idx = i; break; }
        }
        if (ImGui::Combo("Format", &fmt_idx, export_items, IM_ARRAYSIZE(export_items))) {
            s.export_format = kExportMap[fmt_idx];
            fc.changed = true;
        }
        tooltip("PNG (default) saves lossless HDR PQ or SDR with broad app support.\n"
                "JXL matches 16-bit PNG quality at a fraction of the file size.\n"
                "JXL uses 10-bit for HDR10, 16-bit for scRGB and 12-bit for SDR.\n"
                "OpenEXR saves linear FP16 HDR for external grading.");

        if (s.export_format == ExportFormat::ExrHdr16) {
            fc.changed |= draw_exr_compression_selector(s);
        }

        if (is_hdr_export_format(s.export_format)) {
            static constexpr const char *kSdrCopyItems[] = {"Off", "PNG", "JXL"};
            int sdr_idx = static_cast<int>(fc.eff_sdr_copy);
            bool sdr_hovered = false;
            if (draw_segmented("SDR Copy", sdr_idx, kSdrCopyItems, IM_ARRAYSIZE(kSdrCopyItems), "su_sdrcopy", &sdr_hovered)) {
                s.sdr_copy_format = static_cast<SdrCopyFormat>(sdr_idx);
                s.sdr_copy_auto = false;
                fc.changed = true;
            }
            tooltip(s.sdr_copy_auto
                ? "Saves a tone-mapped SDR file alongside each HDR capture.\n"
                  "Defaults to PNG on SDR displays and Off on HDR displays.\n"
                  "PNG has broad app support, while JXL saves smaller files."
                : "Saves a tone-mapped SDR file alongside each HDR capture.\n"
                  "PNG has broad app support, while JXL saves smaller files.", sdr_hovered);

            if (fc.eff_sdr_copy != SdrCopyFormat::Off) {
                const bool copy_jxl = (fc.eff_sdr_copy == SdrCopyFormat::Jxl);
                const char *const dep_items[2] = {"8-bit", copy_jxl ? "12-bit" : "16-bit"};
                int dep_idx = (resolve_effective_sdr_copy_depth(s, fc.eff_sdr_copy) == SdrCopyDepth::Bits8) ? 0 : 1;
                bool dep_hovered = false;
                if (draw_segmented("SDR Bit Depth", dep_idx, dep_items, 2, copy_jxl ? "su_sdrdep_jxl" : "su_sdrdep", &dep_hovered)) {
                    s.sdr_copy_depth = (dep_idx == 0) ? SdrCopyDepth::Bits8 : (copy_jxl ? SdrCopyDepth::Bits12 : SdrCopyDepth::Bits16);
                    fc.changed = true;
                }
                tooltip(copy_jxl
                    ? "8-bit (default) saves smaller files and applies blue-noise dithering.\n"
                      "12-bit keeps HDR-to-sRGB shadow precision, matching 16-bit PNG."
                    : "8-bit (default) saves smaller files and applies blue-noise dithering.\n"
                      "16-bit keeps tone-mapped precision, matching 12-bit JXL.\n"
                      "PNG uses 16-bit because it supports only 8-bit and 16-bit containers.", dep_hovered);
            }
        }

        const bool hdr_uses_jxl =
            (s.export_format == ExportFormat::JxlHdr ||
             s.export_format == ExportFormat::JxlSdr8 ||
             s.export_format == ExportFormat::JxlSdr12) ||
            (is_hdr_export_format(s.export_format) && fc.eff_sdr_copy == SdrCopyFormat::Jxl);
        if (hdr_uses_jxl) {
            fc.changed |= draw_jxl_quality_selector(s);
        }
    } else {
        const ExportFormat base_sdr = is_valid_sdr_export_format(s.sdr_export_format)
            ? s.sdr_export_format
            : ExportFormat::PngSdr16;
        bool sdr_is_exr = (base_sdr == ExportFormat::ExrHdr16);
        bool sdr_is_jxl = (base_sdr == ExportFormat::JxlSdr8 || base_sdr == ExportFormat::JxlSdr12);
        if (!sdr_is_exr) {
            g_sdr_last_high_bit = (base_sdr == ExportFormat::PngSdr16 || base_sdr == ExportFormat::JxlSdr12);
        }
        const bool sdr_is_high = g_sdr_last_high_bit;

        static constexpr const char *kSdrFmtItems[] = {"PNG", "JXL", "OpenEXR"};
        int fmt_sel = sdr_is_exr ? 2 : (sdr_is_jxl ? 1 : 0);
        bool fmt_hovered = false;
        if (draw_segmented("Format", fmt_sel, kSdrFmtItems, IM_ARRAYSIZE(kSdrFmtItems), "su_sdrfmt", &fmt_hovered)) {
            sdr_is_exr = (fmt_sel == 2);
            sdr_is_jxl = (fmt_sel == 1);
            s.sdr_export_format = sdr_is_exr
                ? ExportFormat::ExrHdr16
                : (sdr_is_jxl
                       ? (sdr_is_high ? ExportFormat::JxlSdr12 : ExportFormat::JxlSdr8)
                       : (sdr_is_high ? ExportFormat::PngSdr16 : ExportFormat::PngSdr8));
            fc.changed = true;
        }
        tooltip("PNG (default) saves lossless files with broad app support.\n"
                "JXL matches PNG quality at a fraction of the file size.\n"
                "OpenEXR saves linearized FP16 for compositing and grading, with embedded Z depth.", fmt_hovered);

        if (sdr_is_exr) {
            fc.changed |= draw_exr_compression_selector(s);
        } else {
            if (fc.is_high_bit) {
                const bool fp16_src = (fc.vf.back_format == reshade::api::format::r16g16b16a16_float);
                const bool jxl_12bit_sdr = fp16_src || (fc.vf.swapchain_upgraded && fc.vf.upgraded_srgb_rtv);
                const char *const items[2] = {"8-bit", sdr_is_jxl ? (jxl_12bit_sdr ? "12-bit" : "10-bit") : "16-bit"};
                const char *id_pfx = sdr_is_jxl ? (jxl_12bit_sdr ? "su_sdrbit_jxl" : "su_sdrbit10") : "su_sdrbit";
                int dep_sel = sdr_is_high ? 1 : 0;
                bool dep_hovered = false;
                if (draw_segmented("Bit Depth", dep_sel, items, 2, id_pfx, &dep_hovered)) {
                    s.sdr_export_format = sdr_is_jxl
                        ? ((dep_sel == 1) ? ExportFormat::JxlSdr12 : ExportFormat::JxlSdr8)
                        : ((dep_sel == 1) ? ExportFormat::PngSdr16 : ExportFormat::PngSdr8);
                    g_sdr_last_high_bit = (dep_sel == 1);
                    fc.changed = true;
                }
                const char *dep_tip = sdr_is_jxl
                    ? (jxl_12bit_sdr
                           ? "8-bit saves smaller files and applies blue-noise dithering.\n"
                             "12-bit (default) keeps swapchain precision, matching 16-bit PNG."
                           : "8-bit saves smaller files and applies blue-noise dithering.\n"
                             "10-bit (default) keeps exact 10-bit swapchain values in smaller files.")
                    : (jxl_12bit_sdr
                           ? "8-bit saves smaller files and applies blue-noise dithering.\n"
                             "16-bit (default) keeps swapchain precision, matching 12-bit JXL.\n"
                             "PNG uses 16-bit because it supports only 8-bit and 16-bit containers."
                           : "8-bit saves smaller files and applies blue-noise dithering.\n"
                             "16-bit (default) keeps exact 10-bit values, matching 10-bit JXL.\n"
                             "PNG uses 16-bit because it supports only 8-bit and 16-bit containers.");
                tooltip(dep_tip, dep_hovered);
            } else if (fc.vf.back_format != reshade::api::format::unknown) {
                static constexpr const char *kDepth8Only[] = {"8-bit"};
                int dep_sel = 0;
                bool dep_hovered = false;
                ImGui::BeginDisabled(true);
                draw_segmented("Bit Depth", dep_sel, kDepth8Only, 1, "su_sdrbit8", &dep_hovered);
                ImGui::EndDisabled();
                const bool upgrade_needs_restart =
                    fc.is_d3d11 &&
                    s.swapchain_upgrade != SwapchainUpgradeMode::Off &&
                    !is_swapchain_upgrade_skipped(fc.upg);
                tooltip(
                    upgrade_needs_restart
                        ? "The game outputs an 8-bit back buffer, so captures save at 8-bit.\n"
                          "Restart the game to activate 10-bit or FP16 swapchain upgrade."
                        : "The game outputs an 8-bit back buffer, so captures save at 8-bit.\n"
                          "Higher bit depths add no precision on 8-bit sources.",
                    dep_hovered);
            }

            if (sdr_is_jxl) {
                fc.changed |= draw_jxl_quality_selector(s);
            }
        }
    }

    const bool depth_api_ok = fc.is_d3d11_or_12;
    bool depth_ui = depth_api_ok && s.include_depth;
    ImGui::BeginDisabled(!depth_api_ok);
    if (ImGui::Checkbox("Depth Map", &depth_ui) && depth_api_ok) {
        s.include_depth = depth_ui;
        g_depth_probe_cache.valid = false;
        fc.changed = true;
    }
    ImGui::EndDisabled();
    tooltip(depth_api_ok
        ? "Saves linear depth from ReShade's Generic Depth add-on.\n"
          "Embeds float Z in OpenEXR or saves a 16-bit *_depth.png\n"
          "Raw game depth lacks antialiasing, so supersample for clean edges.\n"
          "Verify alignment with DisplayDepth.fx"
        : "Requires DirectX 11 or 12.",
        ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled));

    if (depth_ui && depth_api_ok) {
        const DepthProbeInfo probe = probe_depth_status_cached(fc.runtime);
        if (probe.status == DepthCaptureStatus::Ok) {
            ImGui::TextDisabled("Depth ready (%ux%u)", probe.width, probe.height);
        } else if (probe.status != DepthCaptureStatus::Off) {
            text_colored_wrapped(warning_text_color(), depth_unavailable_message(probe.status));
        }
    }
}

void draw_tonemap_section(UiFrameContext &fc) {
    const bool show_native_preview = fc.is_hdr && fc.hk.native_hdr_display && fc.is_d3d11_or_12;
    if (!show_native_preview && !fc.uses_tonemap) {
        return;
    }
    ImGui::Separator();

    if (show_native_preview) {
        const bool bypass_on = fc.s.debug_bypass_viewfinder;
        bool preview_ui = fc.s.native_hdr_preview;
        ImGui::BeginDisabled(bypass_on);
        if (ImGui::Checkbox("Live SDR Preview", &preview_ui) && !bypass_on) {
            fc.s.native_hdr_preview = preview_ui;
            fc.live_changed = true;
        }
        ImGui::EndDisabled();
        tooltip(bypass_on
            ? "Turn off Bypass Viewfinder under Advanced / Debug to use Live SDR Preview."
            : "Shows tone-mapped SDR output and Inspection overlays on your HDR display.\n"
              "Leaves HDR captures untouched and resets on next launch.",
            ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled));
    }

    if (!fc.uses_tonemap) {
        return;
    }

    static constexpr const char *kCurveItems[] = {"Neutral", "BT.2446A", "AgX"};
    fc.changed |= draw_enum_segmented(
        "Curve", fc.s.tone_curve, kCurveItems, "su_curve",
        "Tone-maps the SDR preview and SDR exports without altering HDR files.\n"
        "Neutral (default) stays closest to native SDR brightness with smooth highlight rolloff.\n"
        "BT.2446A deepens midtone contrast and keeps more highlight detail.\n"
        "AgX desaturates bright highlights toward white.");

    const bool ev_locked = begin_slider_reset_lock("Exposure");
    bool ev_deactivated = false;
    const bool ev_moved = draw_ev_slider("Exposure", fc.s.exposure_ev, ev_deactivated);
    const ImGuiID ev_id = ImGui::GetItemID();
    finish_slider_reset_lock(ev_locked, ev_id, ev_moved, ev_deactivated, fc.s.exposure_ev, 0.0f, fc.changed, fc.live_changed);
    tooltip("Adjusts brightness of the SDR preview and SDR exports in 1/3-stop steps.\n"
            "Leaves HDR captures untouched.\n"
            "Double-click or right-click to reset to 0 EV.",
            ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled));

    if (fc.vf_active) {
        static constexpr const char *kInspectionItems[] = {"Normal", "EL Zone", "Zebra", "Gamut"};
        fc.live_changed |= draw_enum_segmented(
            "Inspection", fc.s.viewfinder_mode, kInspectionItems, "su_insp",
            "Preview overlay that stays out of saved files and resets on next launch.\n"
            "Normal (default) shows the tone-mapped SDR preview.\n"
            "EL Zone maps exposure stops from 18% middle gray.\n"
            "Zebra marks highlights clipping at the SDR peak with red stripes.\n"
            "Gamut marks colors outside Rec.709 with magenta stripes.");

        if (fc.s.viewfinder_mode == ViewfinderMode::ElZone) {
            draw_el_zone_legend();
        } else if (fc.s.viewfinder_mode == ViewfinderMode::Gamut) {
            text_disabled_wrapped("Gamut: magenta stripes mark colors outside Rec.709 kept in HDR and soft-clipped in SDR.");
        } else if (fc.s.viewfinder_mode == ViewfinderMode::Zebra) {
            text_disabled_wrapped("Zebra: red stripes mark highlights clipping at the SDR peak (lower Exposure to recover).");
        }
    }
}

void draw_debug_section(UiFrameContext &fc) {
    Settings &s = fc.s;
    const ViewfinderTelemetry &vf = fc.vf;
    const HookTelemetry &hk = fc.hk;

    const double scratch_mb = static_cast<double>(vf.scratch_vram_bytes) / (1024.0 * 1024.0);
    const double staging_mb = static_cast<double>(fc.cap.staging_vram_bytes) / (1024.0 * 1024.0);
    const size_t queue_cnt = fc.cap.queue_depth;

    std::string hooks_str;
    auto add_hook = [&](bool on, const char *name) {
        if (!on) return;
        if (!hooks_str.empty()) hooks_str += ", ";
        hooks_str += name;
    };
    add_hook(hk.dxgi_output_hooked, "DXGI");
    add_hook(hk.display_config_hooked, "DisplayConfig");
    add_hook(hk.nvapi_hooked, "NVAPI");
    add_hook(hk.swapchain_cs_hooked, "SwapChain");
    add_hook(hk.swapchain_fs_hooked, "Fullscreen");
    add_hook(hk.swapchain_output_hooked, "Optimus");
    if (hooks_str.empty()) {
        hooks_str = "None";
    }

    char nvapi_buf[32] = {};
    const char *nvapi_str = nvapi_hdr_mode_label(hk.nvapi_hdr_mode, nvapi_buf, sizeof(nvapi_buf));

    char mon_buf[64];
    if (hk.real_display_peak_nits > 0.0f) {
        std::snprintf(mon_buf, sizeof(mon_buf), "%.0f nits (%u-bit)", hk.real_display_peak_nits, hk.real_display_bpc);
    } else {
        std::snprintf(mon_buf, sizeof(mon_buf), "Unknown");
    }

    const bool show_nvapi = hk.nvapi_available && (hk.gpu_vendor_id == 0u || hk.gpu_vendor_id == 0x10DEu);
    const bool dxgi_spoof_active = s.spoof_dxgi && (hk.dxgi_output_hooked || hk.display_config_hooked);
    const bool nvapi_spoof_active = show_nvapi && s.spoof_nvapi && !s.hide_nvapi && hk.nvapi_hooked;
    const char *display_str = hk.native_hdr_display
        ? (fc.is_hdr ? ((vf.native_hdr_preview && vf.active) ? "Native HDR (Preview=On)" : "Native HDR (Preview=Off)") : "Native HDR")
        : (fc.is_d3d11_or_12 ? ((dxgi_spoof_active || nvapi_spoof_active) ? "SDR (Spoofed HDR)" : "SDR (Spoofing Off)") : "SDR");

    const std::string fg_str = format_fg_flags(hk.fg_flags, hk.hooked_vtable_count);

    char queries_buf[96];
    if (hk.optimus_output_fallbacks > 0) {
        std::snprintf(queries_buf, sizeof(queries_buf), "%u DXGI, %u Optimus fallback", hk.getdesc1_calls, hk.optimus_output_fallbacks);
    } else {
        std::snprintf(queries_buf, sizeof(queries_buf), "%u DXGI", hk.getdesc1_calls);
    }

    char mem_buf[96];
    if (queue_cnt > 0) {
        std::snprintf(mem_buf, sizeof(mem_buf), "%.1f MB viewfinder, %.1f MB staging, %zu queued", scratch_mb, staging_mb, queue_cnt);
    } else {
        std::snprintf(mem_buf, sizeof(mem_buf), "%.1f MB viewfinder, %.1f MB staging", scratch_mb, staging_mb);
    }

    const float key_col_w = std::max({
        ImGui::CalcTextSize("Windows Output").x,
        ImGui::CalcTextSize("Display Queries").x,
        ImGui::CalcTextSize("8-bit Upgrade").x,
        ImGui::CalcTextSize("Monitor Peak").x,
        ImGui::CalcTextSize("Graphics API").x,
    }) + ImGui::GetStyle().CellPadding.x * 2.0f + 12.0f * ui_scale();

    if (ImGui::BeginTable("su_debug_tbl", 2, ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("Key", ImGuiTableColumnFlags_WidthFixed, key_col_w);
        ImGui::TableSetupColumn("Value", ImGuiTableColumnFlags_WidthStretch, 1.0f);
        auto row = [](const char *k, const char *v) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextDisabled("%s", k);
            ImGui::TableNextColumn();
            ImGui::TextWrapped("%s", v);
        };
        row("Version", SU_VERSION_STR);
        row("Graphics API", api_label(fc.api));
        row("Early Load", hk.loaded_from_dllmain ? "Active (DllMain)" : "Off");
        row("Display", display_str);
        row("Monitor Peak", mon_buf);
        row("Game Signal", hk.game_color_space == -1 ? cs_label(vf.reshade_cs) : dxgi_color_space_label(hk.game_color_space));
        if (fc.is_dxgi) {
            row("Windows Output", dxgi_color_space_label(hk.actual_dwm_label));
            row("Active Hooks", hooks_str.c_str());
            row("Frame Gen", fg_str.c_str());
            if (!fc.is_hdr) {
                char upg_buf[64] = {};
                const char *upg_str = nullptr;
                if (vf.swapchain_upgraded) {
                    if (vf.back_format == reshade::api::format::r16g16b16a16_float) {
                        upg_str = vf.upgraded_srgb_rtv ? "Active (FP16, sRGB RTV)" : "Active (FP16)";
                    } else {
                        upg_str = vf.upgraded_srgb_rtv ? "Active (10-bit, sRGB RTV)" : "Active (10-bit)";
                    }
                } else if (fc.is_d3d12) {
                    upg_str = "Not used on D3D12";
                } else if (fc.api == reshade::api::device_api::d3d10) {
                    upg_str = "Not used on D3D10";
                } else if (s.swapchain_upgrade == SwapchainUpgradeMode::Off) {
                    upg_str = "Off";
                } else if (fc.is_high_bit) {
                    upg_str = "Not needed (native high-bit)";
                } else if (is_swapchain_upgrade_skipped(fc.upg)) {
                    std::snprintf(upg_buf, sizeof(upg_buf), "Skipped (%s)", swapchain_skip_reason_label(fc.upg.skip_reason));
                    upg_str = upg_buf;
                } else {
                    upg_str = "Inactive (restart required)";
                }
                row("8-bit Upgrade", upg_str);
            }
            const char *fs_row_label = hk.emulate_fullscreen_active
                ? (hk.emulate_fullscreen_passive ? "Borderless (Passive)" : "Borderless Emulation")
                : (hk.emulate_fullscreen_flip_guarded ? "Windowed (Flip Guard)" :
                   (hk.emulate_fullscreen_loop_blocked ? "Native (Loop Guard)" : "Native"));
            row("Fullscreen", fs_row_label);
            row("Display Queries", queries_buf);
        }
        if (show_nvapi) {
            row("NVAPI HDR", nvapi_str);
        }
        row("VRAM Usage", mem_buf);
        ImGui::EndTable();
    }

    if (ImGui::Button("Copy Diagnostics##su_diag")) {
        const std::string diag = build_diagnostics_text(fc, hooks_str, nvapi_str);
        ImGui::SetClipboardText(diag.c_str());
        fc.inst->has_copied_diag = true;
        fc.inst->copied_diag_time = std::chrono::steady_clock::now();
    }
    tooltip("Copies anonymized setup and capture telemetry to the clipboard.");
    if (fc.inst->has_copied_diag) {
        const double age = std::chrono::duration<double>(
            std::chrono::steady_clock::now() - fc.inst->copied_diag_time).count();
        if (age < 2.0) {
            ImGui::SameLine();
            ImGui::TextDisabled("Copied!");
        } else {
            fc.inst->has_copied_diag = false;
        }
    }

    ImGui::Separator();
    if (fc.is_d3d11_or_12) {
        bool early_load = !s.early_load_opt_out;
        if (ImGui::Checkbox("Early Load (DllMain)", &early_load)) {
            s.early_load_opt_out = !early_load;
            fc.inst->early_load_error.clear();
            const std::string self_name = get_self_addon_filename();
            ensure_early_load_configured(self_name, early_load);
            const bool listed = !self_name.empty() &&
                (is_early_load_auto_configured() || is_addon_listed_in_early_load_ini(self_name));
            if (self_name.empty() || listed != early_load) {
                s.early_load_opt_out = !listed;
                fc.inst->early_load_error = "Could not write to ReShade.ini. Check folder permissions or update [ADDON] LoadFromDllMain manually.";
            }
            fc.changed = true;
        }
        tooltip("Registers the add-on under [ADDON] LoadFromDllMain in ReShade.ini\n"
                "Loads hooks at startup so games detect HDR on next launch.");
        if (!fc.inst->early_load_error.empty()) {
            text_colored_wrapped(error_text_color(), fc.inst->early_load_error.c_str());
        }
    }

    if (fc.is_d3d11_or_12 && !hk.native_hdr_display) {
        const float box_pad = ImGui::GetFrameHeight() + ImGui::GetStyle().ItemInnerSpacing.x + ImGui::GetStyle().ItemSpacing.x;
        const float max_x = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
        auto wrap_checkbox = [&](bool first, const char *label, bool &val, const char *tip) {
            const float needed = box_pad + ImGui::CalcTextSize(label).x;
            if (!first && ImGui::GetItemRectMax().x + needed < max_x) {
                ImGui::SameLine();
            }
            fc.changed |= ImGui::Checkbox(label, &val);
            tooltip(tip);
        };
        wrap_checkbox(true, "Spoof DXGI", s.spoof_dxgi,
                      "Reports an HDR10 display through DXGI and Windows DisplayConfig.\n"
                      "Restart if the game caches display info at launch.");
        if (show_nvapi) {
            wrap_checkbox(false, "Spoof NVAPI", s.spoof_nvapi,
                          "Reports HDR support through NVIDIA NVAPI.\n"
                          "Restart if the game caches display info at launch.");
            wrap_checkbox(false, "Hide NVAPI", s.hide_nvapi,
                          "Hides NVAPI from the game so it falls back to DXGI HDR.\n"
                          "Requires a game restart.");
        }
    }

    fc.changed |= ImGui::Checkbox("Sync ReShade Screenshot Key", &s.sync_reshade_screenshot);
    tooltip("Captures alongside ReShade's built-in screenshot key.");
    if (fc.vf_active || vf.sdr_repair_active || s.debug_bypass_viewfinder) {
        fc.changed |= ImGui::Checkbox("Bypass Viewfinder (Raw)", &s.debug_bypass_viewfinder);
        tooltip("Shows the raw signal on screen without altering captures.");
    }
}

void draw_advanced_section(UiFrameContext &fc) {
    if (!ImGui::CollapsingHeader("Advanced")) {
        fc.inst->dir_was_active = false;
        return;
    }

    Settings &s = fc.s;
    if (fc.uses_tonemap) {
        const bool pw_locked = begin_slider_reset_lock("Reference White");
        int pw = static_cast<int>(std::lround(s.paper_white_nits));
        const bool pw_moved = ImGui::SliderInt("Reference White", &pw, 80, 400, "%d nits", ImGuiSliderFlags_AlwaysClamp);
        const bool pw_deactivated = ImGui::IsItemDeactivatedAfterEdit();
        const ImGuiID pw_id = ImGui::GetItemID();
        if (pw_moved) {
            s.paper_white_nits = static_cast<float>(pw);
        }
        finish_slider_reset_lock(pw_locked, pw_id, pw_moved, pw_deactivated, s.paper_white_nits, 203.0f, fc.changed, fc.live_changed);
        tooltip("Sets diffuse white for the SDR preview and SDR exports.\n"
                "Raise if SDR output looks overexposed or lower if it looks dim.\n"
                "Double-click or right-click to reset to 203 nits.",
                ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled));
    }

    if (!fc.is_hdr && fc.is_d3d11) {
        static constexpr const char *kSwapItems[] = {"10-bit", "FP16", "Off"};
        fc.changed |= draw_enum_segmented(
            "Swapchain", s.swapchain_upgrade, kSwapItems, "su_swap",
            "Upgrades D3D11 8-bit SDR swapchains on next launch or display reset.\n"
            "10-bit (default) upgrades to RGB10A2 for smooth ReShade gradients.\n"
            "FP16 upgrades to RGBA16F for 16-bit float shader precision.\n"
            "Off keeps native 8-bit output.");
    }

    if (fc.is_dxgi && !fc.hk.native_hdr_display) {
        if (ImGui::Checkbox("Borderless Fullscreen", &s.borderless_fullscreen)) {
            fc.changed = true;
        }
        tooltip("Converts exclusive fullscreen into a borderless window on SDR displays.\n"
                "Keeps spoofed HDR active and applies on the next fullscreen toggle.");
    }

    if ((fc.is_d3d11_or_12 || fc.is_hdr) && !fc.hk.native_hdr_display) {
        const bool pk_locked = begin_slider_reset_lock("Reported Peak");
        int pk = static_cast<int>(std::lround(s.reported_peak_nits));
        const bool pk_moved = ImGui::SliderInt("Reported Peak", &pk, 400, 10000, "%d nits",
                                               ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_Logarithmic);
        const bool pk_deactivated = ImGui::IsItemDeactivatedAfterEdit();
        const ImGuiID pk_id = ImGui::GetItemID();
        if (pk_moved) {
            if (!ImGui::GetIO().WantTextInput && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                pk = std::clamp(static_cast<int>(std::lround(pk / 50.0)) * 50, 400, 10000);
            }
            s.reported_peak_nits = static_cast<float>(pk);
        }
        finish_slider_reset_lock(pk_locked, pk_id, pk_moved, pk_deactivated, s.reported_peak_nits, 1000.0f, fc.changed, fc.live_changed);
        tooltip("Sets peak brightness for games, SDR tone-mapping and HDR PNG metadata.\n"
                "Match your in-game HDR peak slider. Most games re-read it on restart.\n"
                "Double-click or right-click to reset to 1000 nits.",
                ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled));
    }

    if (resolve_effective_export_format(s, fc.is_hdr, fc.vf.back_format) == ExportFormat::ExrHdr16) {
        static constexpr const char *kPrimItems[] = {"Rec.709", "Rec.2020", "ACEScg"};
        fc.changed |= draw_enum_segmented(
            "EXR Primaries", s.exr_primaries, kPrimItems, "su_prim",
            "Rec.709 uses standard sRGB color primaries.\n"
            "Rec.2020 (default) preserves wide-gamut colors.\n"
            "ACEScg uses AP1 primaries for compositing and grading.");
    }

    if (!fc.inst->dir_was_active && !fc.inst->dir_dirty && fc.inst->dir_synced != s.output_dir_utf8) {
        fc.inst->dir_buf = s.output_dir_utf8;
        fc.inst->dir_synced = s.output_dir_utf8;
    }
    const float spacing = ImGui::GetStyle().ItemInnerSpacing.x;
    const float open_w = ImGui::CalcTextSize("Open").x + ImGui::GetStyle().FramePadding.x * 2.0f;
    ImGui::SetNextItemWidth(std::max(80.0f * ui_scale(), fc.item_w - open_w - spacing));
    const bool input_edited = ImGui::InputTextWithHint(
        "##su_outdir",
        "Default: Screenshots Unchained",
        fc.inst->dir_buf.data(),
        fc.inst->dir_buf.capacity() + 1u,
        ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_CallbackResize,
        input_text_string_resize_cb,
        &fc.inst->dir_buf);
    const bool enter = input_edited;
    if (input_edited) {
        fc.inst->dir_dirty = true;
    }
    fc.inst->dir_was_active = ImGui::IsItemActive();
    const bool deactivated = ImGui::IsItemDeactivatedAfterEdit();
    if (deactivated) {
        fc.inst->dir_dirty = true;
    }
    bool dir_hovered = ImGui::IsItemHovered();
    auto commit_dir_buf = [&]() {
        if (!fc.inst->dir_dirty && fc.inst->dir_buf == fc.inst->dir_synced) {
            return;
        }
        const std::string normalized = normalize_output_dir_input(fc.inst->dir_buf);
        if (s.output_dir_utf8 != normalized) {
            s.output_dir_utf8 = normalized;
            fc.inst->open_dir_error.clear();
            fc.changed = true;
        }
        fc.inst->dir_buf = normalized;
        fc.inst->dir_synced = normalized;
        fc.inst->dir_dirty = false;
    };
    if (enter || deactivated) {
        commit_dir_buf();
    }
    ImGui::SameLine(0.0f, spacing);
    if (ImGui::Button("Open##su_open", ImVec2(open_w, 0.0f))) {
        commit_dir_buf();
        open_output_folder(s, fc.inst->open_dir_error);
    }
    tooltip("Opens the output folder in File Explorer.");
    ImGui::SameLine(0.0f, spacing);
    ImGui::TextUnformatted("Output Folder");
    dir_hovered |= ImGui::IsItemHovered();
    if (dir_hovered) {
        const std::string dir_tip =
            "Leave blank to save in Screenshots Unchained next to ReShade.ini\n"
            "Supports relative or full folder paths.\n"
            "Current: " + path_to_utf8(resolve_output_dir(s));
        tooltip(dir_tip.c_str(), true);
    }
    if (!fc.inst->open_dir_error.empty()) {
        text_colored_wrapped(error_text_color(), fc.inst->open_dir_error.c_str());
    }

    if (ImGui::Checkbox("Separate Window", &s.separate_window)) {
        fc.changed = true;
    }
    tooltip("Opens a separate ScrUnchained window while ReShade's overlay is open.\n"
            "Drag its title bar onto ReShade's tab bar to dock it as a tab.");

    if (fc.inst->confirm_reset) {
        const double age = std::chrono::duration<double>(
            std::chrono::steady_clock::now() - fc.inst->confirm_reset_time).count();
        if (age > 4.0) {
            fc.inst->confirm_reset = false;
        }
    }
    if (!fc.inst->confirm_reset) {
        if (ImGui::Button("Reset Defaults##su_rst")) {
            fc.inst->confirm_reset = true;
            fc.inst->confirm_reset_time = std::chrono::steady_clock::now();
        }
    } else {
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.68f, 0.22f, 0.22f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.80f, 0.28f, 0.28f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.56f, 0.18f, 0.18f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.98f, 0.98f, 0.98f, 1.0f));
        if (ImGui::Button("Confirm Reset##su_rst_yes")) {
            reset_settings(fc.runtime);
            const std::string self_name = get_self_addon_filename();
            ensure_early_load_configured(self_name, true);
            const bool early_listed = !self_name.empty() &&
                (is_early_load_auto_configured() || is_addon_listed_in_early_load_ini(self_name));
            const std::string reset_early_err = (fc.is_d3d11_or_12 && !early_listed)
                ? "Could not write to ReShade.ini. Check folder permissions or update [ADDON] LoadFromDllMain manually."
                : std::string();
            reset_hotkey_suppression();
            clear_hotkey_listen_state();
            g_reset_lock_id = 0;
            g_sdr_last_high_bit = true;
            g_depth_probe_cache = DepthProbeCache{};
            for (auto &inst : g_ui) {
                inst.dir_synced.clear();
                inst.dir_buf[0] = '\0';
                inst.dir_was_active = false;
                inst.open_dir_error.clear();
                inst.early_load_error = reset_early_err;
                inst.confirm_reset = false;
            }
            fc.changed = false;
            fc.live_changed = false;
            fc.aborted_reset = true;
            ImGui::PopStyleColor(4);
            return;
        }
        ImGui::PopStyleColor(4);
        ImGui::SameLine();
        if (ImGui::Button("Cancel##su_rst_no")) {
            fc.inst->confirm_reset = false;
        }
    }

    ImGui::Separator();
    ImGui::Spacing();
    if (ImGui::TreeNodeEx("Debug##su_dbg", ImGuiTreeNodeFlags_SpanAvailWidth | ImGuiTreeNodeFlags_NoTreePushOnOpen)) {
        const float ind = 6.0f * ui_scale();
        ImGui::Indent(ind);
        draw_debug_section(fc);
        ImGui::Unindent(ind);
    }
}

void draw_guide_section() {
    if (!ImGui::CollapsingHeader("Guide")) {
        return;
    }
    auto guide_item = [](const char *title, const char *body) {
        ImGui::TextDisabled("%s", title);
        ImGui::TextWrapped("%s", body);
        ImGui::Spacing();
    };
    guide_item("How It Works",
               "On SDR monitors, Screenshots Unchained reports an HDR10 display so games and ReShade shaders render in HDR. Captures run before the viewfinder tone-maps the live preview, keeping menus and overlays out of saved files. Native HDR monitors pass through untouched unless Live SDR Preview is on.");
    guide_item("Game Still in SDR?",
               "Turn on HDR in the game's display settings and match its peak brightness slider to Reported Peak (1000 nits default). If HDR stays locked, switch the game to borderless window mode or restart once.");
    guide_item("HDR Files Look Dim or Gray?",
               "HDR PNG and JXL files store PQ light levels for HDR-aware viewers (Windows Photos, modern browsers or HDR editors). SDR-only viewers treat PQ values as sRGB, so colors look dim and flat. Keep SDR Copy on for sharing.");
    guide_item("Formats and Bit Depth",
               "16-bit PNG matches 12-bit JXL (and 10-bit JXL on RGB10A2) in visual quality because PNG supports only 8-bit and 16-bit containers. Choose JXL for smaller files or OpenEXR for linear FP16 grading in HDR or SDR.");
    guide_item("Depth Map",
               "On DirectX 11 and 12, Depth Map saves linear depth from ReShade's Generic Depth add-on (float Z in OpenEXR or a 16-bit *_depth.png). Verify alignment with DisplayDepth.fx and supersample for clean edges. Requires non-MSAA depth and active effects, or [DEPTH] DepthCopyBeforeClears=1 in ReShade.ini when effects are off.");
    guide_item("8-Bit SDR Games",
               "In D3D11 SDR games, Swapchain upgrades 8-bit output to 10-bit or FP16 before ReShade shaders run. Restart the game after changing Swapchain.");
}

void draw_unchained_ui(reshade::api::effect_runtime *runtime, UiContext ctx) {
    g_overlay_open = true;
    g_overlay_runtime = runtime;

    UiFrameContext fc;
    fc.ctx = ctx;
    fc.runtime = runtime;
    fc.inst = &g_ui[static_cast<size_t>(ctx)];
    fc.s = get_settings_snapshot();
    fc.vf = get_viewfinder_telemetry();
    fc.hk = get_hook_telemetry();
    fc.cap = get_capture_telemetry();
    fc.upg = get_swapchain_upgrade_state_for_runtime(runtime);

    fc.api = (runtime != nullptr && runtime->get_device() != nullptr)
        ? runtime->get_device()->get_api()
        : static_cast<reshade::api::device_api>(0);
    fc.is_d3d11 = (fc.api == reshade::api::device_api::d3d11);
    fc.is_d3d12 = (fc.api == reshade::api::device_api::d3d12);
    fc.is_d3d11_or_12 = fc.is_d3d11 || fc.is_d3d12;
    fc.is_dxgi = (fc.api == reshade::api::device_api::d3d10 || fc.is_d3d11_or_12);
    fc.is_hdr = (fc.vf.reshade_cs == reshade::api::color_space::hdr10_pq || fc.vf.reshade_cs == reshade::api::color_space::scrgb);
    fc.is_high_bit = is_high_bit_depth_format(fc.vf.back_format);
    fc.vf_active = fc.vf.active;
    fc.eff_sdr_copy = resolve_effective_sdr_copy_format(fc.s, fc.is_hdr, fc.hk.native_hdr_display);
    fc.sdr_output_enabled = fc.is_hdr &&
        (is_sdr_export_format(fc.s.export_format) ||
         (is_hdr_export_format(fc.s.export_format) && fc.eff_sdr_copy != SdrCopyFormat::Off));
    fc.uses_tonemap = fc.is_hdr && (fc.vf_active || fc.sdr_output_enabled);

    const char *upg_tag = (fc.vf.back_format == reshade::api::format::r16g16b16a16_float)
        ? "FP16 Upgrade"
        : "10-bit Upgrade";
    fc.stage_tag = (fc.vf.native_hdr_preview && fc.vf.active)
        ? "Native HDR (Preview)"
        : (fc.vf.native_hdr_bypass
               ? "Native HDR"
               : (fc.vf.active ? "SDR Viewfinder"
                               : (fc.vf.swapchain_upgraded ? upg_tag : "Passthrough")));

    ImGui::PushID(ctx == UiContext::Tab ? "su_tab" : "su_addons");

    draw_status_and_banners(fc);
    ImGui::Separator();
    draw_capture_section(fc);
    ImGui::Separator();
    draw_format_section(fc);
    draw_tonemap_section(fc);
    draw_advanced_section(fc);
    if (!fc.aborted_reset) {
        draw_guide_section();
    }

    ImGui::PopID();

    if (fc.aborted_reset) {
        return;
    }
    if (fc.changed) {
        apply_settings(fc.s, runtime);
    } else if (fc.live_changed) {
        update_live_settings(fc.s);
    }
}

} // namespace

void draw_unchained_window(reshade::api::effect_runtime *runtime) {
    if (!is_overlay_open_for(runtime) || !get_hot_settings().separate_window) {
        return;
    }
    const float sc = ui_scale();
    ImGui::SetNextWindowSize(ImVec2(420.0f * sc, 560.0f * sc), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSizeConstraints(ImVec2(280.0f * sc, 200.0f * sc), ImVec2(FLT_MAX, FLT_MAX), nullptr, nullptr);
    if (ImGui::Begin("ScrUnchained", nullptr, ImGuiWindowFlags_None)) {
        draw_unchained_ui(runtime, UiContext::Tab);
    }
    ImGui::End();
}

void draw_unchained_addons(reshade::api::effect_runtime *runtime) {
    draw_unchained_ui(runtime, UiContext::Addons);
}

void draw_unchained_hud(reshade::api::effect_runtime *runtime) {
    const int frame = ImGui::GetFrameCount();
    const ImGuiIO &io = ImGui::GetIO();
    const bool overlay_here = is_overlay_open_for(runtime);
    set_hotkey_text_input_active(overlay_here && io.WantTextInput, static_cast<uint32_t>(frame));
    expire_hotkey_listening(static_cast<uint32_t>(frame));
    if (g_listening_id != 0 && frame > g_listen_frame + 2) {
        clear_hotkey_listen_state();
    }
    if (g_reset_lock_id != 0 && frame > g_reset_lock_frame + 2) {
        g_reset_lock_id = 0;
    }

    CaptureToast toast;
    if (!get_capture_toast(toast)) {
        return;
    }
    const double hold_sec = toast.is_error ? 5.5 : 3.0;
    const float alpha = (toast.in_progress || toast.age_seconds < hold_sec)
        ? 1.0f
        : std::clamp(static_cast<float>((hold_sec + 0.5 - toast.age_seconds) / 0.5), 0.0f, 1.0f);
    if (alpha <= 0.01f) {
        return;
    }

    ImDrawList *dl = ImGui::GetForegroundDrawList(static_cast<ImGuiViewport *>(nullptr));
    if (dl == nullptr || io.DisplaySize.x <= 0.0f || io.DisplaySize.y <= 0.0f) {
        return;
    }

    const HotSettings s = get_hot_settings();
    const bool at_bottom = overlay_here || s.sync_reshade_screenshot;
    const float font_px = ImGui::GetFontSize();
    const float pad_y = std::round(font_px * 0.375f);
    const float pad_x = std::round(font_px * 0.75f);
    const float bar_h = ImGui::GetTextLineHeight() + pad_y * 2.0f;
    const float y0 = at_bottom ? (io.DisplaySize.y - bar_h) : 0.0f;
    const float y1 = y0 + bar_h;
    const ImU32 bg_col = ImGui::ColorConvertFloat4ToU32(ImVec4(0.08f, 0.09f, 0.11f, 0.88f * alpha));
    ImVec4 border_vec = ImVec4(0.30f, 0.78f, 0.45f, 0.75f * alpha);
    ImVec4 text_vec = ImVec4(0.94f, 0.98f, 0.95f, alpha);
    if (toast.is_error) {
        border_vec = ImVec4(0.95f, 0.35f, 0.35f, 0.85f * alpha);
        text_vec = ImVec4(1.00f, 0.48f, 0.48f, alpha);
    } else if (toast.in_progress) {
        border_vec = ImVec4(0.95f, 0.72f, 0.25f, 0.80f * alpha);
        text_vec = ImVec4(0.98f, 0.94f, 0.82f, alpha);
    }
    const ImU32 border_col = ImGui::ColorConvertFloat4ToU32(border_vec);
    const ImU32 text_col = ImGui::ColorConvertFloat4ToU32(text_vec);

    dl->PushClipRect(ImVec2(0.0f, y0), ImVec2(io.DisplaySize.x, y1), true);
    dl->AddRectFilled(ImVec2(0.0f, y0), ImVec2(io.DisplaySize.x, y1), bg_col);
    const float border_y = at_bottom ? y0 : (y1 - 1.0f);
    dl->AddLine(ImVec2(0.0f, border_y), ImVec2(io.DisplaySize.x, border_y), border_col, 1.0f);

    const std::string line = "Screenshots Unchained: " + toast.message;
    dl->AddText(ImVec2(pad_x, y0 + pad_y), text_col, line.c_str(), line.c_str() + line.size());
    dl->PopClipRect();
}

bool on_unchained_open_overlay(reshade::api::effect_runtime *runtime, bool open, reshade::api::input_source source) {
    if (!open) {
        if (g_overlay_open && g_overlay_runtime != nullptr && runtime != nullptr && runtime != g_overlay_runtime) {
            return false;
        }
        const bool esc_key = raw_async_key_down(VK_ESCAPE) ||
            ((runtime != nullptr) && (runtime->is_key_pressed(VK_ESCAPE) || runtime->is_key_down(VK_ESCAPE)));
        if (esc_key && (g_listening_id != 0 || is_recent_esc_cancel())) {
            if (g_listening_id != 0) {
                clear_hotkey_listen_state();
                notify_hotkey_esc_canceled();
            }
            return true;
        }
        // Block overlay close while recording a shortcut so the overlay toggle key itself can be bound.
        if (g_listening_id != 0 && is_hotkey_listening_active() &&
            source == reshade::api::input_source::keyboard &&
            runtime != nullptr && runtime->last_key_pressed() != 0u) {
            return true;
        }
        reset_overlay_ui_state();
        return false;
    }
    g_overlay_open = true;
    g_overlay_runtime = runtime;
    return false;
}

void on_unchained_destroy_runtime(reshade::api::effect_runtime *runtime) {
    if (runtime == nullptr || runtime == g_depth_probe_cache.runtime) {
        g_depth_probe_cache = DepthProbeCache{};
    }
    if (runtime == nullptr || runtime == g_overlay_runtime || (g_overlay_open && g_overlay_runtime == nullptr)) {
        reset_overlay_ui_state();
    }
}

} // namespace su
