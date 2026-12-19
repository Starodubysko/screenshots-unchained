#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "hotkey_input.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <iterator>
#include <mutex>

namespace su {

namespace {

using NtUserGetAsyncKeyStateFn = SHORT(WINAPI *)(int);

// ReShade's GetAsyncKeyState hook returns 0 while the overlay blocks input and omits left/right modifiers;
// win32u!NtUserGetAsyncKeyState reads live hardware modifier and Print Screen state directly.
NtUserGetAsyncKeyStateFn resolve_nt_user_get_async_key_state() noexcept {
    static std::atomic<NtUserGetAsyncKeyStateFn> cached{nullptr};
    if (const NtUserGetAsyncKeyStateFn fn = cached.load(std::memory_order_acquire)) {
        return fn;
    }
    if (HMODULE w32u = GetModuleHandleW(L"win32u.dll")) {
        if (auto p = reinterpret_cast<NtUserGetAsyncKeyStateFn>(
                GetProcAddress(w32u, "NtUserGetAsyncKeyState"))) {
            cached.store(p, std::memory_order_release);
            return p;
        }
    }
    return nullptr;
}

std::string key_name(int vk) {
    if ((vk >= '0' && vk <= '9') || (vk >= 'A' && vk <= 'Z')) {
        return std::string(1, static_cast<char>(vk));
    }
    if (vk >= VK_F1 && vk <= VK_F24) {
        return "F" + std::to_string(vk - VK_F1 + 1);
    }
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) {
        return "Numpad " + std::to_string(vk - VK_NUMPAD0);
    }
    switch (vk) {
    case VK_BACK: return "Backspace";
    case VK_TAB: return "Tab";
    case VK_CLEAR: return "Clear";
    case VK_RETURN: return "Enter";
    case VK_PAUSE: return "Pause";
    case VK_CAPITAL: return "Caps Lock";
    case VK_ESCAPE: return "Esc";
    case VK_SPACE: return "Space";
    case VK_PRIOR: return "Page Up";
    case VK_NEXT: return "Page Down";
    case VK_END: return "End";
    case VK_HOME: return "Home";
    case VK_LEFT: return "Left";
    case VK_UP: return "Up";
    case VK_RIGHT: return "Right";
    case VK_DOWN: return "Down";
    case VK_SNAPSHOT: return "Print Screen";
    case VK_INSERT: return "Insert";
    case VK_DELETE: return "Delete";
    case VK_MULTIPLY: return "Numpad *";
    case VK_ADD: return "Numpad +";
    case VK_SUBTRACT: return "Numpad -";
    case VK_DECIMAL: return "Numpad .";
    case VK_DIVIDE: return "Numpad /";
    case VK_NUMLOCK: return "Num Lock";
    case VK_SCROLL: return "Scroll Lock";
    case VK_OEM_1: return ";";
    case VK_OEM_PLUS: return "=";
    case VK_OEM_COMMA: return ",";
    case VK_OEM_MINUS: return "-";
    case VK_OEM_PERIOD: return ".";
    case VK_OEM_2: return "/";
    case VK_OEM_3: return "`";
    case VK_OEM_4: return "[";
    case VK_OEM_5: return "\\";
    case VK_OEM_6: return "]";
    case VK_OEM_7: return "'";
    case VK_OEM_8: return "OEM 8";
    case VK_OEM_102: return "OEM 102";
    }
    if (vk > 0 && vk <= 0xFF) {
        const UINT scan = MapVirtualKeyW(static_cast<UINT>(vk), MAPVK_VK_TO_VSC);
        wchar_t name_w[64] = {};
        if (scan != 0 && GetKeyNameTextW(static_cast<LONG>(scan << 16), name_w, static_cast<int>(std::size(name_w))) > 0) {
            std::string ascii;
            bool all_ascii = true;
            for (const wchar_t *p = name_w; *p != L'\0'; ++p) {
                if (*p < 0x20 || *p > 0x7E) {
                    all_ascii = false;
                    break;
                }
                ascii.push_back(static_cast<char>(*p));
            }
            if (all_ascii && !ascii.empty()) {
                return ascii;
            }
        }
    }
    char code[16];
    std::snprintf(code, sizeof(code), "0x%02X", static_cast<unsigned>(vk) & 0xFFu);
    return code;
}

struct CachedReshadeKey {
    bool valid = false;
    bool found = false;
    std::chrono::steady_clock::time_point last_refresh{};
    ReShadeKeyBinding binding{};
};

struct CachedReshadeOverlayKey {
    bool valid = false;
    bool found = false;
    bool force_modifiers = true;
    std::chrono::steady_clock::time_point last_refresh{};
    ReShadeKeyBinding binding{};
};

constexpr auto kReshadeKeyCacheTtl = std::chrono::milliseconds(1000);
constexpr auto kSnapshotDedupWindow = std::chrono::milliseconds(150);
constexpr auto kSnapReleaseModWindow = std::chrono::milliseconds(80);
constexpr double kSuppressSeconds = 0.20;

std::mutex g_hk_mutex;

bool g_listening_active = false;
uint32_t g_listening_frame_id = 0;
bool g_text_input_active = false;
uint32_t g_text_input_frame_id = 0;
bool g_suppress_until_snap_up = false;
bool g_has_suppress_time = false;
std::chrono::steady_clock::time_point g_suppress_time{};
bool g_has_esc_cancel = false;
std::chrono::steady_clock::time_point g_esc_cancel_time{};

bool g_snapshot_was_down = false;
bool g_snapshot_saw_press = false;
std::chrono::steady_clock::time_point g_snapshot_released_time{};

bool g_has_prev_mods = false;
ModifierState g_prev_frame_mods{};
std::chrono::steady_clock::time_point g_prev_mods_time{};

int g_tracked_cap_vk = 0;
bool g_cap_key_was_down = false;
uint32_t g_tracked_rs_vk = 0;
bool g_rs_key_was_down = false;

bool has_any_modifier(const ModifierState &m) noexcept {
    return m.ctrl || m.shift || m.win || m.alt_any || m.l_alt || m.r_alt || m.alt_mode != CaptureAltMode::Off;
}

CachedReshadeKey g_cached_rs_key;
CachedReshadeOverlayKey g_cached_rs_overlay;

bool is_runtime_foreground(reshade::api::effect_runtime *rt) {
    if (rt == nullptr) {
        return false;
    }
    const HWND fg = GetForegroundWindow();
    if (fg == nullptr) {
        return false;
    }
    if (HWND hwnd = static_cast<HWND>(rt->get_hwnd())) {
        const HWND root = GetAncestor(hwnd, GA_ROOT);
        if (fg == hwnd || (root != nullptr && fg == root)) {
            return true;
        }
    }
    DWORD fg_pid = 0;
    GetWindowThreadProcessId(fg, &fg_pid);
    return fg_pid == GetCurrentProcessId();
}

bool is_suppressed_locked(std::chrono::steady_clock::time_point now) {
    if (g_listening_active || g_text_input_active) {
        return true;
    }
    if (g_suppress_until_snap_up) {
        if (raw_async_key_down(VK_SNAPSHOT)) {
            g_suppress_time = now;
            g_has_suppress_time = true;
            return true;
        }
        g_suppress_until_snap_up = false;
    }
    if (!g_has_suppress_time) {
        return false;
    }
    return std::chrono::duration<double>(now - g_suppress_time).count() < kSuppressSeconds;
}

bool read_cached_rs_key_locked(reshade::api::effect_runtime *rt, ReShadeKeyBinding &out) {
    out = {};
    if (rt == nullptr) {
        return false;
    }
    const auto now = std::chrono::steady_clock::now();
    if (!g_cached_rs_key.valid || (now - g_cached_rs_key.last_refresh) >= kReshadeKeyCacheTtl) {
        ReShadeKeyBinding fresh{};
        g_cached_rs_key.found = read_reshade_screenshot_key(rt, fresh);
        g_cached_rs_key.binding = g_cached_rs_key.found ? fresh : ReShadeKeyBinding{};
        g_cached_rs_key.last_refresh = now;
        g_cached_rs_key.valid = true;
    }
    if (!g_cached_rs_key.found || g_cached_rs_key.binding.vk == 0u) {
        return false;
    }
    out = g_cached_rs_key.binding;
    return true;
}

bool read_cached_rs_overlay_locked(
    reshade::api::effect_runtime *rt,
    ReShadeKeyBinding &out,
    bool &out_force_modifiers) {
    out = {};
    out_force_modifiers = true;
    if (rt == nullptr) {
        return false;
    }
    const auto now = std::chrono::steady_clock::now();
    if (!g_cached_rs_overlay.valid || (now - g_cached_rs_overlay.last_refresh) >= kReshadeKeyCacheTtl) {
        ReShadeKeyBinding fresh{};
        bool force_mods = true;
        g_cached_rs_overlay.found = read_reshade_overlay_key(rt, fresh, force_mods);
        g_cached_rs_overlay.binding = g_cached_rs_overlay.found ? fresh : ReShadeKeyBinding{};
        g_cached_rs_overlay.force_modifiers = force_mods;
        g_cached_rs_overlay.last_refresh = now;
        g_cached_rs_overlay.valid = true;
    }
    if (!g_cached_rs_overlay.found || g_cached_rs_overlay.binding.vk == 0u) {
        return false;
    }
    out = g_cached_rs_overlay.binding;
    out_force_modifiers = g_cached_rs_overlay.force_modifiers;
    return true;
}

bool read_cached_rs_force_modifiers_locked(reshade::api::effect_runtime *rt) {
    ReShadeKeyBinding dummy{};
    bool force_mods = true;
    read_cached_rs_overlay_locked(rt, dummy, force_mods);
    return g_cached_rs_overlay.valid ? g_cached_rs_overlay.force_modifiers : true;
}

} // namespace

