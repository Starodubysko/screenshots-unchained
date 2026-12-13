#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

// Required before reshade.hpp so register_addon initializes the ImGui function table.
#include <imgui.h>
#include <reshade.hpp>
#include <MinHook.h>

#include "capture.hpp"
#include "config.hpp"
#include "depth_capture.hpp"
#include "display_hooks.hpp"
#include "log.hpp"
#include "su_version.h"
#include "swapchain_upgrade.hpp"
#include "ui.hpp"
#include "viewfinder.hpp"

#include <atomic>
#include <cwchar>
#include <iterator>
#include <mutex>
#include <string>

extern "C" __declspec(dllexport) const char *NAME = "Screenshots Unchained v" SU_VERSION_STR;
extern "C" __declspec(dllexport) const char *DESCRIPTION =
    "HDR rendering even when the monitor disagrees, a live SDR viewfinder and background PNG, JXL and OpenEXR capture.";

namespace su {

namespace {

HMODULE g_self_module = nullptr;
std::mutex g_device_lifecycle_mutex;
int g_active_devices = 0;
std::atomic<bool> g_shutting_down{false};
std::atomic<bool> g_mh_initialized{false};
std::atomic<bool> g_auto_early_load_attempted{false};
bool g_registered = false;

constexpr const wchar_t *kDeferredEarlyLoadEnv = L"SU_DEFERRED_EARLY_LOAD_PID";
constexpr size_t kBlueNoiseBytes = 512u * 256u * 4u;

void init_blue_noise_assets(HMODULE module) {
    HRSRC res = FindResourceW(module, L"BLUENOISE_RGBA", MAKEINTRESOURCEW(10));
    if (res == nullptr) {
        return;
    }
    HGLOBAL h = LoadResource(module, res);
    const auto *ptr = static_cast<const uint8_t *>(LockResource(h));
    const DWORD sz = SizeofResource(module, res);
    if (ptr != nullptr && sz == kBlueNoiseBytes) {
        set_viewfinder_blue_noise(ptr, sz);
        set_blue_noise_data(ptr, sz);
    }
}

bool is_deferred_early_load_for_this_process() {
    wchar_t cur[32] = {};
    const DWORD n = GetEnvironmentVariableW(kDeferredEarlyLoadEnv, cur, static_cast<DWORD>(std::size(cur)));
    if (n == 0 || n >= std::size(cur)) {
        return false;
    }
    wchar_t expected[32] = {};
    swprintf_s(expected, L"%lu", GetCurrentProcessId());
    return std::wcscmp(cur, expected) == 0;
}

void mark_deferred_early_load_for_this_process() {
    wchar_t pid[32] = {};
    swprintf_s(pid, L"%lu", GetCurrentProcessId());
    SetEnvironmentVariableW(kDeferredEarlyLoadEnv, pid);
}

void try_auto_register_early_load() {
    if (is_loaded_from_dllmain() || g_auto_early_load_attempted.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    const HotSettings hs = get_hot_settings();
    if (!hs.early_load_opt_out) {
        const std::string fname = get_self_addon_filename();
        if (ensure_early_load_configured(fname, true)) {
            mark_deferred_early_load_for_this_process();
            SU_LOG("registered %s in [ADDON] LoadFromDllMain (active on next launch)", fname.c_str());
        }
    }
}

void on_init_device(reshade::api::device *dev) {
    if (g_shutting_down.load(std::memory_order_acquire)) {
        return;
    }
    ensure_settings_loaded(nullptr);
    try_auto_register_early_load();
    record_device_init(dev);
    std::lock_guard<std::mutex> lock(g_device_lifecycle_mutex);
    ++g_active_devices;
    install_early_hooks(true);
}

void on_init_runtime(reshade::api::effect_runtime *runtime) {
    on_depth_init_runtime(runtime);
    on_viewfinder_init_runtime(runtime);
    try_auto_register_early_load();
}

void on_destroy_runtime(reshade::api::effect_runtime *runtime) {
    on_unchained_destroy_runtime(runtime);
    on_depth_destroy_runtime(runtime);
    on_viewfinder_destroy_runtime(runtime);
}

void on_destroy_device(reshade::api::device *dev) {
    on_capture_destroy_device(dev);
    on_depth_destroy_device(dev);
    on_viewfinder_destroy_device(dev);
    on_upgrade_destroy_device(dev);
    record_device_destroy();
    std::lock_guard<std::mutex> lock(g_device_lifecycle_mutex);
    if (g_active_devices > 0) {
        --g_active_devices;
    }
    if (g_active_devices == 0) {
        if (!is_loaded_from_dllmain()) {
            remove_hooks();
        } else if (has_active_hooks()) {
            // Pin before ReShade unloads the DLL so early-load detours never trap on unmapped pages.
            pin_self_module();
        }
    }
}

bool on_create_swapchain(reshade::api::device_api api, reshade::api::swapchain_desc &desc, void *hwnd) {
    bool modified = false;
    modified |= on_display_create_swapchain(api, desc, hwnd);
    modified |= on_upgrade_create_swapchain(api, desc, hwnd);
    return modified;
}

void on_init_swapchain(reshade::api::swapchain *sc, bool resize) {
    const bool upgraded = on_upgrade_init_swapchain(sc, resize);
    on_display_init_swapchain(sc, resize);
    if (upgraded) {
        clear_swapchain_game_colorspace(sc);
    }
}

void on_destroy_swapchain(reshade::api::swapchain *sc, bool resize) {
    on_capture_destroy_swapchain(sc, resize);
    on_depth_destroy_swapchain(sc);
    on_viewfinder_destroy_swapchain(sc, resize);
    on_upgrade_destroy_swapchain(sc, resize);
    on_display_destroy_swapchain(sc, resize);
}

void on_destroy_command_queue(reshade::api::command_queue *queue) {
    on_capture_destroy_command_queue(queue);
    on_depth_destroy_command_queue(queue);
    on_viewfinder_destroy_command_queue(queue);
}

void on_present(
    reshade::api::command_queue *queue,
    reshade::api::swapchain *sc,
    const reshade::api::rect *,
    const reshade::api::rect *,
    uint32_t,
    const reshade::api::rect *) {
    on_viewfinder_present(queue, sc);
}

void on_overlay(reshade::api::effect_runtime *runtime) {
    on_viewfinder_overlay(runtime);
    draw_unchained_window(runtime);
    draw_unchained_hud(runtime);
}

bool register_with_reshade() {
    if (!reshade::register_addon(g_self_module)) {
        return false;
    }
    reshade::register_event<reshade::addon_event::init_device>(on_init_device);
    reshade::register_event<reshade::addon_event::destroy_device>(on_destroy_device);
    reshade::register_event<reshade::addon_event::create_swapchain>(on_create_swapchain);
    reshade::register_event<reshade::addon_event::init_swapchain>(on_init_swapchain);
    reshade::register_event<reshade::addon_event::destroy_swapchain>(on_destroy_swapchain);
    reshade::register_event<reshade::addon_event::create_resource_view>(on_upgrade_create_resource_view);
    reshade::register_event<reshade::addon_event::init_effect_runtime>(on_init_runtime);
    reshade::register_event<reshade::addon_event::destroy_effect_runtime>(on_destroy_runtime);
    reshade::register_event<reshade::addon_event::destroy_command_queue>(on_destroy_command_queue);
    reshade::register_event<reshade::addon_event::present>(on_present);
    reshade::register_event<reshade::addon_event::reshade_begin_effects>(on_viewfinder_begin_effects);
    reshade::register_event<reshade::addon_event::reshade_finish_effects>(on_viewfinder_finish_effects);
    reshade::register_event<reshade::addon_event::reshade_present>(on_viewfinder_reshade_present);
    reshade::register_event<reshade::addon_event::reshade_overlay>(on_overlay);
    reshade::register_event<reshade::addon_event::reshade_open_overlay>(on_unchained_open_overlay);

    reshade::register_overlay(nullptr, draw_unchained_addons);
    return true;
}

DWORD WINAPI early_init_thread(LPVOID param) {
    if (!g_shutting_down.load(std::memory_order_acquire)) {
        ensure_settings_loaded(nullptr);
        // Avoid LoadLibrary during startup loader-lock contention with other proxy DLLs.
        install_early_hooks(false);
        if (has_active_hooks()) {
            // Pin before dropping our thread refcount so early-load hooks cannot unmap before device creation.
            pin_self_module();
        }
    }
    FreeLibraryAndExitThread(static_cast<HMODULE>(param), 0);
}

void spawn_early_init_thread() {
    HMODULE pinned = nullptr;
    if (!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
            reinterpret_cast<LPCWSTR>(&spawn_early_init_thread),
            &pinned)) {
        return;
    }
    if (HANDLE t = CreateThread(nullptr, 0, early_init_thread, pinned, 0, nullptr)) {
        CloseHandle(t);
    } else {
        FreeLibrary(pinned);
    }
}

} // namespace

} // namespace su

