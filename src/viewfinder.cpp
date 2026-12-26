#include "gpu_pass_internal.hpp"
#include "viewfinder.hpp"
#include "capture.hpp"
#include "color_math.hpp"
#include "config.hpp"
#include "depth_capture.hpp"
#include "display_hooks.hpp"
#include "hotkey_input.hpp"
#include "log.hpp"
#include "swapchain_upgrade.hpp"

#include "ps_viewfinder_hdr10.h"
#include "ps_viewfinder_scrgb.h"
#include "ps_viewfinder_sdr_repair.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <iterator>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace su {

namespace {

constexpr size_t kBlueNoiseBytes = 512u * 256u * 4u;

struct alignas(16) ViewfinderCB {
    uint32_t mode;
    uint32_t curve;
    uint32_t dithering;
    uint32_t frame_index;
    uint32_t repair_mode;
    float exp_scale;
    float paper_white_nits;
    float reported_peak_nits;
    float dither_inv_steps;
    float bt_inv_l_hdr;
    float bt_rho_hdr_minus_1;
    float bt_inv_log_rho_hdr;
    float neutral_peak;
    float neutral_inv_peak_sq;
    uint32_t output_encoding;
    uint32_t pad;
};
static_assert(sizeof(ViewfinderCB) == 64);

struct GpuResources {
    reshade::api::device *dev = nullptr;
    reshade::api::command_queue *queue = nullptr;
    reshade::api::swapchain *swapchain = nullptr;
    uint32_t width = 0;
    uint32_t height = 0;
    reshade::api::format back_format = reshade::api::format::unknown;
    reshade::api::format back_typed = reshade::api::format::unknown;
    reshade::api::format back_typeless = reshade::api::format::unknown;

    reshade::api::resource scratch_res = {0};
    reshade::api::resource_view scratch_srv = {0};
    std::unordered_map<uint64_t, reshade::api::resource_view> back_rtvs;
    reshade::api::resource blue_noise_res = {0};
    reshade::api::resource_view blue_noise_srv = {0};
    reshade::api::pipeline_layout layout = {0};

    reshade::api::pipeline pipe_hdr10 = {0};
    reshade::api::pipeline pipe_scrgb = {0};
    reshade::api::pipeline pipe_sdr_repair = {0};

