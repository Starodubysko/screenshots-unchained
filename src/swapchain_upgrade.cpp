#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dxgi1_4.h>

#include "swapchain_upgrade.hpp"
#include "config.hpp"

#include <deque>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace su {

namespace {

constexpr uint32_t kDxgiFlagGdiCompatible = static_cast<uint32_t>(DXGI_SWAP_CHAIN_FLAG_GDI_COMPATIBLE);

struct PendingUpgrade {
    reshade::api::format target_format = reshade::api::format::unknown;
    reshade::api::format original_format = reshade::api::format::unknown;
    bool original_was_srgb = false;
    bool flip_upgraded = false;
    bool explicit_8bit_request = false;
    SwapchainSkipReason skip_reason = SwapchainSkipReason::None;
};

struct BufferRecord {
    reshade::api::swapchain *sc = nullptr;
    reshade::api::format target_format = reshade::api::format::unknown;
};

struct SwapchainRecord {
    reshade::api::device *dev = nullptr;
    void *hwnd = nullptr;
    void *native = nullptr;
    bool upgraded = false;
    bool flip_upgraded = false;
    reshade::api::format target_format = reshade::api::format::unknown;
    reshade::api::format original_format = reshade::api::format::unknown;
    bool original_was_srgb = false;
    bool srgb_rtv_seen = false;
    SwapchainSkipReason skip_reason = SwapchainSkipReason::None;
    uint32_t rtv_rewrites = 0;
    uint32_t srv_rewrites = 0;
    uint32_t resize_count = 0;
    std::vector<uint64_t> buffers;
};

constexpr size_t kMaxPendingPerHwnd = 4u;

std::shared_mutex g_mutex;
std::unordered_map<void *, std::deque<PendingUpgrade>> g_pending;
std::unordered_map<uint64_t, BufferRecord> g_buffers;
std::unordered_map<reshade::api::swapchain *, SwapchainRecord> g_swapchains;
std::unordered_set<void *> g_flip_upgraded_native;

bool is_8bit_sdr_format(reshade::api::format fmt, bool &was_srgb) {
    using F = reshade::api::format;
    switch (fmt) {
    case F::r8g8b8a8_unorm_srgb:
    case F::b8g8r8a8_unorm_srgb:
    case F::r8g8b8x8_unorm_srgb:
    case F::b8g8r8x8_unorm_srgb:
        was_srgb = true;
        return true;
    case F::r8g8b8a8_unorm:
    case F::b8g8r8a8_unorm:
    case F::r8g8b8x8_unorm:
    case F::b8g8r8x8_unorm:
    case F::r8g8b8a8_typeless:
    case F::b8g8r8a8_typeless:
        was_srgb = false;
        return true;
    default:
        was_srgb = false;
        return false;
    }
}

bool is_srgb_format(reshade::api::format fmt) {
    using F = reshade::api::format;
    return fmt == F::r8g8b8a8_unorm_srgb ||
           fmt == F::b8g8r8a8_unorm_srgb ||
           fmt == F::r8g8b8x8_unorm_srgb ||
           fmt == F::b8g8r8x8_unorm_srgb;
}

bool is_flip_mode(uint32_t present_mode) {
    return present_mode == static_cast<uint32_t>(DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL) ||
           present_mode == static_cast<uint32_t>(DXGI_SWAP_EFFECT_FLIP_DISCARD);
}

void clear_buffers_locked(SwapchainRecord &rec) {
    for (uint64_t handle : rec.buffers) {
        g_buffers.erase(handle);
    }
    rec.buffers.clear();
}

void erase_swapchain_locked(reshade::api::swapchain *sc) {
    auto it = g_swapchains.find(sc);
    if (it == g_swapchains.end()) {
        return;
    }
    if (it->second.native != nullptr) {
        g_flip_upgraded_native.erase(it->second.native);
    }
    clear_buffers_locked(it->second);
    g_swapchains.erase(it);
}

void prune_dead_pending_locked() {
    for (auto it = g_pending.begin(); it != g_pending.end(); ) {
        if (it->second.empty() || !IsWindow(static_cast<HWND>(it->first))) {
            it = g_pending.erase(it);
        } else {
            ++it;
        }
    }
}

void push_pending_locked(void *hwnd, const PendingUpgrade &entry) {
    if (hwnd == nullptr) {
        return;
    }
    prune_dead_pending_locked();
    auto &q = g_pending[hwnd];
    if (q.size() >= kMaxPendingPerHwnd) {
        q.pop_front();
    }
    q.push_back(entry);
}

const SwapchainRecord *find_upgraded_by_hwnd_locked(void *hwnd) {
    if (hwnd == nullptr) {
        return nullptr;
    }
    for (const auto &[sc, rec] : g_swapchains) {
        (void)sc;
        if (rec.upgraded && rec.hwnd == hwnd) {
            return &rec;
        }
    }
    return nullptr;
}

SwapchainUpgradeState to_upgrade_state(const SwapchainRecord &rec) {
    SwapchainUpgradeState out;
    out.upgraded = rec.upgraded;
    out.flip_upgraded = rec.flip_upgraded;
    out.srgb_rtv_seen = rec.srgb_rtv_seen;
    out.original_format = rec.original_format;
    out.skip_reason = rec.skip_reason;
    out.rtv_rewrites = rec.rtv_rewrites;
    out.srv_rewrites = rec.srv_rewrites;
    out.resize_count = rec.resize_count;
    return out;
}

} // namespace