void set_hotkey_listening(bool active, uint32_t frame_id) {
    std::lock_guard<std::mutex> lock(g_hk_mutex);
    g_listening_active = active;
    g_listening_frame_id = active ? frame_id : 0u;
}

void set_hotkey_text_input_active(bool active, uint32_t frame_id) {
    std::lock_guard<std::mutex> lock(g_hk_mutex);
    g_text_input_active = active;
    g_text_input_frame_id = active ? frame_id : 0u;
}

void expire_hotkey_listening(uint32_t current_frame_id) {
    std::lock_guard<std::mutex> lock(g_hk_mutex);
    if (g_listening_active && (current_frame_id - g_listening_frame_id) > 2u) {
        g_listening_active = false;
        g_listening_frame_id = 0;
    }
    if (g_text_input_active && (current_frame_id - g_text_input_frame_id) > 2u) {
        g_text_input_active = false;
        g_text_input_frame_id = 0;
    }
}

bool is_hotkey_listening_active() {
    std::lock_guard<std::mutex> lock(g_hk_mutex);
    return g_listening_active;
}

bool is_runtime_window_foreground(reshade::api::effect_runtime *rt) {
    return is_runtime_foreground(rt);
}

void notify_hotkey_rebound(bool was_snapshot) {
    std::lock_guard<std::mutex> lock(g_hk_mutex);
    const auto now = std::chrono::steady_clock::now();
    const bool snap_down = raw_async_key_down(VK_SNAPSHOT);
    g_listening_active = false;
    g_listening_frame_id = 0;
    g_suppress_time = now;
    g_has_suppress_time = true;
    g_suppress_until_snap_up = was_snapshot;
    g_snapshot_was_down = snap_down;
    g_snapshot_saw_press = snap_down || was_snapshot;
    g_snapshot_released_time = now;
}

