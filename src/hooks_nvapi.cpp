#include "hooks_internal.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace su::hooks {

namespace {

std::atomic<bool> g_nvapi_hooked{false};
std::atomic<int> g_nvapi_hdr_mode{0};
std::atomic<bool> g_nvapi_explicit_off{false};

using NvU32 = uint32_t;
using NvU16 = uint16_t;
using NvAPI_Status = int;
constexpr NvAPI_Status kNvApiOk = 0;
constexpr NvU32 kFakeOptimusDisplayId = 0x80061082u;
void *const kFakeNvDisplayHandle = reinterpret_cast<void *>(static_cast<uintptr_t>(0x1u));

constexpr unsigned kIdGetHdrCapabilities = 0x84F2A8DFu;
constexpr unsigned kIdHdrColorControl = 0x351DA224u;
constexpr unsigned kIdGetDisplayIdByDisplayName = 0xAE457190u;
constexpr unsigned kIdEnumNvidiaDisplayHandle = 0x9ABDD40Du;
constexpr unsigned kIdGetAssociatedNvidiaDisplayName = 0x22A78B05u;
constexpr unsigned kIdGetGdiPrimaryDisplayId = 0x1E9D8A31u;

struct NvHdrCapsHead {
    NvU32 version;
    NvU32 flags;
    NvU32 static_metadata_descriptor_id;
    NvU16 prim[8];
    NvU16 max_luminance;
    NvU16 min_luminance;
    NvU16 max_frame_average;
};

struct NvHdrColorHead {
    NvU32 version;
    NvU32 cmd;
    NvU32 hdrMode;
    NvU32 static_metadata_descriptor_id;
    NvU16 mastering[12];
};

struct NvHdrColorV2 {
    NvHdrColorHead head;
    NvU32 hdrColorFormat;
    NvU32 hdrDynamicRange;
    NvU32 hdrBpc;
};

using PFN_nvapi_QueryInterface = void *(__cdecl *)(unsigned);
using PFN_GetHdrCapabilities = NvAPI_Status(__cdecl *)(NvU32, NvHdrCapsHead *);
using PFN_HdrColorControl = NvAPI_Status(__cdecl *)(NvU32, NvHdrColorHead *);
using PFN_GetDisplayIdByDisplayName = NvAPI_Status(__cdecl *)(const char *, NvU32 *);
using PFN_EnumNvidiaDisplayHandle = NvAPI_Status(__cdecl *)(NvU32, void **);
using PFN_GetAssociatedNvidiaDisplayName = NvAPI_Status(__cdecl *)(void *, char *);
using PFN_GetGdiPrimaryDisplayId = NvAPI_Status(__cdecl *)(NvU32 *);

std::atomic<PFN_nvapi_QueryInterface> real_nvapi_QueryInterface{nullptr};
std::atomic<PFN_GetHdrCapabilities> real_GetHdrCapabilities{nullptr};
std::atomic<PFN_HdrColorControl> real_HdrColorControl{nullptr};
std::atomic<PFN_GetDisplayIdByDisplayName> real_GetDisplayIdByDisplayName{nullptr};
std::atomic<PFN_EnumNvidiaDisplayHandle> real_EnumNvidiaDisplayHandle{nullptr};
std::atomic<PFN_GetAssociatedNvidiaDisplayName> real_GetAssociatedNvidiaDisplayName{nullptr};
std::atomic<PFN_GetGdiPrimaryDisplayId> real_GetGdiPrimaryDisplayId{nullptr};

NvHdrColorV2 g_nv_last_set{};
size_t g_nv_last_set_size = 0;
std::mutex g_nv_mutex;

constexpr NvU32 kMaxNvStructBytes = 4096u;

NvU16 to_nv_prim(float v) { return static_cast<NvU16>(std::lround(v * 50000.0f)); }
NvU16 clamp_u16(float v) {
    if (!std::isfinite(v)) {
        return 0u;
    }
    return static_cast<NvU16>(std::clamp(std::round(v), 0.0f, 65535.0f));
}

NvAPI_Status __cdecl hook_GetHdrCapabilities(NvU32 displayId, NvHdrCapsHead *caps) {
    DetourGuard guard;
    const PFN_GetHdrCapabilities orig = real_GetHdrCapabilities.load(std::memory_order_acquire);
    if (is_non_nvidia_active_gpu()) {
        if (displayId == kFakeOptimusDisplayId) {
            return -1;
        }
        return orig ? orig(displayId, caps) : -1;
    }
    const HotSettings s = get_hot_settings();
    const bool native_hdr = is_native_hdr_display();
    const NvAPI_Status status = (displayId == kFakeOptimusDisplayId)
        ? -1
        : (orig ? orig(displayId, caps) : -1);
    if (native_hdr || caps == nullptr) {
        return status;
    }
    const NvU32 size = caps->version & 0xFFFFu;
    if (!s.spoof_nvapi || size < sizeof(NvHdrCapsHead) || size > kMaxNvStructBytes) {
        return status;
    }
    if (status != kNvApiOk) {
        std::memset(reinterpret_cast<char *>(caps) + sizeof(NvU32), 0, size - sizeof(NvU32));
    }
    caps->flags = (1u << 0) | (1u << 4);
    caps->static_metadata_descriptor_id = 0;
    const float prim[8] = {
        kBt2020PrimR[0], kBt2020PrimR[1],
        kBt2020PrimG[0], kBt2020PrimG[1],
        kBt2020PrimB[0], kBt2020PrimB[1],
        kD65White[0], kD65White[1]
    };
    for (int i = 0; i < 8; ++i) {
        caps->prim[i] = to_nv_prim(prim[i]);
    }
    caps->max_luminance = clamp_u16(s.reported_peak_nits);
    caps->min_luminance = clamp_u16(s.reported_min_nits * 10000.0f);
    caps->max_frame_average = clamp_u16(s.reported_max_fall);
    return kNvApiOk;
}

NvAPI_Status __cdecl hook_HdrColorControl(NvU32 displayId, NvHdrColorHead *data) {
    DetourGuard guard;
    const PFN_HdrColorControl orig = real_HdrColorControl.load(std::memory_order_acquire);
    if (is_non_nvidia_active_gpu()) {
        if (displayId == kFakeOptimusDisplayId) {
            return -1;
        }
        return orig ? orig(displayId, data) : -1;
    }
    const HotSettings s = get_hot_settings();
    const bool native_hdr = is_native_hdr_display();
    if (native_hdr || !s.spoof_nvapi || data == nullptr) {
        if (displayId == kFakeOptimusDisplayId) {
            return -1;
        }
        return orig ? orig(displayId, data) : -1;
    }
    const NvU32 size = data->version & 0xFFFFu;
    if (size < sizeof(NvHdrColorHead) || size > kMaxNvStructBytes) {
        if (displayId == kFakeOptimusDisplayId) {
            return -1;
        }
        return orig ? orig(displayId, data) : -1;
    }
    if (data->cmd == 1) {
        std::lock_guard<std::mutex> lock(g_nv_mutex);
        const size_t copy_bytes = std::min<size_t>(size, sizeof(NvHdrColorV2));
        std::memset(&g_nv_last_set, 0, sizeof(g_nv_last_set));
        std::memcpy(&g_nv_last_set, data, copy_bytes);
        g_nv_last_set_size = copy_bytes;
        const int mode = static_cast<int>(data->hdrMode);
        g_nvapi_hdr_mode.store(mode, std::memory_order_release);
        g_nvapi_explicit_off.store(mode == 0, std::memory_order_release);
        return kNvApiOk;
    }
    if (data->cmd != 0) {
        if (displayId == kFakeOptimusDisplayId) {
            return -1;
        }
        return orig ? orig(displayId, data) : -1;
    }

    bool orig_ok = false;
    if (displayId != kFakeOptimusDisplayId && orig != nullptr) {
        orig_ok = (orig(displayId, data) == kNvApiOk);
    }
    if (!orig_ok) {
        // Zero output fields after version + cmd so V2 tail bytes never return stack garbage.
        const size_t hdr_prefix = sizeof(NvU32) * 2u;
        std::memset(reinterpret_cast<char *>(data) + hdr_prefix, 0, size - hdr_prefix);
    }

    std::lock_guard<std::mutex> lock(g_nv_mutex);
    const int mode = g_nvapi_hdr_mode.load(std::memory_order_acquire);
    data->hdrMode = static_cast<NvU32>(mode);
    if (mode != 0) {
        data->static_metadata_descriptor_id = g_nv_last_set.head.static_metadata_descriptor_id;
        std::memcpy(data->mastering, g_nv_last_set.head.mastering, sizeof(data->mastering));
        if (size >= sizeof(NvHdrColorV2) && g_nv_last_set_size >= sizeof(NvHdrColorV2)) {
            auto *v2 = reinterpret_cast<NvHdrColorV2 *>(data);
            v2->hdrColorFormat = g_nv_last_set.hdrColorFormat;
            v2->hdrDynamicRange = g_nv_last_set.hdrDynamicRange;
            v2->hdrBpc = g_nv_last_set.hdrBpc;
        }
    }
    return kNvApiOk;
}

NvAPI_Status __cdecl hook_GetDisplayIdByDisplayName(const char *name, NvU32 *id) {
    DetourGuard guard;
    const PFN_GetDisplayIdByDisplayName orig = real_GetDisplayIdByDisplayName.load(std::memory_order_acquire);
    const NvAPI_Status status = orig ? orig(name, id) : -1;
    if (is_non_nvidia_active_gpu() || is_native_hdr_display() || status == kNvApiOk ||
        name == nullptr || name[0] == '\0' || id == nullptr || !get_hot_settings().spoof_nvapi) {
        return status;
    }
    DEVMODEA dm{};
    dm.dmSize = sizeof(dm);
    if (EnumDisplaySettingsExA(name, ENUM_CURRENT_SETTINGS, &dm, 0) == FALSE) {
        return status;
    }
    *id = kFakeOptimusDisplayId;
    return kNvApiOk;
}

NvAPI_Status __cdecl hook_EnumNvidiaDisplayHandle(NvU32 thisEnum, void **handle) {
    DetourGuard guard;
    const PFN_EnumNvidiaDisplayHandle orig = real_EnumNvidiaDisplayHandle.load(std::memory_order_acquire);
    const NvAPI_Status status = orig ? orig(thisEnum, handle) : -1;
    if (is_non_nvidia_active_gpu() || status == kNvApiOk || handle == nullptr || thisEnum != 0 ||
        is_native_hdr_display() || !get_hot_settings().spoof_nvapi) {
        return status;
    }
    *handle = kFakeNvDisplayHandle;
    return kNvApiOk;
}

NvAPI_Status __cdecl hook_GetAssociatedNvidiaDisplayName(void *dispHandle, char *displayName) {
    DetourGuard guard;
    // Never forward the synthetic Optimus handle sentinel into nvapi64.dll.
    if (dispHandle == kFakeNvDisplayHandle) {
        if (!is_non_nvidia_active_gpu() && displayName != nullptr &&
            !is_native_hdr_display() && get_hot_settings().spoof_nvapi) {
            query_primary_display_name(displayName, 64);
            return kNvApiOk;
        }
        return -1;
    }
    const PFN_GetAssociatedNvidiaDisplayName orig = real_GetAssociatedNvidiaDisplayName.load(std::memory_order_acquire);
    return orig ? orig(dispHandle, displayName) : -1;
}

NvAPI_Status __cdecl hook_GetGdiPrimaryDisplayId(NvU32 *displayId) {
    DetourGuard guard;
    const PFN_GetGdiPrimaryDisplayId orig = real_GetGdiPrimaryDisplayId.load(std::memory_order_acquire);
    const NvAPI_Status status = orig ? orig(displayId) : -1;
    if (is_non_nvidia_active_gpu() || status == kNvApiOk || displayId == nullptr ||
        is_native_hdr_display() || !get_hot_settings().spoof_nvapi) {
        return status;
    }
    *displayId = kFakeOptimusDisplayId;
    return kNvApiOk;
}

template <typename Fn>
void hook_nvapi_fn(void *fn, Fn detour, std::atomic<Fn> &real_slot) {
    if (fn == nullptr || !g_nvapi_hooked.load(std::memory_order_acquire) || is_hooks_removing()) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_hook_mutex);
    if (!g_nvapi_hooked.load(std::memory_order_acquire)) {
        return;
    }
    install_hook_atomic_locked(fn, detour, real_slot);
}

