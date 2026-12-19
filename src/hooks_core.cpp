#include "hooks_internal.hpp"

#include <winreg.h>
#include <winver.h>

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <unordered_set>
#include <vector>

namespace su {

namespace hooks {

std::mutex g_hook_mutex;
std::atomic<uint32_t> g_detour_depth{0};

namespace {

std::unordered_set<void *> g_hooked_targets;
std::unordered_set<void *> g_disabled_targets;
std::atomic<size_t> g_hooked_target_count{0};
std::atomic<bool> g_hooks_removing{false};
std::atomic<HMODULE> g_self_hmodule{nullptr};

std::atomic<bool> g_loaded_from_dllmain{false};
std::atomic<uint32_t> g_fg_flags{kFgNone};
std::atomic<bool> g_native_hdr_display{false};
std::atomic<bool> g_nvapi_available{false};
std::atomic<float> g_real_display_peak_nits{0.0f};
std::atomic<uint32_t> g_real_display_bpc{0};

std::atomic<uint32_t> g_gpu_vendor_id{0};
std::atomic<uint32_t> g_render_device_vendor_id{0};
std::atomic<bool> g_has_nvidia_adapter{false};
std::atomic<bool> g_hybrid_optimus{false};
std::atomic<uint32_t> g_adapter_count{0};
std::atomic<uint32_t> g_monitor_count{0};

std::atomic<int> g_last_mh_error{0};
std::atomic<uint32_t> g_device_init_count{0};
std::atomic<uint32_t> g_device_destroy_count{0};

std::wstring g_game_dir_lower;
std::once_flag g_game_dir_once;

std::mutex g_display_name_mutex;
std::string g_primary_display_name = "\\\\.\\DISPLAY1";

std::once_flag g_host_version_once;
std::atomic<uint32_t> g_os_major{0};
std::atomic<uint32_t> g_os_minor{0};
std::atomic<uint32_t> g_os_build{0};
std::atomic<uint32_t> g_os_ubr{0};
std::atomic<uint32_t> g_reshade_ver_major{0};
std::atomic<uint32_t> g_reshade_ver_minor{0};
std::atomic<uint32_t> g_reshade_ver_patch{0};

std::wstring lowercase_w(std::wstring s) {
    for (wchar_t &ch : s) {
        if (ch >= L'A' && ch <= L'Z') {
            ch = static_cast<wchar_t>(ch - L'A' + L'a');
        }
    }
    return s;
}

std::wstring module_path_w(HMODULE mod) {
    std::wstring buf(MAX_PATH, L'\0');
    for (;;) {
        const DWORD n = GetModuleFileNameW(mod, buf.data(), static_cast<DWORD>(buf.size()));
        if (n == 0) {
            return {};
        }
        if (n < buf.size() - 1 || buf.size() >= 32768u) {
            buf.resize(n);
            return buf;
        }
        buf.resize(buf.size() * 2u);
    }
}

void query_reshade_file_version() {
    HMODULE rs = reshade::internal::get_reshade_module_handle();
    if (rs == nullptr) {
        return;
    }
    HRSRC rsrc = FindResourceW(rs, MAKEINTRESOURCEW(1), RT_VERSION);
    if (rsrc == nullptr) {
        return;
    }
    const DWORD sz = SizeofResource(rs, rsrc);
    HGLOBAL mem = LoadResource(rs, rsrc);
    const auto *bytes = (mem != nullptr) ? static_cast<const uint8_t *>(LockResource(mem)) : nullptr;
    if (bytes == nullptr || sz < sizeof(VS_FIXEDFILEINFO)) {
        return;
    }
    for (DWORD off = 0; off + sizeof(VS_FIXEDFILEINFO) <= sz; off += 4u) {
        VS_FIXEDFILEINFO ffi{};
        std::memcpy(&ffi, bytes + off, sizeof(ffi));
        if (ffi.dwSignature == VS_FFI_SIGNATURE) {
            g_reshade_ver_major.store(HIWORD(ffi.dwFileVersionMS), std::memory_order_relaxed);
            g_reshade_ver_minor.store(LOWORD(ffi.dwFileVersionMS), std::memory_order_relaxed);
            g_reshade_ver_patch.store(HIWORD(ffi.dwFileVersionLS), std::memory_order_relaxed);
            return;
        }
    }
}

void query_os_version() {
    struct RtlOsVersionInfoW {
        ULONG dwOSVersionInfoSize;
        ULONG dwMajorVersion;
        ULONG dwMinorVersion;
        ULONG dwBuildNumber;
        ULONG dwPlatformId;
        WCHAR szCSDVersion[128];
    };
    using PFN_RtlGetVersion = LONG(WINAPI *)(RtlOsVersionInfoW *);
    if (HMODULE ntdll = GetModuleHandleW(L"ntdll.dll")) {
        auto rtl_get_ver = reinterpret_cast<PFN_RtlGetVersion>(GetProcAddress(ntdll, "RtlGetVersion"));
        if (rtl_get_ver != nullptr) {
            RtlOsVersionInfoW vi{};
            vi.dwOSVersionInfoSize = sizeof(vi);
            if (rtl_get_ver(&vi) == 0) {
                g_os_major.store(vi.dwMajorVersion, std::memory_order_relaxed);
                g_os_minor.store(vi.dwMinorVersion, std::memory_order_relaxed);
                g_os_build.store(vi.dwBuildNumber, std::memory_order_relaxed);
            }
        }
    }

    using PFN_RegGetValueW = LSTATUS(WINAPI *)(HKEY, LPCWSTR, LPCWSTR, DWORD, LPDWORD, PVOID, LPDWORD);
    HMODULE reg_mod = GetModuleHandleW(L"kernelbase.dll");
    if (reg_mod == nullptr) {
        reg_mod = GetModuleHandleW(L"advapi32.dll");
    }
    if (reg_mod != nullptr) {
        auto reg_get_val = reinterpret_cast<PFN_RegGetValueW>(GetProcAddress(reg_mod, "RegGetValueW"));
        if (reg_get_val != nullptr) {
            DWORD ubr = 0;
            DWORD cb = sizeof(ubr);
            if (reg_get_val(
                    HKEY_LOCAL_MACHINE,
                    L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion",
                    L"UBR",
                    RRF_RT_REG_DWORD,
                    nullptr,
                    &ubr,
                    &cb) == ERROR_SUCCESS) {
                g_os_ubr.store(ubr, std::memory_order_relaxed);
            }
        }
    }
}

const char *vendor_id_label(uint32_t vendor_id) {
    switch (vendor_id) {
    case 0x10DEu: return "NVIDIA";
    case 0x1002u: return "AMD";
    case 0x8086u: return "Intel";
    case 0x0000u: return "Unknown";
    default:      return "Other";
    }
}

struct D3dkmtOpenAdapterFromLuid {
    LUID adapter_luid;
    UINT adapter_handle;
};

struct D3dkmtQueryAdapterInfo {
    UINT adapter_handle;
    UINT type;
    void *private_driver_data;
    UINT private_driver_data_size;
};

struct D3dkmtCloseAdapter {
    UINT adapter_handle;
};

using PFN_D3DKMTOpenAdapterFromLuid = LONG(WINAPI *)(D3dkmtOpenAdapterFromLuid *);
using PFN_D3DKMTQueryAdapterInfo = LONG(WINAPI *)(const D3dkmtQueryAdapterInfo *);
using PFN_D3DKMTCloseAdapter = LONG(WINAPI *)(const D3dkmtCloseAdapter *);

constexpr UINT kKmtQaiTypeAdapterType = 15u;
constexpr uint32_t kAdapterTypeRenderSupported = 1u << 0;
constexpr uint32_t kAdapterTypeSoftwareDevice = 1u << 2;
constexpr uint32_t kAdapterTypeIndirectDisplay = 1u << 6;

bool is_non_physical_wddm_adapter(LUID luid) {
    static std::atomic<PFN_D3DKMTOpenAdapterFromLuid> fn_open_a{nullptr};
    static std::atomic<PFN_D3DKMTQueryAdapterInfo> fn_query_a{nullptr};
    static std::atomic<PFN_D3DKMTCloseAdapter> fn_close_a{nullptr};
    auto fn_open = fn_open_a.load(std::memory_order_acquire);
    auto fn_query = fn_query_a.load(std::memory_order_acquire);
    auto fn_close = fn_close_a.load(std::memory_order_acquire);
    if (fn_open == nullptr || fn_query == nullptr || fn_close == nullptr) {
        // Resolve dynamically from already-loaded gdi32.dll to avoid adding a static GDI import.
        if (HMODULE gdi = GetModuleHandleW(L"gdi32.dll")) {
            fn_open = reinterpret_cast<PFN_D3DKMTOpenAdapterFromLuid>(GetProcAddress(gdi, "D3DKMTOpenAdapterFromLuid"));
            fn_query = reinterpret_cast<PFN_D3DKMTQueryAdapterInfo>(GetProcAddress(gdi, "D3DKMTQueryAdapterInfo"));
            fn_close = reinterpret_cast<PFN_D3DKMTCloseAdapter>(GetProcAddress(gdi, "D3DKMTCloseAdapter"));
            fn_open_a.store(fn_open, std::memory_order_release);
            fn_query_a.store(fn_query, std::memory_order_release);
            fn_close_a.store(fn_close, std::memory_order_release);
        }
    }
    if (fn_open == nullptr || fn_query == nullptr || fn_close == nullptr) {
        return false;
    }

    D3dkmtOpenAdapterFromLuid open_args{};
    open_args.adapter_luid = luid;
    if (fn_open(&open_args) != 0) {
        return false;
    }

    uint32_t adapter_type = 0;
    D3dkmtQueryAdapterInfo query_args{};
    query_args.adapter_handle = open_args.adapter_handle;
    query_args.type = kKmtQaiTypeAdapterType;
    query_args.private_driver_data = &adapter_type;
    query_args.private_driver_data_size = sizeof(adapter_type);
    const LONG status = fn_query(&query_args);

    D3dkmtCloseAdapter close_args{open_args.adapter_handle};
    fn_close(&close_args);

    if (status != 0) {
        return false;
    }
    return (adapter_type & (kAdapterTypeSoftwareDevice | kAdapterTypeIndirectDisplay)) != 0u ||
           (adapter_type & kAdapterTypeRenderSupported) == 0u;
}

void query_host_versions_once() {
    std::call_once(g_host_version_once, [] {
        query_os_version();
        query_reshade_file_version();
    });
}

} // namespace

void record_mh_error(MH_STATUS st) {
    if (st != MH_OK) {
        g_last_mh_error.store(static_cast<int>(st), std::memory_order_relaxed);
    }
}

bool is_hooks_removing() noexcept {
    return g_hooks_removing.load(std::memory_order_acquire);
}

bool is_target_hooked_locked(void *target) {
    return g_hooked_targets.count(target) != 0;
}

bool is_target_disabled_locked(void *target) {
    return g_disabled_targets.count(target) != 0;
}

void mark_target_disabled_locked(void *target) {
    g_disabled_targets.insert(target);
}

bool try_reuse_existing_hook_locked(void *target) {
    if (g_disabled_targets.count(target) == 0) {
        return true;
    }
    const MH_STATUS en = MH_EnableHook(target);
    if (en == MH_OK || en == MH_ERROR_ENABLED) {
        g_disabled_targets.erase(target);
        return true;
    }
    record_mh_error(en);
    return false;
}

void register_hook_target_locked(void *target) {
    g_hooked_targets.insert(target);
    g_disabled_targets.erase(target);
    g_hooked_target_count.store(g_hooked_targets.size(), std::memory_order_release);
}

bool is_non_nvidia_active_gpu() noexcept {
    const uint32_t render_vid = g_render_device_vendor_id.load(std::memory_order_relaxed);
    if (render_vid != 0u) {
        return render_vid != 0x10DEu;
    }
    const uint32_t vid = g_gpu_vendor_id.load(std::memory_order_relaxed);
    return vid != 0u && vid != 0x10DEu && !g_has_nvidia_adapter.load(std::memory_order_relaxed);
}

HMODULE module_from_address(void *address) {
    HMODULE mod = nullptr;
    GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        static_cast<LPCWSTR>(address),
        &mod);
    return mod;
}

std::wstring caller_filename(void *address) {
    if (HMODULE mod = module_from_address(address)) {
        const std::wstring full = module_path_w(mod);
        if (!full.empty()) {
            return std::filesystem::path(full).filename().wstring();
        }
    }
    return L"?";
}

bool is_game_directory_caller(HMODULE caller) {
    if (caller == nullptr ||
        caller == g_self_hmodule.load(std::memory_order_acquire) ||
        caller == reshade::internal::get_reshade_module_handle()) {
        return false;
    }
    if (caller == GetModuleHandleW(nullptr)) {
        return true;
    }
    std::call_once(g_game_dir_once, [] {
        const std::wstring exe = module_path_w(nullptr);
        if (!exe.empty()) {
            g_game_dir_lower = std::filesystem::path(exe).parent_path().wstring();
            while (g_game_dir_lower.size() > 1u &&
                   (g_game_dir_lower.back() == L'\\' || g_game_dir_lower.back() == L'/')) {
                if (g_game_dir_lower.size() == 3u && g_game_dir_lower[1] == L':') {
                    break;
                }
                g_game_dir_lower.pop_back();
            }
        }
    });
    if (g_game_dir_lower.empty()) {
        return false;
    }
    const std::wstring full = module_path_w(caller);
    if (full.empty()) {
        return false;
    }
    const std::wstring parent = std::filesystem::path(full).parent_path().wstring();
    const std::wstring fname = lowercase_w(std::filesystem::path(full).filename().wstring());
    // Exempt ReShade add-ons, graphics proxy DLLs and NVIDIA Streamline/NGX modules from Hide NVAPI.
    if (fname.ends_with(L".addon64") || fname.ends_with(L".addon") ||
        fname == L"dxgi.dll" || fname == L"d3d11.dll" || fname == L"d3d12.dll" ||
        (fname.starts_with(L"sl.") && fname.ends_with(L".dll")) ||
        (fname.starts_with(L"nvngx_") && fname.ends_with(L".dll"))) {
        return false;
    }
    if (parent.size() < g_game_dir_lower.size()) {
        return false;
    }
    if (CompareStringOrdinal(
            parent.c_str(), static_cast<int>(g_game_dir_lower.size()),
            g_game_dir_lower.c_str(), static_cast<int>(g_game_dir_lower.size()),
            TRUE) != CSTR_EQUAL) {
        return false;
    }
    if (parent.size() == g_game_dir_lower.size()) {
        return true;
    }
    if (g_game_dir_lower.back() == L'\\' || g_game_dir_lower.back() == L'/') {
        return true;
    }
    const wchar_t sep = parent[g_game_dir_lower.size()];
    return sep == L'\\' || sep == L'/';
}

bool is_dxgi_api(reshade::api::swapchain *sc) {
    if (sc == nullptr || sc->get_device() == nullptr) {
        return false;
    }
    const auto api = sc->get_device()->get_api();
    return api == reshade::api::device_api::d3d10 ||
           api == reshade::api::device_api::d3d11 ||
           api == reshade::api::device_api::d3d12;
}

HMODULE resolve_sys_dxgi(bool allow_load_library) {
    wchar_t sys[MAX_PATH] = {};
    const UINT n = GetSystemDirectoryW(sys, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) {
        return nullptr;
    }
    const std::wstring full = std::wstring(sys) + L"\\dxgi.dll";
    HMODULE mod = GetModuleHandleW(full.c_str());
    if (mod == nullptr && allow_load_library) {
        mod = LoadLibraryW(full.c_str());
    }
    return mod;
}

void update_real_display_metrics(const DXGI_OUTPUT_DESC1 &real_desc, bool log_change) {
    g_real_display_peak_nits.store(real_desc.MaxLuminance, std::memory_order_relaxed);
    g_real_display_bpc.store(real_desc.BitsPerColor, std::memory_order_relaxed);
    if (real_desc.DeviceName[0] != L'\0') {
        char ascii[64] = {};
        const int n = WideCharToMultiByte(CP_ACP, 0, real_desc.DeviceName, -1, ascii, static_cast<int>(sizeof(ascii)), nullptr, nullptr);
        if (n > 1) {
            std::lock_guard<std::mutex> lock(g_display_name_mutex);
            g_primary_display_name.assign(ascii, static_cast<size_t>(n - 1));
        }
    }
    const bool native_hdr = (real_desc.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
    const bool prev = g_native_hdr_display.exchange(native_hdr, std::memory_order_acq_rel);
    if (log_change && native_hdr != prev) {
        if (native_hdr) {
            SU_LOG("native HDR display detected on %ls (peak=%.0f nits); bypassing spoofing and viewfinder",
                   real_desc.DeviceName, real_desc.MaxLuminance);
        } else {
            SU_LOG("SDR display active on %ls (peak=%.0f nits); SDR viewfinder ready",
                   real_desc.DeviceName, real_desc.MaxLuminance);
        }
    }
}

void query_primary_display_name(char *buf, size_t buf_size) {
    if (buf == nullptr || buf_size == 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_display_name_mutex);
    std::snprintf(buf, buf_size, "%s", g_primary_display_name.c_str());
}

void refresh_fg_stacks_cache() {
    uint32_t flags = kFgNone;
    if (GetModuleHandleW(L"sl.dlss_g.dll") != nullptr || GetModuleHandleW(L"sl.interposer.dll") != nullptr) {
        flags |= kFgDlss;
    }
    if (GetModuleHandleW(L"amd_fidelityfx_framegeneration_dx12.dll") != nullptr ||
        GetModuleHandleW(L"amd_fidelityfx_loader_dx12.dll") != nullptr ||
        GetModuleHandleW(L"ffx_fsr3_x64.dll") != nullptr) {
        flags |= kFgFsr3;
    }
    if (GetModuleHandleW(L"libxess_fg.dll") != nullptr) {
        flags |= kFgXess;
    }
    if (GetModuleHandleW(L"renodx-mfgunlock.addon64") != nullptr) {
        flags |= kFgMfgUnlock;
    }
    g_fg_flags.store(flags, std::memory_order_relaxed);
}

void update_render_device_vendor(reshade::api::device *dev) {
    if (dev == nullptr) {
        return;
    }
    uint32_t vid = 0;
    if (dev->get_property(reshade::api::device_properties::vendor_id, &vid) && vid != 0u && vid != 0x1414u) {
        g_render_device_vendor_id.store(vid, std::memory_order_relaxed);
        g_gpu_vendor_id.store(vid, std::memory_order_relaxed);
    }
}

void refresh_adapter_topology_from_factory(IDXGIFactory1 *factory) {
    if (factory == nullptr) {
        return;
    }
    uint32_t hw_adapters = 0;
    uint32_t total_monitors = 0;
    uint32_t primary_vendor = 0;
    bool has_nvidia = false;
    bool saw_zero_out_hw = false;
    bool saw_nonzero_out_hw = false;

    for (UINT a = 0; ; ++a) {
        IDXGIAdapter1 *adapter = nullptr;
        if (FAILED(factory->EnumAdapters1(a, &adapter)) || adapter == nullptr) {
            break;
        }
        DXGI_ADAPTER_DESC1 desc{};
        const bool have_desc = SUCCEEDED(adapter->GetDesc1(&desc));
        const bool is_non_physical = !have_desc ||
                                     ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0u) ||
                                     desc.VendorId == 0x1414u ||
                                     desc.VendorId == 0u ||
                                     is_non_physical_wddm_adapter(desc.AdapterLuid);
        uint32_t out_count = 0;
        for (UINT o = 0; ; ++o) {
            IDXGIOutput *output = nullptr;
            if (FAILED(adapter->EnumOutputs(o, &output)) || output == nullptr) {
                break;
            }
            ++out_count;
            output->Release();
        }
        adapter->Release();

        total_monitors += out_count;
        if (!is_non_physical) {
            ++hw_adapters;
            if (desc.VendorId == 0x10DEu) {
                has_nvidia = true;
            }
            if (primary_vendor == 0u) {
                primary_vendor = desc.VendorId;
            }
            if (out_count == 0u) {
                saw_zero_out_hw = true;
            } else {
                saw_nonzero_out_hw = true;
            }
        }
    }

    g_has_nvidia_adapter.store(has_nvidia, std::memory_order_relaxed);
    if (primary_vendor != 0u && g_render_device_vendor_id.load(std::memory_order_relaxed) == 0u) {
        g_gpu_vendor_id.store(primary_vendor, std::memory_order_relaxed);
    }
    g_adapter_count.store(hw_adapters, std::memory_order_relaxed);
    g_monitor_count.store(total_monitors, std::memory_order_relaxed);
    g_hybrid_optimus.store(saw_zero_out_hw && saw_nonzero_out_hw, std::memory_order_relaxed);
}

} // namespace hooks

