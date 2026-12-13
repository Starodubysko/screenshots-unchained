#pragma once

#include <reshade.hpp>
#include <cstdint>

namespace su {

enum class SwapchainSkipReason : int {
    None = 0,
    NonD3D11,
    ModeOff,
    Not8Bit,
    Msaa,
    GdiCompatible,
    TooSmall,
    NoRtvUsage,
    InitMismatch,
};

struct SwapchainUpgradeState {
    bool upgraded = false;
    bool flip_upgraded = false;
    bool srgb_rtv_seen = false;
    reshade::api::format original_format = reshade::api::format::unknown;
    SwapchainSkipReason skip_reason = SwapchainSkipReason::None;
    uint32_t rtv_rewrites = 0;
    uint32_t srv_rewrites = 0;
    uint32_t resize_count = 0;
};

bool on_upgrade_create_swapchain(reshade::api::device_api api, reshade::api::swapchain_desc &desc, void *hwnd);
bool on_upgrade_init_swapchain(reshade::api::swapchain *sc, bool resize);
void on_upgrade_destroy_swapchain(reshade::api::swapchain *sc, bool resize);
void on_upgrade_destroy_device(reshade::api::device *dev);
bool on_upgrade_create_resource_view(
    reshade::api::device *device,
    reshade::api::resource resource,
    reshade::api::resource_usage usage_type,
    reshade::api::resource_view_desc &desc);

SwapchainUpgradeState get_swapchain_upgrade_state(reshade::api::swapchain *sc);
SwapchainUpgradeState get_swapchain_upgrade_state_for_runtime(reshade::api::effect_runtime *runtime);
bool is_native_swapchain_flip_upgraded(void *native_swapchain);
const char *swapchain_skip_reason_label(SwapchainSkipReason r);

} // namespace su