    ViewfinderInitError init_error = ViewfinderInitError::None;
    bool ready = false;
    bool failed = false;
};

struct WorkDecision {
    reshade::api::resource back_buffer = {0};
    reshade::api::color_space raw_cs = reshade::api::color_space::unknown;
    SourceColorKind color_kind = SourceColorKind::Srgb;
    bool native_hdr = false;
    bool is_hdr = false;
    bool is_scrgb = false;
    bool run_hdr_vf = false;
    bool native_hdr_reencode = false;
    bool run_sdr_repair = false;
    uint32_t repair_mode = 0; // 0=srgb+dither, 1=linear_to_srgb+dither, 2=srgb_to_linear+dither, 3=fp16_linear_srgb_dither
    bool force_scrgb_fp16 = false;
    bool swapchain_upgraded = false;
    bool upgraded_srgb_rtv = false;
};

std::mutex g_vf_mutex;
const uint8_t *g_blue_noise_ptr = nullptr;
size_t g_blue_noise_size = 0;
GpuResources g_gpu;

std::vector<reshade::api::effect_runtime *> g_runtimes;
reshade::api::effect_runtime *g_runtime = nullptr;
reshade::api::swapchain *g_runtime_sc = nullptr;

uint64_t g_frame_index = 0;
uint64_t g_effects_began_frame = 0;
bool g_done_this_frame = false;
bool g_polled_hotkey_this_frame = false;
WorkDecision g_frame_decision{};
uint64_t g_frame_decision_idx = 0;

// Overlay compensation state: 0=unpatched, 1=HDR10 as SDR, 2=scRGB at 80 nits
int g_overlay_patch_mode = 0;
reshade::api::effect_runtime *g_overlay_runtime = nullptr;

std::atomic<uint32_t> g_tel_width{0};
std::atomic<uint32_t> g_tel_height{0};
std::atomic<uint32_t> g_tel_format{0};
std::atomic<uint32_t> g_tel_raw_format{0};
std::atomic<uint32_t> g_tel_samples{1};
std::atomic<uint32_t> g_tel_usage{0};
std::atomic<int> g_tel_cs{0};
std::atomic<int> g_tel_raw_cs{0};
std::atomic<bool> g_tel_active{false};
std::atomic<bool> g_tel_native_hdr_bypass{false};
std::atomic<bool> g_tel_native_hdr_preview{false};
std::atomic<bool> g_tel_sdr_repair{false};
std::atomic<bool> g_tel_upgraded{false};
std::atomic<bool> g_tel_upgraded_srgb{false};
std::atomic<uint64_t> g_tel_scratch_bytes{0};
std::atomic<int> g_tel_shader_path{static_cast<int>(ViewfinderShaderPath::None)};
std::atomic<int> g_tel_exec_path{static_cast<int>(ViewfinderExecPath::None)};
std::atomic<int> g_tel_init_error{static_cast<int>(ViewfinderInitError::None)};
std::atomic<bool> g_tel_blue_noise_loaded{false};
std::atomic<uint32_t> g_tel_cached_rtv_count{0};
std::atomic<uint32_t> g_tel_gpu_reinit_count{0};
std::atomic<int> g_tel_overlay_patch_mode{0};

reshade::api::color_space to_reshade_cs(SourceColorKind kind) {
    switch (kind) {
    case SourceColorKind::Hdr10Pq: return reshade::api::color_space::hdr10_pq;
    case SourceColorKind::ScRgb:   return reshade::api::color_space::scrgb;
    default:                       return reshade::api::color_space::srgb;
    }
}

ViewfinderShaderPath shader_path_for(const WorkDecision &d) {
    if (d.run_hdr_vf) {
        return d.is_scrgb ? ViewfinderShaderPath::ScRgb : ViewfinderShaderPath::Hdr10;
    }
    if (d.run_sdr_repair) {
        switch (d.repair_mode) {
        case 1u: return ViewfinderShaderPath::SdrRepair1;
        case 2u: return ViewfinderShaderPath::SdrRepair2;
        case 3u: return ViewfinderShaderPath::SdrRepair3;
        default: return ViewfinderShaderPath::SdrRepair0;
        }
    }
    return ViewfinderShaderPath::None;
}

uint32_t bytes_per_pixel(reshade::api::format fmt) {
    return (fmt == reshade::api::format::r16g16b16a16_float) ? 8u : 4u;
}

void release_gpu_locked(reshade::api::command_queue *queue = nullptr, bool wait_queue = true) {
    reshade::api::device *dev = g_gpu.dev;
    if (dev != nullptr) {
        reshade::api::command_queue *q = wait_queue
            ? ((queue != nullptr) ? queue : g_gpu.queue)
            : nullptr;
        if (q != nullptr && (g_gpu.ready || !g_gpu.back_rtvs.empty() || g_gpu.scratch_res.handle != 0)) {
            q->wait_idle();
        }
        for (const auto &[handle, rtv] : g_gpu.back_rtvs) {
            (void)handle;
            if (rtv.handle) dev->destroy_resource_view(rtv);
        }
        if (g_gpu.pipe_hdr10.handle) dev->destroy_pipeline(g_gpu.pipe_hdr10);
        if (g_gpu.pipe_scrgb.handle) dev->destroy_pipeline(g_gpu.pipe_scrgb);
        if (g_gpu.pipe_sdr_repair.handle) dev->destroy_pipeline(g_gpu.pipe_sdr_repair);
        if (g_gpu.layout.handle) dev->destroy_pipeline_layout(g_gpu.layout);
        if (g_gpu.scratch_srv.handle) dev->destroy_resource_view(g_gpu.scratch_srv);
        if (g_gpu.scratch_res.handle) dev->destroy_resource(g_gpu.scratch_res);
        if (g_gpu.blue_noise_srv.handle) dev->destroy_resource_view(g_gpu.blue_noise_srv);
        if (g_gpu.blue_noise_res.handle) dev->destroy_resource(g_gpu.blue_noise_res);
    }
    g_gpu = GpuResources{};
    g_tel_scratch_bytes.store(0, std::memory_order_relaxed);
    g_tel_cached_rtv_count.store(0, std::memory_order_relaxed);
}

void mark_gpu_failed_locked(
    reshade::api::device *dev,
    reshade::api::swapchain *sc,
    const reshade::api::resource_desc &bb,
    ViewfinderInitError err) {
    release_gpu_locked(g_gpu.queue);
    g_gpu.dev = dev;
    g_gpu.swapchain = sc;
    g_gpu.width = bb.texture.width;
    g_gpu.height = bb.texture.height;
    g_gpu.back_format = bb.texture.format;
    g_gpu.init_error = err;
    g_gpu.failed = true;
    g_tel_init_error.store(static_cast<int>(err), std::memory_order_relaxed);
}

bool ensure_gpu_locked(
    reshade::api::device *dev,
    reshade::api::command_queue *queue,
    reshade::api::swapchain *sc,
    reshade::api::resource back_buffer) {
    using namespace reshade::api;
    if (!gpu::is_d3d11_or_d3d12(dev)) {
        g_tel_init_error.store(static_cast<int>(ViewfinderInitError::UnsupportedApi), std::memory_order_relaxed);
        return false;
    }
    if (back_buffer.handle == 0) {
        return false;
    }
    const resource_desc bb = dev->get_resource_desc(back_buffer);
    if (bb.texture.width == 0 || bb.texture.height == 0) {
        return false;
    }
    if (bb.texture.samples > 1) {
        g_tel_init_error.store(static_cast<int>(ViewfinderInitError::MsaaSkipped), std::memory_order_relaxed);
        return false;
    }
    const format typed = format_to_default_typed(bb.texture.format, 0);
    if (g_gpu.ready && g_gpu.dev == dev &&
        (sc == nullptr || g_gpu.swapchain == sc) &&
        g_gpu.width == bb.texture.width && g_gpu.height == bb.texture.height &&
        g_gpu.back_format == bb.texture.format) {
        if (queue != nullptr && g_gpu.queue != nullptr && queue != g_gpu.queue) {
            g_gpu.queue->wait_idle();
        }
        if (queue != nullptr) {
            g_gpu.queue = queue;
        }
        if (sc != nullptr) {
            g_gpu.swapchain = sc;
        }
        return true;
    }
    if (g_gpu.failed && g_gpu.dev == dev &&
        (sc == nullptr || g_gpu.swapchain == sc) &&
        g_gpu.width == bb.texture.width && g_gpu.height == bb.texture.height &&
        g_gpu.back_format == bb.texture.format) {
        g_tel_init_error.store(static_cast<int>(g_gpu.init_error), std::memory_order_relaxed);
        return false;
    }

    // Wait on the previous device's own queue before tearing down its resources.
    release_gpu_locked(g_gpu.queue);
    g_gpu.dev = dev;
    g_gpu.queue = queue;
    g_gpu.swapchain = sc;
    g_gpu.width = bb.texture.width;
    g_gpu.height = bb.texture.height;
    g_gpu.back_format = bb.texture.format;
    g_gpu.back_typed = typed;
    g_gpu.back_typeless = format_to_typeless(bb.texture.format);

    const resource_desc scratch_desc(
        g_gpu.width, g_gpu.height, 1, 1, g_gpu.back_typeless, 1,
        memory_heap::default_, resource_usage::copy_dest | resource_usage::shader_resource);
    if (!dev->create_resource(scratch_desc, nullptr, resource_usage::shader_resource, &g_gpu.scratch_res) ||
        !dev->create_resource_view(g_gpu.scratch_res, resource_usage::shader_resource, resource_view_desc(typed), &g_gpu.scratch_srv)) {
        mark_gpu_failed_locked(dev, sc, bb, ViewfinderInitError::ScratchAlloc);
        SU_WARN("failed to allocate viewfinder scratch resource");
        return false;
    }

    const bool have_bn = (g_blue_noise_ptr != nullptr && g_blue_noise_size == kBlueNoiseBytes);
    if (have_bn) {
        const subresource_data bn_init = {const_cast<uint8_t *>(g_blue_noise_ptr), 512u * 4u, 0};
        const resource_desc bn_desc(512, 256, 1, 1, format::r8g8b8a8_unorm, 1, memory_heap::default_, resource_usage::shader_resource);
        if (!dev->create_resource(bn_desc, &bn_init, resource_usage::shader_resource, &g_gpu.blue_noise_res) ||
            !dev->create_resource_view(g_gpu.blue_noise_res, resource_usage::shader_resource, resource_view_desc(format::r8g8b8a8_unorm), &g_gpu.blue_noise_srv)) {
            mark_gpu_failed_locked(dev, sc, bb, ViewfinderInitError::BlueNoiseAlloc);
            return false;
        }
    } else {
        uint8_t blank[4] = {128, 128, 128, 255};
        const subresource_data bn_init = {blank, 4, 0};
        const resource_desc bn_desc(1, 1, 1, 1, format::r8g8b8a8_unorm, 1, memory_heap::default_, resource_usage::shader_resource);
        if (!dev->create_resource(bn_desc, &bn_init, resource_usage::shader_resource, &g_gpu.blue_noise_res) ||
            !dev->create_resource_view(g_gpu.blue_noise_res, resource_usage::shader_resource, resource_view_desc(format::r8g8b8a8_unorm), &g_gpu.blue_noise_srv)) {
            mark_gpu_failed_locked(dev, sc, bb, ViewfinderInitError::BlueNoiseAlloc);
            return false;
        }
    }

    pipeline_layout_param params[2];
    params[0] = descriptor_range{0, 0, 0, 2, shader_stage::pixel, 1, descriptor_type::shader_resource_view};
    params[1] = constant_range{0, 0, 0, static_cast<uint32_t>(sizeof(ViewfinderCB) / 4u), shader_stage::pixel};
    if (!dev->create_pipeline_layout(2, params, &g_gpu.layout)) {
        mark_gpu_failed_locked(dev, sc, bb, ViewfinderInitError::Layout);
        return false;
    }

    if (!gpu::create_fullscreen_pipeline(dev, g_gpu.layout, typed, kPSViewfinderHDR10, sizeof(kPSViewfinderHDR10), g_gpu.pipe_hdr10) ||
        !gpu::create_fullscreen_pipeline(dev, g_gpu.layout, typed, kPSViewfinderScRGB, sizeof(kPSViewfinderScRGB), g_gpu.pipe_scrgb) ||
        !gpu::create_fullscreen_pipeline(dev, g_gpu.layout, typed, kPSViewfinderSdrRepair, sizeof(kPSViewfinderSdrRepair), g_gpu.pipe_sdr_repair)) {
        mark_gpu_failed_locked(dev, sc, bb, ViewfinderInitError::Pipeline);
        SU_WARN("failed to create viewfinder graphics pipelines");
        return false;
    }

    const uint64_t scratch_total = static_cast<uint64_t>(g_gpu.width) * g_gpu.height * bytes_per_pixel(typed) +
                                   (have_bn ? kBlueNoiseBytes : 4u);
    g_tel_scratch_bytes.store(scratch_total, std::memory_order_relaxed);
    g_tel_init_error.store(static_cast<int>(ViewfinderInitError::None), std::memory_order_relaxed);
    g_tel_gpu_reinit_count.fetch_add(1u, std::memory_order_relaxed);
    g_gpu.init_error = ViewfinderInitError::None;
    g_gpu.ready = true;
    SU_LOG("viewfinder ready (%ux%u fmt=%u, scratch=%.1f MB)",
            g_gpu.width, g_gpu.height, static_cast<unsigned>(typed),
            static_cast<double>(scratch_total) / (1024.0 * 1024.0));
    return true;
}

// Keep back-buffer RTVs alive across frames because D3D12 command lists execute asynchronously.
reshade::api::resource_view get_or_create_back_rtv_locked(reshade::api::device *dev, reshade::api::resource back_buffer) {
    const auto it = g_gpu.back_rtvs.find(back_buffer.handle);
    if (it != g_gpu.back_rtvs.end()) {
        return it->second;
    }
    reshade::api::resource_view rtv{0};
    if (!dev->create_resource_view(
            back_buffer,
            reshade::api::resource_usage::render_target,
            reshade::api::resource_view_desc(g_gpu.back_typed),
            &rtv) ||
        rtv.handle == 0) {
        g_tel_init_error.store(static_cast<int>(ViewfinderInitError::Rtv), std::memory_order_relaxed);
        SU_WARN("failed to create cached back buffer RTV (fmt=%u)", static_cast<unsigned>(g_gpu.back_typed));
        return {0};
    }
    g_gpu.back_rtvs.emplace(back_buffer.handle, rtv);
    g_tel_cached_rtv_count.store(static_cast<uint32_t>(g_gpu.back_rtvs.size()), std::memory_order_relaxed);
    return rtv;
}

bool is_swapchain_back_buffer(reshade::api::swapchain *sc, reshade::api::resource res) {
    if (sc == nullptr || res.handle == 0) {
        return false;
    }
    const uint32_t count = sc->get_back_buffer_count();
    for (uint32_t i = 0; i < count; ++i) {
        if (sc->get_back_buffer(i).handle == res.handle) {
            return true;
        }
    }
    return false;
}

reshade::api::effect_runtime *runtime_of_locked(reshade::api::swapchain *sc) {
    if (sc == nullptr || sc->get_device() == nullptr) {
        return nullptr;
    }
    reshade::api::device *const sc_dev = sc->get_device();
    if (sc->get_back_buffer_count() > 0) {
        const uint64_t cur = sc->get_current_back_buffer().handle;
        for (auto *r : g_runtimes) {
            if (r->get_device() != sc_dev) {
                continue;
            }
            const uint32_t rc = r->get_back_buffer_count();
            for (uint32_t i = 0; i < rc; ++i) {
                if (r->get_back_buffer(i).handle == cur) {
                    return r;
                }
            }
        }
    }
    void *const sc_hwnd = sc->get_hwnd();
    if (sc_hwnd != nullptr) {
        for (auto *r : g_runtimes) {
            if (r->get_device() == sc_dev && r->get_hwnd() == sc_hwnd) {
                return r;
            }
        }
    }
    return nullptr;
}

bool follow_swapchain_locked(reshade::api::swapchain *sc) {
    if (g_runtime == nullptr) {
        return true;
    }
    if (sc == g_runtime_sc) {
        if (g_runtime->get_device() == sc->get_device()) {
            return true;
        }
        g_runtime_sc = nullptr;
    }
    auto *owner = runtime_of_locked(sc);
    if (owner == g_runtime) {
        g_runtime_sc = sc;
        return true;
    }
    if (owner == nullptr) {
        return false;
    }
    if (g_runtime_sc == nullptr) {
        release_gpu_locked(g_gpu.queue);
        g_runtime = owner;
        g_runtime_sc = sc;
        return true;
    }
    const bool new_is_hdr = (classify_swapchain_color(sc) != SourceColorKind::Srgb);
    const bool cur_is_hdr = (classify_swapchain_color(g_runtime_sc) != SourceColorKind::Srgb);
    if (!new_is_hdr || cur_is_hdr) {
        return false;
    }
    release_gpu_locked(g_gpu.queue);
    g_runtime = owner;
    g_runtime_sc = sc;
    return true;
}

// Preserve SDR UI legibility when ReShade renders ImGui over an HDR swapchain on an SDR monitor.
void sync_imgui_overlay_locked(reshade::api::effect_runtime *rt, int desired_mode) {
    if (rt == nullptr) {
        return;
    }
    if (g_overlay_patch_mode == desired_mode && g_overlay_runtime == rt) {
        return;
    }

    if (desired_mode == 0) {
        bool was_patched = false;
        if (reshade::get_config_value(rt, kConfigSection, "OverlayPatched", was_patched) && was_patched) {
            int saved_cs = 0;
            float saved_br = 203.0f;
            reshade::get_config_value(rt, kConfigSection, "SavedOverlayCS", saved_cs);
            reshade::get_config_value(rt, kConfigSection, "SavedOverlayBrightness", saved_br);
            sanitize_saved_overlay_style(saved_cs, saved_br);
            reshade::set_config_value(rt, "STYLE", "HdrOverlayOverwriteColorSpaceTo", saved_cs);
            reshade::set_config_value(rt, "STYLE", "HdrOverlayBrightness", saved_br);
            reshade::set_config_value(rt, kConfigSection, "OverlayPatched", false);
        }
        g_overlay_patch_mode = 0;
        g_overlay_runtime = rt;
        g_tel_overlay_patch_mode.store(0, std::memory_order_relaxed);
        return;
    }

    bool already_saved = false;
    float saved_br = 203.0f;
    if (!reshade::get_config_value(rt, kConfigSection, "OverlayPatched", already_saved) || !already_saved) {
        int orig_cs = 0;
        reshade::get_config_value(rt, "STYLE", "HdrOverlayOverwriteColorSpaceTo", orig_cs);
        reshade::get_config_value(rt, "STYLE", "HdrOverlayBrightness", saved_br);
        sanitize_saved_overlay_style(orig_cs, saved_br);
        reshade::set_config_value(rt, kConfigSection, "SavedOverlayCS", orig_cs);
        reshade::set_config_value(rt, kConfigSection, "SavedOverlayBrightness", saved_br);
        reshade::set_config_value(rt, kConfigSection, "OverlayPatched", true);
    } else {
        int saved_cs = 0;
        reshade::get_config_value(rt, kConfigSection, "SavedOverlayCS", saved_cs);
        reshade::get_config_value(rt, kConfigSection, "SavedOverlayBrightness", saved_br);
        if (sanitize_saved_overlay_style(saved_cs, saved_br)) {
            reshade::set_config_value(rt, kConfigSection, "SavedOverlayCS", saved_cs);
            reshade::set_config_value(rt, kConfigSection, "SavedOverlayBrightness", saved_br);
        }
    }

    if (desired_mode == 1) {
        reshade::set_config_value(rt, "STYLE", "HdrOverlayOverwriteColorSpaceTo", 1);
        reshade::set_config_value(rt, "STYLE", "HdrOverlayBrightness", saved_br);
    } else if (desired_mode == 2) {
        reshade::set_config_value(rt, "STYLE", "HdrOverlayOverwriteColorSpaceTo", 2);
        reshade::set_config_value(rt, "STYLE", "HdrOverlayBrightness", 80.0f);
    }
    g_overlay_patch_mode = desired_mode;
    g_overlay_runtime = rt;
    g_tel_overlay_patch_mode.store(desired_mode, std::memory_order_relaxed);
}

uint32_t output_encoding_for(const WorkDecision &d) {
    if (d.run_hdr_vf && d.native_hdr_reencode) {
        return d.is_scrgb ? 2u : 1u;
    }
    return 0u;
}

void draw_fullscreen_pass_locked(
    reshade::api::command_list *cmd,
    reshade::api::resource back_buffer,
    reshade::api::resource_view rtv,
    reshade::api::pipeline pipe,
    reshade::api::resource_usage bb_usage,
    uint32_t repair_mode,
    uint32_t output_encoding) {
    using namespace reshade::api;
    const resource copy_pair[2] = {back_buffer, g_gpu.scratch_res};
    const resource_usage copy_before[2] = {bb_usage, resource_usage::shader_resource};
    const resource_usage copy_during[2] = {resource_usage::copy_source, resource_usage::copy_dest};
    cmd->barrier(2, copy_pair, copy_before, copy_during);
    cmd->copy_resource(back_buffer, g_gpu.scratch_res);
    const resource_usage draw_after[2] = {resource_usage::render_target, resource_usage::shader_resource};
    cmd->barrier(2, copy_pair, copy_during, draw_after);

    const HotSettings s = get_hot_settings();
    const HookTelemetry hk = get_hook_telemetry();
    const float eff_peak = compute_effective_reported_peak_nits(s, hk.native_hdr_display, hk.real_display_peak_nits);
    const float ev = color::sanitize_exposure_ev(s.exposure_ev);
    const float pw = std::max(color::sanitize_finite(s.paper_white_nits), 1.0f);
    const color::Bt2446aContext bt_ctx = color::make_bt2446a_context(pw, eff_peak, ev);
    const color::NeutralShoulderParams sp = color::make_neutral_shoulder_params(pw, eff_peak);
    const bool have_bn = (g_blue_noise_ptr != nullptr && g_blue_noise_size == kBlueNoiseBytes);

    ViewfinderCB cb{};
    cb.mode = static_cast<uint32_t>(s.viewfinder_mode);
    cb.curve = static_cast<uint32_t>(s.tone_curve);
    cb.dithering = (have_bn && output_encoding == 0u) ? 1u : 0u;
    cb.frame_index = static_cast<uint32_t>(g_frame_index);
    cb.repair_mode = repair_mode;
    cb.exp_scale = std::exp2(ev);
    cb.paper_white_nits = pw;
    cb.reported_peak_nits = eff_peak;
    cb.dither_inv_steps = (hk.real_display_bpc >= 10u) ? (1.0f / 1023.0f) : (1.0f / 255.0f);
    cb.bt_inv_l_hdr = bt_ctx.inv_l_hdr;
    cb.bt_rho_hdr_minus_1 = bt_ctx.rho_hdr_minus_1;
    cb.bt_inv_log_rho_hdr = bt_ctx.inv_log_rho_hdr;
    cb.neutral_peak = sp.peak;
    cb.neutral_inv_peak_sq = sp.inv_peak_sq;
    cb.output_encoding = output_encoding;
    cb.pad = 0u;

    const resource_view srvs[2] = {g_gpu.scratch_srv, g_gpu.blue_noise_srv};
    cmd->bind_render_targets_and_depth_stencil(1, &rtv);
    const viewport vp = {0.0f, 0.0f, static_cast<float>(g_gpu.width), static_cast<float>(g_gpu.height), 0.0f, 1.0f};
    cmd->bind_viewports(0, 1, &vp);
    const rect scissor = {0, 0, static_cast<int32_t>(g_gpu.width), static_cast<int32_t>(g_gpu.height)};
    cmd->bind_scissor_rects(0, 1, &scissor);
    cmd->bind_pipeline(pipeline_stage::all_graphics, pipe);
    cmd->push_descriptors(shader_stage::pixel, g_gpu.layout, 0, descriptor_table_update{{}, 0, 0, 2, descriptor_type::shader_resource_view, srvs});
    cmd->push_constants(shader_stage::pixel, g_gpu.layout, 1, 0, static_cast<uint32_t>(sizeof(cb) / 4u), &cb);
    cmd->draw(3, 1, 0, 0);

    if (bb_usage != resource_usage::render_target) {
        cmd->barrier(back_buffer, resource_usage::render_target, bb_usage);
    }
}

WorkDecision evaluate_frame_locked(reshade::api::swapchain *sc) {
    WorkDecision d;
    if (sc == nullptr || sc->get_device() == nullptr || sc->get_back_buffer_count() == 0) {
        return d;
    }
    const reshade::api::resource bb = sc->get_current_back_buffer();
    if (bb.handle == 0) {
        return d;
    }
    d.back_buffer = bb;

    reshade::api::device *dev = sc->get_device();
    const auto upg = get_swapchain_upgrade_state(sc);
    const auto desc = dev->get_resource_desc(bb);
    const auto fmt = reshade::api::format_to_default_typed(desc.texture.format, 0);
    const auto raw_cs = sc->get_color_space();

    d.raw_cs = raw_cs;
    d.color_kind = classify_swapchain_color(sc);
    d.is_hdr = (d.color_kind != SourceColorKind::Srgb);
    d.is_scrgb = (d.color_kind == SourceColorKind::ScRgb);
    d.swapchain_upgraded = upg.upgraded;
    d.upgraded_srgb_rtv = upg.srgb_rtv_seen;

    const reshade::api::color_space reported_cs =
        (raw_cs == reshade::api::color_space::hdr10_hlg && !d.is_hdr)
            ? reshade::api::color_space::hdr10_hlg
            : to_reshade_cs(d.color_kind);

    g_tel_width.store(desc.texture.width, std::memory_order_relaxed);
    g_tel_height.store(desc.texture.height, std::memory_order_relaxed);
    g_tel_format.store(static_cast<uint32_t>(fmt), std::memory_order_relaxed);
    g_tel_raw_format.store(static_cast<uint32_t>(desc.texture.format), std::memory_order_relaxed);
    g_tel_samples.store(desc.texture.samples, std::memory_order_relaxed);
    g_tel_usage.store(static_cast<uint32_t>(desc.usage), std::memory_order_relaxed);
    g_tel_cs.store(static_cast<int>(reported_cs), std::memory_order_relaxed);
    g_tel_raw_cs.store(static_cast<int>(raw_cs), std::memory_order_relaxed);
    g_tel_upgraded.store(upg.upgraded, std::memory_order_relaxed);
    g_tel_upgraded_srgb.store(upg.srgb_rtv_seen, std::memory_order_relaxed);

    const HotSettings s = get_hot_settings();
    d.native_hdr = is_native_hdr_display();
    const bool hdr_bypass = (d.native_hdr && !s.native_hdr_preview) || s.debug_bypass_viewfinder;
    const bool sdr_repair_bypass = s.debug_bypass_viewfinder;

    const bool api_ok = gpu::is_d3d11_or_d3d12(dev);
    const bool msaa_ok = (desc.texture.samples <= 1);
    const bool gpu_failed_for_bb = g_gpu.failed && g_gpu.dev == dev &&
                                   g_gpu.swapchain == sc &&
                                   g_gpu.width == desc.texture.width &&
                                   g_gpu.height == desc.texture.height &&
                                   g_gpu.back_format == desc.texture.format;
    const bool can_run_gpu = api_ok && msaa_ok && !gpu_failed_for_bb;

    const bool wants_hdr_vf = d.is_hdr && !hdr_bypass;
    const bool wants_sdr_repair = !d.is_hdr && upg.upgraded && !sdr_repair_bypass;
    if (wants_hdr_vf || wants_sdr_repair) {
        if (!api_ok) {
            g_tel_init_error.store(static_cast<int>(ViewfinderInitError::UnsupportedApi), std::memory_order_relaxed);
        } else if (!msaa_ok) {
            g_tel_init_error.store(static_cast<int>(ViewfinderInitError::MsaaSkipped), std::memory_order_relaxed);
        } else if (gpu_failed_for_bb) {
            g_tel_init_error.store(static_cast<int>(g_gpu.init_error), std::memory_order_relaxed);
        }
    } else if (!gpu_failed_for_bb) {
        g_tel_init_error.store(static_cast<int>(ViewfinderInitError::None), std::memory_order_relaxed);
    }

    const bool have_bn = (g_blue_noise_ptr != nullptr && g_blue_noise_size == kBlueNoiseBytes);
    if (wants_hdr_vf && can_run_gpu) {
        d.run_hdr_vf = true;
        d.native_hdr_reencode = d.native_hdr;
    } else if (!d.is_hdr && upg.upgraded) {
        const bool is_fp16 = (fmt == reshade::api::format::r16g16b16a16_float);
        d.force_scrgb_fp16 = is_fp16 && (upg.srgb_rtv_seen || (!sdr_repair_bypass && can_run_gpu));
        if (!sdr_repair_bypass && can_run_gpu) {
            if (is_fp16) {
                if (!upg.srgb_rtv_seen) {
                    d.run_sdr_repair = true;
                    d.repair_mode = 2u;
                } else if (have_bn) {
                    d.run_sdr_repair = true;
                    d.repair_mode = 3u;
                }
            } else if (fmt == reshade::api::format::r10g10b10a2_unorm) {
                if (upg.srgb_rtv_seen) {
                    d.run_sdr_repair = true;
                    d.repair_mode = 1u;
                } else if (have_bn) {
                    d.run_sdr_repair = true;
                    d.repair_mode = 0u;
                }
            }
        }
    }

    g_tel_active.store(d.run_hdr_vf, std::memory_order_relaxed);
    g_tel_native_hdr_preview.store(d.native_hdr_reencode, std::memory_order_relaxed);
    g_tel_native_hdr_bypass.store(d.native_hdr && d.is_hdr && !d.native_hdr_reencode, std::memory_order_relaxed);
    g_tel_sdr_repair.store(d.run_sdr_repair, std::memory_order_relaxed);
    g_tel_shader_path.store(static_cast<int>(shader_path_for(d)), std::memory_order_relaxed);
    return d;
}

bool run_pass_outside_effects_locked(
    reshade::api::command_queue *queue,
    reshade::api::swapchain *sc,
    reshade::api::resource back_buffer,
    const WorkDecision &d) {
    using namespace reshade::api;
    if (queue == nullptr || sc == nullptr || back_buffer.handle == 0) {
        return false;
    }
    device *dev = sc->get_device();
    if (!ensure_gpu_locked(dev, queue, sc, back_buffer)) {
        return false;
    }

    const resource_view rtv = get_or_create_back_rtv_locked(dev, back_buffer);
    if (rtv.handle == 0) {
        return false;
    }

    command_list *cmd = queue->get_immediate_command_list();
    if (cmd == nullptr) {
        return false;
    }
    // Select pipeline after ensure_gpu_locked so a GPU reinit never binds a destroyed pipeline handle.
    const pipeline pipe = d.run_hdr_vf
        ? (d.is_scrgb ? g_gpu.pipe_scrgb : g_gpu.pipe_hdr10)
        : g_gpu.pipe_sdr_repair;
    auto *d3d11_ctx = (dev->get_api() == device_api::d3d11)
        ? reinterpret_cast<ID3D11DeviceContext *>(cmd->get_native())
        : nullptr;
    gpu::D3D11StateGuard guard;
    if (d3d11_ctx != nullptr) {
        guard.capture(d3d11_ctx);
    }

    draw_fullscreen_pass_locked(
        cmd, back_buffer, rtv, pipe, resource_usage::present,
        d.run_hdr_vf ? 0u : d.repair_mode,
        output_encoding_for(d));

    if (d3d11_ctx != nullptr) {
        guard.restore(d3d11_ctx);
    }
    return true;
}

bool has_any_techniques(reshade::api::effect_runtime *rt) {
    if (rt == nullptr) {
        return false;
    }
    bool any = false;
    rt->enumerate_techniques(nullptr, [&](reshade::api::effect_runtime *, reshade::api::effect_technique) {
        any = true;
    });
    return any;
}

bool has_active_techniques(reshade::api::effect_runtime *rt) {
    if (rt == nullptr || !rt->get_effects_state()) {
        return false;
    }
    bool any = false;
    rt->enumerate_techniques(nullptr, [&](reshade::api::effect_runtime *r, reshade::api::effect_technique tech) {
        if (!any && r->get_technique_state(tech)) {
            any = true;
        }
    });
    return any;
}

void poll_hotkey_once_this_frame_locked(reshade::api::effect_runtime *runtime) {
    if (runtime == nullptr || g_polled_hotkey_this_frame) {
        return;
    }
    g_polled_hotkey_this_frame = true;
    if (poll_capture_hotkeys(runtime)) {
        request_capture();
    }
}

} // namespace