void notify_hotkey_esc_canceled() {
    std::lock_guard<std::mutex> lock(g_hk_mutex);
    const auto now = std::chrono::steady_clock::now();
    g_listening_active = false;
    g_listening_frame_id = 0;
    g_esc_cancel_time = now;
    g_has_esc_cancel = true;
    g_suppress_time = now;
    g_has_suppress_time = true;
}

bool is_recent_esc_cancel() {
    std::lock_guard<std::mutex> lock(g_hk_mutex);
    if (!g_has_esc_cancel) {
        return false;
    }
    const auto now = std::chrono::steady_clock::now();
    return std::chrono::duration<double>(now - g_esc_cancel_time).count() < kSuppressSeconds;
}

bool is_hotkey_capture_suppressed() {
    std::lock_guard<std::mutex> lock(g_hk_mutex);
    return is_suppressed_locked(std::chrono::steady_clock::now());
}

void on_overlay_closed_hotkeys() {
    std::lock_guard<std::mutex> lock(g_hk_mutex);
    g_listening_active = false;
    g_listening_frame_id = 0;
    g_text_input_active = false;
    g_text_input_frame_id = 0;
    const bool snap_down = raw_async_key_down(VK_SNAPSHOT);
    g_snapshot_was_down = snap_down;
    if (snap_down) {
        g_snapshot_saw_press = true;
        g_snapshot_released_time = {};
    }
    g_has_prev_mods = false;
    g_prev_frame_mods = {};
    g_cached_rs_key.valid = false;
    g_cached_rs_overlay.valid = false;
}

