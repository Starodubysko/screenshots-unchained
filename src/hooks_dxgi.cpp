#include "hooks_internal.hpp"

namespace su::hooks {

namespace {

std::atomic<bool> g_dxgi_output_hooked{false};
std::atomic<bool> g_display_config_hooked{false};
std::atomic<bool> g_dc_set_hooked{false};
std::atomic<uint32_t> g_getdesc1_calls{0};
std::atomic<uint32_t> g_dc_v1_calls{0};
std::atomic<uint32_t> g_dc_v2_calls{0};
std::atomic<uint32_t> g_dc_set_blocked{0};

using PFN_GetDesc1 = HRESULT(STDMETHODCALLTYPE *)(IDXGIOutput6 *, DXGI_OUTPUT_DESC1 *);
std::atomic<PFN_GetDesc1> real_GetDesc1{nullptr};
thread_local bool t_bypass_getdesc1_spoof = false;

HRESULT STDMETHODCALLTYPE hook_GetDesc1(IDXGIOutput6 *self, DXGI_OUTPUT_DESC1 *desc) {
    DetourGuard guard;
    const PFN_GetDesc1 orig = real_GetDesc1.load(std::memory_order_acquire);
    if (t_bypass_getdesc1_spoof) {
        return orig ? orig(self, desc) : E_FAIL;
    }
    void *const ret = _ReturnAddress();
    const HRESULT hr = orig ? orig(self, desc) : E_FAIL;
    const uint32_t n = ++g_getdesc1_calls;

    const HotSettings s = get_hot_settings();
    if (SUCCEEDED(hr) && desc != nullptr) {
        const bool already_hdr = (desc->ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
        const bool do_spoof = s.spoof_dxgi && !already_hdr;
        if (n <= 8) {
            SU_LOG("GetDesc1 #%u on %ls from %ls (real cs=%d bpc=%u peak=%.0f)%s",
                    n, desc->DeviceName, caller_filename(ret).c_str(),
                    static_cast<int>(desc->ColorSpace), desc->BitsPerColor, desc->MaxLuminance,
                    already_hdr ? " (native HDR)" : (do_spoof ? " -> HDR10" : ""));
        }
        if (do_spoof) {
            desc->ColorSpace = DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
            desc->BitsPerColor = 10;
            desc->RedPrimary[0] = kBt2020PrimR[0];
            desc->RedPrimary[1] = kBt2020PrimR[1];
            desc->GreenPrimary[0] = kBt2020PrimG[0];
            desc->GreenPrimary[1] = kBt2020PrimG[1];
            desc->BluePrimary[0] = kBt2020PrimB[0];
            desc->BluePrimary[1] = kBt2020PrimB[1];
            desc->WhitePoint[0] = kD65White[0];
            desc->WhitePoint[1] = kD65White[1];
            desc->MinLuminance = s.reported_min_nits;
            desc->MaxLuminance = s.reported_peak_nits;
            desc->MaxFullFrameLuminance = s.reported_max_fall;
        }
    }
    return hr;
}

constexpr UINT32 kDcGetAdvancedColorInfo = 9;
constexpr UINT32 kDcSetAdvancedColorState = 10;
constexpr UINT32 kDcGetAdvancedColorInfo2 = 15;
constexpr UINT32 kDcSetHdrState = 16;

struct DcHeader {
    UINT32 type;
    UINT32 size;
    LUID adapterId;
    UINT32 id;
};
struct DcAdvancedColorInfo {
    DcHeader header;
    UINT32 value;
    UINT32 colorEncoding;
    UINT32 bitsPerColorChannel;
};
struct DcAdvancedColorInfo2 {
    DcHeader header;
    UINT32 value;
    UINT32 colorEncoding;
    UINT32 bitsPerColorChannel;
    UINT32 activeColorMode;
};

using PFN_DisplayConfigGetDeviceInfo = LONG(WINAPI *)(DcHeader *);
using PFN_DisplayConfigSetDeviceInfo = LONG(WINAPI *)(DcHeader *);
std::atomic<PFN_DisplayConfigGetDeviceInfo> real_DisplayConfigGetDeviceInfo{nullptr};
std::atomic<PFN_DisplayConfigSetDeviceInfo> real_DisplayConfigSetDeviceInfo{nullptr};

LONG WINAPI hook_DisplayConfigGetDeviceInfo(DcHeader *packet) {
    DetourGuard guard;
    const PFN_DisplayConfigGetDeviceInfo orig = real_DisplayConfigGetDeviceInfo.load(std::memory_order_acquire);
    const LONG result = orig ? orig(packet) : ERROR_NOT_SUPPORTED;
    if (packet == nullptr || result != ERROR_SUCCESS || !get_hot_settings().spoof_dxgi) {
        return result;
    }

    static std::atomic<int> logged_v1{0}, logged_v2{0};
    if (packet->type == kDcGetAdvancedColorInfo && packet->size >= sizeof(DcAdvancedColorInfo)) {
        g_dc_v1_calls.fetch_add(1u, std::memory_order_relaxed);
        auto *info = reinterpret_cast<DcAdvancedColorInfo *>(packet);
        if ((info->value & 0xFu) == 0x3u) {
            return result;
        }
        if (logged_v1++ < 4) {
            SU_LOG("DisplayConfigGetDeviceInfo(INFO) real=%ld val=0x%X bpc=%u -> HDR",
                    result, info->value, info->bitsPerColorChannel);
        }
        // Clear wideColorEnforced (bit 2) and forceDisabled (bit 3); set supported (bit 0) + enabled (bit 1).
        info->value = (info->value & ~0xFu) | 0x3u;
        info->colorEncoding = 0;
        info->bitsPerColorChannel = 10;
        return ERROR_SUCCESS;
    }
    if (packet->type == kDcGetAdvancedColorInfo2 && packet->size >= sizeof(DcAdvancedColorInfo2)) {
        g_dc_v2_calls.fetch_add(1u, std::memory_order_relaxed);
        auto *info = reinterpret_cast<DcAdvancedColorInfo2 *>(packet);
        if (info->activeColorMode == 2u) {
            return result;
        }
        if (logged_v2++ < 4) {
            SU_LOG("DisplayConfigGetDeviceInfo(INFO_2) real=%ld val=0x%X mode=%u -> HDR",
                    result, info->value, info->activeColorMode);
        }
        // Set supported/active/hdrSupported/hdrUserEnabled/wcgSupported (0x73), activeColorMode = 2 (HDR).
        info->value = (info->value & ~0xFFu) | 0x73u;
        info->colorEncoding = 0;
        info->bitsPerColorChannel = 10;
        info->activeColorMode = 2;
        return ERROR_SUCCESS;
    }
    return result;
}

LONG WINAPI hook_DisplayConfigSetDeviceInfo(DcHeader *packet) {
    DetourGuard guard;
    if (packet != nullptr && !is_native_hdr_display() && get_hot_settings().spoof_dxgi) {
        if (packet->type == kDcSetAdvancedColorState || packet->type == kDcSetHdrState) {
            g_dc_set_blocked.fetch_add(1u, std::memory_order_relaxed);
            return ERROR_SUCCESS;
        }
    }
    const PFN_DisplayConfigSetDeviceInfo orig = real_DisplayConfigSetDeviceInfo.load(std::memory_order_acquire);
    return orig ? orig(packet) : ERROR_NOT_SUPPORTED;
}

} // namespace

void install_dxgi_output_hook(bool allow_load_library) {
    if (g_dxgi_output_hooked.load(std::memory_order_acquire)) {
        return;
    }

    // Perform LoadLibrary, factory creation and DXGI enumeration outside g_hook_mutex.
    HMODULE dxgi = resolve_sys_dxgi(allow_load_library);
    if (dxgi == nullptr) {
        return;
    }

    using PFN_CreateFactory1 = HRESULT(WINAPI *)(REFIID, void **);
    auto create_factory = reinterpret_cast<PFN_CreateFactory1>(GetProcAddress(dxgi, "CreateDXGIFactory1"));
    IDXGIFactory1 *factory = nullptr;
    if (create_factory == nullptr || FAILED(create_factory(__uuidof(IDXGIFactory1), reinterpret_cast<void **>(&factory)))) {
        SU_WARN("CreateDXGIFactory1 failed");
        return;
    }

    refresh_adapter_topology_from_factory(factory);

    const HMONITOR primary_mon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    IDXGIOutput6 *output6 = nullptr;
    IDXGIOutput6 *fallback_output6 = nullptr;
    for (UINT a = 0; output6 == nullptr; ++a) {
        IDXGIAdapter1 *adapter = nullptr;
        if (FAILED(factory->EnumAdapters1(a, &adapter)) || adapter == nullptr) {
            break;
        }
        for (UINT o = 0; output6 == nullptr; ++o) {
            IDXGIOutput *output = nullptr;
            if (FAILED(adapter->EnumOutputs(o, &output)) || output == nullptr) {
                break;
            }
            IDXGIOutput6 *cand = nullptr;
            if (SUCCEEDED(output->QueryInterface(__uuidof(IDXGIOutput6), reinterpret_cast<void **>(&cand))) && cand != nullptr) {
                DXGI_OUTPUT_DESC od{};
                if (primary_mon != nullptr && SUCCEEDED(output->GetDesc(&od)) && od.Monitor == primary_mon) {
                    output6 = cand;
                } else if (fallback_output6 == nullptr) {
                    fallback_output6 = cand;
                } else {
                    cand->Release();
                }
            }
            output->Release();
        }
        adapter->Release();
    }
    factory->Release();

    if (output6 == nullptr) {
        output6 = fallback_output6;
        fallback_output6 = nullptr;
    } else if (fallback_output6 != nullptr) {
        fallback_output6->Release();
    }

    if (output6 == nullptr) {
        SU_WARN("no IDXGIOutput6 available for hook");
        return;
    }

    DXGI_OUTPUT_DESC1 init_desc{};
    if (SUCCEEDED(call_real_get_desc1(output6, &init_desc))) {
        update_real_display_metrics(init_desc, false);
    }

    // IDXGIOutput6::GetDesc1 is vtable slot 27.
    void **vtbl = *reinterpret_cast<void ***>(output6);
    void *target = (vtbl != nullptr) ? vtbl[27] : nullptr;
    output6->Release();

    bool ok = false;
    bool newly_installed = false;
    {
        std::lock_guard<std::mutex> lock(g_hook_mutex);
        if (g_dxgi_output_hooked.load(std::memory_order_acquire)) {
            return;
        }
        ok = install_hook_atomic_locked(target, &hook_GetDesc1, real_GetDesc1, &newly_installed);
        if (ok) {
            g_dxgi_output_hooked.store(true, std::memory_order_release);
        }
    }

    if (ok && newly_installed) {
        SU_LOG("hooked IDXGIOutput6::GetDesc1");
    } else if (!ok) {
        SU_WARN("failed to hook IDXGIOutput6::GetDesc1");
    }
}

void install_display_config_hook(bool allow_load_library) {
    if (g_display_config_hooked.load(std::memory_order_acquire)) {
        return;
    }

    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (user32 == nullptr && allow_load_library) {
        user32 = LoadLibraryW(L"user32.dll");
    }
    if (user32 == nullptr) {
        return;
    }

    void *target_get = reinterpret_cast<void *>(GetProcAddress(user32, "DisplayConfigGetDeviceInfo"));
    void *target_set = reinterpret_cast<void *>(GetProcAddress(user32, "DisplayConfigSetDeviceInfo"));

    bool ok_get = false;
    bool newly_get = false;
    {
        std::lock_guard<std::mutex> lock(g_hook_mutex);
        if (g_display_config_hooked.load(std::memory_order_acquire)) {
            return;
        }
        ok_get = install_hook_atomic_locked(
            target_get,
            &hook_DisplayConfigGetDeviceInfo,
            real_DisplayConfigGetDeviceInfo,
            &newly_get);
        if (ok_get) {
            g_display_config_hooked.store(true, std::memory_order_release);
            if (target_set != nullptr) {
                if (install_hook_atomic_locked(target_set, &hook_DisplayConfigSetDeviceInfo, real_DisplayConfigSetDeviceInfo)) {
                    g_dc_set_hooked.store(true, std::memory_order_release);
                }
            }
        }
    }

    if (ok_get && newly_get) {
        SU_LOG("hooked DisplayConfigGetDeviceInfo");
    } else if (!ok_get) {
        SU_WARN("failed to hook DisplayConfigGetDeviceInfo");
    }
}

void clear_dxgi_hook_flags_locked() {
    g_dxgi_output_hooked.store(false, std::memory_order_release);
    g_display_config_hooked.store(false, std::memory_order_release);
    g_dc_set_hooked.store(false, std::memory_order_release);
}

void reset_dxgi_hook_state_locked() {
    real_GetDesc1.store(nullptr, std::memory_order_release);
    real_DisplayConfigGetDeviceInfo.store(nullptr, std::memory_order_release);
    real_DisplayConfigSetDeviceInfo.store(nullptr, std::memory_order_release);
}

void fill_dxgi_telemetry(HookTelemetry &out) {
    out.dxgi_output_hooked = g_dxgi_output_hooked.load(std::memory_order_acquire);
    out.display_config_hooked = g_display_config_hooked.load(std::memory_order_acquire);
    out.dc_set_hooked = g_dc_set_hooked.load(std::memory_order_acquire);
    out.getdesc1_calls = g_getdesc1_calls.load(std::memory_order_relaxed);
    out.dc_v1_calls = g_dc_v1_calls.load(std::memory_order_relaxed);
    out.dc_v2_calls = g_dc_v2_calls.load(std::memory_order_relaxed);
    out.dc_set_blocked = g_dc_set_blocked.load(std::memory_order_relaxed);
}

HRESULT call_real_get_desc1(IDXGIOutput6 *out6, DXGI_OUTPUT_DESC1 *desc) {
    if (out6 == nullptr || desc == nullptr) {
        return E_INVALIDARG;
    }
    // Dispatch through the COM vtable with spoof bypass so proxy IDXGIOutput6 wrappers stay safe.
    struct BypassGuard {
        bool prev;
        BypassGuard() noexcept : prev(t_bypass_getdesc1_spoof) { t_bypass_getdesc1_spoof = true; }
        ~BypassGuard() noexcept { t_bypass_getdesc1_spoof = prev; }
    } bypass;
    return out6->GetDesc1(desc);
}

} // namespace su::hooks
