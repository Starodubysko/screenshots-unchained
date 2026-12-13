#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11.h>

#include <reshade.hpp>

#include "vs_fullscreen.h"

#include <algorithm>
#include <cstddef>
#include <iterator>

namespace su::gpu {

inline bool is_d3d11_or_d3d12(reshade::api::device *dev) {
    if (dev == nullptr) {
        return false;
    }
    const auto api = dev->get_api();
    return api == reshade::api::device_api::d3d11 || api == reshade::api::device_api::d3d12;
}

struct D3D11StateGuard {
    ID3D11RenderTargetView *rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11DepthStencilView *dsv = nullptr;
    ID3D11UnorderedAccessView *uavs[D3D11_PS_CS_UAV_REGISTER_COUNT] = {};
    UINT active_rtvs = 0;
    UINT uav_start = 0;
    UINT uav_count = 0;
    bool has_uav = false;
    D3D11_VIEWPORT viewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
    UINT viewport_count = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    D3D11_RECT scissors[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
    UINT scissor_count = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    D3D11_PRIMITIVE_TOPOLOGY topology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    ID3D11InputLayout *layout = nullptr;
    ID3D11VertexShader *vs = nullptr;
    ID3D11HullShader *hs = nullptr;
    ID3D11DomainShader *ds = nullptr;
    ID3D11GeometryShader *gs = nullptr;
    ID3D11PixelShader *ps = nullptr;
    ID3D11ShaderResourceView *srvs[2] = {};
    ID3D11Buffer *cbs[2] = {};
    ID3D11RasterizerState *rs = nullptr;
    ID3D11BlendState *blend = nullptr;
    FLOAT blend_factor[4] = {};
    UINT sample_mask = 0;
    ID3D11DepthStencilState *depth = nullptr;
    UINT stencil_ref = 0;

    D3D11StateGuard() = default;
    ~D3D11StateGuard() { release(); }
    D3D11StateGuard(const D3D11StateGuard &) = delete;
    D3D11StateGuard &operator=(const D3D11StateGuard &) = delete;

    void release() {
        auto rel = [](auto *&p) {
            if (p != nullptr) {
                p->Release();
                p = nullptr;
            }
        };
        rel(dsv);
        rel(layout);
        rel(vs);
        rel(hs);
        rel(ds);
        rel(gs);
        rel(ps);
        rel(rs);
        rel(blend);
        rel(depth);
        for (auto *&p : cbs) rel(p);
        for (auto *&p : rtvs) rel(p);
        for (auto *&p : uavs) rel(p);
        for (auto *&p : srvs) rel(p);
    }

    void capture(ID3D11DeviceContext *c) {
        release();
        c->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, &dsv);
        active_rtvs = 0;
        for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
            if (rtvs[i] != nullptr) {
                active_rtvs = i + 1u;
            }
        }
        uav_start = active_rtvs;
        uav_count = (active_rtvs < D3D11_PS_CS_UAV_REGISTER_COUNT)
            ? (D3D11_PS_CS_UAV_REGISTER_COUNT - active_rtvs)
            : 0u;
        has_uav = false;
        if (uav_count > 0) {
            c->OMGetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, uav_start, uav_count, uavs);
            for (UINT i = 0; i < uav_count; ++i) {
                if (uavs[i] != nullptr) {
                    has_uav = true;
                    break;
                }
            }
        }
        c->RSGetViewports(&viewport_count, viewports);
        c->RSGetScissorRects(&scissor_count, scissors);
        c->IAGetPrimitiveTopology(&topology);
        c->IAGetInputLayout(&layout);
        c->VSGetShader(&vs, nullptr, nullptr);
        c->HSGetShader(&hs, nullptr, nullptr);
        c->DSGetShader(&ds, nullptr, nullptr);
        c->GSGetShader(&gs, nullptr, nullptr);
        c->PSGetShader(&ps, nullptr, nullptr);
        c->PSGetShaderResources(0, 2, srvs);
        c->PSGetConstantBuffers(0, 2, cbs);
        c->RSGetState(&rs);
        c->OMGetBlendState(&blend, blend_factor, &sample_mask);
        c->OMGetDepthStencilState(&depth, &stencil_ref);
    }

    void restore(ID3D11DeviceContext *c) {
        // Unbind temporary SRVs first so restoring RTVs/DSV avoids D3D11 OM/PS read-write hazards.
        ID3D11ShaderResourceView *null_srvs[2] = {};
        c->PSSetShaderResources(0, 2, null_srvs);
        if (has_uav) {
            UINT keep_counts[D3D11_PS_CS_UAV_REGISTER_COUNT];
            std::fill(std::begin(keep_counts), std::end(keep_counts), static_cast<UINT>(-1));
            c->OMSetRenderTargetsAndUnorderedAccessViews(
                active_rtvs,
                active_rtvs > 0 ? rtvs : nullptr,
                dsv,
                uav_start,
                uav_count,
                uavs,
                keep_counts);
        } else {
            c->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, dsv);
        }
        c->RSSetViewports(viewport_count, viewports);
        c->RSSetScissorRects(scissor_count, scissors);
        c->IASetPrimitiveTopology(topology);
        c->IASetInputLayout(layout);
        c->VSSetShader(vs, nullptr, 0);
        c->HSSetShader(hs, nullptr, 0);
        c->DSSetShader(ds, nullptr, 0);
        c->GSSetShader(gs, nullptr, 0);
        c->PSSetShader(ps, nullptr, 0);
        c->PSSetShaderResources(0, 2, srvs);
        c->PSSetConstantBuffers(0, 2, cbs);
        c->RSSetState(rs);
        c->OMSetBlendState(blend, blend_factor, sample_mask);
        c->OMSetDepthStencilState(depth, stencil_ref);

        release();
    }
};

inline bool create_fullscreen_pipeline(
    reshade::api::device *dev,
    reshade::api::pipeline_layout layout,
    reshade::api::format rt_fmt,
    const void *ps_bytes,
    size_t ps_size,
    reshade::api::pipeline &out_pipe) {
    using namespace reshade::api;
    shader_desc vs_desc = {kVSFullscreen, sizeof(kVSFullscreen)};
    shader_desc ps_desc = {ps_bytes, ps_size};
    primitive_topology topology = primitive_topology::triangle_list;
    blend_desc blend{};
    blend.blend_enable[0] = false;
    blend.render_target_write_mask[0] = 0xFu;
    rasterizer_desc rast{};
    rast.cull_mode = cull_mode::none;
    depth_stencil_desc depth{};
    depth.depth_enable = false;
    depth.depth_write_mask = false;
    pipeline_subobject subobjects[] = {
        {pipeline_subobject_type::vertex_shader, 1, &vs_desc},
        {pipeline_subobject_type::pixel_shader, 1, &ps_desc},
        {pipeline_subobject_type::render_target_formats, 1, &rt_fmt},
        {pipeline_subobject_type::primitive_topology, 1, &topology},
        {pipeline_subobject_type::blend_state, 1, &blend},
        {pipeline_subobject_type::rasterizer_state, 1, &rast},
        {pipeline_subobject_type::depth_stencil_state, 1, &depth},
    };
    return dev->create_pipeline(layout, static_cast<uint32_t>(std::size(subobjects)), subobjects, &out_pipe);
}

} // namespace su::gpu