void reset_hotkey_suppression() {
    std::lock_guard<std::mutex> lock(g_hk_mutex);
    g_listening_active = false;
    g_listening_frame_id = 0;
    g_text_input_active = false;
    g_text_input_frame_id = 0;
    g_suppress_until_snap_up = false;
    g_has_suppress_time = false;
    g_suppress_time = {};
    g_has_esc_cancel = false;
    g_esc_cancel_time = {};
    g_snapshot_was_down = false;
    g_snapshot_saw_press = false;
    g_snapshot_released_time = {};
    g_has_prev_mods = false;
    g_prev_frame_mods = {};
    g_prev_mods_time = {};
    g_tracked_cap_vk = 0;
    g_cap_key_was_down = false;
    g_tracked_rs_vk = 0;
    g_rs_key_was_down = false;
    g_cached_rs_key = CachedReshadeKey{};
    g_cached_rs_overlay = CachedReshadeOverlayKey{};
}

void invalidate_reshade_hotkey_cache() {
    std::lock_guard<std::mutex> lock(g_hk_mutex);
    g_cached_rs_key.valid = false;
    g_cached_rs_overlay.valid = false;
}

bool hotkey_matches_reshade_screenshot(reshade::api::effect_runtime *rt, const Settings &s) {
    if (rt == nullptr || s.sync_reshade_screenshot) {
        return false;
    }
    ReShadeKeyBinding rs{};
    bool force_mods = true;
    {
        std::lock_guard<std::mutex> lock(g_hk_mutex);
        if (!read_cached_rs_key_locked(rt, rs)) {
            return false;
        }
        force_mods = read_cached_rs_force_modifiers_locked(rt);
    }
    return hotkey_conflicts_with_reshade_overlay(s, rs, force_mods);
}

bool hotkey_binding_conflicts_with_reshade(
    int vk,
    bool ctrl,
    bool shift,
    CaptureAltMode alt_mode,
    const ReShadeKeyBinding &rs_key,
    bool force_modifiers) {
    if (vk <= 0 || rs_key.vk == 0u || rs_key.vk != static_cast<uint32_t>(vk)) {
        return false;
    }
    const bool want_alt = (alt_mode != CaptureAltMode::Off);
    if (force_modifiers) {
        return ctrl == rs_key.ctrl &&
               shift == rs_key.shift &&
               want_alt == rs_key.alt;
    }
    return (!rs_key.ctrl || ctrl) &&
           (!rs_key.shift || shift) &&
           (!rs_key.alt || want_alt);
}

bool hotkey_conflicts_with_reshade_overlay(
    const Settings &s,
    const ReShadeKeyBinding &overlay_key,
    bool force_modifiers) {
    return hotkey_binding_conflicts_with_reshade(
        s.capture_vk, s.capture_ctrl, s.capture_shift, s.capture_alt_mode, overlay_key, force_modifiers);
}

bool hotkey_conflicts_with_reshade_overlay(reshade::api::effect_runtime *rt, const Settings &s) {
    if (rt == nullptr) {
        return false;
    }
    ReShadeKeyBinding ov{};
    bool force_mods = true;
    {
        std::lock_guard<std::mutex> lock(g_hk_mutex);
        if (!read_cached_rs_overlay_locked(rt, ov, force_mods)) {
            return false;
        }
    }
    return hotkey_conflicts_with_reshade_overlay(s, ov, force_mods);
}

