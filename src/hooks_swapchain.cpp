#include "hooks_internal.hpp"
#include "swapchain_upgrade.hpp"

#include <array>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace su {

namespace hooks {

namespace {

std::atomic<bool> g_swapchain_cs_hooked{false};
std::atomic<bool> g_swapchain_fs_hooked{false};
std::atomic<bool> g_swapchain_output_hooked{false};
std::atomic<uint32_t> g_swapchain_vtbl_count{0};
std::atomic<int> g_game_color_space{-1};
std::atomic<int> g_actual_dwm_label{-1};
std::atomic<uint32_t> g_optimus_output_fallbacks{0};
std::atomic<uintptr_t> g_last_monitor{0};
std::atomic<uint32_t> g_sc_buffer_count{0};
std::atomic<uint32_t> g_sc_swap_effect{0};
std::atomic<uint32_t> g_sc_flags{0};
std::atomic<uint32_t> g_sc_sample_count{0};
std::atomic<bool> g_sc_windowed{true};
std::atomic<uint32_t> g_set_cs_calls{0};
std::atomic<uint32_t> g_set_cs_failures{0};
std::atomic<int32_t> g_last_set_cs_hr{0};

thread_local bool t_own_cs_call = false;
thread_local bool t_own_fs_call = false;
thread_local bool t_in_fs_window_op = false;

struct FsWindowOpGuard {
    FsWindowOpGuard() noexcept : prev(t_in_fs_window_op) { t_in_fs_window_op = true; }
    ~FsWindowOpGuard() noexcept { t_in_fs_window_op = prev; }
    bool prev;
};

struct SwapchainColorState {
    int game_cs = -1;
    int actual_dwm_label = -1;
    bool saw_reshade_hdr = false;
    bool ever_declared_scrgb = false;
};

struct EmulatedFullscreen {
    IDXGIOutput *output = nullptr;
    HWND hwnd = nullptr;
    LONG_PTR style = 0;
    LONG_PTR ex_style = 0;
    RECT rect = {};
};

std::mutex g_cs_mutex;
std::unordered_map<IDXGISwapChain *, SwapchainColorState> g_sc_states;
std::unordered_set<void *> g_seen_sc_vtbls;

using PFN_CheckColorSpaceSupport = HRESULT(STDMETHODCALLTYPE *)(IDXGISwapChain3 *, DXGI_COLOR_SPACE_TYPE, UINT *);
using PFN_SetColorSpace1 = HRESULT(STDMETHODCALLTYPE *)(IDXGISwapChain3 *, DXGI_COLOR_SPACE_TYPE);
using PFN_SetFullscreenState = HRESULT(STDMETHODCALLTYPE *)(IDXGISwapChain *, BOOL, IDXGIOutput *);
using PFN_GetFullscreenState = HRESULT(STDMETHODCALLTYPE *)(IDXGISwapChain *, BOOL *, IDXGIOutput **);
using PFN_ResizeTarget = HRESULT(STDMETHODCALLTYPE *)(IDXGISwapChain *, const DXGI_MODE_DESC *);
using PFN_GetContainingOutput = HRESULT(STDMETHODCALLTYPE *)(IDXGISwapChain *, IDXGIOutput **);

std::array<std::atomic<PFN_CheckColorSpaceSupport>, kMaxVtableSlots> g_real_check_cs{};
std::array<std::atomic<PFN_SetColorSpace1>, kMaxVtableSlots> g_real_set_cs{};
std::array<std::atomic<PFN_SetFullscreenState>, kMaxVtableSlots> g_real_set_fs{};
std::array<std::atomic<PFN_GetFullscreenState>, kMaxVtableSlots> g_real_get_fs{};
std::array<std::atomic<PFN_ResizeTarget>, kMaxVtableSlots> g_real_resize_target{};
std::array<std::atomic<PFN_GetContainingOutput>, kMaxVtableSlots> g_real_get_output{};

size_t g_next_check_cs_slot = 0;
size_t g_next_set_cs_slot = 0;
size_t g_next_set_fs_slot = 0;
size_t g_next_get_fs_slot = 0;
size_t g_next_resize_target_slot = 0;
size_t g_next_get_output_slot = 0;

std::unordered_map<void *, size_t> g_target_to_set_cs_slot;
std::unordered_map<IDXGISwapChain *, size_t> g_sc_set_cs_slot;

std::mutex g_fs_mutex;
std::unordered_map<IDXGISwapChain *, EmulatedFullscreen> g_fs;
std::unordered_set<HWND> g_startup_fs_hwnds;

bool want_srgb_viewfinder() {
    return !is_native_hdr_display() && !get_hot_settings().debug_bypass_viewfinder;
}

DXGI_COLOR_SPACE_TYPE actual_label_for(DXGI_COLOR_SPACE_TYPE cs) {
    if (is_native_hdr_display()) {
        return cs;
    }
    if (get_hot_settings().spoof_dxgi && cs == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 && want_srgb_viewfinder()) {
        return DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    }
    return cs;
}

HRESULT handle_check_color_space_support(
    PFN_CheckColorSpaceSupport orig,
    IDXGISwapChain3 *self,
    DXGI_COLOR_SPACE_TYPE cs,
    UINT *support) {
    HRESULT hr = orig ? orig(self, cs, support) : E_FAIL;
    const UINT real_sup = (SUCCEEDED(hr) && support != nullptr) ? *support : 0u;
    if (!is_native_hdr_display() && get_hot_settings().spoof_dxgi && support != nullptr) {
        DXGI_SWAP_CHAIN_DESC1 d1{};
        const bool have_desc = (self != nullptr && SUCCEEDED(self->GetDesc1(&d1)));
        const bool is_10bit = have_desc && (d1.Format == DXGI_FORMAT_R10G10B10A2_UNORM);
        const bool is_fp16 = have_desc && (d1.Format == DXGI_FORMAT_R16G16B16A16_FLOAT);
        const bool allow_hdr10 = (cs == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020) && (!have_desc || is_10bit);
        const bool allow_scrgb = (cs == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709) && (!have_desc || is_fp16);
        if (allow_hdr10 || allow_scrgb) {
            *support = real_sup | DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT;
            hr = S_OK;
        }
    }
    return hr;
}

HRESULT handle_set_color_space1(
    size_t slot,
    PFN_SetColorSpace1 orig,
    IDXGISwapChain3 *self,
    DXGI_COLOR_SPACE_TYPE cs) {
    if (t_own_cs_call) {
        return orig ? orig(self, cs) : E_FAIL;
    }
    g_set_cs_calls.fetch_add(1u, std::memory_order_relaxed);

    IDXGISwapChain *const key = static_cast<IDXGISwapChain *>(self);
    {
        std::lock_guard<std::mutex> lock(g_cs_mutex);
        auto &st = g_sc_states[key];
        st.game_cs = static_cast<int>(cs);
        if (cs == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709) {
            st.ever_declared_scrgb = true;
        }
        g_sc_set_cs_slot[key] = slot;
    }
    g_game_color_space.store(static_cast<int>(cs), std::memory_order_relaxed);
    const DXGI_COLOR_SPACE_TYPE real_cs = actual_label_for(cs);
    HRESULT hr = orig ? orig(self, real_cs) : E_FAIL;
    if (SUCCEEDED(hr)) {
        {
            std::lock_guard<std::mutex> lock(g_cs_mutex);
            g_sc_states[key].actual_dwm_label = static_cast<int>(real_cs);
        }
        g_actual_dwm_label.store(static_cast<int>(real_cs), std::memory_order_relaxed);
    } else {
        g_set_cs_failures.fetch_add(1u, std::memory_order_relaxed);
        g_last_set_cs_hr.store(static_cast<int32_t>(hr), std::memory_order_relaxed);
    }

    static std::atomic<long long> logged{-1};
    const long long lkey = static_cast<long long>(cs) |
                           (static_cast<long long>(real_cs) << 16) |
                           (static_cast<long long>(FAILED(hr)) << 32);
    if (logged.exchange(lkey) != lkey) {
        SU_LOG("SetColorSpace1(%d)%s hr=0x%08X", static_cast<int>(cs),
                real_cs != cs ? " -> sRGB for DWM" : "", static_cast<unsigned>(hr));
    }
    const bool spoof_hdr_req =
        (cs == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 || cs == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709);
    if (FAILED(hr) && spoof_hdr_req && !is_native_hdr_display() &&
        get_hot_settings().spoof_dxgi) {
        hr = S_OK;
    }
    return hr;
}

IDXGIOutput *output_for_monitor(IDXGIFactory1 *factory, HMONITOR monitor) {
    if (factory == nullptr || monitor == nullptr) {
        return nullptr;
    }
    IDXGIOutput *found = nullptr;
    IDXGIAdapter1 *adapter = nullptr;
    for (UINT a = 0; found == nullptr && factory->EnumAdapters1(a, &adapter) != DXGI_ERROR_NOT_FOUND; ++a) {
        IDXGIOutput *output = nullptr;
        for (UINT o = 0; found == nullptr && adapter->EnumOutputs(o, &output) != DXGI_ERROR_NOT_FOUND; ++o) {
            DXGI_OUTPUT_DESC desc = {};
            if (SUCCEEDED(output->GetDesc(&desc)) && desc.Monitor == monitor) {
                found = output;
            } else {
                output->Release();
            }
        }
        adapter->Release();
    }
    return found;
}

IDXGIOutput *output_for_window(IDXGISwapChain *sc, HWND hwnd) {
    const HMONITOR monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    IDXGIFactory1 *factory = nullptr;
    if (sc == nullptr || FAILED(sc->GetParent(__uuidof(IDXGIFactory1), reinterpret_cast<void **>(&factory))) || factory == nullptr) {
        return nullptr;
    }
    IDXGIOutput *found = output_for_monitor(factory, monitor);
    factory->Release();
    return found;
}

HRESULT handle_get_containing_output(PFN_GetContainingOutput orig, IDXGISwapChain *self, IDXGIOutput **output) {
    const HRESULT hr = orig ? orig(self, output) : E_FAIL;
    if (SUCCEEDED(hr) || output == nullptr) {
        return hr;
    }
    DXGI_SWAP_CHAIN_DESC desc = {};
    if (FAILED(self->GetDesc(&desc)) || desc.OutputWindow == nullptr) {
        return hr;
    }
    if (IDXGIOutput *fallback = output_for_window(self, desc.OutputWindow)) {
        *output = fallback;
        ++g_optimus_output_fallbacks;
        return S_OK;
    }
    return hr;
}

bool save_and_enter_borderless(IDXGISwapChain *sc, HWND hwnd, IDXGIOutput *target) {
    const LONG_PTR cur_style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    if ((cur_style & WS_CHILD) != 0) {
        return false;
    }

    IDXGIOutput *output = target;
    HMONITOR target_mon = nullptr;
    if (output != nullptr) {
        output->AddRef();
        DXGI_OUTPUT_DESC od{};
        if (SUCCEEDED(output->GetDesc(&od))) {
            target_mon = od.Monitor;
        }
    } else if (sc != nullptr) {
        output = output_for_window(sc, hwnd);
    }
    if (target_mon == nullptr) {
        target_mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    }

    EmulatedFullscreen state;
    IDXGIOutput *old_output = nullptr;
    bool first = false;
    {
        std::lock_guard<std::mutex> lock(g_fs_mutex);
        auto it = g_fs.find(sc);
        first = (it == g_fs.end());
        if (first) {
            state.hwnd = hwnd;
            state.style = cur_style;
            state.ex_style = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
            GetWindowRect(hwnd, &state.rect);
            it = g_fs.emplace(sc, state).first;
        } else {
            old_output = it->second.output;
        }
        it->second.output = output;
        state = it->second;
    }
    if (old_output != nullptr) {
        old_output->Release();
    }

    MONITORINFO mi = {sizeof(mi)};
    GetMonitorInfoW(target_mon, &mi);
    {
        FsWindowOpGuard win_guard;
        SetWindowLongPtrW(hwnd, GWL_STYLE, (state.style & ~static_cast<LONG_PTR>(WS_OVERLAPPEDWINDOW)) | WS_POPUP | WS_VISIBLE);
        // Clear topmost flag so the borderless window yields focus normally.
        SetWindowLongPtrW(
            hwnd,
            GWL_EXSTYLE,
            state.ex_style & ~static_cast<LONG_PTR>(
                WS_EX_TOPMOST | WS_EX_DLGMODALFRAME | WS_EX_WINDOWEDGE | WS_EX_CLIENTEDGE | WS_EX_STATICEDGE));
        UINT swp = SWP_FRAMECHANGED | SWP_NOOWNERZORDER | SWP_SHOWWINDOW;
        if (GetWindowThreadProcessId(hwnd, nullptr) != GetCurrentThreadId()) {
            swp |= SWP_ASYNCWINDOWPOS;
        }
        SetWindowPos(
            hwnd,
            HWND_NOTOPMOST,
            mi.rcMonitor.left,
            mi.rcMonitor.top,
            mi.rcMonitor.right - mi.rcMonitor.left,
            mi.rcMonitor.bottom - mi.rcMonitor.top,
            swp);
    }

    if (first) {
        SU_LOG("emulating exclusive fullscreen as borderless (%ldx%ld)",
                mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top);
    }
    return true;
}

HRESULT handle_set_fullscreen_state(
    PFN_SetFullscreenState orig,
    IDXGISwapChain *self,
    BOOL fullscreen,
    IDXGIOutput *target) {
    if (t_in_fs_window_op) {
        return S_OK;
    }

    bool emulating = false;
    {
        std::lock_guard<std::mutex> lock(g_fs_mutex);
        emulating = g_fs.count(self) != 0;
    }
    const HotSettings s = get_hot_settings();
    DXGI_SWAP_CHAIN_DESC desc = {};
    if ((!s.borderless_fullscreen && !emulating) || FAILED(self->GetDesc(&desc)) || desc.OutputWindow == nullptr) {
        return orig ? orig(self, fullscreen, target) : E_FAIL;
    }
    const HWND hwnd = desc.OutputWindow;

    if (fullscreen) {
        if (!save_and_enter_borderless(self, hwnd, target)) {
            return orig ? orig(self, fullscreen, target) : E_FAIL;
        }
        return S_OK;
    }

    EmulatedFullscreen state;
    {
        std::lock_guard<std::mutex> lock(g_fs_mutex);
        auto it = g_fs.find(self);
        if (it != g_fs.end()) {
            const HWND fg = GetForegroundWindow();
            const HWND root = GetAncestor(hwnd, GA_ROOT);
            const bool focused = (fg == hwnd) || (root != nullptr && fg == root);
            // Focus loss during Alt+Tab must not drop emulated exclusive fullscreen while enabled.
            if (s.borderless_fullscreen && !focused && IsWindowVisible(hwnd)) {
                return S_OK;
            }
            state = it->second;
            g_fs.erase(it);
        }
    }
    if (state.hwnd != nullptr) {
        if (state.output != nullptr) {
            state.output->Release();
        }
        {
            FsWindowOpGuard win_guard;
            SetWindowLongPtrW(hwnd, GWL_STYLE, state.style);
            SetWindowLongPtrW(hwnd, GWL_EXSTYLE, state.ex_style);
            UINT swp = SWP_FRAMECHANGED | SWP_NOOWNERZORDER | SWP_NOZORDER;
            if (GetWindowThreadProcessId(hwnd, nullptr) != GetCurrentThreadId()) {
                swp |= SWP_ASYNCWINDOWPOS;
            }
            SetWindowPos(
                hwnd,
                nullptr,
                state.rect.left,
                state.rect.top,
                state.rect.right - state.rect.left,
                state.rect.bottom - state.rect.top,
                swp);
        }
        SU_LOG("exited borderless fullscreen");
    }

    BOOL real_fs = FALSE;
    t_own_fs_call = true;
    const HRESULT gfs_hr = self->GetFullscreenState(&real_fs, nullptr);
    t_own_fs_call = false;
    if (SUCCEEDED(gfs_hr) && real_fs && orig != nullptr) {
        return orig(self, FALSE, nullptr);
    }
    return S_OK;
}

HRESULT handle_get_fullscreen_state(
    PFN_GetFullscreenState orig,
    IDXGISwapChain *self,
    BOOL *fullscreen,
    IDXGIOutput **target) {
    if (!t_own_fs_call) {
        std::lock_guard<std::mutex> lock(g_fs_mutex);
        auto it = g_fs.find(self);
        if (it != g_fs.end()) {
            if (fullscreen != nullptr) {
                *fullscreen = TRUE;
            }
            if (target != nullptr) {
                *target = it->second.output;
                if (*target != nullptr) {
                    (*target)->AddRef();
                }
            }
            return S_OK;
        }
    }
    return orig ? orig(self, fullscreen, target) : E_FAIL;
}

HRESULT handle_resize_target(PFN_ResizeTarget orig, IDXGISwapChain *self, const DXGI_MODE_DESC *mode) {
    {
        std::lock_guard<std::mutex> lock(g_fs_mutex);
        if (g_fs.count(self) != 0) {
            return S_OK;
        }
    }
    return orig ? orig(self, mode) : E_FAIL;
}

template <size_t Slot>
HRESULT STDMETHODCALLTYPE thunk_CheckColorSpaceSupport(IDXGISwapChain3 *self, DXGI_COLOR_SPACE_TYPE cs, UINT *support) {
    DetourGuard guard;
    return handle_check_color_space_support(g_real_check_cs[Slot].load(std::memory_order_acquire), self, cs, support);
}

template <size_t Slot>
HRESULT STDMETHODCALLTYPE thunk_SetColorSpace1(IDXGISwapChain3 *self, DXGI_COLOR_SPACE_TYPE cs) {
    DetourGuard guard;
    return handle_set_color_space1(Slot, g_real_set_cs[Slot].load(std::memory_order_acquire), self, cs);
}

template <size_t Slot>
HRESULT STDMETHODCALLTYPE thunk_SetFullscreenState(IDXGISwapChain *self, BOOL fs, IDXGIOutput *target) {
    DetourGuard guard;
    return handle_set_fullscreen_state(g_real_set_fs[Slot].load(std::memory_order_acquire), self, fs, target);
}

template <size_t Slot>
HRESULT STDMETHODCALLTYPE thunk_GetFullscreenState(IDXGISwapChain *self, BOOL *fs, IDXGIOutput **target) {
    DetourGuard guard;
    return handle_get_fullscreen_state(g_real_get_fs[Slot].load(std::memory_order_acquire), self, fs, target);
}

template <size_t Slot>
HRESULT STDMETHODCALLTYPE thunk_ResizeTarget(IDXGISwapChain *self, const DXGI_MODE_DESC *mode) {
    DetourGuard guard;
    return handle_resize_target(g_real_resize_target[Slot].load(std::memory_order_acquire), self, mode);
}

template <size_t Slot>
HRESULT STDMETHODCALLTYPE thunk_GetContainingOutput(IDXGISwapChain *self, IDXGIOutput **output) {
    DetourGuard guard;
    return handle_get_containing_output(g_real_get_output[Slot].load(std::memory_order_acquire), self, output);
}

struct SlotInstallRecord {
    void *target = nullptr;
    size_t slot = 0;
    bool installed = false;
};

template <typename PfnType, typename ThunkFn>
bool install_slot_hook_locked(
    void *target,
    size_t &next_slot,
    std::array<std::atomic<PfnType>, kMaxVtableSlots> &real_slots,
    const std::array<ThunkFn, kMaxVtableSlots> &thunks,
    SlotInstallRecord &out_rec) {
    out_rec = {};
    if (target == nullptr) {
        return false;
    }
    if (is_target_hooked_locked(target)) {
        return true;
    }
    if (next_slot >= kMaxVtableSlots) {
        return false;
    }
    const size_t slot = next_slot;
    bool newly_installed = false;
    if (!install_hook_atomic_locked(target, thunks[slot], real_slots[slot], &newly_installed)) {
        return false;
    }
    ++next_slot;
    out_rec = {target, slot, newly_installed};
    return true;
}

template <typename PfnType>
void rollback_slot_hook_locked(
    const SlotInstallRecord &rec,
    size_t &next_slot,
    std::array<std::atomic<PfnType>, kMaxVtableSlots> &real_slots) {
    if (!rec.installed || rec.target == nullptr) {
        return;
    }
    if (unregister_hook_target_locked(rec.target)) {
        MH_DisableHook(rec.target);
        MH_RemoveHook(rec.target);
    }
    real_slots[rec.slot].store(nullptr, std::memory_order_release);
    if (next_slot == rec.slot + 1u) {
        --next_slot;
    }
}

void install_swapchain_hooks(IDXGISwapChain *native) {
    if (native == nullptr) {
        return;
    }

    static const std::array<PFN_SetFullscreenState, kMaxVtableSlots> kSetFsThunks = {
        &thunk_SetFullscreenState<0>, &thunk_SetFullscreenState<1>, &thunk_SetFullscreenState<2>, &thunk_SetFullscreenState<3>,
        &thunk_SetFullscreenState<4>, &thunk_SetFullscreenState<5>, &thunk_SetFullscreenState<6>, &thunk_SetFullscreenState<7>,
    };
    static const std::array<PFN_GetFullscreenState, kMaxVtableSlots> kGetFsThunks = {
        &thunk_GetFullscreenState<0>, &thunk_GetFullscreenState<1>, &thunk_GetFullscreenState<2>, &thunk_GetFullscreenState<3>,
        &thunk_GetFullscreenState<4>, &thunk_GetFullscreenState<5>, &thunk_GetFullscreenState<6>, &thunk_GetFullscreenState<7>,
    };
    static const std::array<PFN_ResizeTarget, kMaxVtableSlots> kResizeTargetThunks = {
        &thunk_ResizeTarget<0>, &thunk_ResizeTarget<1>, &thunk_ResizeTarget<2>, &thunk_ResizeTarget<3>,
        &thunk_ResizeTarget<4>, &thunk_ResizeTarget<5>, &thunk_ResizeTarget<6>, &thunk_ResizeTarget<7>,
    };
    static const std::array<PFN_GetContainingOutput, kMaxVtableSlots> kGetOutputThunks = {
        &thunk_GetContainingOutput<0>, &thunk_GetContainingOutput<1>, &thunk_GetContainingOutput<2>, &thunk_GetContainingOutput<3>,
        &thunk_GetContainingOutput<4>, &thunk_GetContainingOutput<5>, &thunk_GetContainingOutput<6>, &thunk_GetContainingOutput<7>,
    };
    static const std::array<PFN_CheckColorSpaceSupport, kMaxVtableSlots> kCheckCsThunks = {
        &thunk_CheckColorSpaceSupport<0>, &thunk_CheckColorSpaceSupport<1>, &thunk_CheckColorSpaceSupport<2>, &thunk_CheckColorSpaceSupport<3>,
        &thunk_CheckColorSpaceSupport<4>, &thunk_CheckColorSpaceSupport<5>, &thunk_CheckColorSpaceSupport<6>, &thunk_CheckColorSpaceSupport<7>,
    };
    static const std::array<PFN_SetColorSpace1, kMaxVtableSlots> kSetCsThunks = {
        &thunk_SetColorSpace1<0>, &thunk_SetColorSpace1<1>, &thunk_SetColorSpace1<2>, &thunk_SetColorSpace1<3>,
        &thunk_SetColorSpace1<4>, &thunk_SetColorSpace1<5>, &thunk_SetColorSpace1<6>, &thunk_SetColorSpace1<7>,
    };

    // Extract vtable pointers and release COM interface before taking g_hook_mutex.
    void **vtbl = *reinterpret_cast<void ***>(native);
    void *fn_set_fs = (vtbl != nullptr) ? vtbl[10] : nullptr;
    void *fn_get_fs = (vtbl != nullptr) ? vtbl[11] : nullptr;
    void *fn_resize_target = (vtbl != nullptr) ? vtbl[14] : nullptr;
    void *fn_get_output = (vtbl != nullptr) ? vtbl[15] : nullptr;

    void *check_fn = nullptr;
    void *set_fn = nullptr;
    IDXGISwapChain3 *sc3 = nullptr;
    if (SUCCEEDED(native->QueryInterface(__uuidof(IDXGISwapChain3), reinterpret_cast<void **>(&sc3))) && sc3 != nullptr) {
        void **vtbl3 = *reinterpret_cast<void ***>(sc3);
        if (vtbl3 != nullptr) {
            check_fn = vtbl3[37];
            set_fn = vtbl3[38];
        }
        sc3->Release();
    }

    bool log_fs = false;
    bool log_out = false;
    bool log_cs_first = false;
    bool log_cs_extra = false;
    uint32_t vtbl_count_snapshot = 0;

    {
        std::lock_guard<std::mutex> lock(g_hook_mutex);
        if (vtbl != nullptr && g_seen_sc_vtbls.insert(vtbl).second) {
            g_swapchain_vtbl_count.store(static_cast<uint32_t>(g_seen_sc_vtbls.size()), std::memory_order_relaxed);
        }
        vtbl_count_snapshot = g_swapchain_vtbl_count.load(std::memory_order_relaxed);

        if (vtbl != nullptr) {
            SlotInstallRecord r1, r2, r3;
            const bool ok1 = install_slot_hook_locked(fn_set_fs, g_next_set_fs_slot, g_real_set_fs, kSetFsThunks, r1);
            const bool ok2 = ok1 && install_slot_hook_locked(fn_get_fs, g_next_get_fs_slot, g_real_get_fs, kGetFsThunks, r2);
            const bool ok3 = ok2 && install_slot_hook_locked(fn_resize_target, g_next_resize_target_slot, g_real_resize_target, kResizeTargetThunks, r3);
            if (ok3) {
                log_fs = !g_swapchain_fs_hooked.exchange(true, std::memory_order_acq_rel);
            } else {
                rollback_slot_hook_locked(r3, g_next_resize_target_slot, g_real_resize_target);
                rollback_slot_hook_locked(r2, g_next_get_fs_slot, g_real_get_fs);
                rollback_slot_hook_locked(r1, g_next_set_fs_slot, g_real_set_fs);
            }

            SlotInstallRecord r_out;
            if (install_slot_hook_locked(fn_get_output, g_next_get_output_slot, g_real_get_output, kGetOutputThunks, r_out)) {
                log_out = !g_swapchain_output_hooked.exchange(true, std::memory_order_acq_rel);
            }
        }

        if (check_fn != nullptr && set_fn != nullptr) {
            SlotInstallRecord c1, c2;
            const bool ok_c1 = install_slot_hook_locked(check_fn, g_next_check_cs_slot, g_real_check_cs, kCheckCsThunks, c1);
            const bool ok_c2 = ok_c1 && install_slot_hook_locked(set_fn, g_next_set_cs_slot, g_real_set_cs, kSetCsThunks, c2);
            if (ok_c2) {
                if (!g_swapchain_cs_hooked.exchange(true, std::memory_order_acq_rel)) {
                    log_cs_first = true;
                } else if (c2.installed) {
                    log_cs_extra = true;
                }
                if (c2.installed) {
                    g_target_to_set_cs_slot[set_fn] = c2.slot;
                }
                if (auto it = g_target_to_set_cs_slot.find(set_fn); it != g_target_to_set_cs_slot.end()) {
                    std::lock_guard<std::mutex> cslock(g_cs_mutex);
                    g_sc_set_cs_slot[native] = it->second;
                }
            } else {
                rollback_slot_hook_locked(c2, g_next_set_cs_slot, g_real_set_cs);
                rollback_slot_hook_locked(c1, g_next_check_cs_slot, g_real_check_cs);
            }
        }
    }

    if (log_fs) {
        SU_LOG("hooked swapchain fullscreen methods");
    }
    if (log_out) {
        SU_LOG("hooked IDXGISwapChain::GetContainingOutput (Optimus fallback)");
    }
    if (log_cs_first) {
        SU_LOG("hooked IDXGISwapChain3 color space methods");
    } else if (log_cs_extra) {
        SU_LOG("hooked additional IDXGISwapChain3 proxy vtable (#%u)", vtbl_count_snapshot);
    }
}

void poll_output_metrics(IDXGIFactory1 *factory, HWND hwnd, bool log_change) {
    if (factory == nullptr || hwnd == nullptr) {
        return;
    }
    const HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    if (mon != nullptr) {
        g_last_monitor.store(reinterpret_cast<uintptr_t>(mon), std::memory_order_relaxed);
    }
    if (IDXGIOutput *out = output_for_monitor(factory, mon)) {
        IDXGIOutput6 *out6 = nullptr;
        if (SUCCEEDED(out->QueryInterface(__uuidof(IDXGIOutput6), reinterpret_cast<void **>(&out6))) && out6 != nullptr) {
            DXGI_OUTPUT_DESC1 real_desc{};
            if (SUCCEEDED(call_real_get_desc1(out6, &real_desc))) {
                update_real_display_metrics(real_desc, log_change);
            }
            out6->Release();
        }
        out->Release();
    }
}

IDXGIFactory1 *create_fresh_dxgi_factory() {
    HMODULE dxgi = resolve_sys_dxgi(false);
    if (dxgi == nullptr) {
        return nullptr;
    }
    using PFN_CreateFactory1 = HRESULT(WINAPI *)(REFIID, void **);
    auto create_factory = reinterpret_cast<PFN_CreateFactory1>(GetProcAddress(dxgi, "CreateDXGIFactory1"));
    IDXGIFactory1 *fresh = nullptr;
    if (create_factory != nullptr &&
        SUCCEEDED(create_factory(__uuidof(IDXGIFactory1), reinterpret_cast<void **>(&fresh)))) {
        return fresh;
    }
    return nullptr;
}

bool has_emulated_fullscreen() {
    std::lock_guard<std::mutex> lock(g_fs_mutex);
    return !g_fs.empty();
}

} // namespace

void clear_swapchain_hook_flags_locked() {
    g_swapchain_cs_hooked.store(false, std::memory_order_release);
    g_swapchain_fs_hooked.store(false, std::memory_order_release);
    g_swapchain_output_hooked.store(false, std::memory_order_release);
}

void reset_swapchain_hook_state_locked() {
    g_seen_sc_vtbls.clear();
    g_swapchain_vtbl_count.store(0, std::memory_order_relaxed);
    for (auto &a : g_real_check_cs) a.store(nullptr, std::memory_order_release);
    for (auto &a : g_real_set_cs) a.store(nullptr, std::memory_order_release);
    for (auto &a : g_real_set_fs) a.store(nullptr, std::memory_order_release);
    for (auto &a : g_real_get_fs) a.store(nullptr, std::memory_order_release);
    for (auto &a : g_real_resize_target) a.store(nullptr, std::memory_order_release);
    for (auto &a : g_real_get_output) a.store(nullptr, std::memory_order_release);
    g_next_check_cs_slot = 0;
    g_next_set_cs_slot = 0;
    g_next_set_fs_slot = 0;
    g_next_get_fs_slot = 0;
    g_next_resize_target_slot = 0;
    g_next_get_output_slot = 0;
    g_target_to_set_cs_slot.clear();
}

void release_swapchain_runtime_state() {
    std::vector<IDXGIOutput *> outputs_to_release;
    {
        std::lock_guard<std::mutex> lock(g_fs_mutex);
        outputs_to_release.reserve(g_fs.size());
        for (auto &[sc, state] : g_fs) {
            (void)sc;
            if (state.output != nullptr) {
                outputs_to_release.push_back(state.output);
            }
        }
        g_fs.clear();
        g_startup_fs_hwnds.clear();
    }
    for (IDXGIOutput *out : outputs_to_release) {
        out->Release();
    }
    {
        std::lock_guard<std::mutex> lock(g_cs_mutex);
        g_sc_states.clear();
        g_sc_set_cs_slot.clear();
    }
}

void fill_swapchain_telemetry(HookTelemetry &out) {
    out.swapchain_cs_hooked = g_swapchain_cs_hooked.load(std::memory_order_acquire);
    out.swapchain_fs_hooked = g_swapchain_fs_hooked.load(std::memory_order_acquire);
    out.swapchain_output_hooked = g_swapchain_output_hooked.load(std::memory_order_acquire);
    out.hooked_vtable_count = g_swapchain_vtbl_count.load(std::memory_order_relaxed);
    out.game_color_space = g_game_color_space.load(std::memory_order_relaxed);
    out.actual_dwm_label = g_actual_dwm_label.load(std::memory_order_relaxed);
    out.optimus_output_fallbacks = g_optimus_output_fallbacks.load(std::memory_order_relaxed);
    out.emulate_fullscreen_active = has_emulated_fullscreen();
    out.sc_buffer_count = g_sc_buffer_count.load(std::memory_order_relaxed);
    out.sc_swap_effect = g_sc_swap_effect.load(std::memory_order_relaxed);
    out.sc_flags = g_sc_flags.load(std::memory_order_relaxed);
    out.sc_sample_count = g_sc_sample_count.load(std::memory_order_relaxed);
    out.sc_windowed = g_sc_windowed.load(std::memory_order_relaxed);
    out.set_cs_calls = g_set_cs_calls.load(std::memory_order_relaxed);
    out.set_cs_failures = g_set_cs_failures.load(std::memory_order_relaxed);
    out.last_set_cs_hr = g_last_set_cs_hr.load(std::memory_order_relaxed);
}

} // namespace hooks

