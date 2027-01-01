#pragma once

#include <array>
#include <cstdint>
#include <cstring>
#include <utility>

#include <d3d12.h>
#include <glm/glm.hpp>
#include <spdlog/spdlog.h>

#include "PDAFWPlugin.h"
#include "d3d12/ComPtr.hpp"
#include "AFWEdgeDepth.hpp"
#include "AFWObjectMotion.hpp"

// UEVR's own frame warp (shaders/afw_warp.hlsl): makes the eye the game did not draw in this frame, instead of
// EvaluateFrameWarp and AFWEdgeDepth::fill_gaps. The plugin throws pixels forward, which leaves cracks where the picture
// grows or turns; this one looks up every pixel of the made eye backwards.
//
// It needs AFWEdgeDepth's result for this frame. The made eye's own last picture is missing in the first frame and after
// a skipped one; what the drawn eye does not see is then filled from around it.
namespace vrmod {
class AFWWarp {
public:
    struct Input {
        const FrameBufferDesc* drawn{};   // what the game drew, with the depth from AFWEdgeDepth::evaluate
        const FrameBufferDesc* made{};    // the result
        glm::dmat4 made_to_drawn{};       // clip space of the made eye -> clip space of the drawn one
        float near_plane{};               // metres, the constant of the reverse-Z projection
        float focal_length{};             // px
        float ignore_motion_threshold{};  // pixels of a 2160 px high image, as in FrameWarpEvaluateParams
        const AFWObjectMotion::HistoryMotion* history_motion{};
        glm::mat4 space_to_made{};        // space of history_motion -> clip space of the made eye
        bool debug{};                     // tint the picture by where each pixel comes from
        bool part_of_more{};              // a wider view lies behind this one: alpha 0 where only that one can know
    };