bool on_upgrade_create_swapchain(reshade::api::device_api api, reshade::api::swapchain_desc &desc, void *hwnd) {
    auto mark_unupgraded = [&](SwapchainSkipReason reason) {
        if (hwnd == nullptr) {
            return;
        }
        std::unique_lock<std::shared_mutex> lock(g_mutex);
        push_pending_locked(hwnd, PendingUpgrade{
            reshade::api::format::unknown,
            desc.back_buffer.texture.format,
            false,
            false,
            false,
            reason
        });
    };

    if (api != reshade::api::device_api::d3d10 &&
        api != reshade::api::device_api::d3d11 &&
        api != reshade::api::device_api::d3d12) {
        mark_unupgraded(SwapchainSkipReason::NonD3D11);
        return false;
    }

    bool prev_upgraded = false;
    bool prev_flip_upgraded = false;
    reshade::api::format prev_target = reshade::api::format::unknown;
    reshade::api::format prev_orig_fmt = reshade::api::format::unknown;
    bool prev_orig_srgb = false;
    {
        std::shared_lock<std::shared_mutex> lock(g_mutex);
        if (const SwapchainRecord *prev = find_upgraded_by_hwnd_locked(hwnd)) {
            prev_upgraded = true;
            prev_flip_upgraded = prev->flip_upgraded;
            prev_target = prev->target_format;
            prev_orig_fmt = prev->original_format;
            prev_orig_srgb = prev->original_was_srgb;
        }
    }

    if (desc.back_buffer.texture.samples > 1) {
        mark_unupgraded(SwapchainSkipReason::Msaa);
        return false;
    }

    uint32_t eff_w = desc.back_buffer.texture.width;
    uint32_t eff_h = desc.back_buffer.texture.height;
    if ((eff_w == 0 || eff_h == 0) && hwnd != nullptr) {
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
    if (!prev_upgraded && (eff_w < 320 || eff_h < 240)) {
        // Small ResizeBuffers(1, ...) on a FLIP_* swapchain still needs at least 2 back buffers.
        if (api == reshade::api::device_api::d3d11 &&
            is_flip_mode(desc.present_mode) &&
            desc.back_buffer_count == 1) {
            desc.back_buffer_count = 2;
            return true;
        }
        mark_unupgraded(SwapchainSkipReason::TooSmall);
        return false;
    }

    if ((desc.back_buffer.usage & reshade::api::resource_usage::render_target) == reshade::api::resource_usage::undefined) {
        mark_unupgraded(SwapchainSkipReason::NoRtvUsage);
        return false;
    }

    // Only D3D11 supports swapchain format upgrades (D3D10 forbids FLIP_*; D3D12 bakes PSO RTV formats).
    if (api != reshade::api::device_api::d3d11) {
        mark_unupgraded(SwapchainSkipReason::NonD3D11);
        return false;
    }

    if ((desc.present_flags & kDxgiFlagGdiCompatible) != 0u) {
        mark_unupgraded(SwapchainSkipReason::GdiCompatible);
        return false;
    }

    if (hwnd == nullptr) {
        return false;
    }

    ensure_settings_loaded(nullptr);
    const HotSettings s = get_hot_settings();
    bool modified = false;

    if (s.swapchain_upgrade == SwapchainUpgradeMode::Off) {
        if ((prev_upgraded || is_flip_mode(desc.present_mode)) && desc.back_buffer_count == 1) {
            desc.back_buffer_count = 2;
            modified = true;
        }
        mark_unupgraded(SwapchainSkipReason::ModeOff);
        return modified;
    }

    bool was_srgb = false;
    bool explicit_8bit = false;
    reshade::api::format orig_fmt = desc.back_buffer.texture.format;
    reshade::api::format target = reshade::api::format::unknown;
    if (is_8bit_sdr_format(desc.back_buffer.texture.format, was_srgb)) {
        explicit_8bit = true;
        target = (s.swapchain_upgrade == SwapchainUpgradeMode::ForceFp16)
            ? reshade::api::format::r16g16b16a16_float
            : reshade::api::format::r10g10b10a2_unorm;
    } else if (prev_upgraded &&
               (desc.back_buffer.texture.format == reshade::api::format::unknown ||
                desc.back_buffer.texture.format == prev_target)) {
        target = prev_target;
        was_srgb = prev_orig_srgb;
        orig_fmt = prev_orig_fmt;
    } else {
        if ((prev_upgraded || is_flip_mode(desc.present_mode)) && desc.back_buffer_count == 1) {
            desc.back_buffer_count = 2;
            modified = true;
        }
        mark_unupgraded(SwapchainSkipReason::Not8Bit);
        return modified;
    }

    desc.back_buffer.texture.format = target;
    if (desc.back_buffer_count == 1) {
        desc.back_buffer_count = 2;
    }
    bool flip_upgraded = prev_flip_upgraded;
    switch (desc.present_mode) {
    case static_cast<uint32_t>(DXGI_SWAP_EFFECT_DISCARD):
        desc.present_mode = static_cast<uint32_t>(DXGI_SWAP_EFFECT_FLIP_DISCARD);
        flip_upgraded = true;
        break;
    case static_cast<uint32_t>(DXGI_SWAP_EFFECT_SEQUENTIAL):
        desc.present_mode = static_cast<uint32_t>(DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL);
        flip_upgraded = true;
        break;
    default:
        break;
    }

    {
        std::unique_lock<std::shared_mutex> lock(g_mutex);
        push_pending_locked(
            hwnd,
            PendingUpgrade{target, orig_fmt, was_srgb, flip_upgraded, explicit_8bit, SwapchainSkipReason::None});
    }
    return true;
}

bool on_upgrade_init_swapchain(reshade::api::swapchain *sc, bool resize) {
    if (sc == nullptr || sc->get_device() == nullptr) {
        return false;
    }
    const auto api = sc->get_device()->get_api();
    void *const hwnd = sc->get_hwnd();
    void *const native = reinterpret_cast<void *>(sc->get_native());

    PendingUpgrade pending{};
    bool had_pending = false;
    if (hwnd != nullptr) {
        std::unique_lock<std::shared_mutex> lock(g_mutex);
        auto it = g_pending.find(hwnd);
        if (it != g_pending.end() && !it->second.empty()) {
            pending = it->second.front();
            it->second.pop_front();
            had_pending = true;
            if (it->second.empty()) {
                g_pending.erase(it);
            }
        }
    }

    const uint32_t count = sc->get_back_buffer_count();
    if (count == 0) {
        return false;
    }
    const auto bb0 = sc->get_back_buffer(0);
    if (bb0.handle == 0) {
        return false;
    }
    const auto bb_desc = sc->get_device()->get_resource_desc(bb0);
    const auto actual_fmt = reshade::api::format_to_default_typed(bb_desc.texture.format, 0);

    std::unique_lock<std::shared_mutex> lock(g_mutex);
    const auto prev_it = g_swapchains.find(sc);
    const bool had_prev = (prev_it != g_swapchains.end());
    const bool prev_upgraded = had_prev && prev_it->second.upgraded;
    const bool prev_flip_upgraded = had_prev && prev_it->second.flip_upgraded;
    const uint32_t next_resizes = (had_prev ? prev_it->second.resize_count : 0u) + (resize ? 1u : 0u);
    const uint32_t prev_rtv_rewrites = had_prev ? prev_it->second.rtv_rewrites : 0u;
    const uint32_t prev_srv_rewrites = had_prev ? prev_it->second.srv_rewrites : 0u;

    if (api != reshade::api::device_api::d3d11) {
        SwapchainRecord diag;
        diag.dev = sc->get_device();
        diag.hwnd = hwnd;
        diag.native = native;
        diag.upgraded = false;
        diag.flip_upgraded = false;
        diag.original_format = (had_pending && pending.original_format != reshade::api::format::unknown)
            ? pending.original_format
            : actual_fmt;
        diag.skip_reason = had_pending ? pending.skip_reason : SwapchainSkipReason::NonD3D11;
        diag.resize_count = next_resizes;
        erase_swapchain_locked(sc);
        if (native != nullptr) {
            g_flip_upgraded_native.erase(native);
        }
        g_swapchains.emplace(sc, std::move(diag));
        return false;
    }

    const bool requested_upgrade = had_pending && pending.target_format != reshade::api::format::unknown;
    reshade::api::format expected = reshade::api::format::unknown;
    if (requested_upgrade) {
        expected = pending.target_format;
    } else if (prev_upgraded &&
               is_high_bit_depth_format(actual_fmt) &&
               actual_fmt == prev_it->second.target_format &&
               (!had_pending || pending.skip_reason == SwapchainSkipReason::ModeOff)) {
        // ResizeBuffers(..., DXGI_FORMAT_UNKNOWN) after disabling upgrade retains the active high-bit format.
        expected = actual_fmt;
    }

    if (expected == reshade::api::format::unknown || actual_fmt != expected) {
        // DXGI keeps the FLIP swap effect across ResizeBuffers even if the format upgrade stops.
        const bool keep_flip = resize && prev_flip_upgraded;
        SwapchainRecord diag;
        diag.dev = sc->get_device();
        diag.hwnd = hwnd;
        diag.native = native;
        diag.upgraded = false;
        diag.flip_upgraded = keep_flip;
        diag.original_format = (had_pending && pending.original_format != reshade::api::format::unknown)
            ? pending.original_format
            : actual_fmt;
        if (expected != reshade::api::format::unknown && actual_fmt != expected) {
            diag.skip_reason = SwapchainSkipReason::InitMismatch;
        } else if (had_pending && pending.skip_reason != SwapchainSkipReason::None) {
            diag.skip_reason = pending.skip_reason;
        } else if (had_prev) {
            diag.skip_reason = prev_it->second.skip_reason;
        }
        diag.rtv_rewrites = prev_rtv_rewrites;
        diag.srv_rewrites = prev_srv_rewrites;
        diag.resize_count = next_resizes;
        erase_swapchain_locked(sc);
        if (native != nullptr) {
            if (keep_flip) {
                g_flip_upgraded_native.insert(native);
            } else {
                g_flip_upgraded_native.erase(native);
            }
        }
        g_swapchains.emplace(sc, std::move(diag));
        return false;
    }

    const bool orig_srgb = requested_upgrade
        ? pending.original_was_srgb
        : (had_prev ? prev_it->second.original_was_srgb : false);
    const reshade::api::format orig_fmt = requested_upgrade
        ? pending.original_format
        : (had_prev ? prev_it->second.original_format : actual_fmt);
    const bool seen_srgb = orig_srgb || (prev_upgraded && prev_it->second.srgb_rtv_seen);
    const bool flip_upgraded =
        (requested_upgrade && pending.flip_upgraded) ||
        (prev_upgraded && prev_flip_upgraded) ||
        (resize && prev_flip_upgraded);
    erase_swapchain_locked(sc);

    SwapchainRecord rec;
    rec.dev = sc->get_device();
    rec.hwnd = hwnd;
    rec.native = native;
    rec.upgraded = true;
    rec.flip_upgraded = flip_upgraded;
    rec.target_format = expected;
    rec.original_format = orig_fmt;
    rec.original_was_srgb = orig_srgb;
    rec.srgb_rtv_seen = seen_srgb;
    rec.skip_reason = SwapchainSkipReason::None;
    rec.rtv_rewrites = prev_rtv_rewrites;
    rec.srv_rewrites = prev_srv_rewrites;
    rec.resize_count = next_resizes;
    rec.buffers.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        const uint64_t h = sc->get_back_buffer(i).handle;
        if (h != 0) {
            rec.buffers.push_back(h);
            g_buffers[h] = BufferRecord{sc, expected};
        }
    }
    if (native != nullptr) {
        if (flip_upgraded) {
            g_flip_upgraded_native.insert(native);
        } else {
            g_flip_upgraded_native.erase(native);
        }
    }
    g_swapchains.emplace(sc, std::move(rec));
    return requested_upgrade && (!resize || pending.explicit_8bit_request);
}

