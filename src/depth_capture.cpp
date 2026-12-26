#include "gpu_pass_internal.hpp"
#include "depth_capture.hpp"
#include "color_math.hpp"
#include "config.hpp"
#include "log.hpp"

#include "ps_copy_depth.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <mutex>
#include <unordered_map>

namespace su {

namespace {

struct alignas(16) DepthCopyCB {
    float inv_out_w;
    float inv_out_h;
    float src_w;
    float src_h;
    float x_scale;
    float y_scale;
    float x_offset;
    float y_offset;
    float x_pixel_offset;
    float y_pixel_offset;
    float multiplier;
    float far_plane;
    uint32_t flags;
    uint32_t pad[3];
};
static_assert(sizeof(DepthCopyCB) == 64);

struct DepthGpuResources {
    reshade::api::device *dev = nullptr;
    reshade::api::command_queue *queue = nullptr;
    reshade::api::swapchain *swapchain = nullptr;
    uint32_t width = 0;
    uint32_t height = 0;
    reshade::api::resource rt_res = {0};
    reshade::api::resource_view rt_view = {0};
    reshade::api::pipeline_layout layout = {0};
    reshade::api::pipeline pipe_copy_depth = {0};
    bool rt_is_copy_source = false;
    bool ready = false;
};

// Matches ReShade's built-in Generic Depth add-on private data layout (examples/09-depth/generic_depth_addon.cpp).
struct __declspec(uuid("7c6363c7-f94e-437a-9160-141782c44a98")) GenericDepthData {
    reshade::api::resource selected_depth_stencil = {0};
    reshade::api::resource override_depth_stencil = {0};
    reshade::api::resource_view selected_shader_resource = {0};
    bool using_backup_texture = false;
};

struct ResolvedDepthSource {
    reshade::api::resource_view srv = {0};
    reshade::api::resource res = {0};
    reshade::api::resource_desc desc{};
    uint32_t src_width = 0;
    uint32_t src_height = 0;
    reshade::api::resource_usage restore_state = reshade::api::resource_usage::undefined;
};

constexpr uint64_t kDepthIdleFrames = 600u;
constexpr uint64_t kDepthDisabledDelayFrames = 8u;

std::mutex g_depth_mutex;
DepthGpuResources g_depth_gpu;
std::atomic<bool> g_depth_gpu_ready{false};
std::atomic<uint64_t> g_depth_idle_frames{0};
std::unordered_map<reshade::api::effect_runtime *, bool> g_gd_runs_before_us_map;

void release_depth_gpu_locked(reshade::api::command_queue *wait_queue = nullptr) {
    reshade::api::device *dev = g_depth_gpu.dev;
    if (dev != nullptr) {
        if (wait_queue != nullptr && (g_depth_gpu.ready || g_depth_gpu.rt_res.handle != 0)) {
            wait_queue->wait_idle();
        }
        if (g_depth_gpu.pipe_copy_depth.handle) dev->destroy_pipeline(g_depth_gpu.pipe_copy_depth);
        if (g_depth_gpu.layout.handle) dev->destroy_pipeline_layout(g_depth_gpu.layout);
        if (g_depth_gpu.rt_view.handle) dev->destroy_resource_view(g_depth_gpu.rt_view);
        if (g_depth_gpu.rt_res.handle) dev->destroy_resource(g_depth_gpu.rt_res);
    }
    g_depth_gpu = DepthGpuResources{};
    g_depth_gpu_ready.store(false, std::memory_order_release);
    g_depth_idle_frames.store(0u, std::memory_order_relaxed);
}

bool ensure_depth_gpu_locked(
    reshade::api::device *dev,
    reshade::api::command_queue *queue,
    reshade::api::swapchain *sc,
    uint32_t width,
    uint32_t height) {
    using namespace reshade::api;
    if (!gpu::is_d3d11_or_d3d12(dev) || width == 0 || height == 0) {
        return false;
    }
    if (g_depth_gpu.ready && g_depth_gpu.dev == dev &&
        g_depth_gpu.width == width && g_depth_gpu.height == height) {
        if (queue != nullptr && g_depth_gpu.queue != nullptr && queue != g_depth_gpu.queue) {
            g_depth_gpu.queue->wait_idle();
        }
        if (queue != nullptr) g_depth_gpu.queue = queue;
        if (sc != nullptr) g_depth_gpu.swapchain = sc;
        g_depth_idle_frames.store(0u, std::memory_order_relaxed);
        return true;
    }

    release_depth_gpu_locked(g_depth_gpu.queue);
    g_depth_gpu.dev = dev;
    g_depth_gpu.queue = queue;
    g_depth_gpu.swapchain = sc;
    g_depth_gpu.width = width;
    g_depth_gpu.height = height;

    const resource_desc rt_desc(
        width, height, 1, 1, format::r32_float, 1,
        memory_heap::default_, resource_usage::render_target | resource_usage::copy_source);
    if (!dev->create_resource(rt_desc, nullptr, resource_usage::render_target, &g_depth_gpu.rt_res) ||
        !dev->create_resource_view(g_depth_gpu.rt_res, resource_usage::render_target,
                                   resource_view_desc(format::r32_float), &g_depth_gpu.rt_view)) {
        SU_WARN("depth copy init failed at render target (%ux%u)", width, height);
        release_depth_gpu_locked(nullptr);
        return false;
    }

    pipeline_layout_param params[2];
    params[0] = descriptor_range{0, 0, 0, 1, shader_stage::pixel, 1, descriptor_type::shader_resource_view};
    params[1] = constant_range{0, 0, 0, static_cast<uint32_t>(sizeof(DepthCopyCB) / 4u), shader_stage::pixel};
    if (!dev->create_pipeline_layout(2, params, &g_depth_gpu.layout)) {
        SU_WARN("depth copy init failed at pipeline layout");
        release_depth_gpu_locked(nullptr);
        return false;
    }
    if (!gpu::create_fullscreen_pipeline(dev, g_depth_gpu.layout, format::r32_float,
                                         kPSCopyDepth, sizeof(kPSCopyDepth), g_depth_gpu.pipe_copy_depth)) {
        SU_WARN("depth copy init failed at pipeline state");
        release_depth_gpu_locked(nullptr);
        return false;
    }

    g_depth_gpu.rt_is_copy_source = false;
    g_depth_gpu.ready = true;
    g_depth_gpu_ready.store(true, std::memory_order_release);
    g_depth_idle_frames.store(0u, std::memory_order_relaxed);
    return true;
}

bool is_strict_depth_format(reshade::api::format fmt) {
    using F = reshade::api::format;
    switch (fmt) {
    case F::d16_unorm:
    case F::d16_unorm_s8_uint:
    case F::d24_unorm_x8_uint:
    case F::d24_unorm_s8_uint:
    case F::d32_float:
    case F::d32_float_s8_uint:
    case F::r24_g8_typeless:
    case F::r24_unorm_x8_uint:
    case F::r32_g8_typeless:
    case F::r32_float_x8_uint:
    case F::intz:
        return true;
    default:
        return false;
    }
}

bool is_generic_depth_format(reshade::api::format fmt) {
    using F = reshade::api::format;
    switch (fmt) {
    case F::r16_typeless:
    case F::r16_unorm:
    case F::r16_float:
    case F::r32_typeless:
    case F::r32_float:
        return true;
    default:
        return false;
    }
}

bool is_incompatible_depth_view_format(reshade::api::format fmt) {
    using F = reshade::api::format;
    switch (fmt) {
    case F::s8_uint:
    case F::x24_unorm_g8_uint:
    case F::x32_float_g8_uint:
    case F::r8_uint:
    case F::r8_sint:
    case F::r16_uint:
    case F::r16_sint:
    case F::r32_uint:
    case F::r32_sint:
    case F::r8g8_uint:
    case F::r8g8_sint:
    case F::r16g16_uint:
    case F::r16g16_sint:
    case F::r32g32_uint:
    case F::r32g32_sint:
    case F::r8g8b8a8_uint:
    case F::r8g8b8a8_sint:
    case F::r10g10b10a2_uint:
    case F::b10g10r10a2_uint:
    case F::r16g16b16a16_uint:
    case F::r16g16b16a16_sint:
    case F::r32g32b32a32_uint:
    case F::r32g32b32a32_sint:
        return true;
    default:
        return false;
    }
}

uint32_t mip_dim(uint32_t base_dim, uint32_t first_level) {
    if (base_dim == 0u) {
        return 0u;
    }
    return (first_level < 31u) ? std::max(1u, base_dim >> first_level) : 1u;
}

bool contains_ascii_icase(const char *haystack, const char *needle) {
    if (haystack == nullptr || needle == nullptr || *needle == '\0') {
        return false;
    }
    auto lower_c = [](char c) -> char {
        return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
    };
    for (const char *h = haystack; *h != '\0'; ++h) {
        size_t i = 0;
        while (needle[i] != '\0' && h[i] != '\0' && lower_c(h[i]) == lower_c(needle[i])) {
            ++i;
        }
        if (needle[i] == '\0') {
            return true;
        }
    }
    return false;
}

bool gd_runs_before_us_locked(reshade::api::effect_runtime *rt, bool has_gd_data) {
    const auto it = g_gd_runs_before_us_map.find(rt);
    if (it != g_gd_runs_before_us_map.end()) {
        return it->second;
    }
    // Runtime initialized before our callback registered, so Generic Depth runs first.
    return has_gd_data;
}

ResolvedDepthSource resolve_depth_source_locked(
    reshade::api::effect_runtime *rt,
    reshade::api::device *dev,
    uint32_t target_w,
    uint32_t target_h,
    bool in_finish_effects,
    bool effects_ran_this_frame,
    DepthCaptureStatus &out_status) {
    using namespace reshade::api;
    ResolvedDepthSource out{};
    out_status = DepthCaptureStatus::NoDepthSrv;
    if (dev == nullptr || !gpu::is_d3d11_or_d3d12(dev)) {
        out_status = DepthCaptureStatus::UnsupportedApi;
        return out;
    }
    if (rt == nullptr) {
        return out;
    }

    const auto *gd = rt->get_private_data<GenericDepthData>();
    const bool gd_runs_before_us = gd_runs_before_us_locked(rt, gd != nullptr);
    const bool is_d3d11 = (dev->get_api() == device_api::d3d11);
    bool gd_blocked_by_effects_off = false;
    bool rejected_msaa = false;

    // Generic Depth private data handles upscaled depth and presets without depth shaders.
    // When loaded before Generic Depth, finish_effects sees depth already in shader_resource.
    if (gd != nullptr && gd->selected_shader_resource.handle != 0 &&
        (gd->using_backup_texture ||
         gd->selected_depth_stencil.handle != 0 ||
         gd->override_depth_stencil.handle != 0)) {
        const resource_view_desc vdesc = dev->get_resource_view_desc(gd->selected_shader_resource);
        const resource res = dev->get_resource_from_view(gd->selected_shader_resource);
        const bool is_2d_view = (vdesc.type == resource_view_type::texture_2d);
        const bool is_2d_ms_view = (vdesc.type == resource_view_type::texture_2d_multisample);
        if ((is_2d_view || is_2d_ms_view) &&
            !is_incompatible_depth_view_format(vdesc.format) &&
            res.handle != 0) {
            const resource_desc desc = dev->get_resource_desc(res);
            if (desc.type == resource_type::texture_2d &&
                desc.texture.width > 0 && desc.texture.height > 0) {
                if (desc.texture.samples > 1 || is_2d_ms_view) {
                    rejected_msaa = true;
                } else {
                    const uint32_t src_w = mip_dim(desc.texture.width, vdesc.texture.first_level);
                    const uint32_t src_h = mip_dim(desc.texture.height, vdesc.texture.first_level);
                    if (gd->using_backup_texture) {
                        if (!effects_ran_this_frame) {
                            int copy_before_clears = 0;
                            reshade::get_config_value(rt, "DEPTH", "DepthCopyBeforeClears", copy_before_clears);
                            if (copy_before_clears == 0) {
                                out_status = DepthCaptureStatus::EffectsOff;
                                return out;
                            }
                        }
                        const bool in_copy_dest = !effects_ran_this_frame || !in_finish_effects || gd_runs_before_us;
                        out.srv = gd->selected_shader_resource;
                        out.res = res;
                        out.desc = desc;
                        out.src_width = src_w;
                        out.src_height = src_h;
                        out.restore_state = in_copy_dest ? resource_usage::copy_dest : resource_usage::undefined;
                        out_status = DepthCaptureStatus::Ok;
                        return out;
                    }
                    if (in_finish_effects || is_d3d11) {
                        const bool gd_already_finished = (!effects_ran_this_frame || !in_finish_effects || gd_runs_before_us);
                        out.srv = gd->selected_shader_resource;
                        out.res = res;
                        out.desc = desc;
                        out.src_width = src_w;
                        out.src_height = src_h;
                        out.restore_state = gd_already_finished
                            ? (resource_usage::depth_stencil | resource_usage::shader_resource)
                            : resource_usage::undefined;
                        out_status = DepthCaptureStatus::Ok;
                        return out;
                    }
                    gd_blocked_by_effects_off = true;
                }
            }
        }
    } else if (gd != nullptr && gd->selected_shader_resource.handle == 0) {
        const resource gd_ds = (gd->override_depth_stencil.handle != 0)
            ? gd->override_depth_stencil
            : gd->selected_depth_stencil;
        if (gd_ds.handle != 0) {
            const resource_desc ds_desc = dev->get_resource_desc(gd_ds);
            if (ds_desc.type == resource_type::texture_2d &&
                ds_desc.texture.samples > 1 &&
                ds_desc.texture.width > 0 && ds_desc.texture.height > 0) {
                rejected_msaa = true;
            }
        }
    }

    auto try_accept_srv = [&](resource_view srv, bool is_known_depth_var, bool name_mentions_depth,
                              ResolvedDepthSource &dst, bool *out_strong_depth = nullptr) -> bool {
        if (out_strong_depth != nullptr) {
            *out_strong_depth = false;
        }
        if (srv.handle == 0) {
            return false;
        }
        const resource_view_desc vdesc = dev->get_resource_view_desc(srv);
        const bool is_2d_view = (vdesc.type == resource_view_type::texture_2d);
        const bool is_2d_ms_view = (vdesc.type == resource_view_type::texture_2d_multisample);
        if ((!is_2d_view && !is_2d_ms_view) ||
            is_incompatible_depth_view_format(vdesc.format)) {
            return false;
        }
        const resource res = dev->get_resource_from_view(srv);
        if (res.handle == 0) {
            return false;
        }
        const resource_desc desc = dev->get_resource_desc(res);
        if (desc.type != resource_type::texture_2d ||
            desc.texture.width == 0 || desc.texture.height == 0) {
            return false;
        }
        const uint32_t src_w = mip_dim(desc.texture.width, vdesc.texture.first_level);
        const uint32_t src_h = mip_dim(desc.texture.height, vdesc.texture.first_level);
        const bool is_ds = (desc.usage & resource_usage::depth_stencil) != 0;
        if (!in_finish_effects && is_ds && !is_d3d11) {
            return false;
        }
        const bool strict_fmt = is_strict_depth_format(desc.texture.format) || is_strict_depth_format(vdesc.format);
        const bool generic_fmt = is_generic_depth_format(desc.texture.format) || is_generic_depth_format(vdesc.format);
        // Reject ReShade's 1x1 RGBA8 empty dummy binding when no depth provider is active.
        const uint32_t min_generic_dim = is_known_depth_var ? 16u : 64u;
        const bool reasonable_size = (src_w >= min_generic_dim && src_h >= min_generic_dim);
        if (!is_ds && !strict_fmt && !(generic_fmt && name_mentions_depth && reasonable_size)) {
            return false;
        }
        if (desc.texture.samples > 1 || is_2d_ms_view) {
            rejected_msaa = true;
            return false;
        }
        if (out_strong_depth != nullptr) {
            *out_strong_depth = is_ds || strict_fmt;
        }
        dst.srv = srv;
        dst.res = res;
        dst.desc = desc;
        dst.src_width = src_w;
        dst.src_height = src_h;
        // ReShade's D3D12 backend ORs copy_dest onto every resource; only Generic Depth backup
        // textures need copy_dest transitions (handled above). Other shader textures stay in shader_resource.
        dst.restore_state = (is_ds && (!effects_ran_this_frame || !in_finish_effects || gd_runs_before_us))
            ? (resource_usage::depth_stencil | resource_usage::shader_resource)
            : resource_usage::undefined;
        return true;
    };

    // ReShade strips namespace prefixes in standard depth texture variable names.
    static constexpr const char *kKnownDepthVars[] = {"DepthBufferTex", "ReShade::DepthBufferTex"};
    for (const char *name : kKnownDepthVars) {
        const effect_texture_variable known = rt->find_texture_variable(nullptr, name);
        if (known.handle != 0) {
            resource_view srv{0};
            resource_view srv_srgb{0};
            rt->get_texture_binding(known, &srv, &srv_srgb);
            if (try_accept_srv(srv, true, true, out)) {
                out_status = DepthCaptureStatus::Ok;
                return out;
            }
        }
    }

    ResolvedDepthSource best{};
    int best_score = 0;
    const float target_ar = (target_h > 0u) ? (static_cast<float>(target_w) / static_cast<float>(target_h)) : 0.0f;
    rt->enumerate_texture_variables(nullptr, [&](effect_runtime *r, effect_texture_variable tv) {
        if (best_score >= 4) {
            return;
        }
        char var_name[128] = {};
        r->get_texture_variable_name(tv, var_name);
        const bool name_is_depth = contains_ascii_icase(var_name, "depth");
        resource_view srv{0};
        resource_view srv_srgb{0};
        r->get_texture_binding(tv, &srv, &srv_srgb);
        ResolvedDepthSource cand{};
        bool strong = false;
        if (!try_accept_srv(srv, false, name_is_depth, cand, &strong)) {
            return;
        }
        const float cand_ar = static_cast<float>(cand.src_width) / static_cast<float>(cand.src_height);
        const bool similar_ar = (target_ar <= 0.0f) || (std::fabs(cand_ar - target_ar) < 0.25f);
        const int score = (similar_ar ? 2 : 0) + (strong ? 2 : 1);
        if (score > best_score) {
            best = cand;
            best_score = score;
        }
    });
    if (best.srv.handle != 0) {
        out_status = DepthCaptureStatus::Ok;
        return best;
    }
    if (gd_blocked_by_effects_off) {
        out_status = DepthCaptureStatus::EffectsOff;
    } else if (rejected_msaa) {
        out_status = DepthCaptureStatus::MsaaUnsupported;
    } else {
        out_status = DepthCaptureStatus::NoDepthSrv;
    }
    return out;
}

} // namespace

void on_depth_init_runtime(reshade::api::effect_runtime *runtime) {
    if (runtime == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_depth_mutex);
    // Generic Depth registers all callbacks together; if its private data already exists here,
    // its reshade_finish_effects runs before ours and transitions depth out of shader_resource.
    g_gd_runs_before_us_map[runtime] = (runtime->get_private_data<GenericDepthData>() != nullptr);
}

void on_depth_destroy_runtime(reshade::api::effect_runtime *runtime) {
    std::lock_guard<std::mutex> lock(g_depth_mutex);
    g_gd_runs_before_us_map.erase(runtime);
    if ((runtime != nullptr && runtime->get_device() == g_depth_gpu.dev) ||
        g_gd_runs_before_us_map.empty()) {
        release_depth_gpu_locked(g_depth_gpu.queue);
    }
}

void on_depth_destroy_swapchain(reshade::api::swapchain *sc) {
    if (sc == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_depth_mutex);
    if (sc == g_depth_gpu.swapchain) {
        release_depth_gpu_locked(g_depth_gpu.queue);
    }
}

void on_depth_destroy_command_queue(reshade::api::command_queue *queue) {
    if (queue == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_depth_mutex);
    if (queue == g_depth_gpu.queue) {
        release_depth_gpu_locked(queue);
    }
}

void on_depth_destroy_device(reshade::api::device *dev) {
    if (dev == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_depth_mutex);
    if (dev == g_depth_gpu.dev) {
        release_depth_gpu_locked(nullptr);
    }
}

DepthProbeInfo probe_depth_status(reshade::api::effect_runtime *runtime) {
    DepthProbeInfo info{};
    if (!get_hot_settings().include_depth) {
        info.status = DepthCaptureStatus::Off;
        return info;
    }
    if (runtime == nullptr || runtime->get_device() == nullptr) {
        info.status = DepthCaptureStatus::UnsupportedApi;
        return info;
    }
    reshade::api::device *dev = runtime->get_device();
    if (!gpu::is_d3d11_or_d3d12(dev)) {
        info.status = DepthCaptureStatus::UnsupportedApi;
        return info;
    }

    uint32_t target_w = 0;
    uint32_t target_h = 0;
    if (runtime->get_back_buffer_count() > 0) {
        const reshade::api::resource bb = runtime->get_current_back_buffer();
        if (bb.handle != 0) {
            const auto bb_desc = dev->get_resource_desc(bb);
            if (bb_desc.type == reshade::api::resource_type::texture_2d) {
                target_w = bb_desc.texture.width;
                target_h = bb_desc.texture.height;
            }
        }
    }

    bool any_tech = false;
    if (runtime->get_effects_state()) {
        runtime->enumerate_techniques(nullptr, [&](reshade::api::effect_runtime *, reshade::api::effect_technique) {
            any_tech = true;
        });
    }
    const bool effects_active = runtime->get_effects_state() && any_tech;

    std::lock_guard<std::mutex> lock(g_depth_mutex);
    const ResolvedDepthSource depth = resolve_depth_source_locked(
        runtime, dev, target_w, target_h, effects_active, effects_active, info.status);
    if (depth.srv.handle != 0 && info.status == DepthCaptureStatus::Ok) {
        info.width = depth.src_width;
        info.height = depth.src_height;
    }
    return info;
}

bool wants_depth_capture(reshade::api::swapchain *sc, reshade::api::resource back_buffer) {
    if (!is_capture_requested() || sc == nullptr || sc->get_device() == nullptr || back_buffer.handle == 0) {
        return false;
    }
    if (!gpu::is_d3d11_or_d3d12(sc->get_device())) {
        return false;
    }
    return get_hot_settings().include_depth;
}

reshade::api::resource prepare_depth_copy(
    reshade::api::effect_runtime *rt,
    reshade::api::command_queue *queue,
    reshade::api::command_list *cmd,
    reshade::api::swapchain *sc,
    reshade::api::resource back_buffer,
    bool in_finish_effects,
    bool effects_ran_this_frame,
    DepthCaptureStatus &out_status) {
    using namespace reshade::api;
    out_status = DepthCaptureStatus::Off;
    const bool include_depth = get_hot_settings().include_depth;
    if (!is_capture_requested() || !include_depth) {
        if (g_depth_gpu_ready.load(std::memory_order_acquire)) {
            const uint64_t idle = g_depth_idle_frames.fetch_add(1u, std::memory_order_relaxed) + 1u;
            const uint64_t limit = include_depth ? kDepthIdleFrames : kDepthDisabledDelayFrames;
            if (idle >= limit) {
                std::lock_guard<std::mutex> lock(g_depth_mutex);
                if (g_depth_gpu.ready && g_depth_idle_frames.load(std::memory_order_relaxed) >= limit) {
                    release_depth_gpu_locked(g_depth_gpu.queue);
                }
            }
        }
        return {0};
    }
    if (sc == nullptr || sc->get_device() == nullptr || back_buffer.handle == 0) {
        out_status = DepthCaptureStatus::NoDepthSrv;
        return {0};
    }
    device *dev = sc->get_device();
    if (!gpu::is_d3d11_or_d3d12(dev)) {
        out_status = DepthCaptureStatus::UnsupportedApi;
        return {0};
    }
    if (rt == nullptr || queue == nullptr || rt->get_device() != dev) {
        out_status = DepthCaptureStatus::NoDepthSrv;
        return {0};
    }

    std::lock_guard<std::mutex> lock(g_depth_mutex);
    const resource_desc bb_desc = dev->get_resource_desc(back_buffer);
    if (bb_desc.type != resource_type::texture_2d || bb_desc.texture.width == 0 || bb_desc.texture.height == 0) {
        out_status = DepthCaptureStatus::PipelineInit;
        return {0};
    }
    const ResolvedDepthSource depth = resolve_depth_source_locked(
        rt, dev, bb_desc.texture.width, bb_desc.texture.height,
        in_finish_effects, effects_ran_this_frame, out_status);
    if (depth.srv.handle == 0) {
        if (out_status == DepthCaptureStatus::EffectsOff) {
            SU_WARN("Depth capture skipped: effects are off and [DEPTH] DepthCopyBeforeClears is 0");
        } else if (out_status == DepthCaptureStatus::MsaaUnsupported) {
            SU_WARN("Depth capture skipped: MSAA depth buffer is unsupported");
        } else if (out_status == DepthCaptureStatus::NoDepthSrv) {
            const auto *gd = rt->get_private_data<GenericDepthData>();
            uint32_t ds_samples = 0;
            if (gd != nullptr && gd->selected_depth_stencil.handle != 0) {
                ds_samples = dev->get_resource_desc(gd->selected_depth_stencil).texture.samples;
            }
            SU_WARN("Depth capture skipped: no depth SRV found (generic_depth=%d, selected_srv=%d, samples=%u, in_effects=%d; set [DEPTH] UseAspectRatioHeuristics=0 for upscaled depth above 1.85x)",
                     gd != nullptr ? 1 : 0,
                     (gd != nullptr && gd->selected_shader_resource.handle != 0) ? 1 : 0,
                     ds_samples,
                     in_finish_effects ? 1 : 0);
        }
        return {0};
    }
    if (cmd == nullptr) {
        cmd = queue->get_immediate_command_list();
    }
    if (cmd == nullptr || !ensure_depth_gpu_locked(dev, queue, sc, bb_desc.texture.width, bb_desc.texture.height)) {
        out_status = DepthCaptureStatus::PipelineInit;
        SU_WARN("Depth capture skipped: failed to initialize depth copy pipeline (api=%u, %ux%u)",
                 static_cast<unsigned>(dev->get_api()), bb_desc.texture.width, bb_desc.texture.height);
        return {0};
    }

    const DepthLinearizationParams dp = read_reshade_depth_params(rt);
    DepthCopyCB cb{};
    cb.inv_out_w = 1.0f / static_cast<float>(g_depth_gpu.width);
    cb.inv_out_h = 1.0f / static_cast<float>(g_depth_gpu.height);
    cb.src_w = static_cast<float>(depth.src_width);
    cb.src_h = static_cast<float>(depth.src_height);
    cb.x_scale = (std::isfinite(dp.x_scale) && std::fabs(dp.x_scale) > 1e-6f) ? dp.x_scale : 1.0f;
    cb.y_scale = (std::isfinite(dp.y_scale) && std::fabs(dp.y_scale) > 1e-6f) ? dp.y_scale : 1.0f;
    cb.x_offset = color::sanitize_finite(dp.x_offset);
    cb.y_offset = color::sanitize_finite(dp.y_offset);
    cb.x_pixel_offset = color::sanitize_finite(dp.x_pixel_offset);
    cb.y_pixel_offset = color::sanitize_finite(dp.y_pixel_offset);
    cb.multiplier = (std::isfinite(dp.multiplier) && dp.multiplier >= 0.0f) ? dp.multiplier : 1.0f;
    cb.far_plane = std::isfinite(dp.far_plane) ? std::max(dp.far_plane, 1.0f) : 1000.0f;
    cb.flags =
        (dp.upside_down ? 1u : 0u) |
        (dp.reversed ? 2u : 0u) |
        (dp.logarithmic ? 4u : 0u) |
        (dp.mirrored ? 8u : 0u);

    auto *d3d11_ctx = (dev->get_api() == device_api::d3d11)
        ? reinterpret_cast<ID3D11DeviceContext *>(cmd->get_native())
        : nullptr;
    gpu::D3D11StateGuard guard;
    if (d3d11_ctx != nullptr) {
        guard.capture(d3d11_ctx);
    }

    if (g_depth_gpu.rt_is_copy_source) {
        cmd->barrier(g_depth_gpu.rt_res, resource_usage::copy_source, resource_usage::render_target);
        g_depth_gpu.rt_is_copy_source = false;
    }

    const bool need_src_barrier = (depth.restore_state != resource_usage::undefined);
    if (need_src_barrier) {
        cmd->barrier(depth.res, depth.restore_state, resource_usage::shader_resource);
    }

    cmd->bind_render_targets_and_depth_stencil(1, &g_depth_gpu.rt_view);
    const viewport vp = {0.0f, 0.0f, static_cast<float>(g_depth_gpu.width), static_cast<float>(g_depth_gpu.height), 0.0f, 1.0f};
    cmd->bind_viewports(0, 1, &vp);
    const rect scissor = {0, 0, static_cast<int32_t>(g_depth_gpu.width), static_cast<int32_t>(g_depth_gpu.height)};
    cmd->bind_scissor_rects(0, 1, &scissor);
    cmd->bind_pipeline(pipeline_stage::all_graphics, g_depth_gpu.pipe_copy_depth);
    cmd->push_descriptors(shader_stage::pixel, g_depth_gpu.layout, 0,
                          descriptor_table_update{{}, 0, 0, 1, descriptor_type::shader_resource_view, &depth.srv});
    cmd->push_constants(shader_stage::pixel, g_depth_gpu.layout, 1, 0,
                        static_cast<uint32_t>(sizeof(cb) / 4u), &cb);
    cmd->draw(3, 1, 0, 0);

    if (need_src_barrier) {
        cmd->barrier(depth.res, resource_usage::shader_resource, depth.restore_state);
    }
    cmd->barrier(g_depth_gpu.rt_res, resource_usage::render_target, resource_usage::copy_source);
    g_depth_gpu.rt_is_copy_source = true;

    if (d3d11_ctx != nullptr) {
        // Unbind depth SRV before restoring the game's DSV to prevent D3D11 simultaneous-binding hazards.
        ID3D11ShaderResourceView *null_srv = nullptr;
        d3d11_ctx->PSSetShaderResources(0, 1, &null_srv);
        guard.restore(d3d11_ctx);
    }
    out_status = DepthCaptureStatus::Ok;
    return g_depth_gpu.rt_res;
}

} // namespace su