void *__cdecl hook_nvapi_QueryInterface(unsigned id) {
    DetourGuard guard;
    if (!is_non_nvidia_active_gpu() && get_hot_settings().hide_nvapi) {
        void *const ret = _ReturnAddress();
        if (is_game_directory_caller(module_from_address(ret))) {
            return nullptr;
        }
    }
    const PFN_nvapi_QueryInterface orig = real_nvapi_QueryInterface.load(std::memory_order_acquire);
    void *fn = orig ? orig(id) : nullptr;
    if (fn == nullptr) {
        return nullptr;
    }
    switch (id) {
    case kIdGetHdrCapabilities:
        hook_nvapi_fn(fn, &hook_GetHdrCapabilities, real_GetHdrCapabilities);
        break;
    case kIdHdrColorControl:
        hook_nvapi_fn(fn, &hook_HdrColorControl, real_HdrColorControl);
        break;
    case kIdGetDisplayIdByDisplayName:
        hook_nvapi_fn(fn, &hook_GetDisplayIdByDisplayName, real_GetDisplayIdByDisplayName);
        break;
    case kIdEnumNvidiaDisplayHandle:
        hook_nvapi_fn(fn, &hook_EnumNvidiaDisplayHandle, real_EnumNvidiaDisplayHandle);
        break;
    case kIdGetAssociatedNvidiaDisplayName:
        hook_nvapi_fn(fn, &hook_GetAssociatedNvidiaDisplayName, real_GetAssociatedNvidiaDisplayName);
        break;
    case kIdGetGdiPrimaryDisplayId:
        hook_nvapi_fn(fn, &hook_GetGdiPrimaryDisplayId, real_GetGdiPrimaryDisplayId);
        break;
    default:
        break;
    }
    return fn;
}

} // namespace