bool on_display_create_swapchain(reshade::api::device_api api, reshade::api::swapchain_desc &desc, void *hwnd) {
    if (api != reshade::api::device_api::d3d10 &&
        api != reshade::api::device_api::d3d11 &&
        api != reshade::api::device_api::d3d12) {
        return false;
    }
    if (desc.back_buffer.texture.samples > 1 ||
        desc.back_buffer.texture.width < 320 ||
        desc.back_buffer.texture.height < 240 ||
        hwnd == nullptr) {
        return false;
    }
    ensure_settings_loaded(nullptr);
    if (!get_hot_settings().borderless_fullscreen || !desc.fullscreen_state) {
        return false;
    }
    desc.fullscreen_state = false;
    desc.fullscreen_refresh_rate = 0.0f;
    {
        std::lock_guard<std::mutex> lock(hooks::g_fs_mutex);
        for (auto it = hooks::g_startup_fs_hwnds.begin(); it != hooks::g_startup_fs_hwnds.end(); ) {
            if (!IsWindow(*it)) {
                it = hooks::g_startup_fs_hwnds.erase(it);
            } else {
                ++it;
            }
        }
        hooks::g_startup_fs_hwnds.insert(static_cast<HWND>(hwnd));
    }
    return true;
}

void clear_swapchain_game_colorspace(reshade::api::swapchain *sc) {
    if (!hooks::is_dxgi_api(sc)) {
        return;
    }
    auto *native = reinterpret_cast<IDXGISwapChain *>(sc->get_native());
    if (native != nullptr) {
        std::lock_guard<std::mutex> lock(hooks::g_cs_mutex);
        auto &st = hooks::g_sc_states[native];
        st.game_cs = -1;
        st.saw_reshade_hdr = false;
        st.actual_dwm_label = -1;
    }
    hooks::g_game_color_space.store(0, std::memory_order_relaxed);
    hooks::g_actual_dwm_label.store(-1, std::memory_order_relaxed);
}