bool poll_capture_hotkeys(reshade::api::effect_runtime *rt) {
    if (rt == nullptr) {
        return false;
    }

    const HotSettings s = get_hot_settings();
    const auto now = std::chrono::steady_clock::now();

    std::lock_guard<std::mutex> lock(g_hk_mutex);
    ReShadeKeyBinding rs_key{};
    const bool have_rs_key = s.sync_reshade_screenshot && read_cached_rs_key_locked(rt, rs_key);
    const bool fg = is_runtime_foreground(rt);
    if (is_suppressed_locked(now) || !fg) {
        const bool snap_down = raw_async_key_down(VK_SNAPSHOT);
        if (snap_down) {
            g_snapshot_saw_press = true;
            g_snapshot_released_time = {};
        } else if (g_snapshot_was_down) {
            g_snapshot_released_time = now;
        }
        g_snapshot_was_down = snap_down;
        if (s.capture_vk > 0 && s.capture_vk != VK_SNAPSHOT) {
            g_tracked_cap_vk = s.capture_vk;
            g_cap_key_was_down = raw_async_key_down(s.capture_vk);
        }
        if (have_rs_key && rs_key.vk != VK_SNAPSHOT) {
            g_tracked_rs_vk = rs_key.vk;
            g_rs_key_was_down = raw_async_key_down(static_cast<int>(rs_key.vk));
        }
        g_has_prev_mods = false;
        g_prev_frame_mods = {};
        return false;
    }

    const bool track_snap = (s.capture_vk == VK_SNAPSHOT) || (have_rs_key && rs_key.vk == VK_SNAPSHOT);

    bool snap_event = false;
    bool snap_from_release = false;
    if (track_snap) {
        // Windows omits key-down messages for Print Screen; poll its physical rising edge and ReShade flags.
        const bool raw_snap_down = raw_async_key_down(VK_SNAPSHOT);
        const bool snap_rising = raw_snap_down && !g_snapshot_was_down;
        if (snap_rising) {
            g_snapshot_saw_press = true;
            g_snapshot_released_time = {};
            snap_event = true;
        } else if (!raw_snap_down && g_snapshot_was_down) {
            g_snapshot_released_time = now;
        }
        g_snapshot_was_down = raw_snap_down;

        const bool rs_snap_pressed = rt->is_key_pressed(VK_SNAPSHOT);
        const bool rs_snap_released = rt->is_key_released(VK_SNAPSHOT);
        if (!snap_rising) {
            if (rs_snap_pressed && !g_snapshot_saw_press) {
                g_snapshot_saw_press = true;
                g_snapshot_released_time = raw_snap_down ? std::chrono::steady_clock::time_point{} : now;
                snap_event = true;
            } else if (!raw_snap_down && rs_snap_released) {
                const bool dup = g_snapshot_saw_press &&
                                 ((now - g_snapshot_released_time) < kSnapshotDedupWindow || g_snapshot_released_time == std::chrono::steady_clock::time_point{});
                g_snapshot_saw_press = false;
                if (!dup) {
                    snap_event = true;
                    snap_from_release = true;
                }
            }
        }
        if (!raw_snap_down && g_snapshot_saw_press &&
            g_snapshot_released_time != std::chrono::steady_clock::time_point{} &&
            (now - g_snapshot_released_time) >= kSnapshotDedupWindow) {
            g_snapshot_saw_press = false;
        }
    } else {
        g_snapshot_was_down = false;
        g_snapshot_saw_press = false;
    }

    // Track physical key-down state so holding a non-PrintScreen key does not repeat-trigger captures.
    bool cap_key_fired = false;
    if (s.capture_vk == VK_SNAPSHOT) {
        cap_key_fired = snap_event;
        g_tracked_cap_vk = VK_SNAPSHOT;
        g_cap_key_was_down = false;
    } else if (s.capture_vk > 0) {
        if (g_tracked_cap_vk != s.capture_vk) {
            g_tracked_cap_vk = s.capture_vk;
            g_cap_key_was_down = false;
        }
        const bool raw_down = raw_async_key_down(s.capture_vk);
        if (!raw_down) {
            g_cap_key_was_down = false;
        }
        cap_key_fired = rt->is_key_pressed(static_cast<uint32_t>(s.capture_vk)) && !g_cap_key_was_down;
        if (cap_key_fired && raw_down) {
            g_cap_key_was_down = true;
        }
    } else {
        g_tracked_cap_vk = 0;
        g_cap_key_was_down = false;
    }

    bool rs_key_fired = false;
    if (have_rs_key) {
        if (rs_key.vk == VK_SNAPSHOT) {
            rs_key_fired = snap_event;
            g_tracked_rs_vk = VK_SNAPSHOT;
            g_rs_key_was_down = false;
        } else {
            if (g_tracked_rs_vk != rs_key.vk) {
                g_tracked_rs_vk = rs_key.vk;
                g_rs_key_was_down = false;
            }
            const bool raw_down = raw_async_key_down(static_cast<int>(rs_key.vk));
            if (!raw_down) {
                g_rs_key_was_down = false;
            }
            rs_key_fired = rt->is_key_pressed(rs_key.vk) && !g_rs_key_was_down;
            if (rs_key_fired && raw_down) {
                g_rs_key_was_down = true;
            }
        }
    } else {
        g_tracked_rs_vk = 0;
        g_rs_key_was_down = false;
    }

    if (!cap_key_fired && !rs_key_fired) {
        if (track_snap) {
            g_prev_frame_mods = sample_hotkey_modifiers(rt);
            g_prev_mods_time = now;
            g_has_prev_mods = true;
        } else {
            g_has_prev_mods = false;
        }
        return false;
    }

    const ModifierState live_mods = sample_hotkey_modifiers(rt);
    // Preserve prior-frame modifiers on keyup-only Print Screen taps when the user released the modifier first.
    const bool carry_prev =
        snap_from_release &&
        !has_any_modifier(live_mods) &&
        g_has_prev_mods &&
        has_any_modifier(g_prev_frame_mods) &&
        (now - g_prev_mods_time) <= kSnapReleaseModWindow;
    const ModifierState snap_mods = carry_prev ? g_prev_frame_mods : live_mods;

    g_prev_frame_mods = live_mods;
    g_prev_mods_time = now;
    g_has_prev_mods = track_snap;

    const ModifierState &cap_mods = (s.capture_vk == VK_SNAPSHOT) ? snap_mods : live_mods;
    if (cap_key_fired && modifiers_match_hotkey(cap_mods, s.capture_ctrl, s.capture_shift, s.capture_alt_mode)) {
        return true;
    }
    if (rs_key_fired) {
        const ModifierState &rs_mods = (rs_key.vk == VK_SNAPSHOT) ? snap_mods : live_mods;
        const bool force_mods = read_cached_rs_force_modifiers_locked(rt);
        const CaptureAltMode rs_alt = rs_key.alt ? CaptureAltMode::Any : CaptureAltMode::Off;
        if (force_mods) {
            if (modifiers_match_hotkey(rs_mods, rs_key.ctrl, rs_key.shift, rs_alt)) {
                return true;
            }
        } else {
            const bool alt_any =
                rs_mods.alt_any || rs_mods.l_alt || rs_mods.r_alt || (rs_mods.alt_mode != CaptureAltMode::Off);
            if (!rs_mods.win &&
                (!rs_key.ctrl || rs_mods.ctrl) &&
                (!rs_key.shift || rs_mods.shift) &&
                (!rs_key.alt || alt_any)) {
                return true;
            }
        }
    }

    return false;
}