void on_upgrade_destroy_swapchain(reshade::api::swapchain *sc, bool resize) {
    if (sc == nullptr) {
        return;
    }
    std::unique_lock<std::shared_mutex> lock(g_mutex);
    auto it = g_swapchains.find(sc);
    if (resize) {
        if (it != g_swapchains.end()) {
            clear_buffers_locked(it->second);
        }
        return;
    }
    if (it != g_swapchains.end()) {
        if (it->second.hwnd != nullptr) {
            g_pending.erase(it->second.hwnd);
        }
        if (it->second.native != nullptr) {
            g_flip_upgraded_native.erase(it->second.native);
        }
        clear_buffers_locked(it->second);
        g_swapchains.erase(it);
    }
}

void on_upgrade_destroy_device(reshade::api::device *dev) {
    if (dev == nullptr) {
        return;
    }
    std::unique_lock<std::shared_mutex> lock(g_mutex);
    for (auto it = g_swapchains.begin(); it != g_swapchains.end(); ) {
        if (it->second.dev == dev) {
            if (it->second.hwnd != nullptr) {
                g_pending.erase(it->second.hwnd);
            }
            if (it->second.native != nullptr) {
                g_flip_upgraded_native.erase(it->second.native);
            }
            clear_buffers_locked(it->second);
            it = g_swapchains.erase(it);
        } else {
            ++it;
        }
    }
}