SourceColorKind classify_swapchain_color(reshade::api::swapchain *sc) {
    if (sc == nullptr || sc->get_device() == nullptr || sc->get_back_buffer_count() == 0) {
        return SourceColorKind::Srgb;
    }
    const auto bb = sc->get_current_back_buffer();
    if (bb.handle == 0) {
        return SourceColorKind::Srgb;
    }
    const auto desc = sc->get_device()->get_resource_desc(bb);
    const auto fmt = reshade::api::format_to_default_typed(desc.texture.format, 0);
    const bool is_10bit = (fmt == reshade::api::format::r10g10b10a2_unorm ||
                           fmt == reshade::api::format::b10g10r10a2_unorm);
    const bool is_fp16 = (fmt == reshade::api::format::r16g16b16a16_float);
    if (!is_10bit && !is_fp16) {
        return SourceColorKind::Srgb;
    }

    const auto upg = get_swapchain_upgrade_state(sc);
    const auto cs = sc->get_color_space();
    int nv_mode = 0;
    bool nv_explicit_off = false;
    hooks::get_nvapi_hdr_state(nv_mode, nv_explicit_off);

    int per_sc_cs = -1;
    if (hooks::is_dxgi_api(sc)) {
        if (auto *native = reinterpret_cast<IDXGISwapChain *>(sc->get_native())) {
            std::lock_guard<std::mutex> lock(hooks::g_cs_mutex);
            auto &st = hooks::g_sc_states[native];
            if (cs == reshade::api::color_space::hdr10_pq || cs == reshade::api::color_space::scrgb) {
                st.saw_reshade_hdr = true;
            } else if (cs == reshade::api::color_space::srgb && nv_mode == 0 && st.saw_reshade_hdr) {
                st.saw_reshade_hdr = false;
                st.game_cs = 0;
                hooks::g_game_color_space.store(0, std::memory_order_relaxed);
            }
            per_sc_cs = st.game_cs;
        }
    }

    if (upg.upgraded) {
        if (is_10bit && (per_sc_cs == 12 || nv_mode == 5)) {
            return SourceColorKind::Hdr10Pq;
        }
        if (is_fp16 && (per_sc_cs == 1 || nv_mode == 2)) {
            return SourceColorKind::ScRgb;
        }
        return SourceColorKind::Srgb;
    }

    // Explicit SetColorSpace1(0) or NVAPI hdrMode=0 overrides spoofed runtime state.
    if (per_sc_cs == 0 && nv_mode == 0) {
        return SourceColorKind::Srgb;
    }
    if (nv_explicit_off && per_sc_cs != 12 && per_sc_cs != 1) {
        return SourceColorKind::Srgb;
    }

    if (is_10bit && (cs == reshade::api::color_space::hdr10_pq || per_sc_cs == 12 || nv_mode == 5)) {
        return SourceColorKind::Hdr10Pq;
    }
    if (is_fp16 && (cs == reshade::api::color_space::scrgb || per_sc_cs == 1 || nv_mode == 2)) {
        return SourceColorKind::ScRgb;
    }
    return SourceColorKind::Srgb;
}