bool raw_async_key_down(int vk) noexcept {
    if (const NtUserGetAsyncKeyStateFn fn = resolve_nt_user_get_async_key_state()) {
        return (fn(vk) & 0x8000) != 0;
    }
    return (GetAsyncKeyState(vk) & 0x8000) != 0;
}

ModifierState normalize_modifier_state(
    bool l_ctrl,
    bool r_ctrl,
    bool l_shift,
    bool r_shift,
    bool l_alt,
    bool r_alt,
    bool fallback_shift,
    bool fallback_alt,
    bool fallback_ctrl,
    bool win) {
    ModifierState st;
    // AltGr layouts synthesize VK_LCONTROL and generic Ctrl alongside VK_RMENU without VK_RCONTROL.
    const bool altgr = r_alt && !r_ctrl;
    st.ctrl = altgr ? false : (l_ctrl || r_ctrl || fallback_ctrl);
    st.shift = (l_shift || r_shift) ? true : fallback_shift;
    st.win = win;
    st.l_alt = l_alt;
    st.r_alt = r_alt;
    st.alt_any = (l_alt || r_alt) ? true : fallback_alt;
    if (l_alt && !r_alt) {
        st.alt_mode = CaptureAltMode::Left;
    } else if (r_alt && !l_alt) {
        st.alt_mode = CaptureAltMode::Right;
    } else if (st.alt_any) {
        st.alt_mode = CaptureAltMode::Any;
    } else {
        st.alt_mode = CaptureAltMode::Off;
    }
    return st;
}