    // eye = the drawn one. False = nothing recorded.
    bool evaluate(D3D12RendererAPI* renderer, ID3D12GraphicsCommandList* cmd_list, uint32_t eye, const AFWEdgeDepth& edge_depth,
        const Input& in)
    {
        AFWEdgeDepth::History last{};
        if (m_failed || renderer == nullptr || cmd_list == nullptr || eye > 1 || in.drawn == nullptr || in.made == nullptr ||
            in.drawn->color.pTexture == nullptr || in.drawn->depth.pTexture == nullptr || in.made->color.pTexture == nullptr ||
            !(in.near_plane > 0.0f) || !(in.focal_length > 0.0f))
        {
            return false;
        }

        const auto desc = in.made->color.pTexture->GetDesc();
        const auto matches = [&](const TextureDesc& texture, DXGI_FORMAT format) {
            const auto other = texture.pTexture->GetDesc();
            return other.Width == desc.Width && other.Height == desc.Height && (format == DXGI_FORMAT_UNKNOWN || other.Format == format);
        };
        if ((desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) == 0 || !matches(in.drawn->color, DXGI_FORMAT_UNKNOWN) ||
            !matches(in.drawn->depth, DXGI_FORMAT_R32_FLOAT))
        {
            return false;
        }

        const bool has_last = edge_depth.find_history(eye, last) && matches(*last.color, DXGI_FORMAT_UNKNOWN);

        const auto device = renderer->GetDevice();
        if (m_warp_pso == nullptr && !setup(device)) {
            m_failed = true;
            return false;
        }

        const auto width = (uint32_t)desc.Width;
        const auto height = desc.Height;
        const auto cells_x = (width + CELL - 1) / CELL;
        const auto cells_y = (height + CELL - 1) / CELL;
        for (auto& seed : m_seeds) {
            if (!ensure_seed(device, seed, cells_x, cells_y)) {
                return false;
            }
        }

        // The depth goes to the headset when depth is submitted.
        const bool has_depth = in.made->depth.pTexture != nullptr && matches(in.made->depth, DXGI_FORMAT_R32_FLOAT) &&
                               (in.made->depth.pTexture->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0;

        struct Constants {
            float size[2];
            float edge;
            float near_plane;
            glm::mat4 to_drawn; // stored by rows
            glm::mat4 from_drawn;
            glm::mat4 to_last;
            glm::mat4 from_last;
            glm::mat4 last_to_prev;
            glm::mat4 last_to_space;
            glm::mat4 space_to_made;
            float mv_to_px[2];
            float motion_size[2];
            float motion_jitter[2];
            float still;
            uint32_t has_last;
            uint32_t has_motion;
            uint32_t has_depth;
            uint32_t debug;
            uint32_t part;
        } constants{};
        static_assert(sizeof(Constants) <= CONSTANTS_SIZE);

        constants.size[0] = (float)width;
        constants.size[1] = (float)height;
        constants.edge = in.near_plane / (in.focal_length * AFWEdgeDepth::EYE_DISTANCE);
        constants.near_plane = in.near_plane;
        constants.to_drawn = glm::transpose(glm::mat4{in.made_to_drawn});
        constants.from_drawn = glm::transpose(glm::mat4{glm::inverse(in.made_to_drawn)});
        if (has_last) {
            const auto to_last = glm::dmat4{last.drawn_to_last} * in.made_to_drawn;
            constants.has_last = 1;
            constants.to_last = glm::transpose(glm::mat4{to_last});
            constants.from_last = glm::transpose(glm::mat4{glm::inverse(to_last)});
            constants.last_to_prev = last.last_to_prev;
            constants.mv_to_px[0] = last.mv_to_px[0];
            constants.mv_to_px[1] = last.mv_to_px[1];
        }
        constants.still = in.ignore_motion_threshold / 2160.0f * (float)height;
        constants.has_depth = has_depth ? 1 : 0;
        constants.debug = in.debug ? 1 : 0;
        constants.part = in.part_of_more ? 1 : 0;

        const auto* motion = has_last && in.history_motion != nullptr && in.history_motion->moved != nullptr ? in.history_motion : nullptr;
        if (motion != nullptr) {
            constants.has_motion = 1;
            constants.last_to_space = glm::transpose(motion->history_to_space);
            constants.space_to_made = glm::transpose(in.space_to_made);
            for (int i = 0; i < 2; ++i) {
                constants.motion_size[i] = motion->size[i];
                constants.motion_jitter[i] = motion->jitter[i];
            }
        }

        const auto slot = m_next_slot;
        m_next_slot = (m_next_slot + 1) % NUM_SLOTS;
        std::memcpy(m_constants_data + (size_t)slot * CONSTANTS_SIZE, &constants, sizeof(constants));

        auto cpu = m_heap->GetCPUDescriptorHandleForHeapStart();
        auto gpu = m_heap->GetGPUDescriptorHandleForHeapStart();
        cpu.ptr += (SIZE_T)slot * NUM_DESCRIPTORS * m_descriptor_size;
        gpu.ptr += (UINT64)slot * NUM_DESCRIPTORS * m_descriptor_size;

        const auto color_format = AFWEdgeDepth::color_srv_format(desc.Format);
        const std::array<std::pair<ID3D12Resource*, DXGI_FORMAT>, NUM_SRVS> srvs{{
            {in.drawn->color.pTexture, AFWEdgeDepth::color_srv_format(in.drawn->color.pTexture->GetDesc().Format)},
            {in.drawn->depth.pTexture, DXGI_FORMAT_R32_FLOAT},
            {has_last ? last.color->pTexture : nullptr,
                has_last ? AFWEdgeDepth::color_srv_format(last.color->pTexture->GetDesc().Format) : color_format},
            {has_last ? last.depth->pTexture : nullptr, DXGI_FORMAT_R32_FLOAT},
            {has_last ? last.motion_vectors->pTexture : nullptr, DXGI_FORMAT_R16G16_FLOAT},
            {motion != nullptr ? motion->moved->pTexture : nullptr, DXGI_FORMAT_R16G16B16A16_FLOAT},
            {motion != nullptr ? motion->turn->pTexture : nullptr, DXGI_FORMAT_R16G16B16A16_FLOAT},
        }};
        for (const auto& [resource, format] : srvs) {
            D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
            srv.Format = format;
            srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            srv.Texture2D.MipLevels = 1;
            device->CreateShaderResourceView(resource, &srv, cpu);
            cpu.ptr += m_descriptor_size;
        }
        const std::array<std::pair<ID3D12Resource*, DXGI_FORMAT>, NUM_UAVS> uavs{{
            {in.made->color.pTexture, color_format},
            {m_seeds[0].texture.Get(), DXGI_FORMAT_R32_UINT},
            {m_seeds[1].texture.Get(), DXGI_FORMAT_R32_UINT},
            {has_depth ? in.made->depth.pTexture : nullptr, DXGI_FORMAT_R32_FLOAT},
        }};
        for (const auto& [resource, format] : uavs) {
            D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
            uav.Format = format;
            uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            device->CreateUnorderedAccessView(resource, nullptr, &uav, cpu);
            cpu.ptr += m_descriptor_size;
        }

        std::array<D3D12_RESOURCE_BARRIER, 4> barriers{};
        uint32_t num_barriers = 0;
        const auto transition = [&](const TextureDesc& texture, D3D12_RESOURCE_STATES state) {
            if ((texture.initialState & state) != 0) {
                return;
            }

            auto& barrier = barriers[num_barriers++];
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barrier.Transition.pResource = texture.pTexture;
            barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            barrier.Transition.StateBefore = texture.initialState;
            barrier.Transition.StateAfter = state;
        };
        transition(in.drawn->color, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        transition(in.drawn->depth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        transition(in.made->color, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        if (has_depth) {
            transition(in.made->depth, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        }
        if (num_barriers != 0) {
            cmd_list->ResourceBarrier(num_barriers, barriers.data());
        }

        ID3D12DescriptorHeap* heaps[] = {m_heap.Get()};
        cmd_list->SetDescriptorHeaps(1, heaps);
        cmd_list->SetComputeRootSignature(m_root_signature.Get());
        cmd_list->SetComputeRootDescriptorTable(0, gpu);
        cmd_list->SetComputeRootConstantBufferView(1, m_constants->GetGPUVirtualAddress() + (UINT64)slot * CONSTANTS_SIZE);

        const auto dispatch = [&](ID3D12PipelineState* pso, uint32_t threads_x, uint32_t threads_y) {
            cmd_list->SetPipelineState(pso);
            cmd_list->Dispatch((threads_x + 7) / 8, (threads_y + 7) / 8, 1);
            D3D12_RESOURCE_BARRIER written{};
            written.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            cmd_list->ResourceBarrier(1, &written);
        };
        dispatch(m_clear_pso.Get(), cells_x, cells_y);
        dispatch(m_seed_pso.Get(), cells_x, cells_y);
        dispatch(m_warp_pso.Get(), width, height);

        for (uint32_t i = 0; i < num_barriers; ++i) {
            std::swap(barriers[i].Transition.StateBefore, barriers[i].Transition.StateAfter);
        }
        if (num_barriers != 0) {
            cmd_list->ResourceBarrier(num_barriers, barriers.data());
        }

        if (!m_logged || (motion != nullptr && !m_logged_motion)) {
            m_logged = true;
            m_logged_motion = motion != nullptr;
            spdlog::info("[AFW] UEVR warp active, {}x{}, measured motion {}, depth {}", width, height,
                motion != nullptr ? "included" : "not included yet", has_depth ? "written" : "left alone");
        }

        return true;
    }

private:
    static constexpr uint32_t CONSTANTS_SIZE = 512;
    static constexpr uint32_t NUM_SRVS = 7;
    static constexpr uint32_t NUM_UAVS = 4;
    static constexpr uint32_t NUM_DESCRIPTORS = NUM_SRVS + NUM_UAVS;
    static constexpr uint32_t NUM_SLOTS = 32; // one per frame, more than the frames that can be in flight
    static constexpr uint32_t CELL = 2;       // as in the shader

    // Always in the unordered access state.
    struct Seed {
        d3d12::ComPtr<ID3D12Resource> texture{};
        d3d12::ComPtr<ID3D12Resource> retired{}; // the GPU may still use it
    };

    static bool ensure_seed(ID3D12Device* device, Seed& seed, uint32_t width, uint32_t height) {
        if (seed.texture != nullptr) {
            const auto desc = seed.texture->GetDesc();
            if (desc.Width == width && desc.Height == height) {
                return true;
            }

            seed.retired = seed.texture;
            seed.texture.Reset();
        }

        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = width;
        desc.Height = height;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = DXGI_FORMAT_R32_UINT;
        desc.SampleDesc.Count = 1;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        return SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            nullptr, IID_PPV_ARGS(&seed.texture)));
    }

    bool setup(ID3D12Device* device);

    d3d12::ComPtr<ID3D12RootSignature> m_root_signature{};
    d3d12::ComPtr<ID3D12PipelineState> m_clear_pso{};
    d3d12::ComPtr<ID3D12PipelineState> m_seed_pso{};
    d3d12::ComPtr<ID3D12PipelineState> m_warp_pso{};
    d3d12::ComPtr<ID3D12DescriptorHeap> m_heap{};
    d3d12::ComPtr<ID3D12Resource> m_constants{};
    uint8_t* m_constants_data{};
    uint32_t m_descriptor_size{};
    uint32_t m_next_slot{};
    std::array<Seed, 2> m_seeds{};
    bool m_failed{};
    bool m_logged{};
    bool m_logged_motion{};
};
} // namespace vrmod
