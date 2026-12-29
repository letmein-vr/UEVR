#pragma once
// Records the pass that turns the 2x2 grid of quad views into two whole eyes, in the same texture. The grid, a third of the
// picture or less, is copied out first; the eyes are then drawn straight into the texture.
// Only Direct3D 12, so tests/QuadViewsD3D12Tests.cpp can run it without the game.
#include <array>
#include <cstdint>

#include <d3d12.h>
#include <wrl/client.h>

#include "FrameWarp.hpp"
#include "QuadViews.hpp"

#include "shaders/Compiled/quad_views_composite_CompositeVertexShader.inc"
#include "shaders/Compiled/quad_views_composite_CompositePixelShader.inc"
#include "shaders/Compiled/quad_views_composite_OuterPixelShader.inc"
#include "shaders/Compiled/quad_views_composite_InnerPixelShader.inc"
#include "shaders/Compiled/quad_views_composite_PlainPixelShader.inc"

namespace uevr::quad_views {
class Compositor {
public:
    // For a target like `scene`, viewed as `format`. Call again when the target changes, once the GPU is done with the old one.
    bool setup(ID3D12Device* device, ID3D12Resource* scene, DXGI_FORMAT format) {
        reset();
        const auto desc = scene->GetDesc();
        if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.DepthOrArraySize != 1 || desc.MipLevels != 1 || desc.SampleDesc.Count != 1 ||
            (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) == 0) {
            return false;
        }