void set_viewfinder_blue_noise(const uint8_t *data, size_t bytes) {
    if (data == nullptr || bytes != kBlueNoiseBytes) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_vf_mutex);
    g_blue_noise_ptr = data;
    g_blue_noise_size = bytes;
    g_tel_blue_noise_loaded.store(true, std::memory_order_relaxed);
}

void on_viewfinder_init_runtime(reshade::api::effect_runtime *runtime) {
    if (runtime == nullptr) {
        return;
    }
    bool became_primary = false;
    {
        std::lock_guard<std::mutex> lock(g_vf_mutex);
        if (std::find(g_runtimes.begin(), g_runtimes.end(), runtime) == g_runtimes.end()) {
            g_runtimes.push_back(runtime);
        }
        if (g_runtime != nullptr) {
            return;
        }
        g_runtime = runtime;
        g_runtime_sc = nullptr;
        became_primary = true;
    }
    if (became_primary) {
        invalidate_reshade_hotkey_cache();
        load_settings(runtime);
    }
}

void on_viewfinder_destroy_runtime(reshade::api::effect_runtime *runtime) {
    std::lock_guard<std::mutex> lock(g_vf_mutex);
    if (runtime == g_overlay_runtime) {
        sync_imgui_overlay_locked(runtime, 0);
        g_overlay_runtime = nullptr;
    }
    g_runtimes.erase(std::remove(g_runtimes.begin(), g_runtimes.end(), runtime), g_runtimes.end());
    if (runtime == g_runtime || g_runtime == nullptr || g_runtimes.empty()) {
        release_gpu_locked(g_gpu.queue);
    }
    if (runtime == g_runtime) {
        g_runtime = g_runtimes.empty() ? nullptr : g_runtimes.back();
        g_runtime_sc = nullptr;
        g_frame_decision_idx = 0;
        g_effects_began_frame = 0;
    }
}