void install_early_hooks(bool allow_load_library) {
    hooks::query_host_versions_once();
    hooks::refresh_fg_stacks_cache();

    const bool nv_avail = (GetModuleHandleW(L"nvapi64.dll") != nullptr) ||
                          (SearchPathW(nullptr, L"nvapi64.dll", nullptr, 0, nullptr, nullptr) != 0);
    hooks::g_nvapi_available.store(nv_avail, std::memory_order_release);

    const HotSettings s = get_hot_settings();
    if (s.spoof_dxgi) {
        hooks::install_dxgi_output_hook(allow_load_library);
        hooks::install_display_config_hook(allow_load_library);
    } else {
        hooks::probe_initial_display_metrics(allow_load_library);
    }
    if (nv_avail && (s.spoof_nvapi || s.hide_nvapi) && !hooks::is_non_nvidia_active_gpu()) {
        hooks::install_nvapi_hook(allow_load_library);
    }
    if (has_active_hooks()) {
        // Pin outside DllMain once any detour is live so FreeLibrary cannot unmap active trampolines.
        pin_self_module();
    }
}

void remove_hooks() {
    std::vector<void *> targets;
    {
        std::lock_guard<std::mutex> lock(hooks::g_hook_mutex);
        // Block concurrent hook installation while draining active detours.
        hooks::g_hooks_removing.store(true, std::memory_order_release);
        targets.assign(hooks::g_hooked_targets.begin(), hooks::g_hooked_targets.end());
        for (void *t : targets) {
            MH_DisableHook(t);
            hooks::g_disabled_targets.insert(t);
        }
    }

    // Wait briefly for threads already inside C++ detours to exit before freeing trampolines.
    for (int i = 0; i < 200 && hooks::g_detour_depth.load(std::memory_order_acquire) > 0u; ++i) {
        Sleep(i < 50 ? 0u : 1u);
    }

    const bool drained = (hooks::g_detour_depth.load(std::memory_order_acquire) == 0u);
    if (!drained) {
        // Pin module and keep trampolines intact so blocked in-flight detours return safely.
        pin_self_module();
    }

    {
        std::lock_guard<std::mutex> lock(hooks::g_hook_mutex);
        if (drained) {
            for (void *t : targets) {
                MH_RemoveHook(t);
            }
            hooks::g_hooked_targets.clear();
            hooks::g_disabled_targets.clear();
            hooks::g_hooked_target_count.store(0, std::memory_order_release);
            hooks::reset_dxgi_hook_state_locked();
            hooks::reset_nvapi_hook_state_locked();
            hooks::reset_swapchain_hook_state_locked();
        }
        hooks::clear_dxgi_hook_flags_locked();
        hooks::clear_nvapi_hook_flags_locked();
        hooks::clear_swapchain_hook_flags_locked();
        hooks::g_hooks_removing.store(false, std::memory_order_release);
    }

    hooks::release_swapchain_runtime_state();
}