bool on_upgrade_create_resource_view(
    reshade::api::device *,
    reshade::api::resource resource,
    reshade::api::resource_usage usage_type,
    reshade::api::resource_view_desc &desc) {
    std::shared_lock<std::shared_mutex> rlock(g_mutex);
    auto it = g_buffers.find(resource.handle);
    if (it == g_buffers.end() || desc.format == reshade::api::format::unknown) {
        return false;
    }
    const auto target_fmt = it->second.target_format;
    const bool is_rtv = (usage_type & reshade::api::resource_usage::render_target) != reshade::api::resource_usage::undefined;
    const bool is_srv = (usage_type & reshade::api::resource_usage::shader_resource) != reshade::api::resource_usage::undefined;
    const bool view_srgb = is_rtv && is_srgb_format(desc.format);
    const bool will_rewrite = (desc.format != target_fmt);
    reshade::api::swapchain *sc = it->second.sc;
    rlock.unlock();

    if (view_srgb || (will_rewrite && (is_rtv || is_srv))) {
        std::unique_lock<std::shared_mutex> wlock(g_mutex);
        auto sit = g_swapchains.find(sc);
        if (sit != g_swapchains.end()) {
            if (view_srgb) {
                sit->second.srgb_rtv_seen = true;
            }
            if (will_rewrite) {
                if (is_rtv) {
                    ++sit->second.rtv_rewrites;
                } else if (is_srv) {
                    ++sit->second.srv_rewrites;
                }
            }
        }
    }

    if (!will_rewrite) {
        return false;
    }
    desc.format = target_fmt;
    return true;
}