void on_viewfinder_destroy_swapchain(reshade::api::swapchain *sc, bool resize) {
    if (sc == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_vf_mutex);
    const bool matches_runtime = (sc == g_runtime_sc);
    const bool matches_gpu = (sc == g_gpu.swapchain);
    if (!matches_runtime && !matches_gpu) {
        return;
    }
    if (!resize && matches_runtime) {
        g_runtime_sc = nullptr;
        g_tel_active.store(false, std::memory_order_relaxed);
        g_tel_native_hdr_preview.store(false, std::memory_order_relaxed);
        g_tel_native_hdr_bypass.store(false, std::memory_order_relaxed);
        g_tel_sdr_repair.store(false, std::memory_order_relaxed);
        g_tel_shader_path.store(static_cast<int>(ViewfinderShaderPath::None), std::memory_order_relaxed);
    }
    g_frame_decision_idx = 0;
    release_gpu_locked(g_gpu.queue);
}

void on_viewfinder_destroy_command_queue(reshade::api::command_queue *queue) {
    if (queue == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_vf_mutex);
    if (queue == g_gpu.queue) {
        release_gpu_locked(queue);
    }
}

void on_viewfinder_destroy_device(reshade::api::device *dev) {
    if (dev == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_vf_mutex);
    if (dev == g_gpu.dev) {
        release_gpu_locked(nullptr, false);
    }
}

