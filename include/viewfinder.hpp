#pragma once

#include <reshade.hpp>
#include <cmath>
#include <cstdint>

namespace su {

enum class ViewfinderShaderPath : int {
    None = 0,
    Hdr10,
    ScRgb,
    SdrRepair0,
    SdrRepair1,
    SdrRepair2,
    SdrRepair3,
};

enum class ViewfinderExecPath : int {
    None = 0,
    Present,
    FinishEffects,
    OverlayFallback,
};

enum class ViewfinderInitError : int {
    None = 0,
    UnsupportedApi,
    MsaaSkipped,
    ScratchAlloc,
    BlueNoiseAlloc,
    Layout,
    Pipeline,
    Rtv,
};

struct ViewfinderTelemetry {
    uint32_t width = 0;
    uint32_t height = 0;
    reshade::api::format back_format = reshade::api::format::unknown;
    reshade::api::format back_raw_format = reshade::api::format::unknown;
    uint32_t back_samples = 1;
    uint32_t back_usage = 0;
    reshade::api::color_space reshade_cs = reshade::api::color_space::unknown;
    reshade::api::color_space swapchain_raw_cs = reshade::api::color_space::unknown;
    bool active = false;
    bool native_hdr_bypass = false;
    bool native_hdr_preview = false;
    bool sdr_repair_active = false;
    bool swapchain_upgraded = false;
    bool upgraded_srgb_rtv = false;
    uint64_t scratch_vram_bytes = 0;
    ViewfinderShaderPath active_shader_path = ViewfinderShaderPath::None;
    ViewfinderExecPath exec_hook_path = ViewfinderExecPath::None;
    ViewfinderInitError gpu_init_error = ViewfinderInitError::None;
    bool blue_noise_loaded = false;
    uint32_t cached_rtv_count = 0;
    uint32_t gpu_reinit_count = 0;
    int overlay_patch_mode = 0;
};

void set_viewfinder_blue_noise(const uint8_t *data, size_t bytes);

void on_viewfinder_init_runtime(reshade::api::effect_runtime *runtime);
void on_viewfinder_destroy_runtime(reshade::api::effect_runtime *runtime);
void on_viewfinder_destroy_swapchain(reshade::api::swapchain *sc, bool resize);
void on_viewfinder_destroy_command_queue(reshade::api::command_queue *queue);
void on_viewfinder_destroy_device(reshade::api::device *dev);
void on_viewfinder_present(reshade::api::command_queue *queue, reshade::api::swapchain *sc);
void on_viewfinder_begin_effects(
    reshade::api::effect_runtime *runtime,
    reshade::api::command_list *cmd,
    reshade::api::resource_view rtv,
    reshade::api::resource_view rtv_srgb);
void on_viewfinder_finish_effects(
    reshade::api::effect_runtime *runtime,
    reshade::api::command_list *cmd,
    reshade::api::resource_view rtv,
    reshade::api::resource_view rtv_srgb);
void on_viewfinder_overlay(reshade::api::effect_runtime *runtime);
void on_viewfinder_reshade_present(reshade::api::effect_runtime *runtime);

ViewfinderTelemetry get_viewfinder_telemetry();
const char *viewfinder_shader_path_label(ViewfinderShaderPath path);
const char *viewfinder_exec_path_label(ViewfinderExecPath path);
const char *viewfinder_init_error_label(ViewfinderInitError err);

// Guard against restoring our own scRGB overlay patch signature left behind by an unclean exit.
inline bool sanitize_saved_overlay_style(int &color_space, float &brightness) noexcept {
    if (color_space == 2 && std::isfinite(brightness) && std::fabs(brightness - 80.0f) < 0.5f) {
        color_space = 0;
        brightness = 203.0f;
        return true;
    }
    return false;
}

} // namespace su