void on_display_init_swapchain(reshade::api::swapchain *sc, bool resize) {
    if (sc != nullptr) {
        hooks::update_render_device_vendor(sc->get_device());
    }
    if (!hooks::is_dxgi_api(sc) || sc->get_back_buffer_count() == 0) {
        return;
    }
    const auto bb_desc = sc->get_device()->get_resource_desc(sc->get_back_buffer(0));
    if (bb_desc.texture.width < 320 || bb_desc.texture.height < 240) {
        // Ignore auxiliary DX12/D3D11 probe swapchains so main display/color state stays intact.
        return;
    }

    hooks::refresh_fg_stacks_cache();

    auto *native = reinterpret_cast<IDXGISwapChain *>(sc->get_native());
    hooks::install_swapchain_hooks(native);

    const auto fmt = reshade::api::format_to_default_typed(bb_desc.texture.format, 0);
    const bool non_hdr_resize = resize &&
        (fmt != reshade::api::format::r10g10b10a2_unorm &&
         fmt != reshade::api::format::r16g16b16a16_float);

    if (native != nullptr) {
        std::lock_guard<std::mutex> lock(hooks::g_cs_mutex);
        auto &st = hooks::g_sc_states[native];
        st.actual_dwm_label = -1;
        if (!resize || non_hdr_resize) {
            st.game_cs = resize ? 0 : -1;
            st.saw_reshade_hdr = false;
            hooks::g_game_color_space.store(st.game_cs, std::memory_order_relaxed);
        }
        hooks::g_actual_dwm_label.store(-1, std::memory_order_relaxed);
    }

    if (native != nullptr) {
        DXGI_SWAP_CHAIN_DESC desc = {};
        if (SUCCEEDED(native->GetDesc(&desc))) {
            hooks::g_sc_buffer_count.store(desc.BufferCount, std::memory_order_relaxed);
            hooks::g_sc_swap_effect.store(static_cast<uint32_t>(desc.SwapEffect), std::memory_order_relaxed);
            hooks::g_sc_flags.store(desc.Flags, std::memory_order_relaxed);
            hooks::g_sc_sample_count.store(desc.SampleDesc.Count, std::memory_order_relaxed);
            hooks::g_sc_windowed.store(desc.Windowed != FALSE, std::memory_order_relaxed);

            if (desc.OutputWindow != nullptr) {
                IDXGIFactory1 *factory = nullptr;
                if (SUCCEEDED(native->GetParent(__uuidof(IDXGIFactory1), reinterpret_cast<void **>(&factory))) && factory != nullptr) {
                    if (factory->IsCurrent() == FALSE) {
                        if (IDXGIFactory1 *fresh = hooks::create_fresh_dxgi_factory()) {
                            factory->Release();
                            factory = fresh;
                        }
                    }
                    hooks::refresh_adapter_topology_from_factory(factory);
                    hooks::poll_output_metrics(factory, desc.OutputWindow, true);
                    factory->Release();
                }

                bool startup_fs = false;
                {
                    std::lock_guard<std::mutex> lock(hooks::g_fs_mutex);
                    startup_fs = hooks::g_startup_fs_hwnds.erase(desc.OutputWindow) > 0;
                }
                if (startup_fs && get_hot_settings().borderless_fullscreen) {
                    hooks::save_and_enter_borderless(native, desc.OutputWindow, nullptr);
                }
            }
        }
    }
}