void on_viewfinder_present(reshade::api::command_queue *queue, reshade::api::swapchain *sc) {
    if (sc == nullptr || sc->get_back_buffer_count() == 0) {
        return;
    }

    poll_borderless_emulation_health(sc);

    uint64_t frame_idx = 0;
    {
        std::lock_guard<std::mutex> lock(g_vf_mutex);
        if (!follow_swapchain_locked(sc)) {
            return;
        }
        frame_idx = ++g_frame_index;
        g_done_this_frame = false;
        g_polled_hotkey_this_frame = false;
        g_frame_decision_idx = 0;
    }

    if ((frame_idx % 60u) == 0u) {
        refresh_display_info_if_monitor_changed(sc);
    }

    on_capture_frame_poll(sc->get_device(), queue, frame_idx);

    std::lock_guard<std::mutex> lock(g_vf_mutex);
    if (sc->get_back_buffer_count() == 0) {
        return;
    }

    WorkDecision d = evaluate_frame_locked(sc);
    if ((d.run_hdr_vf || d.run_sdr_repair) &&
        !ensure_gpu_locked(sc->get_device(), queue, sc, d.back_buffer)) {
        d.run_hdr_vf = false;
        d.native_hdr_reencode = false;
        d.run_sdr_repair = false;
        if (!d.is_hdr && d.swapchain_upgraded && !d.upgraded_srgb_rtv) {
            d.force_scrgb_fp16 = false;
        }
        g_tel_active.store(false, std::memory_order_relaxed);
        g_tel_native_hdr_preview.store(false, std::memory_order_relaxed);
        g_tel_native_hdr_bypass.store(d.native_hdr && d.is_hdr, std::memory_order_relaxed);
        g_tel_sdr_repair.store(false, std::memory_order_relaxed);
        g_tel_shader_path.store(static_cast<int>(ViewfinderShaderPath::None), std::memory_order_relaxed);
    }

    sync_swapchain_colorspace(sc, d.color_kind, d.run_hdr_vf && !d.native_hdr_reencode, d.force_scrgb_fp16);

    const bool is_primary_sc = (sc == g_runtime_sc);
    // Keep ReShade's effect runtime color space in sync without overwriting HLG or FP16 scRGB upgrades.
    if (g_runtime != nullptr && is_primary_sc &&
        !d.force_scrgb_fp16 && d.raw_cs != reshade::api::color_space::hdr10_hlg) {
        g_runtime->set_color_space(to_reshade_cs(d.color_kind));
    }

    int desired_overlay_mode = 0;
    if (d.run_hdr_vf && !d.native_hdr_reencode) {
        desired_overlay_mode = d.is_scrgb ? 2 : 1;
    } else if (d.force_scrgb_fp16 && !d.native_hdr) {
        desired_overlay_mode = 2;
    }
    sync_imgui_overlay_locked(g_runtime, desired_overlay_mode);

    g_frame_decision = d;
    g_frame_decision_idx = frame_idx;

    bool will_run_effects = is_primary_sc && has_active_techniques(g_runtime);
    if (!will_run_effects && is_primary_sc && g_runtime != nullptr &&
        g_runtime->get_effects_state() && has_any_techniques(g_runtime)) {
        poll_hotkey_once_this_frame_locked(g_runtime);
        // Defer depth capture to finish_effects so Generic Depth refreshes its depth copy for this frame even with 0 active shaders.
        if (wants_depth_capture(sc, d.back_buffer)) {
            will_run_effects = true;
        }
    }

    if (!d.run_hdr_vf && !d.run_sdr_repair) {
        if (g_gpu.ready || !g_gpu.back_rtvs.empty()) {
            release_gpu_locked(g_gpu.queue);
        }
        if (!will_run_effects) {
            poll_hotkey_once_this_frame_locked(g_runtime);
            DepthCaptureStatus depth_status = DepthCaptureStatus::Off;
            reshade::api::effect_runtime *depth_rt = is_primary_sc ? g_runtime : nullptr;
            const reshade::api::resource depth_res = prepare_depth_copy(depth_rt, queue, nullptr, sc, d.back_buffer, false, false, depth_status);
            consume_capture_if_requested(queue, nullptr, sc, d.back_buffer, reshade::api::resource_usage::present, frame_idx, depth_res, depth_status);
            g_tel_exec_path.store(static_cast<int>(ViewfinderExecPath::Present), std::memory_order_relaxed);
            g_done_this_frame = true;
        }
        if (g_runtime == nullptr) {
            signal_pending_capture_fences(queue);
        }
        return;
    }

    if (!will_run_effects) {
        poll_hotkey_once_this_frame_locked(g_runtime);
        DepthCaptureStatus depth_status = DepthCaptureStatus::Off;
        reshade::api::effect_runtime *depth_rt = is_primary_sc ? g_runtime : nullptr;
        const reshade::api::resource depth_res = prepare_depth_copy(depth_rt, queue, nullptr, sc, d.back_buffer, false, false, depth_status);
        consume_capture_if_requested(queue, nullptr, sc, d.back_buffer, reshade::api::resource_usage::present, frame_idx, depth_res, depth_status);
        if (!run_pass_outside_effects_locked(queue, sc, d.back_buffer, d)) {
            g_tel_active.store(false, std::memory_order_relaxed);
            g_tel_native_hdr_preview.store(false, std::memory_order_relaxed);
            g_tel_native_hdr_bypass.store(d.native_hdr && d.is_hdr, std::memory_order_relaxed);
            g_tel_sdr_repair.store(false, std::memory_order_relaxed);
            g_tel_shader_path.store(static_cast<int>(ViewfinderShaderPath::None), std::memory_order_relaxed);
        }
        g_tel_exec_path.store(static_cast<int>(ViewfinderExecPath::Present), std::memory_order_relaxed);
        g_done_this_frame = true;
        if (g_runtime == nullptr) {
            signal_pending_capture_fences(queue);
        }
    }
}

