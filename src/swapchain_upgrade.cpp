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

#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <vector>

namespace su {

namespace {

constexpr uint32_t kDxgiFlagGdiCompatible = static_cast<uint32_t>(DXGI_SWAP_CHAIN_FLAG_GDI_COMPATIBLE);

struct PendingUpgrade {
    reshade::api::format target_format = reshade::api::format::unknown;
    reshade::api::format original_format = reshade::api::format::unknown;
    bool original_was_srgb = false;
    SwapchainSkipReason skip_reason = SwapchainSkipReason::None;
};

struct BufferRecord {
    reshade::api::swapchain *sc = nullptr;
    reshade::api::format target_format = reshade::api::format::unknown;
};

struct SwapchainRecord {
    void *hwnd = nullptr;
    bool upgraded = false;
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

std::shared_mutex g_mutex;
std::unordered_map<void *, PendingUpgrade> g_pending;
std::unordered_map<uint64_t, BufferRecord> g_buffers;
std::unordered_map<reshade::api::swapchain *, SwapchainRecord> g_swapchains;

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
    clear_buffers_locked(it->second);
    g_swapchains.erase(it);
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
    return {
        rec.upgraded,
        rec.srgb_rtv_seen,
        rec.original_format,
        rec.skip_reason,
        rec.rtv_rewrites,
        rec.srv_rewrites,
        rec.resize_count
    };
}

} // namespace

bool on_upgrade_create_swapchain(reshade::api::device_api api, reshade::api::swapchain_desc &desc, void *hwnd) {
    auto mark_unupgraded = [&](SwapchainSkipReason reason) {
        if (hwnd == nullptr) {
            return;
        }
        std::unique_lock<std::shared_mutex> lock(g_mutex);
        g_pending[hwnd] = PendingUpgrade{
            reshade::api::format::unknown,
            desc.back_buffer.texture.format,
            false,
            reason
        };
    };

    if (api != reshade::api::device_api::d3d10 &&
        api != reshade::api::device_api::d3d11 &&
        api != reshade::api::device_api::d3d12) {
        mark_unupgraded(SwapchainSkipReason::NonD3D11);
        return false;
    }

    bool prev_upgraded = false;
    reshade::api::format prev_target = reshade::api::format::unknown;
    reshade::api::format prev_orig_fmt = reshade::api::format::unknown;
    bool prev_orig_srgb = false;
    {
        std::shared_lock<std::shared_mutex> lock(g_mutex);
        if (const SwapchainRecord *prev = find_upgraded_by_hwnd_locked(hwnd)) {
            prev_upgraded = true;
            prev_target = prev->target_format;
            prev_orig_fmt = prev->original_format;
            prev_orig_srgb = prev->original_was_srgb;
        }
    }

    if (desc.back_buffer.texture.samples > 1) {
        mark_unupgraded(SwapchainSkipReason::Msaa);
        return false;
    }

    if (desc.back_buffer.texture.width < 320 || desc.back_buffer.texture.height < 240) {
        // Minimized or 0x0 ResizeBuffers(1, ...) on an already-upgraded FLIP_* swapchain still needs at least 2 back buffers.
        if (api == reshade::api::device_api::d3d11 &&
            (prev_upgraded || is_flip_mode(desc.present_mode)) &&
            desc.back_buffer_count == 1) {
            desc.back_buffer_count = 2;
            return true;
        }
        if (!prev_upgraded) {
            mark_unupgraded(SwapchainSkipReason::TooSmall);
        }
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
    reshade::api::format orig_fmt = desc.back_buffer.texture.format;
    reshade::api::format target = reshade::api::format::unknown;
    if (is_8bit_sdr_format(desc.back_buffer.texture.format, was_srgb)) {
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
    switch (desc.present_mode) {
    case static_cast<uint32_t>(DXGI_SWAP_EFFECT_DISCARD):
        desc.present_mode = static_cast<uint32_t>(DXGI_SWAP_EFFECT_FLIP_DISCARD);
        break;
    case static_cast<uint32_t>(DXGI_SWAP_EFFECT_SEQUENTIAL):
        desc.present_mode = static_cast<uint32_t>(DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL);
        break;
    default:
        break;
    }

    if (hwnd != nullptr) {
        std::unique_lock<std::shared_mutex> lock(g_mutex);
        g_pending[hwnd] = PendingUpgrade{target, orig_fmt, was_srgb, SwapchainSkipReason::None};
    }
    return true;
}

bool on_upgrade_init_swapchain(reshade::api::swapchain *sc, bool resize) {
    if (sc == nullptr || sc->get_device() == nullptr) {
        return false;
    }
    const auto api = sc->get_device()->get_api();
    void *const hwnd = sc->get_hwnd();

    PendingUpgrade pending{};
    bool had_pending = false;
    if (hwnd != nullptr) {
        std::unique_lock<std::shared_mutex> lock(g_mutex);
        auto it = g_pending.find(hwnd);
        if (it != g_pending.end()) {
            pending = it->second;
            had_pending = true;
            g_pending.erase(it);
        }
    }

    const uint32_t count = sc->get_back_buffer_count();
    if (count == 0) {
        return false;
    }
    const auto bb_desc = sc->get_device()->get_resource_desc(sc->get_back_buffer(0));
    const auto actual_fmt = reshade::api::format_to_default_typed(bb_desc.texture.format, 0);

    std::unique_lock<std::shared_mutex> lock(g_mutex);
    const auto prev_it = g_swapchains.find(sc);
    const bool had_prev = (prev_it != g_swapchains.end());
    const bool prev_upgraded = had_prev && prev_it->second.upgraded;
    const uint32_t next_resizes = (had_prev ? prev_it->second.resize_count : 0u) + (resize ? 1u : 0u);
    const uint32_t prev_rtv_rewrites = had_prev ? prev_it->second.rtv_rewrites : 0u;
    const uint32_t prev_srv_rewrites = had_prev ? prev_it->second.srv_rewrites : 0u;

    if (api != reshade::api::device_api::d3d11) {
        SwapchainRecord diag;
        diag.hwnd = hwnd;
        diag.upgraded = false;
        diag.original_format = (had_pending && pending.original_format != reshade::api::format::unknown)
            ? pending.original_format
            : actual_fmt;
        diag.skip_reason = had_pending ? pending.skip_reason : SwapchainSkipReason::NonD3D11;
        diag.resize_count = next_resizes;
        erase_swapchain_locked(sc);
        g_swapchains.emplace(sc, std::move(diag));
        return false;
    }

    const bool requested_upgrade = had_pending && pending.target_format != reshade::api::format::unknown;
    reshade::api::format expected = reshade::api::format::unknown;
    if (requested_upgrade) {
        expected = pending.target_format;
    } else if (prev_upgraded && is_high_bit_depth_format(actual_fmt)) {
        // ResizeBuffers(..., DXGI_FORMAT_UNKNOWN) after disabling upgrade retains the active high-bit format.
        expected = actual_fmt;
    }

    if (expected == reshade::api::format::unknown || actual_fmt != expected) {
        SwapchainRecord diag;
        diag.hwnd = hwnd;
        diag.upgraded = false;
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
        g_swapchains.emplace(sc, std::move(diag));
        return false;
    }

    const bool orig_srgb = requested_upgrade
        ? pending.original_was_srgb
        : (had_prev ? prev_it->second.original_was_srgb : false);
    const reshade::api::format orig_fmt = requested_upgrade
        ? pending.original_format
        : (had_prev ? prev_it->second.original_format : actual_fmt);
    const bool seen_srgb = prev_upgraded ? prev_it->second.srgb_rtv_seen : orig_srgb;
    erase_swapchain_locked(sc);

    SwapchainRecord rec;
    rec.hwnd = hwnd;
    rec.upgraded = true;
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
        rec.buffers.push_back(h);
        g_buffers[h] = BufferRecord{sc, expected};
    }
    g_swapchains.emplace(sc, std::move(rec));
    return requested_upgrade;
}

void on_upgrade_destroy_swapchain(reshade::api::swapchain *sc, bool resize) {
    if (sc == nullptr) {
        return;
    }
    std::unique_lock<std::shared_mutex> lock(g_mutex);
    if (resize) {
        auto it = g_swapchains.find(sc);
        if (it != g_swapchains.end()) {
            clear_buffers_locked(it->second);
        }
        return;
    }
    erase_swapchain_locked(sc);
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
