#pragma once

#include "config.hpp"

#include <reshade.hpp>
#include <cstdint>
#include <string>

namespace su {

struct ModifierState {
    bool ctrl = false;
    bool shift = false;
    bool win = false;
    CaptureAltMode alt_mode = CaptureAltMode::Off;
    bool l_alt = false;
    bool r_alt = false;
    bool alt_any = false;
};

bool raw_async_key_down(int vk) noexcept;
ModifierState normalize_modifier_state(
    bool l_ctrl,
    bool r_ctrl,
    bool l_shift,
    bool r_shift,
    bool l_alt,
    bool r_alt,
    bool fallback_shift = false,
    bool fallback_alt = false,
    bool fallback_ctrl = false,
    bool win = false);
ModifierState sample_hotkey_modifiers(reshade::api::effect_runtime *rt);
bool modifiers_match_hotkey(const ModifierState &st, bool want_ctrl, bool want_shift, CaptureAltMode want_alt);

std::string format_hotkey_modifiers(bool ctrl, bool shift, CaptureAltMode alt_mode);
std::string format_hotkey(int vk, bool ctrl, bool shift, CaptureAltMode alt_mode);

void set_hotkey_listening(bool active, uint32_t frame_id = 0);
void set_hotkey_text_input_active(bool active, uint32_t frame_id = 0);
void expire_hotkey_listening(uint32_t current_frame_id);
bool is_hotkey_listening_active();
bool is_runtime_window_foreground(reshade::api::effect_runtime *rt);
void notify_hotkey_rebound(bool was_snapshot);
void notify_hotkey_esc_canceled();
bool is_recent_esc_cancel();
bool is_hotkey_capture_suppressed();
void on_overlay_closed_hotkeys();
void reset_hotkey_suppression();

void invalidate_reshade_hotkey_cache();
bool hotkey_binding_conflicts_with_reshade(
    int vk,
    bool ctrl,
    bool shift,
    CaptureAltMode alt_mode,
    const ReShadeKeyBinding &rs_key,
    bool force_modifiers);
bool hotkey_matches_reshade_screenshot(reshade::api::effect_runtime *rt, const Settings &s);
bool hotkey_conflicts_with_reshade_overlay(
    const Settings &s,
    const ReShadeKeyBinding &overlay_key,
    bool force_modifiers);
bool hotkey_conflicts_with_reshade_overlay(reshade::api::effect_runtime *rt, const Settings &s);

bool poll_capture_hotkeys(reshade::api::effect_runtime *rt);

} // namespace su