using namespace su;

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID lpvReserved) {
    switch (reason) {
    case DLL_PROCESS_ATTACH: {
        DisableThreadLibraryCalls(module);
        g_self_module = module;
        set_self_module(module);
        set_reshade_alive(true);
        if (!register_with_reshade()) {
            HMODULE rs_mod = reshade::internal::get_reshade_module_handle();
            if (rs_mod == nullptr || GetProcAddress(rs_mod, "ReShadeLogMessage") == nullptr) {
                return FALSE;
            }
            return TRUE;
        }
        g_registered = true;
        init_blue_noise_assets(module);
        if (MH_Initialize() == MH_OK) {
            g_mh_initialized.store(true, std::memory_order_release);
        }
        const bool early = !is_deferred_early_load_for_this_process() &&
                           is_addon_listed_in_early_load_ini(get_self_addon_filename());
        set_loaded_from_dllmain(early);
        if (early) {
            spawn_early_init_thread();
        } else {
            // Ensure later lazy reloads in the same PID never misidentify as DllMain early loads.
            mark_deferred_early_load_for_this_process();
        }
        break;
    }
    case DLL_PROCESS_DETACH: {
        g_shutting_down.store(true, std::memory_order_release);
        const bool was_reshade_alive = exchange_reshade_alive(false);
        if (!g_registered || lpvReserved != nullptr) {
            break;
        }
        shutdown_capture_worker();
        if (was_reshade_alive) {
            reshade::unregister_event<reshade::addon_event::reshade_begin_effects>(on_viewfinder_begin_effects);
            reshade::unregister_addon(module);
        }
        // Never invoke MH_DisableHook/SuspendThread under the OS loader lock if hooks remain active;
        // pin the module instead so live detours cannot trap on unmapped pages.
        if (has_active_hooks()) {
            pin_self_module();
        } else if (g_mh_initialized.exchange(false, std::memory_order_acq_rel)) {
            MH_Uninitialize();
        }
        break;
    }
    }
    return TRUE;
}
