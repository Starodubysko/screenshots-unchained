#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dxgi1_6.h>
#include <intrin.h>

#include "display_hooks.hpp"
#include "config.hpp"
#include "log.hpp"

#include <MinHook.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>

namespace su::hooks {

inline constexpr float kBt2020PrimR[2] = {0.708f, 0.292f};
inline constexpr float kBt2020PrimG[2] = {0.170f, 0.797f};
inline constexpr float kBt2020PrimB[2] = {0.131f, 0.046f};
inline constexpr float kD65White[2]    = {0.3127f, 0.3290f};
inline constexpr size_t kMaxVtableSlots = 8u;

extern std::mutex g_hook_mutex;
extern std::atomic<uint32_t> g_detour_depth;

struct DetourGuard {
    DetourGuard() noexcept {
        g_detour_depth.fetch_add(1u, std::memory_order_acq_rel);
    }
    ~DetourGuard() noexcept {
        g_detour_depth.fetch_sub(1u, std::memory_order_release);
    }
    DetourGuard(const DetourGuard &) = delete;
    DetourGuard &operator=(const DetourGuard &) = delete;
};

void record_mh_error(MH_STATUS st);
bool is_hooks_removing() noexcept;
bool is_target_hooked_locked(void *target);
bool is_target_disabled_locked(void *target);
void mark_target_disabled_locked(void *target);
bool try_reuse_existing_hook_locked(void *target);
void register_hook_target_locked(void *target);
bool is_non_nvidia_active_gpu() noexcept;

template <typename Fn>
bool install_hook_atomic_locked(
    void *target,
    Fn detour,
    std::atomic<Fn> &real_slot,
    bool *out_newly_installed = nullptr) {
    if (out_newly_installed != nullptr) {
        *out_newly_installed = false;
    }
    if (target == nullptr || detour == nullptr || is_hooks_removing()) {
        return false;
    }
    if (is_target_hooked_locked(target)) {
        return try_reuse_existing_hook_locked(target);
    }
    Fn orig = nullptr;
    const MH_STATUS cr = MH_CreateHook(
        target,
        reinterpret_cast<void *>(detour),
        reinterpret_cast<void **>(&orig));
    if (cr != MH_OK) {
        record_mh_error(cr);
        return false;
    }
    // Publish trampoline before enabling so concurrent threads entering the detour never read nullptr.
    real_slot.store(orig, std::memory_order_release);
    const MH_STATUS en = MH_EnableHook(target);
    if (en != MH_OK) {
        record_mh_error(en);
        real_slot.store(nullptr, std::memory_order_release);
        MH_RemoveHook(target);
        return false;
    }
    register_hook_target_locked(target);
    if (out_newly_installed != nullptr) {
        *out_newly_installed = true;
    }
    return true;
}

HMODULE module_from_address(void *address);
std::wstring caller_filename(void *address);
bool is_game_directory_caller(HMODULE caller);
bool is_dxgi_api(reshade::api::swapchain *sc);
HMODULE resolve_sys_dxgi(bool allow_load_library);
void update_real_display_metrics(const DXGI_OUTPUT_DESC1 &real_desc, bool log_change);
void query_primary_display_name(char *buf, size_t buf_size);
void refresh_fg_stacks_cache();
void update_render_device_vendor(reshade::api::device *dev);
void refresh_adapter_topology_from_factory(IDXGIFactory1 *factory);

void install_dxgi_output_hook(bool allow_load_library);
void install_display_config_hook(bool allow_load_library);
void clear_dxgi_hook_flags_locked();
void reset_dxgi_hook_state_locked();
void fill_dxgi_telemetry(HookTelemetry &out);
HRESULT call_real_get_desc1(IDXGIOutput6 *out6, DXGI_OUTPUT_DESC1 *desc);

void install_nvapi_hook(bool allow_load_library);
void clear_nvapi_hook_flags_locked();
void reset_nvapi_hook_state_locked();
void reset_nvapi_hdr_mode_on_destroy();
void fill_nvapi_telemetry(HookTelemetry &out);
void get_nvapi_hdr_state(int &out_mode, bool &out_explicit_off) noexcept;

void clear_swapchain_hook_flags_locked();
void reset_swapchain_hook_state_locked();
void release_swapchain_runtime_state();
void probe_initial_display_metrics(bool allow_load_library);
void fill_swapchain_telemetry(HookTelemetry &out);

} // namespace su::hooks