void on_viewfinder_begin_effects(
    reshade::api::effect_runtime *runtime,
    reshade::api::command_list *,
    reshade::api::resource_view,
    reshade::api::resource_view) {
    if (runtime == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_vf_mutex);
    if (runtime == g_runtime) {
        g_effects_began_frame = g_frame_index;
    }
}

void on_viewfinder_finish_effects(
    reshade::api::effect_runtime *runtime,
    reshade::api::command_list *cmd,
    reshade::api::resource_view rtv,
    reshade::api::resource_view) {
    if (runtime == nullptr || rtv.handle == 0 || cmd == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_vf_mutex);
    if (runtime != g_runtime || g_done_this_frame || g_runtime_sc == nullptr ||
        runtime->get_device() == nullptr || runtime->get_device() != g_runtime_sc->get_device()) {
        return;
    }

    reshade::api::command_queue *queue = runtime->get_command_queue();
    reshade::api::command_list *imm_cmd = (queue != nullptr) ? queue->get_immediate_command_list() : nullptr;
    if (imm_cmd == nullptr || cmd != imm_cmd) {
        // Defer captures and viewfinder passes from external non-immediate command lists to reshade_overlay
        // so fence signaling on queue always covers the submitted capture copy.
        return;
    }

    const reshade::api::resource back_buffer = runtime->get_device()->get_resource_from_view(rtv);
    if (back_buffer.handle == 0 || !is_swapchain_back_buffer(g_runtime_sc, back_buffer)) {
        // Ignore mid-frame offscreen render passes from other add-ons.
        return;
    }

    const WorkDecision d = (g_frame_decision_idx == g_frame_index)
        ? g_frame_decision
        : evaluate_frame_locked(g_runtime_sc);
    poll_hotkey_once_this_frame_locked(runtime);

    DepthCaptureStatus depth_status = DepthCaptureStatus::Off;
    const reshade::api::resource depth_res = prepare_depth_copy(
        runtime, queue, cmd, g_runtime_sc, back_buffer, true, g_effects_began_frame == g_frame_index, depth_status);
    consume_capture_if_requested(
        queue,
        cmd,
        g_runtime_sc,
        back_buffer,
        reshade::api::resource_usage::render_target,
        g_frame_index,
        depth_res,
        depth_status);

    bool drew_viewfinder = false;
    if (d.run_hdr_vf || d.run_sdr_repair) {
        if (ensure_gpu_locked(runtime->get_device(), queue, g_runtime_sc, back_buffer)) {
            const reshade::api::pipeline pipe = d.run_hdr_vf
                ? (d.is_scrgb ? g_gpu.pipe_scrgb : g_gpu.pipe_hdr10)
                : g_gpu.pipe_sdr_repair;
            draw_fullscreen_pass_locked(
                cmd,
                back_buffer,
                rtv,
                pipe,
                reshade::api::resource_usage::render_target,
                d.run_hdr_vf ? 0u : d.repair_mode,
                output_encoding_for(d));
            drew_viewfinder = true;
        } else {
            g_tel_active.store(false, std::memory_order_relaxed);
            g_tel_native_hdr_preview.store(false, std::memory_order_relaxed);
            g_tel_native_hdr_bypass.store(d.native_hdr && d.is_hdr, std::memory_order_relaxed);
            g_tel_sdr_repair.store(false, std::memory_order_relaxed);
            g_tel_shader_path.store(static_cast<int>(ViewfinderShaderPath::None), std::memory_order_relaxed);
        }
    }
    if (depth_res.handle != 0 && !drew_viewfinder) {
        const auto bb_desc = runtime->get_device()->get_resource_desc(back_buffer);
        cmd->bind_render_targets_and_depth_stencil(1, &rtv);
        const reshade::api::viewport vp = {
            0.0f, 0.0f,
            static_cast<float>(bb_desc.texture.width), static_cast<float>(bb_desc.texture.height),
            0.0f, 1.0f};
        cmd->bind_viewports(0, 1, &vp);
        const reshade::api::rect scissor = {
            0, 0,
            static_cast<int32_t>(bb_desc.texture.width), static_cast<int32_t>(bb_desc.texture.height)};
        cmd->bind_scissor_rects(0, 1, &scissor);
    }
    g_tel_exec_path.store(static_cast<int>(ViewfinderExecPath::FinishEffects), std::memory_order_relaxed);
    g_done_this_frame = true;
}