ModifierState sample_hotkey_modifiers(reshade::api::effect_runtime *rt) {
    const bool direct_async = (resolve_nt_user_get_async_key_state() != nullptr);
    auto key_down = [rt, direct_async](int vk) -> bool {
        if (raw_async_key_down(vk)) {
            return true;
        }
        if (direct_async) {
            return false;
        }
        return ((GetKeyState(vk) & 0x8000) != 0) ||
               (rt != nullptr && rt->is_key_down(static_cast<uint32_t>(vk)));
    };
    const bool l_ctrl = key_down(VK_LCONTROL);
    const bool r_ctrl = key_down(VK_RCONTROL);
    const bool l_shift = key_down(VK_LSHIFT);
    const bool r_shift = key_down(VK_RSHIFT);
    const bool l_alt = key_down(VK_LMENU);
    const bool r_alt = key_down(VK_RMENU);
    const bool win = key_down(VK_LWIN) || key_down(VK_RWIN);
    const bool fb_shift = key_down(VK_SHIFT);
    const bool fb_alt = key_down(VK_MENU);
    const bool fb_ctrl = key_down(VK_CONTROL);
    return normalize_modifier_state(
        l_ctrl, r_ctrl, l_shift, r_shift, l_alt, r_alt, fb_shift, fb_alt, fb_ctrl, win);
}

bool modifiers_match_hotkey(
    const ModifierState &st,
    bool want_ctrl,
    bool want_shift,
    CaptureAltMode want_alt) {
    if (st.win || st.ctrl != want_ctrl || st.shift != want_shift) {
        return false;
    }
    const bool alt_any = st.alt_any || st.l_alt || st.r_alt || (st.alt_mode != CaptureAltMode::Off);
    switch (want_alt) {
    case CaptureAltMode::Off:
        return !alt_any;
    case CaptureAltMode::Any:
        return alt_any;
    case CaptureAltMode::Left:
        return (st.l_alt && !st.r_alt) || (!st.l_alt && !st.r_alt && st.alt_mode == CaptureAltMode::Left);
    case CaptureAltMode::Right:
        return (st.r_alt && !st.l_alt) || (!st.l_alt && !st.r_alt && st.alt_mode == CaptureAltMode::Right);
    }
    return false;
}

std::string format_hotkey_modifiers(bool ctrl, bool shift, CaptureAltMode alt_mode) {
    std::string out;
    if (ctrl) out += "Ctrl + ";
    if (shift) out += "Shift + ";
    switch (alt_mode) {
    case CaptureAltMode::Any:   out += "Alt + "; break;
    case CaptureAltMode::Left:  out += "Left Alt + "; break;
    case CaptureAltMode::Right: out += "Right Alt + "; break;
    case CaptureAltMode::Off:   break;
    }
    return out;
}

std::string format_hotkey(int vk, bool ctrl, bool shift, CaptureAltMode alt_mode) {
    if (vk == 0) {
        return "None";
    }
    return format_hotkey_modifiers(ctrl, shift, alt_mode) + key_name(vk);
}

} // namespace su