SwapchainUpgradeState get_swapchain_upgrade_state(reshade::api::swapchain *sc) {
    std::shared_lock<std::shared_mutex> lock(g_mutex);
    auto it = g_swapchains.find(sc);
    if (it == g_swapchains.end()) {
        return {};
    }
    return to_upgrade_state(it->second);
}

SwapchainUpgradeState get_swapchain_upgrade_state_for_runtime(reshade::api::effect_runtime *runtime) {
    if (runtime == nullptr) {
        return {};
    }
    const uint64_t bb_handle = (runtime->get_back_buffer_count() > 0)
        ? runtime->get_current_back_buffer().handle
        : 0u;
    void *const hwnd = runtime->get_hwnd();

    std::shared_lock<std::shared_mutex> lock(g_mutex);
    if (bb_handle != 0u) {
        auto bit = g_buffers.find(bb_handle);
        if (bit != g_buffers.end()) {
            auto sit = g_swapchains.find(bit->second.sc);
            if (sit != g_swapchains.end()) {
                return to_upgrade_state(sit->second);
            }
        }
    }
    if (hwnd != nullptr) {
        const SwapchainRecord *fallback = nullptr;
        for (const auto &[sc, rec] : g_swapchains) {
            (void)sc;
            if (rec.hwnd == hwnd) {
                if (rec.upgraded) {
                    return to_upgrade_state(rec);
                }
                fallback = &rec;
            }
        }
        if (fallback != nullptr) {
            return to_upgrade_state(*fallback);
        }
    }
    return {};
}

bool is_native_swapchain_flip_upgraded(void *native_swapchain) {
    if (native_swapchain == nullptr) {
        return false;
    }
    std::shared_lock<std::shared_mutex> lock(g_mutex);
    return g_flip_upgraded_native.count(native_swapchain) != 0;
}

const char *swapchain_skip_reason_label(SwapchainSkipReason r) {
    switch (r) {
    case SwapchainSkipReason::None:          return "None";
    case SwapchainSkipReason::NonD3D11:      return "NonD3D11";
    case SwapchainSkipReason::ModeOff:       return "ModeOff";
    case SwapchainSkipReason::Not8Bit:       return "Not8Bit";
    case SwapchainSkipReason::Msaa:          return "Msaa";
    case SwapchainSkipReason::GdiCompatible: return "GdiCompatible";
    case SwapchainSkipReason::TooSmall:      return "TooSmall";
    case SwapchainSkipReason::NoRtvUsage:    return "NoRtvUsage";
    case SwapchainSkipReason::InitMismatch:  return "InitMismatch";
    default:                                 return "Unknown";
    }
}

} // namespace su