void install_nvapi_hook(bool allow_load_library) {
    if (g_nvapi_hooked.load(std::memory_order_acquire)) {
        return;
    }

    HMODULE nvapi = nullptr;
    // Pin an already-loaded nvapi64.dll so game FreeLibrary calls cannot unmap hooked targets.
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN, L"nvapi64.dll", &nvapi) && allow_load_library) {
        nvapi = LoadLibraryW(L"nvapi64.dll");
        if (nvapi != nullptr) {
            HMODULE pinned = nullptr;
            GetModuleHandleExW(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                reinterpret_cast<LPCWSTR>(nvapi),
                &pinned);
        }
    }
    if (nvapi == nullptr) {
        return;
    }
    void *target = reinterpret_cast<void *>(GetProcAddress(nvapi, "nvapi_QueryInterface"));

    bool ok = false;
    bool newly_installed = false;
    PFN_nvapi_QueryInterface qi = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_hook_mutex);
        if (g_nvapi_hooked.load(std::memory_order_acquire)) {
            return;
        }
        ok = install_hook_atomic_locked(target, &hook_nvapi_QueryInterface, real_nvapi_QueryInterface, &newly_installed);
        if (ok) {
            g_nvapi_hooked.store(true, std::memory_order_release);
            qi = real_nvapi_QueryInterface.load(std::memory_order_acquire);
        }
    }

    if (ok && qi != nullptr) {
        // Proactively hook the known HDR and Optimus entry points in case nvapi64.lib already cached them.
        if (void *fn = qi(kIdGetHdrCapabilities)) {
            hook_nvapi_fn(fn, &hook_GetHdrCapabilities, real_GetHdrCapabilities);
        }
        if (void *fn = qi(kIdHdrColorControl)) {
            hook_nvapi_fn(fn, &hook_HdrColorControl, real_HdrColorControl);
        }
        if (void *fn = qi(kIdGetDisplayIdByDisplayName)) {
            hook_nvapi_fn(fn, &hook_GetDisplayIdByDisplayName, real_GetDisplayIdByDisplayName);
        }
        if (void *fn = qi(kIdEnumNvidiaDisplayHandle)) {
            hook_nvapi_fn(fn, &hook_EnumNvidiaDisplayHandle, real_EnumNvidiaDisplayHandle);
        }
        if (void *fn = qi(kIdGetAssociatedNvidiaDisplayName)) {
            hook_nvapi_fn(fn, &hook_GetAssociatedNvidiaDisplayName, real_GetAssociatedNvidiaDisplayName);
        }
        if (void *fn = qi(kIdGetGdiPrimaryDisplayId)) {
            hook_nvapi_fn(fn, &hook_GetGdiPrimaryDisplayId, real_GetGdiPrimaryDisplayId);
        }
    }

    if (ok && newly_installed) {
        SU_LOG("hooked nvapi_QueryInterface");
    } else if (!ok) {
        SU_WARN("failed to hook nvapi_QueryInterface");
    }
}

