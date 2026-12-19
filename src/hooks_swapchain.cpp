#include "hooks_internal.hpp"
#include "swapchain_upgrade.hpp"

#include <algorithm>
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
thread_local bool t_in_game_cs_call = false;
thread_local int t_outer_game_cs = -1;
thread_local bool t_own_fs_call = false;
thread_local bool t_in_fs_window_op = false;
thread_local bool t_in_fs_passthrough = false;

struct ScopedBoolFlag {
    bool &flag;
    bool prev;
    explicit ScopedBoolFlag(bool &f) noexcept : flag(f), prev(f) { flag = true; }
    ~ScopedBoolFlag() noexcept { flag = prev; }
    ScopedBoolFlag(const ScopedBoolFlag &) = delete;
    ScopedBoolFlag &operator=(const ScopedBoolFlag &) = delete;
};

struct ScopedIntValue {
    int &slot;
    int prev;
    ScopedIntValue(int &s, int v) noexcept : slot(s), prev(s) { slot = v; }
    ~ScopedIntValue() noexcept { slot = prev; }
    ScopedIntValue(const ScopedIntValue &) = delete;
    ScopedIntValue &operator=(const ScopedIntValue &) = delete;
};

struct SwapchainColorState {
    int game_cs = -1;
    int actual_dwm_label = -1;
    int failed_dwm_label = -1;
    bool saw_reshade_hdr = false;
    bool ever_declared_scrgb = false;
};

enum class PendingFsAction : int {
    None = 0,
    EnterPassive,
    EnterPassiveMatch,
    BailoutNative,
    BailoutFlipGuard,
};