bool has_active_hooks() {
    return hooks::g_hooked_target_count.load(std::memory_order_acquire) > 0u;
}

void pin_self_module() {
    static std::atomic<bool> pinned{false};
    if (pinned.load(std::memory_order_acquire)) {
        return;
    }
    HMODULE dummy = nullptr;
    if (GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
            reinterpret_cast<LPCWSTR>(&pin_self_module),
            &dummy)) {
        pinned.store(true, std::memory_order_release);
    }
}

void record_device_init(reshade::api::device *dev) {
    hooks::g_device_init_count.fetch_add(1u, std::memory_order_relaxed);
    hooks::update_render_device_vendor(dev);
}

void record_device_destroy() {
    hooks::g_device_destroy_count.fetch_add(1u, std::memory_order_relaxed);
}

void set_loaded_from_dllmain(bool v) {
    hooks::g_loaded_from_dllmain.store(v, std::memory_order_release);
}

bool is_loaded_from_dllmain() {
    return hooks::g_loaded_from_dllmain.load(std::memory_order_acquire);
}

void set_self_module(HMODULE mod) {
    hooks::g_self_hmodule.store(mod, std::memory_order_release);
}

bool is_native_hdr_display() {
    return hooks::g_native_hdr_display.load(std::memory_order_acquire);
}

