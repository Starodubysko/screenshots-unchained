#pragma once

#include "config.hpp"

#include <reshade.hpp>
#include <cstddef>
#include <cstdint>

namespace su {

enum FgStackFlags : uint32_t {
    kFgNone = 0u,
    kFgDlss = 1u << 0,
    kFgFsr3 = 1u << 1,
    kFgXess = 1u << 2,
    kFgMfgUnlock = 1u << 3,
};

struct HookTelemetry {
    bool dxgi_output_hooked = false;
    bool display_config_hooked = false;
    bool dc_set_hooked = false;
    bool nvapi_hooked = false;
    bool swapchain_cs_hooked = false;
    bool swapchain_fs_hooked = false;
    bool swapchain_output_hooked = false;
    uint32_t hooked_vtable_count = 0;
    uint32_t fg_flags = 0;
    int game_color_space = -1;
    int actual_dwm_label = -1;
    int nvapi_hdr_mode = 0;
    uint32_t getdesc1_calls = 0;
    uint32_t optimus_output_fallbacks = 0;
    bool emulate_fullscreen_active = false;
    bool emulate_fullscreen_passive = false;
    bool emulate_fullscreen_loop_blocked = false;
    bool emulate_fullscreen_flip_guarded = false;
    bool loaded_from_dllmain = false;
    bool native_hdr_display = false;
    bool nvapi_available = false;
    float real_display_peak_nits = 0.0f;
    uint32_t real_display_bpc = 0;

    uint32_t os_major = 0;
    uint32_t os_minor = 0;
    uint32_t os_build = 0;
    uint32_t os_ubr = 0;
    uint32_t reshade_ver_major = 0;
    uint32_t reshade_ver_minor = 0;
    uint32_t reshade_ver_patch = 0;
    uint32_t gpu_vendor_id = 0;
    const char *gpu_vendor_label = "Unknown";
    bool hybrid_optimus = false;
    uint32_t adapter_count = 0;
    uint32_t monitor_count = 0;
    uint32_t sc_buffer_count = 0;
    uint32_t sc_swap_effect = 0;
    uint32_t sc_flags = 0;
    uint32_t sc_sample_count = 0;
    bool sc_windowed = true;
    uint32_t dc_v1_calls = 0;
    uint32_t dc_v2_calls = 0;
    uint32_t dc_set_blocked = 0;
    uint32_t set_cs_calls = 0;
    uint32_t set_cs_failures = 0;
    int32_t last_set_cs_hr = 0;
    int last_mh_error = 0;
    uint32_t device_init_count = 0;
    uint32_t device_destroy_count = 0;
};

void install_early_hooks(bool allow_load_library = true);
void remove_hooks();
bool has_active_hooks();
void pin_self_module();

void record_device_init(reshade::api::device *dev = nullptr);
void record_device_destroy();

struct ResizeLoopTracker {
    static constexpr uint64_t kWindowMs = 2000u;
    static constexpr uint32_t kSameDimTripCount = 4u;
    static constexpr uint32_t kRapidTripCount = 8u;

    struct Sample {
        uint64_t time_ms = 0;
        uint32_t width = 0;
        uint32_t height = 0;
    };

    Sample samples[kRapidTripCount]{};
    uint32_t count = 0;
    uint32_t head = 0;

    void reset() noexcept {
        count = 0;
        head = 0;
    }

    bool record(uint32_t width, uint32_t height, uint64_t now_ms) noexcept {
        if (width == 0u || height == 0u) {
            return false;
        }
        if (count > 0u) {
            const uint32_t newest = (head + count - 1u) % kRapidTripCount;
            if (now_ms < samples[newest].time_ms) {
                reset();
            }
        }
        while (count > 0u && (now_ms - samples[head].time_ms) > kWindowMs) {
            head = (head + 1u) % kRapidTripCount;
            --count;
        }
        if (count == kRapidTripCount) {
            head = (head + 1u) % kRapidTripCount;
            --count;
        }
        const uint32_t tail = (head + count) % kRapidTripCount;
        samples[tail] = Sample{now_ms, width, height};
        ++count;

        if (count >= kRapidTripCount) {
            return true;
        }
        uint32_t same_dim = 0;
        for (uint32_t i = 0; i < count; ++i) {
            const Sample &s = samples[(head + i) % kRapidTripCount];
            if (s.width == width && s.height == height) {
                ++same_dim;
            }
        }
        return same_dim >= kSameDimTripCount;
    }
};

enum class ResizeLoopAction : int {
    None = 0,
    EnterPassive,
    BailoutNative,
    BailoutFlipGuard,
};

inline ResizeLoopAction evaluate_resize_loop_step(
    ResizeLoopTracker &tracker,
    bool already_passive,
    bool flip_upgraded,
    uint32_t width,
    uint32_t height,
    uint64_t now_ms) noexcept {
    if (!tracker.record(width, height, now_ms)) {
        return ResizeLoopAction::None;
    }
    if (!already_passive) {
        tracker.reset();
        return ResizeLoopAction::EnterPassive;
    }
    return flip_upgraded ? ResizeLoopAction::BailoutFlipGuard : ResizeLoopAction::BailoutNative;
}

bool on_display_create_swapchain(reshade::api::device_api api, reshade::api::swapchain_desc &desc, void *hwnd);
void on_display_init_swapchain(reshade::api::swapchain *sc, bool resize);
void on_display_destroy_swapchain(reshade::api::swapchain *sc, bool resize);
void poll_borderless_emulation_health(reshade::api::swapchain *sc);

void clear_swapchain_game_colorspace(reshade::api::swapchain *sc);
SourceColorKind classify_swapchain_color(reshade::api::swapchain *sc);
void sync_swapchain_colorspace(reshade::api::swapchain *sc, SourceColorKind color_kind, bool viewfinder_srgb, bool force_scrgb_fp16);
void refresh_display_info_if_monitor_changed(reshade::api::swapchain *sc);

void set_loaded_from_dllmain(bool v);
bool is_loaded_from_dllmain();
void set_self_module(HMODULE mod);
bool is_native_hdr_display();
HookTelemetry get_hook_telemetry();

const char *dxgi_color_space_label(int dxgi_cs);
const char *nvapi_hdr_mode_label(int mode, char *buf, size_t buf_size);

} // namespace su