void on_display_destroy_swapchain(reshade::api::swapchain *sc, bool resize) {
    if (resize || !hooks::is_dxgi_api(sc)) {
        return;
    }
    auto *native = reinterpret_cast<IDXGISwapChain *>(sc->get_native());
    if (native == nullptr) {
        return;
    }
    bool empty_sc = false;
    {
        std::lock_guard<std::mutex> lock(hooks::g_cs_mutex);
        hooks::g_sc_states.erase(native);
        hooks::g_sc_set_cs_slot.erase(native);
        empty_sc = hooks::g_sc_states.empty();
    }
    if (empty_sc) {
        hooks::reset_nvapi_hdr_mode_on_destroy();
    }

    IDXGIOutput *output_to_release = nullptr;
    {
        std::lock_guard<std::mutex> lock(hooks::g_fs_mutex);
        auto it = hooks::g_fs.find(native);
        if (it != hooks::g_fs.end()) {
            output_to_release = it->second.output;
            hooks::g_fs.erase(it);
        }
    }
    if (output_to_release != nullptr) {
        output_to_release->Release();
    }
}

void sync_swapchain_colorspace(
    reshade::api::swapchain *sc,
    SourceColorKind color_kind,
    bool viewfinder_srgb,
    bool force_scrgb_fp16) {
    if (!hooks::is_dxgi_api(sc) || sc->get_back_buffer_count() == 0) {
        return;
    }
    auto *native = reinterpret_cast<IDXGISwapChain *>(sc->get_native());
    if (native == nullptr) {
        return;
    }
    const auto bb = sc->get_current_back_buffer();
    if (bb.handle == 0) {
        return;
    }
    const auto desc = sc->get_device()->get_resource_desc(bb);
    const auto fmt = reshade::api::format_to_default_typed(desc.texture.format, 0);
    const bool fp16 = (fmt == reshade::api::format::r16g16b16a16_float);
    const auto sc_cs = sc->get_color_space();
    const bool sc_is_hdr_cs = (sc_cs == reshade::api::color_space::hdr10_pq ||
                               sc_cs == reshade::api::color_space::scrgb);

    int cur_dwm = -1;
    bool cur_ever_scrgb = false;
    {
        std::lock_guard<std::mutex> lock(hooks::g_cs_mutex);
        auto &st = hooks::g_sc_states[native];
        cur_dwm = st.actual_dwm_label;
        cur_ever_scrgb = st.ever_declared_scrgb;
    }

    auto apply_cs = [&](DXGI_COLOR_SPACE_TYPE want) -> bool {
        hooks::PFN_SetColorSpace1 fn = nullptr;
        {
            std::lock_guard<std::mutex> lock(hooks::g_cs_mutex);
            auto it = hooks::g_sc_set_cs_slot.find(native);
            if (it != hooks::g_sc_set_cs_slot.end() && it->second < hooks::kMaxVtableSlots) {
                fn = hooks::g_real_set_cs[it->second].load(std::memory_order_acquire);
            }
        }
        if (fn == nullptr) {
            fn = hooks::g_real_set_cs[0].load(std::memory_order_acquire);
        }
        IDXGISwapChain3 *sc3 = nullptr;
        if (fn != nullptr &&
            SUCCEEDED(native->QueryInterface(__uuidof(IDXGISwapChain3), reinterpret_cast<void **>(&sc3))) &&
            sc3 != nullptr) {
            hooks::t_own_cs_call = true;
            const HRESULT hr = fn(sc3, want);
            hooks::t_own_cs_call = false;
            sc3->Release();
            if (SUCCEEDED(hr)) {
                {
                    std::lock_guard<std::mutex> lock(hooks::g_cs_mutex);
                    auto &st = hooks::g_sc_states[native];
                    st.actual_dwm_label = static_cast<int>(want);
                    if (want == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709) {
                        st.ever_declared_scrgb = true;
                    }
                }
                hooks::g_actual_dwm_label.store(static_cast<int>(want), std::memory_order_relaxed);
                return true;
            }
            hooks::g_set_cs_failures.fetch_add(1u, std::memory_order_relaxed);
            hooks::g_last_set_cs_hr.store(static_cast<int32_t>(hr), std::memory_order_relaxed);
        }
        return false;
    };

    const bool native_hdr = is_native_hdr_display();
    DXGI_COLOR_SPACE_TYPE desired = DXGI_COLOR_SPACE_CUSTOM;
    if (fp16) {
        if (color_kind == SourceColorKind::ScRgb || force_scrgb_fp16) {
            desired = DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;
        }
    } else {
        if (color_kind == SourceColorKind::Hdr10Pq) {
            desired = (!native_hdr && viewfinder_srgb)
                ? DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709
                : DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
        } else if (color_kind == SourceColorKind::Srgb) {
            if (cur_dwm != -1 || sc_is_hdr_cs || cur_ever_scrgb) {
                desired = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
            }
        }
    }

    if (desired != DXGI_COLOR_SPACE_CUSTOM && cur_dwm != static_cast<int>(desired)) {
        if (color_kind == SourceColorKind::Srgb) {
            std::lock_guard<std::mutex> lock(hooks::g_cs_mutex);
            auto it = hooks::g_sc_states.find(native);
            if (it != hooks::g_sc_states.end() &&
                (it->second.game_cs == static_cast<int>(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020) ||
                 it->second.game_cs == static_cast<int>(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709))) {
                it->second.game_cs = static_cast<int>(DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
                hooks::g_game_color_space.store(it->second.game_cs, std::memory_order_relaxed);
            }
        }
        apply_cs(desired);
    }
}

void refresh_display_info_if_monitor_changed(reshade::api::swapchain *sc) {
    if (!hooks::is_dxgi_api(sc)) {
        return;
    }
    auto *native = reinterpret_cast<IDXGISwapChain *>(sc->get_native());
    if (native == nullptr) {
        return;
    }
    DXGI_SWAP_CHAIN_DESC desc = {};
    if (FAILED(native->GetDesc(&desc)) || desc.OutputWindow == nullptr) {
        return;
    }
    const HMONITOR mon = MonitorFromWindow(desc.OutputWindow, MONITOR_DEFAULTTONEAREST);
    const uintptr_t mon_id = reinterpret_cast<uintptr_t>(mon);
    const bool mon_changed = (mon != nullptr && mon_id != hooks::g_last_monitor.load(std::memory_order_relaxed));

    bool factory_stale = false;
    IDXGIFactory1 *parent = nullptr;
    if (SUCCEEDED(native->GetParent(__uuidof(IDXGIFactory1), reinterpret_cast<void **>(&parent))) && parent != nullptr) {
        factory_stale = (parent->IsCurrent() == FALSE);
        parent->Release();
    }
    if (!mon_changed && !factory_stale) {
        return;
    }

    if (IDXGIFactory1 *fresh = hooks::create_fresh_dxgi_factory()) {
        hooks::refresh_adapter_topology_from_factory(fresh);
        hooks::poll_output_metrics(fresh, desc.OutputWindow, true);
        fresh->Release();
    }
}

} // namespace su