HookTelemetry get_hook_telemetry() {
    hooks::query_host_versions_once();

    HookTelemetry t;
    t.fg_flags = hooks::g_fg_flags.load(std::memory_order_relaxed);
    t.loaded_from_dllmain = hooks::g_loaded_from_dllmain.load(std::memory_order_acquire);
    t.native_hdr_display = hooks::g_native_hdr_display.load(std::memory_order_acquire);
    t.nvapi_available = hooks::g_nvapi_available.load(std::memory_order_acquire);
    t.real_display_peak_nits = hooks::g_real_display_peak_nits.load(std::memory_order_relaxed);
    t.real_display_bpc = hooks::g_real_display_bpc.load(std::memory_order_relaxed);

    t.os_major = hooks::g_os_major.load(std::memory_order_relaxed);
    t.os_minor = hooks::g_os_minor.load(std::memory_order_relaxed);
    t.os_build = hooks::g_os_build.load(std::memory_order_relaxed);
    t.os_ubr = hooks::g_os_ubr.load(std::memory_order_relaxed);
    t.reshade_ver_major = hooks::g_reshade_ver_major.load(std::memory_order_relaxed);
    t.reshade_ver_minor = hooks::g_reshade_ver_minor.load(std::memory_order_relaxed);
    t.reshade_ver_patch = hooks::g_reshade_ver_patch.load(std::memory_order_relaxed);

    t.gpu_vendor_id = hooks::g_gpu_vendor_id.load(std::memory_order_relaxed);
    t.gpu_vendor_label = hooks::vendor_id_label(t.gpu_vendor_id);
    t.hybrid_optimus = hooks::g_hybrid_optimus.load(std::memory_order_relaxed);
    t.adapter_count = hooks::g_adapter_count.load(std::memory_order_relaxed);
    t.monitor_count = hooks::g_monitor_count.load(std::memory_order_relaxed);

    t.last_mh_error = hooks::g_last_mh_error.load(std::memory_order_relaxed);
    t.device_init_count = hooks::g_device_init_count.load(std::memory_order_relaxed);
    t.device_destroy_count = hooks::g_device_destroy_count.load(std::memory_order_relaxed);

    hooks::fill_dxgi_telemetry(t);
    hooks::fill_nvapi_telemetry(t);
    hooks::fill_swapchain_telemetry(t);
    return t;
}

const char *dxgi_color_space_label(int dxgi_cs) {
    switch (dxgi_cs) {
    case -1: return "Default";
    case 0:  return "sRGB (SDR)";
    case 1:  return "scRGB (Linear, BT.709)";
    case 12: return "HDR10 (PQ, BT.2020)";
    case 19: return "HLG (BT.2020)";
    default: return "Other";
    }
}

const char *nvapi_hdr_mode_label(int mode, char *buf, size_t buf_size) {
    if (mode == 0) {
        return "Off";
    }
    if (mode == 2) {
        return "scRGB";
    }
    if (mode == 5) {
        return "HDR10";
    }
    if (buf != nullptr && buf_size > 0) {
        std::snprintf(buf, buf_size, "Mode %d", mode);
        return buf;
    }
    return "Other";
}

} // namespace su