struct EmulatedFullscreen {
    IDXGIOutput *output = nullptr;
    HWND hwnd = nullptr;
    LONG_PTR style = 0;
    LONG_PTR ex_style = 0;
    RECT rect = {};
    ResizeLoopTracker resize_tracker{};
    bool passive = false;
    PendingFsAction pending_action = PendingFsAction::None;
    uint32_t bailout_width = 0;
    uint32_t bailout_height = 0;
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

std::mutex g_fs_mutex;
std::unordered_map<IDXGISwapChain *, EmulatedFullscreen> g_fs;
std::unordered_set<IDXGISwapChain *> g_fs_passive_set;
std::unordered_set<IDXGISwapChain *> g_fs_loop_blocked;
std::unordered_set<IDXGISwapChain *> g_fs_flip_blocked;
std::unordered_set<HWND> g_startup_fs_hwnds;
std::atomic<bool> g_startup_fs_nonempty{false};
std::atomic<bool> g_initial_metrics_probed{false};
std::atomic<bool> g_fs_loop_blocked_active{false};
std::atomic<bool> g_fs_flip_blocked_active{false};
std::atomic<bool> g_fs_guard_sets_nonempty{false};
std::atomic<bool> g_fs_pending_work{false};

void refresh_fs_flags_locked() {
    bool any_pending = false;
    for (const auto &[sc, st] : g_fs) {
        (void)sc;
        if (st.pending_action != PendingFsAction::None) {
            any_pending = true;
            break;
        }
    }
    g_fs_pending_work.store(any_pending, std::memory_order_release);
    g_fs_loop_blocked_active.store(!g_fs_loop_blocked.empty(), std::memory_order_release);
    g_fs_flip_blocked_active.store(!g_fs_flip_blocked.empty(), std::memory_order_release);
    g_fs_guard_sets_nonempty.store(!g_fs_loop_blocked.empty() || !g_fs_passive_set.empty(), std::memory_order_release);
}

void clear_guard_sets_locked() {
    if (!g_fs_loop_blocked.empty() || !g_fs_passive_set.empty()) {
        g_fs_loop_blocked.clear();
        g_fs_passive_set.clear();
        g_fs_loop_blocked_active.store(false, std::memory_order_release);
        g_fs_guard_sets_nonempty.store(false, std::memory_order_release);
    }
}

std::mutex g_watch_factory_mutex;
IDXGIFactory1 *g_watch_factory = nullptr;

IDXGIFactory1 *create_fresh_dxgi_factory(bool allow_load_library = false);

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
    PFN_SetColorSpace1 orig,
    IDXGISwapChain3 *self,
    DXGI_COLOR_SPACE_TYPE cs) {
    if (t_own_cs_call) {
        return orig ? orig(self, cs) : E_FAIL;
    }

    IDXGISwapChain *const key = static_cast<IDXGISwapChain *>(self);
    if (t_in_game_cs_call) {
        // Nested proxy forwarding into a hooked inner vtable: record the outer game color space
        // without re-rewriting cs, clobbering global state or double-counting calls.
        const int outer_cs = t_outer_game_cs;
        if (outer_cs != -1) {
            std::lock_guard<std::mutex> lock(g_cs_mutex);
            auto &st = g_sc_states[key];
            st.game_cs = outer_cs;
            if (outer_cs == static_cast<int>(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709)) {
                st.ever_declared_scrgb = true;
            }
        }
        const HRESULT hr = orig ? orig(self, cs) : E_FAIL;
        if (SUCCEEDED(hr)) {
            std::lock_guard<std::mutex> lock(g_cs_mutex);
            auto &st = g_sc_states[key];
            st.actual_dwm_label = static_cast<int>(cs);
            st.failed_dwm_label = -1;
        }
        return hr;
    }

    g_set_cs_calls.fetch_add(1u, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(g_cs_mutex);
        auto &st = g_sc_states[key];
        st.game_cs = static_cast<int>(cs);
        if (cs == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709) {
            st.ever_declared_scrgb = true;
        }
    }
    g_game_color_space.store(static_cast<int>(cs), std::memory_order_relaxed);
    const DXGI_COLOR_SPACE_TYPE real_cs = actual_label_for(cs);
    HRESULT hr = E_FAIL;
    {
        ScopedBoolFlag reenter_guard(t_in_game_cs_call);
        ScopedIntValue outer_guard(t_outer_game_cs, static_cast<int>(cs));
        hr = orig ? orig(self, real_cs) : E_FAIL;
    }
    if (SUCCEEDED(hr)) {
        {
            std::lock_guard<std::mutex> lock(g_cs_mutex);
            auto &st = g_sc_states[key];
            st.actual_dwm_label = static_cast<int>(real_cs);
            st.failed_dwm_label = -1;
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
    for (UINT a = 0; found == nullptr; ++a) {
        IDXGIAdapter1 *adapter = nullptr;
        if (FAILED(factory->EnumAdapters1(a, &adapter)) || adapter == nullptr) {
            break;
        }
        for (UINT o = 0; found == nullptr; ++o) {
            IDXGIOutput *output = nullptr;
            if (FAILED(adapter->EnumOutputs(o, &output)) || output == nullptr) {
                break;
            }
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
    if (monitor == nullptr) {
        return nullptr;
    }
    IDXGIOutput *found = nullptr;
    IDXGIFactory1 *factory = nullptr;
    if (sc != nullptr &&
        SUCCEEDED(sc->GetParent(__uuidof(IDXGIFactory1), reinterpret_cast<void **>(&factory))) &&
        factory != nullptr) {
        found = output_for_monitor(factory, monitor);
        factory->Release();
    }
    if (found == nullptr) {
        if (IDXGIFactory1 *fresh = create_fresh_dxgi_factory()) {
            found = output_for_monitor(fresh, monitor);
            fresh->Release();
        }
    }
    return found;
}

HRESULT handle_get_containing_output(PFN_GetContainingOutput orig, IDXGISwapChain *self, IDXGIOutput **output) {
    const HRESULT hr = orig ? orig(self, output) : E_FAIL;
    if (SUCCEEDED(hr) || self == nullptr || output == nullptr) {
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

void restore_borderless_window(HWND hwnd, const EmulatedFullscreen &state) {
    if (state.output != nullptr) {
        state.output->Release();
    }
    if (hwnd == nullptr || !IsWindow(hwnd)) {
        return;
    }
    ScopedBoolFlag win_guard(t_in_fs_window_op);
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

void resize_borderless_window_to_backbuffer(HWND hwnd, uint32_t width, uint32_t height) {
    if (hwnd == nullptr || !IsWindow(hwnd) || width == 0u || height == 0u) {
        return;
    }
    int x = 0;
    int y = 0;
    HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    if (mon == nullptr) {
        mon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    }
    MONITORINFO mi = {sizeof(mi)};
    if (mon != nullptr && GetMonitorInfoW(mon, &mi) &&
        mi.rcMonitor.right > mi.rcMonitor.left && mi.rcMonitor.bottom > mi.rcMonitor.top) {
        const LONG mon_w = mi.rcMonitor.right - mi.rcMonitor.left;
        const LONG mon_h = mi.rcMonitor.bottom - mi.rcMonitor.top;
        x = static_cast<int>(mi.rcMonitor.left + std::max<LONG>(0L, (mon_w - static_cast<LONG>(width)) / 2));
        y = static_cast<int>(mi.rcMonitor.top + std::max<LONG>(0L, (mon_h - static_cast<LONG>(height)) / 2));
    }
    ScopedBoolFlag win_guard(t_in_fs_window_op);
    UINT swp = SWP_FRAMECHANGED | SWP_NOOWNERZORDER | SWP_SHOWWINDOW;
    if (GetWindowThreadProcessId(hwnd, nullptr) != GetCurrentThreadId()) {
        swp |= SWP_ASYNCWINDOWPOS;
    }
    SetWindowPos(
        hwnd,
        HWND_NOTOPMOST,
        x,
        y,
        static_cast<int>(width),
        static_cast<int>(height),
        swp);
}

bool save_and_enter_borderless(IDXGISwapChain *sc, HWND hwnd, IDXGIOutput *target, bool allow_spoof_fs) {
    if (hwnd == nullptr || !IsWindow(hwnd)) {
        return false;
    }
    const LONG_PTR cur_style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    if ((cur_style & WS_CHILD) != 0) {
        return false;
    }
    const LONG_PTR cur_ex_style = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);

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
    if (target_mon == nullptr) {
        target_mon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    }

    MONITORINFO mi = {sizeof(mi)};
    if (target_mon == nullptr || !GetMonitorInfoW(target_mon, &mi) ||
        mi.rcMonitor.right <= mi.rcMonitor.left || mi.rcMonitor.bottom <= mi.rcMonitor.top) {
        if (output != nullptr) {
            output->Release();
        }
        return false;
    }

    RECT restore_rect{};
    bool have_cur_rect = false;
    if (IsIconic(hwnd)) {
        WINDOWPLACEMENT wp = {sizeof(wp)};
        if (GetWindowPlacement(hwnd, &wp) &&
            wp.rcNormalPosition.right > wp.rcNormalPosition.left &&
            wp.rcNormalPosition.bottom > wp.rcNormalPosition.top) {
            restore_rect = wp.rcNormalPosition;
            OffsetRect(&restore_rect, mi.rcWork.left - mi.rcMonitor.left, mi.rcWork.top - mi.rcMonitor.top);
        } else {
            restore_rect = mi.rcWork;
        }
    } else {
        have_cur_rect = (GetWindowRect(hwnd, &restore_rect) != FALSE);
    }

    EmulatedFullscreen state;
    IDXGIOutput *old_output = nullptr;
    bool first = false;
    bool skip_window_resize = false;
    {
        std::lock_guard<std::mutex> lock(g_fs_mutex);
        auto it = g_fs.find(sc);
        first = (it == g_fs.end());
        const bool keep_passive = !allow_spoof_fs || (g_fs_passive_set.count(sc) != 0);
        if (first) {
            state.hwnd = hwnd;
            state.style = cur_style;
            state.ex_style = cur_ex_style;
            state.rect = restore_rect;
            state.passive = keep_passive;
            it = g_fs.emplace(sc, state).first;
        } else {
            old_output = it->second.output;
            if (it->second.passive) {
                skip_window_resize = true;
            } else if (keep_passive) {
                it->second.passive = true;
            }
        }
        it->second.output = output;
        state = it->second;
    }
    if (old_output != nullptr) {
        old_output->Release();
    }
    if (skip_window_resize) {
        return true;
    }

    const LONG_PTR target_style =
        (state.style & ~static_cast<LONG_PTR>(WS_OVERLAPPEDWINDOW | WS_MAXIMIZE | WS_MINIMIZE)) |
        WS_POPUP | WS_VISIBLE;
    const LONG_PTR target_ex_style =
        state.ex_style & ~static_cast<LONG_PTR>(
            WS_EX_TOPMOST | WS_EX_DLGMODALFRAME | WS_EX_WINDOWEDGE | WS_EX_CLIENTEDGE | WS_EX_STATICEDGE);
    const bool already_borderless = !first && have_cur_rect &&
        cur_style == target_style &&
        cur_ex_style == target_ex_style &&
        restore_rect.left == mi.rcMonitor.left &&
        restore_rect.top == mi.rcMonitor.top &&
        restore_rect.right == mi.rcMonitor.right &&
        restore_rect.bottom == mi.rcMonitor.bottom;

    if (!already_borderless) {
        ScopedBoolFlag win_guard(t_in_fs_window_op);
        SetWindowLongPtrW(hwnd, GWL_STYLE, target_style);
        // Clear topmost flag so the borderless window yields focus normally.
        SetWindowLongPtrW(hwnd, GWL_EXSTYLE, target_ex_style);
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
        if (!state.passive) {
            SU_LOG("emulating exclusive fullscreen as borderless (%ldx%ld)",
                    mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top);
        } else {
            SU_LOG("emulating exclusive fullscreen as passive borderless (%ldx%ld)",
                    mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top);
        }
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
    if (t_in_fs_passthrough) {
        return orig ? orig(self, fullscreen, target) : E_FAIL;
    }
    if (self == nullptr) {
        return orig ? orig(self, fullscreen, target) : E_INVALIDARG;
    }
    auto call_orig = [&](BOOL fs, IDXGIOutput *out) -> HRESULT {
        if (orig == nullptr) {
            return E_FAIL;
        }
        ScopedBoolFlag pass_guard(t_in_fs_passthrough);
        return orig(self, fs, out);
    };

    const HotSettings s = get_hot_settings();
    const bool flip_upgraded = is_native_swapchain_flip_upgraded(self);
    bool emulating = false;
    bool loop_blocked = false;
    bool flip_blocked = false;
    EmulatedFullscreen bailout_state;
    bool do_bailout = false;
    bool do_restore_flip_guard = false;
    {
        std::lock_guard<std::mutex> lock(g_fs_mutex);
        if (!s.borderless_fullscreen) {
            clear_guard_sets_locked();
        }
        loop_blocked = !flip_upgraded && (g_fs_loop_blocked.count(self) != 0);
        flip_blocked = flip_upgraded && (g_fs_flip_blocked.count(self) != 0);
        auto it = g_fs.find(self);
        if (it != g_fs.end()) {
            if (loop_blocked && it->second.pending_action == PendingFsAction::BailoutNative) {
                bailout_state = it->second;
                g_fs.erase(it);
                refresh_fs_flags_locked();
                do_bailout = true;
            } else if (flip_blocked && it->second.pending_action == PendingFsAction::BailoutFlipGuard) {
                bailout_state = it->second;
                g_fs.erase(it);
                refresh_fs_flags_locked();
                do_restore_flip_guard = true;
            } else {
                emulating = true;
            }
        }
    }
    if (do_bailout) {
        restore_borderless_window(bailout_state.hwnd, bailout_state);
        SU_WARN("exited borderless fullscreen after repeated ResizeBuffers loop (%ux%u)",
                bailout_state.bailout_width, bailout_state.bailout_height);
    } else if (do_restore_flip_guard) {
        restore_borderless_window(bailout_state.hwnd, bailout_state);
        SU_WARN("restored windowed state on flip-upgraded swapchain after repeated ResizeBuffers loop (%ux%u)",
                bailout_state.bailout_width, bailout_state.bailout_height);
    }
    if (loop_blocked) {
        return call_orig(fullscreen, target);
    }
    if (flip_blocked) {
        if (fullscreen != FALSE) {
            return S_OK;
        }
        BOOL real_fs = FALSE;
        HRESULT gfs_hr = E_FAIL;
        {
            ScopedBoolFlag fs_guard(t_own_fs_call);
            gfs_hr = self->GetFullscreenState(&real_fs, nullptr);
        }
        if (SUCCEEDED(gfs_hr) && real_fs && orig != nullptr) {
            return call_orig(FALSE, nullptr);
        }
        return S_OK;
    }

    const bool want_emulate = s.borderless_fullscreen && !is_native_hdr_display();
    // Flip-promoted swapchains cannot safely enter native exclusive fullscreen under legacy BitBlt call order.
    const bool force_flip_borderless = flip_upgraded && (fullscreen != FALSE);
    if (!want_emulate && !emulating && !force_flip_borderless) {
        return call_orig(fullscreen, target);
    }
    DXGI_SWAP_CHAIN_DESC desc = {};
    if (FAILED(self->GetDesc(&desc)) || desc.OutputWindow == nullptr) {
        if (force_flip_borderless) {
            return S_OK;
        }
        return call_orig(fullscreen, target);
    }
    const HWND hwnd = desc.OutputWindow;

    if (fullscreen) {
        if (want_emulate || flip_upgraded) {
            if (!save_and_enter_borderless(self, hwnd, target, want_emulate)) {
                if (flip_upgraded) {
                    return S_OK;
                }
                return call_orig(fullscreen, target);
            }
            return S_OK;
        }
        // Emulation was disabled or native HDR became active; restore window before entering native fullscreen.
        EmulatedFullscreen prev_state;
        {
            std::lock_guard<std::mutex> lock(g_fs_mutex);
            auto it = g_fs.find(self);
            if (it != g_fs.end()) {
                prev_state = it->second;
                g_fs.erase(it);
                refresh_fs_flags_locked();
            }
        }
        if (prev_state.hwnd != nullptr) {
            restore_borderless_window(hwnd, prev_state);
        }
        return call_orig(fullscreen, target);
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
            if ((want_emulate || flip_upgraded) && !focused && IsWindowVisible(hwnd)) {
                return S_OK;
            }
            state = it->second;
            g_fs.erase(it);
            refresh_fs_flags_locked();
        }
    }
    if (state.hwnd != nullptr) {
        restore_borderless_window(hwnd, state);
        SU_LOG("exited borderless fullscreen");
    }

    BOOL real_fs = FALSE;
    HRESULT gfs_hr = E_FAIL;
    {
        ScopedBoolFlag fs_guard(t_own_fs_call);
        gfs_hr = self->GetFullscreenState(&real_fs, nullptr);
    }
    if (SUCCEEDED(gfs_hr) && real_fs && orig != nullptr) {
        return call_orig(FALSE, nullptr);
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
        if (it != g_fs.end() && !it->second.passive &&
            it->second.pending_action == PendingFsAction::None) {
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
        auto it = g_fs.find(self);
        if (it != g_fs.end() && !it->second.passive &&
            it->second.pending_action == PendingFsAction::None) {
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
    return handle_set_color_space1(g_real_set_cs[Slot].load(std::memory_order_acquire), self, cs);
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

struct SlotPrepareRecord {
    void *target = nullptr;
    size_t slot = 0;
    bool created = false;
    bool reused_disabled = false;
    bool enabled_now = false;
    bool newly_installed = false;
    size_t *next_slot_ptr = nullptr;
    void (*clear_real_slot)(size_t) = nullptr;
};

template <typename PfnType, typename ThunkFn>
bool prepare_slot_hook_locked(
    void *target,
    size_t &next_slot,
    std::array<std::atomic<PfnType>, kMaxVtableSlots> &real_slots,
    const std::array<ThunkFn, kMaxVtableSlots> &thunks,
    void (*clear_real_slot)(size_t),
    SlotPrepareRecord &out_rec) {
    out_rec = {};
    if (target == nullptr || is_hooks_removing()) {
        return false;
    }
    if (is_target_hooked_locked(target)) {
        out_rec.target = target;
        out_rec.reused_disabled = is_target_disabled_locked(target);
        return true;
    }
    if (next_slot >= kMaxVtableSlots) {
        return false;
    }
    const size_t slot = next_slot;
    PfnType orig = nullptr;
    const MH_STATUS cr = MH_CreateHook(
        target,
        reinterpret_cast<void *>(thunks[slot]),
        reinterpret_cast<void **>(&orig));
    if (cr != MH_OK) {
        record_mh_error(cr);
        return false;
    }
    // Publish trampoline before phase-2 enable so concurrent callers never read nullptr.
    real_slots[slot].store(orig, std::memory_order_release);
    ++next_slot;
    out_rec = {target, slot, true, false, false, false, &next_slot, clear_real_slot};
    return true;
}

void rollback_slot_group_locked(SlotPrepareRecord *recs, size_t count) {
    for (size_t i = count; i > 0; --i) {
        const SlotPrepareRecord &rec = recs[i - 1u];
        if (rec.target == nullptr) {
            continue;
        }
        if (rec.enabled_now) {
            // Keep trampoline intact once enabled because in-flight detours cannot be drained under g_hook_mutex.
            MH_DisableHook(rec.target);
            mark_target_disabled_locked(rec.target);
        } else if (rec.created) {
            MH_RemoveHook(rec.target);
            if (rec.clear_real_slot != nullptr) {
                rec.clear_real_slot(rec.slot);
            }
            if (rec.next_slot_ptr != nullptr && *rec.next_slot_ptr == rec.slot + 1u) {
                --(*rec.next_slot_ptr);
            }
        }
    }
}

bool enable_slot_group_locked(SlotPrepareRecord *recs, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        SlotPrepareRecord &rec = recs[i];
        if (rec.created) {
            const MH_STATUS en = MH_EnableHook(rec.target);
            if (en != MH_OK) {
                record_mh_error(en);
                rollback_slot_group_locked(recs, count);
                return false;
            }
            register_hook_target_locked(rec.target);
            rec.enabled_now = true;
            rec.newly_installed = true;
        } else if (rec.reused_disabled) {
            if (!try_reuse_existing_hook_locked(rec.target)) {
                rollback_slot_group_locked(recs, count);
                return false;
            }
            rec.enabled_now = true;
        }
    }
    return true;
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
            SlotPrepareRecord fs_recs[3]{};
            const bool prep_fs =
                prepare_slot_hook_locked(
                    fn_set_fs, g_next_set_fs_slot, g_real_set_fs, kSetFsThunks,
                    +[](size_t s) { g_real_set_fs[s].store(nullptr, std::memory_order_release); }, fs_recs[0]) &&
                prepare_slot_hook_locked(
                    fn_get_fs, g_next_get_fs_slot, g_real_get_fs, kGetFsThunks,
                    +[](size_t s) { g_real_get_fs[s].store(nullptr, std::memory_order_release); }, fs_recs[1]) &&
                prepare_slot_hook_locked(
                    fn_resize_target, g_next_resize_target_slot, g_real_resize_target, kResizeTargetThunks,
                    +[](size_t s) { g_real_resize_target[s].store(nullptr, std::memory_order_release); }, fs_recs[2]);
            if (prep_fs && enable_slot_group_locked(fs_recs, 3u)) {
                log_fs = !g_swapchain_fs_hooked.exchange(true, std::memory_order_acq_rel);
            } else if (!prep_fs) {
                rollback_slot_group_locked(fs_recs, 3u);
            }

            SlotPrepareRecord out_rec{};
            if (prepare_slot_hook_locked(
                    fn_get_output, g_next_get_output_slot, g_real_get_output, kGetOutputThunks,
                    +[](size_t s) { g_real_get_output[s].store(nullptr, std::memory_order_release); }, out_rec) &&
                enable_slot_group_locked(&out_rec, 1u)) {
                log_out = !g_swapchain_output_hooked.exchange(true, std::memory_order_acq_rel);
            }
        }

        if (check_fn != nullptr && set_fn != nullptr) {
            SlotPrepareRecord cs_recs[2]{};
            const bool prep_cs =
                prepare_slot_hook_locked(
                    check_fn, g_next_check_cs_slot, g_real_check_cs, kCheckCsThunks,
                    +[](size_t s) { g_real_check_cs[s].store(nullptr, std::memory_order_release); }, cs_recs[0]) &&
                prepare_slot_hook_locked(
                    set_fn, g_next_set_cs_slot, g_real_set_cs, kSetCsThunks,
                    +[](size_t s) { g_real_set_cs[s].store(nullptr, std::memory_order_release); }, cs_recs[1]);
            if (prep_cs && enable_slot_group_locked(cs_recs, 2u)) {
                if (!g_swapchain_cs_hooked.exchange(true, std::memory_order_acq_rel)) {
                    log_cs_first = true;
                } else if (cs_recs[1].newly_installed) {
                    log_cs_extra = true;
                }
            } else if (!prep_cs) {
                rollback_slot_group_locked(cs_recs, 2u);
            }
        }
    }

    if (has_active_hooks()) {
        pin_self_module();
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

IDXGIFactory1 *create_fresh_dxgi_factory(bool allow_load_library) {
    HMODULE dxgi = resolve_sys_dxgi(allow_load_library);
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

void release_watch_factory() {
    IDXGIFactory1 *old = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_watch_factory_mutex);
        old = g_watch_factory;
        g_watch_factory = nullptr;
    }
    if (old != nullptr) {
        old->Release();
    }
}

void store_watch_factory(IDXGIFactory1 *fresh) {
    if (fresh != nullptr) {
        fresh->AddRef();
    }
    IDXGIFactory1 *old = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_watch_factory_mutex);
        old = g_watch_factory;
        g_watch_factory = fresh;
    }
    if (old != nullptr) {
        old->Release();
    }
}

bool is_watch_factory_stale() {
    std::lock_guard<std::mutex> lock(g_watch_factory_mutex);
    return g_watch_factory == nullptr || g_watch_factory->IsCurrent() == FALSE;
}

void query_emulated_fullscreen_state(bool &active, bool &passive) {
    std::lock_guard<std::mutex> lock(g_fs_mutex);
    active = !g_fs.empty();
    passive = false;
    for (const auto &[sc, st] : g_fs) {
        (void)sc;
        if (st.passive) {
            passive = true;
            break;
        }
    }
}

} // namespace

void clear_swapchain_hook_flags_locked() {
    g_swapchain_cs_hooked.store(false, std::memory_order_release);
    g_swapchain_fs_hooked.store(false, std::memory_order_release);
    g_swapchain_output_hooked.store(false, std::memory_order_release);
}

void reset_swapchain_hook_state_locked() {
    g_initial_metrics_probed.store(false, std::memory_order_release);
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
}

void release_swapchain_runtime_state() {
    release_watch_factory();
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
        g_fs_passive_set.clear();
        g_fs_loop_blocked.clear();
        g_fs_flip_blocked.clear();
        g_startup_fs_hwnds.clear();
        g_startup_fs_nonempty.store(false, std::memory_order_release);
        refresh_fs_flags_locked();
    }
    for (IDXGIOutput *out : outputs_to_release) {
        out->Release();
    }
    {
        std::lock_guard<std::mutex> lock(g_cs_mutex);
        g_sc_states.clear();
    }
    g_game_color_space.store(-1, std::memory_order_relaxed);
    g_actual_dwm_label.store(-1, std::memory_order_relaxed);
}

void probe_initial_display_metrics(bool allow_load_library) {
    if (g_initial_metrics_probed.load(std::memory_order_acquire)) {
        return;
    }
    IDXGIFactory1 *factory = create_fresh_dxgi_factory(allow_load_library);
    if (factory == nullptr) {
        return;
    }
    refresh_adapter_topology_from_factory(factory);
    const HMONITOR primary_mon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    IDXGIOutput *out = output_for_monitor(factory, primary_mon);
    if (out == nullptr) {
        for (UINT a = 0; out == nullptr; ++a) {
            IDXGIAdapter1 *adapter = nullptr;
            if (FAILED(factory->EnumAdapters1(a, &adapter)) || adapter == nullptr) {
                break;
            }
            if (FAILED(adapter->EnumOutputs(0, &out))) {
                out = nullptr;
            }
            adapter->Release();
        }
    }
    if (out != nullptr) {
        IDXGIOutput6 *out6 = nullptr;
        if (SUCCEEDED(out->QueryInterface(__uuidof(IDXGIOutput6), reinterpret_cast<void **>(&out6))) && out6 != nullptr) {
            DXGI_OUTPUT_DESC1 real_desc{};
            if (SUCCEEDED(call_real_get_desc1(out6, &real_desc))) {
                update_real_display_metrics(real_desc, false);
                g_initial_metrics_probed.store(true, std::memory_order_release);
            }
            out6->Release();
        }
        out->Release();
    }
    factory->Release();
}

void fill_swapchain_telemetry(HookTelemetry &out) {
    out.swapchain_cs_hooked = g_swapchain_cs_hooked.load(std::memory_order_acquire);
    out.swapchain_fs_hooked = g_swapchain_fs_hooked.load(std::memory_order_acquire);
    out.swapchain_output_hooked = g_swapchain_output_hooked.load(std::memory_order_acquire);
    out.hooked_vtable_count = g_swapchain_vtbl_count.load(std::memory_order_relaxed);
    out.game_color_space = g_game_color_space.load(std::memory_order_relaxed);
    out.actual_dwm_label = g_actual_dwm_label.load(std::memory_order_relaxed);
    out.optimus_output_fallbacks = g_optimus_output_fallbacks.load(std::memory_order_relaxed);
    bool fs_active = false;
    bool fs_passive = false;
    query_emulated_fullscreen_state(fs_active, fs_passive);
    out.emulate_fullscreen_active = fs_active;
    out.emulate_fullscreen_passive = fs_passive;
    out.emulate_fullscreen_loop_blocked = g_fs_loop_blocked_active.load(std::memory_order_acquire);
    out.emulate_fullscreen_flip_guarded = g_fs_flip_blocked_active.load(std::memory_order_acquire);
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
    auto clear_startup_fs = [&]() {
        if (hwnd == nullptr || !hooks::g_startup_fs_nonempty.load(std::memory_order_acquire)) {
            return;
        }
        std::lock_guard<std::mutex> lock(hooks::g_fs_mutex);
        hooks::g_startup_fs_hwnds.erase(static_cast<HWND>(hwnd));
        hooks::g_startup_fs_nonempty.store(!hooks::g_startup_fs_hwnds.empty(), std::memory_order_release);
    };
    if (desc.back_buffer.texture.samples > 1 || hwnd == nullptr) {
        clear_startup_fs();
        return false;
    }
    uint32_t eff_w = desc.back_buffer.texture.width;
    uint32_t eff_h = desc.back_buffer.texture.height;
    if (eff_w == 0 || eff_h == 0) {
        RECT rc{};
        if (GetClientRect(static_cast<HWND>(hwnd), &rc) && rc.right > rc.left && rc.bottom > rc.top) {
            if (eff_w == 0) {
                eff_w = static_cast<uint32_t>(rc.right - rc.left);
            }
            if (eff_h == 0) {
                eff_h = static_cast<uint32_t>(rc.bottom - rc.top);
            }
        }
    }
    if (eff_w < 320 || eff_h < 240) {
        clear_startup_fs();
        return false;
    }
    ensure_settings_loaded(nullptr);
    if (!desc.fullscreen_state || !get_hot_settings().borderless_fullscreen) {
        clear_startup_fs();
        return false;
    }
    // Refresh metrics on the target window monitor so native HDR secondary monitors are not stripped to windowed.
    if (IDXGIFactory1 *factory = hooks::create_fresh_dxgi_factory(false)) {
        hooks::poll_output_metrics(factory, static_cast<HWND>(hwnd), false);
        factory->Release();
    }
    if (is_native_hdr_display()) {
        clear_startup_fs();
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
        hooks::g_startup_fs_nonempty.store(true, std::memory_order_release);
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
        st.failed_dwm_label = -1;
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
    if (sc == nullptr || sc->get_device() == nullptr || sc->get_back_buffer_count() == 0) {
        return;
    }
    const auto bb0 = sc->get_back_buffer(0);
    if (bb0.handle == 0) {
        return;
    }
    const auto bb_desc = sc->get_device()->get_resource_desc(bb0);
    if (bb_desc.texture.width < 320 || bb_desc.texture.height < 240) {
        // Ignore auxiliary DX12/D3D11 probe swapchains so main display/color state stays intact.
        return;
    }
    hooks::update_render_device_vendor(sc->get_device());
    if (!hooks::is_dxgi_api(sc)) {
        return;
    }

    hooks::refresh_fg_stacks_cache();

    auto *native = reinterpret_cast<IDXGISwapChain *>(sc->get_native());
    hooks::install_swapchain_hooks(native);

    const auto fmt = reshade::api::format_to_default_typed(bb_desc.texture.format, 0);
    const bool non_hdr_resize = resize && !is_high_bit_depth_format(fmt);

    if (native != nullptr) {
        std::lock_guard<std::mutex> lock(hooks::g_cs_mutex);
        auto &st = hooks::g_sc_states[native];
        st.actual_dwm_label = -1;
        st.failed_dwm_label = -1;
        if (!resize || non_hdr_resize) {
            st.game_cs = resize ? 0 : -1;
            st.saw_reshade_hdr = false;
            if (!resize) {
                st.ever_declared_scrgb = false;
            }
            hooks::g_game_color_space.store(st.game_cs, std::memory_order_relaxed);
        }
        hooks::g_actual_dwm_label.store(-1, std::memory_order_relaxed);
    }

    DXGI_SWAP_CHAIN_DESC desc = {};
    const bool have_sc_desc = (native != nullptr && SUCCEEDED(native->GetDesc(&desc)));

    if (resize && native != nullptr) {
        const bool flip_upgraded = is_native_swapchain_flip_upgraded(native);
        bool client_matches_bb = false;
        if (have_sc_desc && desc.OutputWindow != nullptr) {
            RECT crc{};
            if (GetClientRect(desc.OutputWindow, &crc)) {
                const int cw = crc.right - crc.left;
                const int ch = crc.bottom - crc.top;
                client_matches_bb =
                    (cw == static_cast<int>(bb_desc.texture.width)) &&
                    (ch == static_cast<int>(bb_desc.texture.height));
            }
        }
        const uint64_t now_ms = GetTickCount64();
        std::lock_guard<std::mutex> lock(hooks::g_fs_mutex);
        auto it = hooks::g_fs.find(native);
        if (it != hooks::g_fs.end() &&
            it->second.pending_action != hooks::PendingFsAction::BailoutNative &&
            it->second.pending_action != hooks::PendingFsAction::BailoutFlipGuard) {
            const ResizeLoopAction action = evaluate_resize_loop_step(
                it->second.resize_tracker,
                it->second.passive,
                flip_upgraded,
                bb_desc.texture.width,
                bb_desc.texture.height,
                now_ms);
            if (action == ResizeLoopAction::EnterPassive) {
                it->second.passive = true;
                it->second.bailout_width = bb_desc.texture.width;
                it->second.bailout_height = bb_desc.texture.height;
                it->second.pending_action = (flip_upgraded && !client_matches_bb)
                    ? hooks::PendingFsAction::EnterPassiveMatch
                    : hooks::PendingFsAction::EnterPassive;
                hooks::g_fs_passive_set.insert(native);
                hooks::refresh_fs_flags_locked();
            } else if (action == ResizeLoopAction::BailoutNative) {
                it->second.pending_action = hooks::PendingFsAction::BailoutNative;
                it->second.bailout_width = bb_desc.texture.width;
                it->second.bailout_height = bb_desc.texture.height;
                hooks::g_fs_loop_blocked.insert(native);
                hooks::refresh_fs_flags_locked();
            } else if (action == ResizeLoopAction::BailoutFlipGuard) {
                it->second.pending_action = hooks::PendingFsAction::BailoutFlipGuard;
                it->second.bailout_width = bb_desc.texture.width;
                it->second.bailout_height = bb_desc.texture.height;
                hooks::g_fs_flip_blocked.insert(native);
                hooks::refresh_fs_flags_locked();
            }
        }
    }

    if (have_sc_desc) {
        hooks::g_sc_buffer_count.store(desc.BufferCount, std::memory_order_relaxed);
        hooks::g_sc_swap_effect.store(static_cast<uint32_t>(desc.SwapEffect), std::memory_order_relaxed);
        hooks::g_sc_flags.store(desc.Flags, std::memory_order_relaxed);
        hooks::g_sc_sample_count.store(desc.SampleDesc.Count, std::memory_order_relaxed);
        hooks::g_sc_windowed.store(desc.Windowed != FALSE, std::memory_order_relaxed);

        if (desc.OutputWindow != nullptr) {
            IDXGIFactory1 *factory = hooks::create_fresh_dxgi_factory();
            if (factory == nullptr) {
                native->GetParent(__uuidof(IDXGIFactory1), reinterpret_cast<void **>(&factory));
            }
            if (factory != nullptr) {
                hooks::store_watch_factory(factory);
                hooks::refresh_adapter_topology_from_factory(factory);
                hooks::poll_output_metrics(factory, desc.OutputWindow, true);
                factory->Release();
            }

            if (!resize) {
                bool startup_fs = false;
                bool loop_blocked = false;
                bool flip_blocked = false;
                {
                    std::lock_guard<std::mutex> lock(hooks::g_fs_mutex);
                    startup_fs = hooks::g_startup_fs_hwnds.erase(desc.OutputWindow) > 0;
                    hooks::g_startup_fs_nonempty.store(!hooks::g_startup_fs_hwnds.empty(), std::memory_order_release);
                    loop_blocked = hooks::g_fs_loop_blocked.count(native) != 0;
                    flip_blocked = hooks::g_fs_flip_blocked.count(native) != 0;
                }
                if (startup_fs && !loop_blocked && !flip_blocked &&
                    !is_native_hdr_display() && get_hot_settings().borderless_fullscreen) {
                    hooks::save_and_enter_borderless(native, desc.OutputWindow, nullptr, true);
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
        const bool erased = hooks::g_sc_states.erase(native) > 0;
        empty_sc = erased && hooks::g_sc_states.empty();
    }
    if (empty_sc) {
        hooks::reset_nvapi_hdr_mode_on_destroy();
        hooks::release_watch_factory();
        hooks::g_game_color_space.store(-1, std::memory_order_relaxed);
        hooks::g_actual_dwm_label.store(-1, std::memory_order_relaxed);
    }

    IDXGIOutput *output_to_release = nullptr;
    {
        std::lock_guard<std::mutex> lock(hooks::g_fs_mutex);
        auto it = hooks::g_fs.find(native);
        if (it != hooks::g_fs.end()) {
            output_to_release = it->second.output;
            hooks::g_fs.erase(it);
        }
        hooks::g_fs_passive_set.erase(native);
        hooks::g_fs_loop_blocked.erase(native);
        hooks::g_fs_flip_blocked.erase(native);
        hooks::refresh_fs_flags_locked();
    }
    if (output_to_release != nullptr) {
        output_to_release->Release();
    }
}

void poll_borderless_emulation_health(reshade::api::swapchain *sc) {
    if (!get_hot_settings().borderless_fullscreen &&
        hooks::g_fs_guard_sets_nonempty.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> lock(hooks::g_fs_mutex);
        hooks::clear_guard_sets_locked();
    }
    if (!hooks::g_fs_pending_work.load(std::memory_order_acquire)) {
        return;
    }
    if (!hooks::is_dxgi_api(sc)) {
        return;
    }
    auto *native = reinterpret_cast<IDXGISwapChain *>(sc->get_native());
    if (native == nullptr) {
        return;
    }
    hooks::EmulatedFullscreen state;
    hooks::PendingFsAction action = hooks::PendingFsAction::None;
    HWND match_hwnd = nullptr;
    uint32_t log_w = 0;
    uint32_t log_h = 0;
    {
        std::lock_guard<std::mutex> lock(hooks::g_fs_mutex);
        auto it = hooks::g_fs.find(native);
        if (it != hooks::g_fs.end()) {
            action = it->second.pending_action;
            if (action == hooks::PendingFsAction::BailoutNative ||
                action == hooks::PendingFsAction::BailoutFlipGuard) {
                state = it->second;
                hooks::g_fs.erase(it);
                hooks::refresh_fs_flags_locked();
            } else if (action == hooks::PendingFsAction::EnterPassive ||
                       action == hooks::PendingFsAction::EnterPassiveMatch) {
                it->second.pending_action = hooks::PendingFsAction::None;
                match_hwnd = it->second.hwnd;
                log_w = it->second.bailout_width;
                log_h = it->second.bailout_height;
                hooks::refresh_fs_flags_locked();
            }
        }
    }
    if (action == hooks::PendingFsAction::BailoutNative) {
        hooks::restore_borderless_window(state.hwnd, state);
        SU_WARN("exited borderless fullscreen after repeated ResizeBuffers loop (%ux%u)",
                state.bailout_width, state.bailout_height);
    } else if (action == hooks::PendingFsAction::BailoutFlipGuard) {
        hooks::restore_borderless_window(state.hwnd, state);
        SU_WARN("restored windowed state on flip-upgraded swapchain after repeated ResizeBuffers loop (%ux%u)",
                state.bailout_width, state.bailout_height);
    } else if (action == hooks::PendingFsAction::EnterPassiveMatch) {
        hooks::resize_borderless_window_to_backbuffer(match_hwnd, log_w, log_h);
        SU_WARN("switched borderless fullscreen to passive mode and matched backbuffer (%ux%u)",
                log_w, log_h);
    } else if (action == hooks::PendingFsAction::EnterPassive) {
        SU_WARN("switched borderless fullscreen to passive mode after repeated ResizeBuffers loop (%ux%u)",
                log_w, log_h);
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
    int cur_failed_dwm = -1;
    bool cur_ever_scrgb = false;
    {
        std::lock_guard<std::mutex> lock(hooks::g_cs_mutex);
        auto &st = hooks::g_sc_states[native];
        cur_dwm = st.actual_dwm_label;
        cur_failed_dwm = st.failed_dwm_label;
        cur_ever_scrgb = st.ever_declared_scrgb;
    }

    auto apply_cs = [&](DXGI_COLOR_SPACE_TYPE want) -> bool {
        IDXGISwapChain3 *sc3 = nullptr;
        if (SUCCEEDED(native->QueryInterface(__uuidof(IDXGISwapChain3), reinterpret_cast<void **>(&sc3))) &&
            sc3 != nullptr) {
            // Dispatch through the COM vtable with bypass flag so multi-vtable proxy swapchains use their own trampoline.
            HRESULT hr = E_FAIL;
            {
                hooks::ScopedBoolFlag cs_guard(hooks::t_own_cs_call);
                hr = sc3->SetColorSpace1(want);
            }
            sc3->Release();
            if (SUCCEEDED(hr)) {
                {
                    std::lock_guard<std::mutex> lock(hooks::g_cs_mutex);
                    auto &st = hooks::g_sc_states[native];
                    st.actual_dwm_label = static_cast<int>(want);
                    st.failed_dwm_label = -1;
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
        {
            std::lock_guard<std::mutex> lock(hooks::g_cs_mutex);
            hooks::g_sc_states[native].failed_dwm_label = static_cast<int>(want);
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

    if (desired != DXGI_COLOR_SPACE_CUSTOM &&
        cur_dwm != static_cast<int>(desired) &&
        cur_failed_dwm != static_cast<int>(desired)) {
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

    const bool factory_stale = hooks::is_watch_factory_stale();
    if (!mon_changed && !factory_stale) {
        return;
    }

    if (IDXGIFactory1 *fresh = hooks::create_fresh_dxgi_factory()) {
        hooks::store_watch_factory(fresh);
        hooks::refresh_adapter_topology_from_factory(fresh);
        hooks::poll_output_metrics(fresh, desc.OutputWindow, true);
        fresh->Release();
    }
}

} // namespace su