// Execute fallback capture and viewfinder before ImGui renders so overlays never appear in screenshots.
void on_viewfinder_overlay(reshade::api::effect_runtime *runtime) {
    if (runtime == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_vf_mutex);
    if (runtime != g_runtime || g_done_this_frame || g_runtime_sc == nullptr ||
        runtime->get_device() == nullptr || runtime->get_device() != g_runtime_sc->get_device() ||
        g_runtime_sc->get_back_buffer_count() == 0) {
        return;
    }
    reshade::api::command_queue *queue = runtime->get_command_queue();
    if (queue == nullptr) {
        return;
    }
    const reshade::api::resource bb = runtime->get_current_back_buffer();
    if (bb.handle == 0) {
        poll_hotkey_once_this_frame_locked(runtime);
        return;
    }
    const WorkDecision d = (g_frame_decision_idx == g_frame_index)
        ? g_frame_decision
        : evaluate_frame_locked(g_runtime_sc);
    poll_hotkey_once_this_frame_locked(runtime);

    DepthCaptureStatus depth_status = DepthCaptureStatus::Off;
    const reshade::api::resource depth_res = prepare_depth_copy(
        runtime, queue, nullptr, g_runtime_sc, bb, false, g_effects_began_frame == g_frame_index, depth_status);
    consume_capture_if_requested(queue, nullptr, g_runtime_sc, bb, reshade::api::resource_usage::present, g_frame_index, depth_res, depth_status);
    if ((d.run_hdr_vf || d.run_sdr_repair) &&
        !run_pass_outside_effects_locked(queue, g_runtime_sc, bb, d)) {
        g_tel_active.store(false, std::memory_order_relaxed);
        g_tel_native_hdr_preview.store(false, std::memory_order_relaxed);
        g_tel_native_hdr_bypass.store(d.native_hdr && d.is_hdr, std::memory_order_relaxed);
        g_tel_sdr_repair.store(false, std::memory_order_relaxed);
        g_tel_shader_path.store(static_cast<int>(ViewfinderShaderPath::None), std::memory_order_relaxed);
    }
    g_tel_exec_path.store(static_cast<int>(ViewfinderExecPath::OverlayFallback), std::memory_order_relaxed);
    g_done_this_frame = true;
}