void clear_nvapi_hook_flags_locked() {
    g_nvapi_hooked.store(false, std::memory_order_release);
}

void reset_nvapi_hook_state_locked() {
    real_nvapi_QueryInterface.store(nullptr, std::memory_order_release);
    real_GetHdrCapabilities.store(nullptr, std::memory_order_release);
    real_HdrColorControl.store(nullptr, std::memory_order_release);
    real_GetDisplayIdByDisplayName.store(nullptr, std::memory_order_release);
    real_EnumNvidiaDisplayHandle.store(nullptr, std::memory_order_release);
    real_GetAssociatedNvidiaDisplayName.store(nullptr, std::memory_order_release);
    real_GetGdiPrimaryDisplayId.store(nullptr, std::memory_order_release);
}

void reset_nvapi_hdr_mode_on_destroy() {
    std::lock_guard<std::mutex> lock(g_nv_mutex);
    g_nvapi_hdr_mode.store(0, std::memory_order_release);
    g_nvapi_explicit_off.store(false, std::memory_order_release);
    std::memset(&g_nv_last_set, 0, sizeof(g_nv_last_set));
    g_nv_last_set_size = 0;
}

void fill_nvapi_telemetry(HookTelemetry &out) {
    out.nvapi_hooked = g_nvapi_hooked.load(std::memory_order_acquire);
    out.nvapi_hdr_mode = g_nvapi_hdr_mode.load(std::memory_order_acquire);
}

void get_nvapi_hdr_state(int &out_mode, bool &out_explicit_off) noexcept {
    out_mode = g_nvapi_hdr_mode.load(std::memory_order_acquire);
    out_explicit_off = g_nvapi_explicit_off.load(std::memory_order_acquire);
}

} // namespace su::hooks