        auto grid_desc = desc;
        grid_desc.Flags = D3D12_RESOURCE_FLAG_NONE;
        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
        const D3D12_DESCRIPTOR_HEAP_DESC srv_heap{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
        const D3D12_DESCRIPTOR_HEAP_DESC rtv_heap{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 3};
        if (FAILED(device->CreateRootSignature(0, quad_views_composite_CompositePixelShader, sizeof(quad_views_composite_CompositePixelShader), IID_PPV_ARGS(&m_root))) ||
            FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &grid_desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&m_grid))) ||
            FAILED(device->CreateDescriptorHeap(&srv_heap, IID_PPV_ARGS(&m_srv))) || FAILED(device->CreateDescriptorHeap(&rtv_heap, IID_PPV_ARGS(&m_rtv)))) {
            reset();
            return false;
        }

        D3D12_GRAPHICS_PIPELINE_STATE_DESC pso{};
        pso.pRootSignature = m_root.Get();
        pso.VS = {quad_views_composite_CompositeVertexShader, sizeof(quad_views_composite_CompositeVertexShader)};
        pso.PS = {quad_views_composite_CompositePixelShader, sizeof(quad_views_composite_CompositePixelShader)};
        pso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        pso.SampleMask = UINT_MAX;
        pso.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
        pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pso.NumRenderTargets = 1;
        pso.RTVFormats[0] = format;
        pso.SampleDesc.Count = 1;
        if (FAILED(device->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(&m_pso)))) {
            reset();
            return false;
        }
        pso.PS = {quad_views_composite_OuterPixelShader, sizeof(quad_views_composite_OuterPixelShader)};
        const bool outer = SUCCEEDED(device->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(&m_sheet_pso[0])));
        pso.PS = {quad_views_composite_InnerPixelShader, sizeof(quad_views_composite_InnerPixelShader)};
        if (!outer || FAILED(device->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(&m_sheet_pso[1])))) { m_sheet_pso = {}; }
        pso.PS = {quad_views_composite_PlainPixelShader, sizeof(quad_views_composite_PlainPixelShader)};
        if (FAILED(device->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(&m_plain)))) { m_plain.Reset(); }
        m_format = format;

        D3D12_SHADER_RESOURCE_VIEW_DESC srv{format, D3D12_SRV_DIMENSION_TEXTURE2D, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
        srv.Texture2D.MipLevels = 1;
        device->CreateShaderResourceView(m_grid.Get(), &srv, m_srv->GetCPUDescriptorHandleForHeapStart());
        // Without the warp's own pieces quad views still work, all four of them.
        m_can_warp = m_warp.setup(device, m_grid.Get(), format);
        auto second = m_srv->GetCPUDescriptorHandleForHeapStart();
        second.ptr += device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        device->CreateShaderResourceView(m_can_warp ? m_warp.made() : m_grid.Get(), &srv, second);
        const D3D12_RENDER_TARGET_VIEW_DESC rtv{format, D3D12_RTV_DIMENSION_TEXTURE2D};
        device->CreateRenderTargetView(scene, &rtv, m_rtv->GetCPUDescriptorHandleForHeapStart());
        m_scene = scene;
        m_desc = desc;
        return true;
    }
    void reset() { *this = {}; }
    // Holds a reference, so the address cannot come back as another texture.
    bool ready_for(ID3D12Resource* scene) const { return m_scene != nullptr && m_scene.Get() == scene; }

    bool can_warp() const { return m_can_warp; }

    // The outer views and the inner views as two pictures of their own, besides the whole eyes: see Split. They rest in SHEET_STATE.
    static constexpr auto SHEET_STATE = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    ID3D12Resource* sheet(bool inner) const { return m_sheets[inner].Get(); }
    bool sheets_fit(const Layout& l) const { return m_sheets[0] != nullptr && m_sheets[1] != nullptr && m_sheet_layout.outer_w == l.outer_w && m_sheet_layout.outer_h == l.outer_h && m_sheet_layout.view_w == l.view_w && m_sheet_layout.view_h == l.view_h; }
    // Only once the GPU is done with the old ones.
    bool setup_sheets(ID3D12Device* device, const Layout& layout) {
        m_sheets = {};
        if (m_scene == nullptr || m_sheet_pso[1] == nullptr || !can_split(layout)) { return false; }
        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
        const D3D12_RENDER_TARGET_VIEW_DESC rtv{m_format, D3D12_RTV_DIMENSION_TEXTURE2D};
        for (const bool inner : {false, true}) {
            auto desc = m_desc;
            desc.Alignment = 0;
            desc.Width = (inner ? layout.view_w : layout.outer_w) * 2ull;
            desc.Height = inner ? layout.view_h : layout.outer_h;
            desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
            if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, SHEET_STATE, nullptr, IID_PPV_ARGS(&m_sheets[inner])))) { m_sheets = {}; return false; }
            device->CreateRenderTargetView(m_sheets[inner].Get(), &rtv, sheet_rtv(device, inner));
        }
        m_sheet_rtv = {sheet_rtv(device, false), sheet_rtv(device, true)};
        m_sheet_layout = layout;
        return true;
    }
    void set_tint(int kind) { m_warp.tint = kind; }

    // `state` is the state the scene is in, and is left in. Changes the list's pipeline, heaps and targets.
    bool record(ID3D12GraphicsCommandList* list, const Layout& layout, const std::array<Rect, 2>& windows, D3D12_RESOURCE_STATES state) { return record(list, DrawnFrame{0, layout, windows}, state); }
    // sheets: draw those too. A picture that was composited before changes neither them nor the scene.
    // plain: nobody but the desktop sees the whole eyes. guides: for frame generation with one eye made, see `guides`.
    const WarpGuides& guides() const { return m_warp.guides(); }
    bool record(ID3D12GraphicsCommandList* list, const DrawnFrame& frame, D3D12_RESOURCE_STATES state, bool sheets = false, bool plain = false, bool guides = false) {
        if (!only_one_made(frame) || !guides) { m_warp.no_guides(); }
        const auto& layout = frame.layout;
        const auto& windows = frame.windows;
        const auto& only_eye = frame.eye;
        if (m_scene == nullptr || m_desc.Width != layout.eye_w * 2ull || m_desc.Height != layout.eye_h || !layout.fits_stereo_target()) { return false; }
        std::array<float, 16> constants{};
        for (size_t eye = 0; eye < 2; ++eye) {
            const auto& w = windows[eye];
            if (w.x < 0 || w.y < 0 || w.w != layout.view_w || w.h != layout.view_h || w.x + w.w > layout.eye_w || w.y + w.h > layout.eye_h) { return false; }
            constants[eye * 4] = float(w.x); constants[eye * 4 + 1] = float(w.y);
            constants[eye * 4 + 2] = float(w.w); constants[eye * 4 + 3] = float(w.h);
        }
        constants[8] = float(layout.eye_w); constants[9] = float(layout.eye_h);
        constants[10] = float(layout.outer_w); constants[11] = float(layout.outer_h);
        constants[12] = float(layout.column()); constants[13] = float(layout.outer_h);
        // One eye was drawn, always in the left column. The other one's last picture is still in the copy.
        const uint32_t to_x = only_eye.value_or(0) * layout.column();
        constants[14] = float(to_x);

        constexpr auto READ = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        const D3D12_TEXTURE_COPY_LOCATION from{m_scene.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, to{m_grid.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        const D3D12_BOX grid{0, 0, 0, only_eye ? layout.column() : layout.target_w(), frame.both_centres ? layout.outer_h : layout.target_h(), 1};
        transition(list, m_scene.Get(), state, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->CopyTextureRegion(&to, to_x, 0, 0, &from, &grid);
        if (frame.both_centres) { const D3D12_BOX inner{0, layout.outer_h, 0, layout.target_w(), layout.target_h(), 1}; list->CopyTextureRegion(&to, 0, layout.outer_h, 0, &from, &inner); }
        transition(list, m_scene.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
        transition(list, m_grid.Get(), D3D12_RESOURCE_STATE_COPY_DEST, READ);
        if (only_eye && m_warp.record(list, frame, guides)) { constants[15] = float((*only_eye ^ 1) + 1) * (frame.both_centres ? -1.0f : 1.0f); }
        const D3D12_VIEWPORT viewport{0, 0, float(m_desc.Width), float(m_desc.Height), 0, 1};
        const D3D12_RECT scissor{0, 0, LONG(m_desc.Width), LONG(m_desc.Height)};
        const auto rtv = m_rtv->GetCPUDescriptorHandleForHeapStart();
        ID3D12DescriptorHeap* const heaps[]{m_srv.Get()};
        list->SetDescriptorHeaps(1, heaps);
        list->SetGraphicsRootSignature(m_root.Get());
        list->SetPipelineState(plain && m_plain != nullptr ? m_plain.Get() : m_pso.Get());
        list->SetGraphicsRoot32BitConstants(0, UINT(constants.size()), constants.data(), 0);
        list->SetGraphicsRootDescriptorTable(1, m_srv->GetGPUDescriptorHandleForHeapStart());
        list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        list->RSSetViewports(1, &viewport);
        list->RSSetScissorRects(1, &scissor);
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        list->DrawInstanced(3, 1, 0, 0);
        for (const bool inner : {false, true}) {
            if (!sheets || !sheets_fit(layout)) { break; }
            const uint32_t w = (inner ? layout.view_w : layout.outer_w) * 2, h = inner ? layout.view_h : layout.outer_h;
            const D3D12_VIEWPORT whole{0, 0, float(w), float(h), 0, 1};
            const D3D12_RECT all{0, 0, LONG(w), LONG(h)};
            transition(list, m_sheets[inner].Get(), SHEET_STATE, D3D12_RESOURCE_STATE_RENDER_TARGET);
            list->SetPipelineState(m_sheet_pso[inner].Get());
            list->OMSetRenderTargets(1, &m_sheet_rtv[inner], FALSE, nullptr);
            list->RSSetViewports(1, &whole);
            list->RSSetScissorRects(1, &all);
            list->DrawInstanced(3, 1, 0, 0);
            transition(list, m_sheets[inner].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, SHEET_STATE);
        }

        transition(list, m_scene.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, state);
        transition(list, m_grid.Get(), READ, D3D12_RESOURCE_STATE_COPY_DEST);
        return true;
    }
private:
    static bool only_one_made(const DrawnFrame& frame) { return frame.eye && !frame.both_centres; }
    static void transition(ID3D12GraphicsCommandList* list, ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
        if (before == after) { return; }
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
        list->ResourceBarrier(1, &barrier);
    }
    D3D12_CPU_DESCRIPTOR_HANDLE sheet_rtv(ID3D12Device* device, bool inner) const {
        auto at = m_rtv->GetCPUDescriptorHandleForHeapStart();
        at.ptr += SIZE_T(device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV)) * (inner ? 2 : 1);
        return at;
    }
    template <typename T> using ComPtr = Microsoft::WRL::ComPtr<T>;
    ComPtr<ID3D12Resource> m_scene{}, m_grid{};
    ComPtr<ID3D12RootSignature> m_root{};
    ComPtr<ID3D12PipelineState> m_pso{}, m_plain{};
    ComPtr<ID3D12DescriptorHeap> m_srv{}, m_rtv{};
    D3D12_RESOURCE_DESC m_desc{};
    std::array<ComPtr<ID3D12Resource>, 2> m_sheets{};
    std::array<ComPtr<ID3D12PipelineState>, 2> m_sheet_pso{};
    std::array<D3D12_CPU_DESCRIPTOR_HANDLE, 2> m_sheet_rtv{};
    Layout m_sheet_layout{};
    DXGI_FORMAT m_format{};
    FrameWarp m_warp{};
    bool m_can_warp{};
};
} // namespace uevr::quad_views