void on_viewfinder_reshade_present(reshade::api::effect_runtime *runtime) {
    if (runtime == nullptr) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(g_vf_mutex);
        if (runtime != g_runtime) {
            return;
        }
        poll_hotkey_once_this_frame_locked(runtime);
    }
    signal_pending_capture_fences(runtime->get_command_queue());
}

ViewfinderTelemetry get_viewfinder_telemetry() {
    ViewfinderTelemetry t;
    t.width = g_tel_width.load(std::memory_order_relaxed);
    t.height = g_tel_height.load(std::memory_order_relaxed);
    t.back_format = static_cast<reshade::api::format>(g_tel_format.load(std::memory_order_relaxed));
    t.back_raw_format = static_cast<reshade::api::format>(g_tel_raw_format.load(std::memory_order_relaxed));
    t.back_samples = g_tel_samples.load(std::memory_order_relaxed);
    t.back_usage = g_tel_usage.load(std::memory_order_relaxed);
    t.reshade_cs = static_cast<reshade::api::color_space>(g_tel_cs.load(std::memory_order_relaxed));
    t.swapchain_raw_cs = static_cast<reshade::api::color_space>(g_tel_raw_cs.load(std::memory_order_relaxed));
    t.active = g_tel_active.load(std::memory_order_relaxed);
    t.native_hdr_bypass = g_tel_native_hdr_bypass.load(std::memory_order_relaxed);
    t.native_hdr_preview = g_tel_native_hdr_preview.load(std::memory_order_relaxed);
    t.sdr_repair_active = g_tel_sdr_repair.load(std::memory_order_relaxed);
    t.swapchain_upgraded = g_tel_upgraded.load(std::memory_order_relaxed);
    t.upgraded_srgb_rtv = g_tel_upgraded_srgb.load(std::memory_order_relaxed);
    t.scratch_vram_bytes = g_tel_scratch_bytes.load(std::memory_order_relaxed);
    t.active_shader_path = static_cast<ViewfinderShaderPath>(g_tel_shader_path.load(std::memory_order_relaxed));
    t.exec_hook_path = static_cast<ViewfinderExecPath>(g_tel_exec_path.load(std::memory_order_relaxed));
    t.gpu_init_error = static_cast<ViewfinderInitError>(g_tel_init_error.load(std::memory_order_relaxed));
    t.blue_noise_loaded = g_tel_blue_noise_loaded.load(std::memory_order_relaxed);
    t.cached_rtv_count = g_tel_cached_rtv_count.load(std::memory_order_relaxed);
    t.gpu_reinit_count = g_tel_gpu_reinit_count.load(std::memory_order_relaxed);
    t.overlay_patch_mode = g_tel_overlay_patch_mode.load(std::memory_order_relaxed);
    return t;
}

const char *viewfinder_shader_path_label(ViewfinderShaderPath path) {
    switch (path) {
    case ViewfinderShaderPath::Hdr10:      return "HDR10";
    case ViewfinderShaderPath::ScRgb:      return "scRGB";
    case ViewfinderShaderPath::SdrRepair0: return "SDRRepair0";
    case ViewfinderShaderPath::SdrRepair1: return "SDRRepair1";
    case ViewfinderShaderPath::SdrRepair2: return "SDRRepair2";
    case ViewfinderShaderPath::SdrRepair3: return "SDRRepair3";
    default:                               return "None";
    }
}

const char *viewfinder_exec_path_label(ViewfinderExecPath path) {
    switch (path) {
    case ViewfinderExecPath::Present:         return "Present";
    case ViewfinderExecPath::FinishEffects:   return "FinishEffects";
    case ViewfinderExecPath::OverlayFallback: return "OverlayFallback";
    default:                                  return "None";
    }
}

const char *viewfinder_init_error_label(ViewfinderInitError err) {
    switch (err) {
    case ViewfinderInitError::UnsupportedApi: return "UnsupportedApi";
    case ViewfinderInitError::MsaaSkipped:    return "MsaaSkipped";
    case ViewfinderInitError::ScratchAlloc:   return "ScratchAlloc";
    case ViewfinderInitError::BlueNoiseAlloc: return "BlueNoiseAlloc";
    case ViewfinderInitError::Layout:         return "Layout";
    case ViewfinderInitError::Pipeline:       return "Pipeline";
    case ViewfinderInitError::Rtv:            return "Rtv";
    default:                                  return "None";
    }
}

} // namespace su
