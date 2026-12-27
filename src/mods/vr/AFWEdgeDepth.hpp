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
#include "AFWObjectMotion.hpp"

// Builds the depth and motion vectors AFW warps with at the resolution of the warped image
// (shaders/afw_edge_depth.hlsl). The plugin itself point samples the low resolution, jittered DLSS inputs, which
// puts an object's outline pixels on the wrong side of the outline: broken lines beside hands and weapons.
// Afterwards fill_gaps (shaders/afw_history_tiles.hlsl, afw_fill_gaps.hlsl) closes the holes the warp left in surfaces
// it had to stretch, moves the parts of hands and weapons only the warped eye sees along with them, and brings the
// background beside them to the brightness of the rest.
namespace vrmod {
class AFWEdgeDepth {
public:
    struct Input {
        TextureDesc* color{};
        TextureDesc* depth{};
        TextureDesc* motion_vectors{};
        uint32_t render_width{};   // rendered part of the depth texture, 0 = all of it
        uint32_t render_height{};
        float jitter[2]{};         // in render pixels
        float near_plane{};        // metres, the constant of the reverse-Z projection
        float focal_length{};      // output pixels
        float motion_scale[2]{};   // motion vector -> output pixels
        float ignore_motion_threshold{}; // pixels of a 2160 px high image, as in FrameWarpEvaluateParams
        glm::mat4 clip_to_prev_clip{0.0f}; // to the frame the motion vectors point to; all zero = unknown
        bool motion_from_same_eye{};       // that frame is this eye's previous one, two frames ago

        // The other eye's previous frame, for things that moved away since. All zero = unknown.
        int32_t frame{};
        glm::mat4 clip_to_other{0.0f};
        glm::mat4 other_to_clip{0.0f};
        glm::mat4 other_to_clip_attached{0.0f}; // for things that move along with the player

        // The same frame once more: the game has shown something without drawing the world, as in a menu with a black
        // background. The pictures of before show the world and are not used, and this one is not kept for afterwards.
        bool repeated{};
    };

    // Records the pass and points depth / motion_vectors at the results. False = nothing recorded, use the originals.
    bool evaluate(D3D12RendererAPI* renderer, ID3D12GraphicsCommandList* cmd_list, uint32_t eye, const Input& in,
        TextureDesc& depth, TextureDesc& motion_vectors)
    {
        if (m_failed || renderer == nullptr || cmd_list == nullptr || eye > 1 || in.color == nullptr || in.depth == nullptr ||
            in.color->pTexture == nullptr || in.depth->pTexture == nullptr ||
            !(in.near_plane > 0.0f) || !(in.focal_length > 0.0f))
        {
            return false;
        }

        const auto color_desc = in.color->pTexture->GetDesc();
        const auto depth_desc = in.depth->pTexture->GetDesc();
        const auto depth_format = depth_srv_format(depth_desc.Format);

        if (depth_format == DXGI_FORMAT_UNKNOWN || color_desc.SampleDesc.Count != 1 || depth_desc.SampleDesc.Count != 1) {
            return false;
        }

        if (m_pso == nullptr && !setup(renderer->GetDevice())) {
            m_failed = true;
            return false;
        }

        bool has_mv = in.motion_vectors != nullptr && in.motion_vectors->pTexture != nullptr &&
                      in.motion_scale[0] != 0.0f && in.motion_scale[1] != 0.0f && in.clip_to_prev_clip != glm::mat4{0.0f};
        D3D12_RESOURCE_DESC mv_desc{};
        if (has_mv) {
            mv_desc = in.motion_vectors->pTexture->GetDesc();
            has_mv = mv_desc.Format == DXGI_FORMAT_R16G16_FLOAT;
        }

        const auto width = (uint32_t)color_desc.Width;
        const auto height = color_desc.Height;

        if (!ensure_texture(renderer, m_depth[eye], m_retired_depth[eye], width, height, DXGI_FORMAT_R32_FLOAT) ||
            (has_mv && !ensure_texture(renderer, m_mv[eye], m_retired_mv[eye], width, height, DXGI_FORMAT_R16G16_FLOAT)))
        {
            return false;
        }

        auto render_width = in.render_width;
        auto render_height = in.render_height;
        if (render_width == 0 || render_height == 0 || render_width > depth_desc.Width || render_height > depth_desc.Height) {
            render_width = (uint32_t)depth_desc.Width;
            render_height = depth_desc.Height;
        }

        // The other eye's depth is only of use when it is from the frame right before this one.
        const auto other = 1 - eye;
        bool has_other = has_mv && in.clip_to_other != glm::mat4{0.0f} && m_depth[other].pTexture != nullptr &&
                         m_mv[other].pTexture != nullptr && m_to_prev_clip[other] != glm::mat4{0.0f} &&
                         in.frame - m_frame[other] == 1;
        if (has_other) {
            const auto other_desc = m_depth[other].pTexture->GetDesc();
            has_other = other_desc.Width == width && other_desc.Height == height;
        }
        // For fill_gaps: that frame is also the last one the other eye was really rendered in.
        m_history_valid = has_other && !in.repeated && in.motion_from_same_eye && m_color_frame[other] == m_frame[other];
        if (m_history_valid) {
            const auto history_desc = m_color[other].pTexture->GetDesc();
            m_history_valid = history_desc.Width == width && history_desc.Height == height;
        }
        m_clip_to_other = in.clip_to_other;
        m_mv_to_px[0] = in.motion_scale[0];
        m_mv_to_px[1] = in.motion_scale[1];
        m_frame[eye] = in.frame;
        m_to_prev_clip[eye] = has_mv ? glm::transpose(in.clip_to_prev_clip) : glm::mat4{0.0f};

        struct Constants {
            float out_size[2];
            float in_size[2];
            float jitter[2];
            float edge;
            uint32_t fix_mv;
            glm::mat4 to_prev_clip; // stored by rows
            float mv_size[2];
            float mv_jitter[2];
            float mv_to_uv[2];
            float still[2];
            glm::mat4 to_other;
            glm::mat4 from_other;
            glm::mat4 from_other_attached;
            float near_plane;
            uint32_t has_other;
            float padding[2];
            glm::mat4 other_to_prev_clip;
        } constants{};
        static_assert(sizeof(Constants) <= CONSTANTS_SIZE);

        constants.out_size[0] = (float)width;
        constants.out_size[1] = (float)height;
        constants.in_size[0] = (float)render_width;
        constants.in_size[1] = (float)render_height;
        constants.jitter[0] = in.jitter[0];
        constants.jitter[1] = in.jitter[1];
        // Eye disparity in pixels = focal * eye distance / z, and device depth = near / z.
        constants.edge = in.near_plane / (in.focal_length * EYE_DISTANCE);
        constants.fix_mv = has_mv ? 1 : 0;

        if (has_mv) {
            // Raw motion vectors share the depth's texels; the game may already have brought them to the output size.
            const bool raw = mv_desc.Width == depth_desc.Width && mv_desc.Height == depth_desc.Height;
            constants.to_prev_clip = glm::transpose(in.clip_to_prev_clip);
            constants.mv_size[0] = raw ? (float)render_width : (float)mv_desc.Width;
            constants.mv_size[1] = raw ? (float)render_height : (float)mv_desc.Height;
            constants.mv_jitter[0] = raw ? in.jitter[0] : 0.0f;
            constants.mv_jitter[1] = raw ? in.jitter[1] : 0.0f;
            constants.mv_to_uv[0] = in.motion_scale[0] / (float)width;
            constants.mv_to_uv[1] = in.motion_scale[1] / (float)height;
            constants.still[0] = constants.still[1] = in.ignore_motion_threshold / 2160.0f;
            constants.to_other = glm::transpose(in.clip_to_other);
            constants.from_other = glm::transpose(in.other_to_clip);
            constants.from_other_attached = glm::transpose(in.other_to_clip_attached);
            constants.near_plane = in.near_plane;
            constants.has_other = has_other ? 1 : 0;
            constants.other_to_prev_clip = m_to_prev_clip[other];
        }

        if (m_logged_size[0] != render_width || m_logged_size[1] != render_height ||
            m_logged_size[2] != width || m_logged_size[3] != height)
        {
            m_logged_size = {render_width, render_height, width, height};
            spdlog::info("[AFW] Edge depth: rendered {}x{} in a {}x{} texture (format {}) -> {}x{}, motion vectors {}, "
                         "jitter ({:.3f}, {:.3f}), near {:.4f} m, focal {:.0f} px, motion {}x{} scale ({:.4f}, {:.4f})",
                render_width, render_height, depth_desc.Width, depth_desc.Height, (uint32_t)depth_desc.Format,
                width, height, has_mv ? "included" : "left alone", in.jitter[0], in.jitter[1], in.near_plane, in.focal_length,
                (uint32_t)mv_desc.Width, mv_desc.Height, in.motion_scale[0], in.motion_scale[1]);
        }

        const auto device = renderer->GetDevice();
        const auto slot = m_next_slot;
        m_next_slot = (m_next_slot + 1) % NUM_SLOTS;

        auto cpu = m_heap->GetCPUDescriptorHandleForHeapStart();
        auto gpu = m_heap->GetGPUDescriptorHandleForHeapStart();
        cpu.ptr += (SIZE_T)slot * NUM_DESCRIPTORS * m_descriptor_size;
        gpu.ptr += (UINT64)slot * NUM_DESCRIPTORS * m_descriptor_size;

        const auto add_srv = [&](ID3D12Resource* resource, DXGI_FORMAT format) {
            D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
            desc.Format = format;
            desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            desc.Texture2D.MipLevels = 1;
            device->CreateShaderResourceView(resource, &desc, cpu);
            cpu.ptr += m_descriptor_size;
        };
        const auto add_uav = [&](ID3D12Resource* resource, DXGI_FORMAT format) {
            D3D12_UNORDERED_ACCESS_VIEW_DESC desc{};
            desc.Format = format;
            desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            device->CreateUnorderedAccessView(resource, nullptr, &desc, cpu);
            cpu.ptr += m_descriptor_size;
        };

        add_srv(in.color->pTexture, color_srv_format(color_desc.Format));
        add_srv(in.depth->pTexture, depth_format);
        add_srv(has_mv ? in.motion_vectors->pTexture : nullptr, DXGI_FORMAT_R16G16_FLOAT);
        add_srv(has_other ? m_depth[other].pTexture : nullptr, DXGI_FORMAT_R32_FLOAT);
        add_srv(has_other ? m_mv[other].pTexture : nullptr, DXGI_FORMAT_R16G16_FLOAT);
        for (uint32_t i = 5; i < NUM_SRVS; ++i) {
            add_srv(nullptr, DXGI_FORMAT_R32_FLOAT);
        }
        add_uav(m_depth[eye].pTexture, DXGI_FORMAT_R32_FLOAT);
        add_uav(has_mv ? m_mv[eye].pTexture : nullptr, DXGI_FORMAT_R16G16_FLOAT);

        std::array<D3D12_RESOURCE_BARRIER, 5> barriers{};
        uint32_t num_barriers = 0;
        const auto transition = [&](const TextureDesc& texture, D3D12_RESOURCE_STATES state) {
            if (texture.initialState == state ||
                (state == D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE && (texture.initialState & state) != 0))
            {
                return;
            }

            auto& barrier = barriers[num_barriers++];
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barrier.Transition.pResource = texture.pTexture;
            barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            barrier.Transition.StateBefore = texture.initialState;
            barrier.Transition.StateAfter = state;
        };

        transition(*in.color, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        transition(*in.depth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        transition(m_depth[eye], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        if (has_mv) {
            transition(*in.motion_vectors, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            transition(m_mv[eye], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        }

        cmd_list->ResourceBarrier(num_barriers, barriers.data());

        ID3D12DescriptorHeap* heaps[] = {m_heap.Get()};
        cmd_list->SetDescriptorHeaps(1, heaps);
        cmd_list->SetComputeRootSignature(m_root_signature.Get());
        cmd_list->SetPipelineState(m_pso.Get());
        cmd_list->SetComputeRootDescriptorTable(0, gpu);
        std::memcpy(m_constants_data + (size_t)slot * CONSTANTS_SIZE, &constants, sizeof(constants));
        cmd_list->SetComputeRootConstantBufferView(1, m_constants->GetGPUVirtualAddress() + (UINT64)slot * CONSTANTS_SIZE);
        cmd_list->Dispatch((width + 7) / 8, (height + 7) / 8, 1);

        for (uint32_t i = 0; i < num_barriers; ++i) {
            std::swap(barriers[i].Transition.StateBefore, barriers[i].Transition.StateAfter);
        }

        cmd_list->ResourceBarrier(num_barriers, barriers.data());

        // This eye's image as it was rendered, for when it is the warped eye in the next frame.
        const auto color_format = color_srv_format(color_desc.Format);
        if (ensure_texture(renderer, m_color[eye], m_retired_color[eye], width, height, color_format)) {
            num_barriers = 0;
            transition(*in.color, D3D12_RESOURCE_STATE_COPY_SOURCE);
            transition(m_color[eye], D3D12_RESOURCE_STATE_COPY_DEST);
            cmd_list->ResourceBarrier(num_barriers, barriers.data());
            cmd_list->CopyResource(m_color[eye].pTexture, in.color->pTexture);
            for (uint32_t i = 0; i < num_barriers; ++i) {
                std::swap(barriers[i].Transition.StateBefore, barriers[i].Transition.StateAfter);
            }
            cmd_list->ResourceBarrier(num_barriers, barriers.data());
            m_color_frame[eye] = in.repeated ? -1 : in.frame;
        }

        depth = m_depth[eye];
        if (has_mv) {
            motion_vectors = m_mv[eye];
        }

        return true;
    }

    // Records the passes that repair the warped image, after EvaluateFrameWarp. evaluate must have run for this frame.
    // eye = the rendered one; rendered = what was warped, with the depth from evaluate; warped = the plugin's result
    // for the other eye.
    bool fill_gaps(D3D12RendererAPI* renderer, ID3D12GraphicsCommandList* cmd_list, uint32_t eye, const FrameBufferDesc& rendered,
        const FrameBufferDesc& warped, const glm::mat4& warped_to_rendered, float near_plane, float focal_length,
        const AFWObjectMotion::HistoryMotion* history_motion = nullptr, const glm::mat4& space_to_warped = {})
    {
        if (m_failed || m_arrivals_pso == nullptr || renderer == nullptr || cmd_list == nullptr || eye > 1 ||
            rendered.color.pTexture == nullptr || rendered.depth.pTexture == nullptr ||
            warped.color.pTexture == nullptr || warped.depth.pTexture == nullptr)
        {
            return false;
        }

        const auto desc = warped.color.pTexture->GetDesc();
        const auto matches = [&](const TextureDesc& texture, DXGI_FORMAT format) {
            const auto other = texture.pTexture->GetDesc();
            return other.Width == desc.Width && other.Height == desc.Height && (format == DXGI_FORMAT_UNKNOWN || other.Format == format);
        };
        if ((desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) == 0 || !matches(rendered.color, DXGI_FORMAT_UNKNOWN) ||
            !matches(rendered.depth, DXGI_FORMAT_R32_FLOAT) || !matches(warped.depth, DXGI_FORMAT_R32_FLOAT))
        {
            return false;
        }

        struct Constants {
            float size[2];
            float edge;
            float near_plane;
            glm::mat4 to_rendered; // stored by rows
            glm::mat4 to_history;
            glm::mat4 history_to_prev;
            float mv_to_px[2];
            uint32_t has_history;
            uint32_t has_motion;
            glm::mat4 history_to_space;
            glm::mat4 space_to_warped;
            float motion_size[2];
            float motion_jitter[2];
        } constants{};
        static_assert(sizeof(Constants) <= CONSTANTS_SIZE);

        constants.size[0] = (float)desc.Width;
        constants.size[1] = (float)desc.Height;
        constants.edge = near_plane / (focal_length * EYE_DISTANCE);
        constants.near_plane = near_plane;
        constants.to_rendered = glm::transpose(warped_to_rendered);

        const auto other = 1 - eye;
        const auto tiles_x = ((uint32_t)desc.Width + TILE - 1) / TILE;
        const auto tiles_y = (desc.Height + TILE - 1) / TILE;
        const bool has_history = m_history_valid &&
                                 ensure_texture(renderer, m_light, m_retired_light, tiles_x, tiles_y, DXGI_FORMAT_R16G16B16A16_FLOAT) &&
                                 ensure_texture(renderer, m_speedup, m_retired_speedup, tiles_x, tiles_y, DXGI_FORMAT_R16G16B16A16_FLOAT) &&
                                 ensure_texture(renderer, m_arrivals, m_retired_arrivals, tiles_x, tiles_y, DXGI_FORMAT_R16G16B16A16_FLOAT);
        if (has_history) {
            constants.to_history = glm::transpose(m_clip_to_other * warped_to_rendered);
            constants.history_to_prev = m_to_prev_clip[other];
            constants.mv_to_px[0] = m_mv_to_px[0];
            constants.mv_to_px[1] = m_mv_to_px[1];
            constants.has_history = 1;
            if (history_motion != nullptr && history_motion->moved != nullptr) {
                constants.has_motion = 1;
                constants.history_to_space = glm::transpose(history_motion->history_to_space);
                constants.space_to_warped = glm::transpose(space_to_warped);
                for (int i = 0; i < 2; ++i) {
                    constants.motion_size[i] = history_motion->size[i];
                    constants.motion_jitter[i] = history_motion->jitter[i];
                }
            }
        }

        const auto device = renderer->GetDevice();
        const auto history = [&](const TextureDesc& texture) { return has_history ? texture.pTexture : nullptr; };

        // The inputs, then one shader's outputs. Returns the slot.
        enum class Stage { TILES, ARRIVALS, FILL };
        const auto bind = [&](Stage stage) {
            const auto slot = m_next_slot;
            m_next_slot = (m_next_slot + 1) % NUM_SLOTS;

            auto cpu = m_heap->GetCPUDescriptorHandleForHeapStart();
            cpu.ptr += (SIZE_T)slot * NUM_DESCRIPTORS * m_descriptor_size;

            const std::array<std::pair<ID3D12Resource*, DXGI_FORMAT>, NUM_SRVS> srvs{{
                {rendered.color.pTexture, color_srv_format(rendered.color.pTexture->GetDesc().Format)},
                {rendered.depth.pTexture, DXGI_FORMAT_R32_FLOAT},
                {warped.depth.pTexture, DXGI_FORMAT_R32_FLOAT},
                {history(m_color[other]), color_srv_format(rendered.color.pTexture->GetDesc().Format)},
                {history(m_depth[other]), DXGI_FORMAT_R32_FLOAT},
                {history(m_mv[other]), DXGI_FORMAT_R16G16_FLOAT},
                {history(m_mv[eye]), DXGI_FORMAT_R16G16_FLOAT},
                {stage == Stage::FILL ? history(m_light) : nullptr, DXGI_FORMAT_R16G16B16A16_FLOAT},
                {stage != Stage::TILES ? history(m_speedup) : nullptr, DXGI_FORMAT_R16G16B16A16_FLOAT},
                {stage == Stage::FILL ? history(m_arrivals) : nullptr, DXGI_FORMAT_R16G16B16A16_FLOAT},
                {constants.has_motion != 0 ? history_motion->moved->pTexture : nullptr, DXGI_FORMAT_R16G16B16A16_FLOAT},
                {constants.has_motion != 0 ? history_motion->turn->pTexture : nullptr, DXGI_FORMAT_R16G16B16A16_FLOAT},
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

            const std::array<ID3D12Resource*, 2> uavs{
                stage == Stage::TILES ? m_light.pTexture : (stage == Stage::ARRIVALS ? m_arrivals.pTexture : warped.color.pTexture),
                stage == Stage::TILES ? m_speedup.pTexture : nullptr};
            for (const auto resource : uavs) {
                D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
                uav.Format = stage != Stage::FILL ? DXGI_FORMAT_R16G16B16A16_FLOAT : color_srv_format(desc.Format);
                uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
                device->CreateUnorderedAccessView(resource, nullptr, &uav, cpu);
                cpu.ptr += m_descriptor_size;
            }

            std::memcpy(m_constants_data + (size_t)slot * CONSTANTS_SIZE, &constants, sizeof(constants));
            return slot;
        };
        const auto dispatch = [&](ID3D12PipelineState* pso, uint32_t slot, uint32_t width, uint32_t height) {
            auto gpu = m_heap->GetGPUDescriptorHandleForHeapStart();
            gpu.ptr += (UINT64)slot * NUM_DESCRIPTORS * m_descriptor_size;
            cmd_list->SetPipelineState(pso);
            cmd_list->SetComputeRootDescriptorTable(0, gpu);
            cmd_list->SetComputeRootConstantBufferView(1, m_constants->GetGPUVirtualAddress() + (UINT64)slot * CONSTANTS_SIZE);
            cmd_list->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
        };

        std::array<D3D12_RESOURCE_BARRIER, 8> barriers{};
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
        transition(rendered.color, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        transition(rendered.depth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        transition(warped.depth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        transition(warped.color, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        if (num_barriers != 0) {
            cmd_list->ResourceBarrier(num_barriers, barriers.data());
        }

        ID3D12DescriptorHeap* heaps[] = {m_heap.Get()};
        cmd_list->SetDescriptorHeaps(1, heaps);
        cmd_list->SetComputeRootSignature(m_root_signature.Get());

        if (has_history) {
            const auto first = num_barriers;
            const auto run = [&](ID3D12PipelineState* pso, Stage stage, uint32_t threads_per_tile) {
                cmd_list->ResourceBarrier(num_barriers - first, barriers.data() + first);
                dispatch(pso, bind(stage), tiles_x * threads_per_tile, tiles_y * threads_per_tile);
                for (uint32_t i = first; i < num_barriers; ++i) {
                    std::swap(barriers[i].Transition.StateBefore, barriers[i].Transition.StateAfter);
                }
                cmd_list->ResourceBarrier(num_barriers - first, barriers.data() + first);
                num_barriers = first;
            };
            transition(m_light, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            transition(m_speedup, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            run(m_tiles_pso.Get(), Stage::TILES, 8);
            transition(m_arrivals, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            run(m_arrivals_pso.Get(), Stage::ARRIVALS, 1);
        }

        dispatch(m_fill_pso.Get(), bind(Stage::FILL), (uint32_t)desc.Width, desc.Height);

        for (uint32_t i = 0; i < num_barriers; ++i) {
            std::swap(barriers[i].Transition.StateBefore, barriers[i].Transition.StateAfter);
        }
        if (num_barriers != 0) {
            cmd_list->ResourceBarrier(num_barriers, barriers.data());
        }

        const bool has_motion = constants.has_motion != 0;
        if (!m_logged_fill || (has_history && !m_logged_history) || (has_motion && !m_logged_motion)) {
            m_logged_fill = true;
            m_logged_history = has_history;
            m_logged_motion = has_motion;
            spdlog::info("[AFW] Gap fill active, previous frame {}, measured motion {}", has_history ? "included" : "not included yet",
                has_motion ? "included" : "not included yet");
        }

        return true;
    }

    // The last picture the game drew of the eye it does not draw in this frame, for AFWWarp. False = there is none from
    // the frame before. eye = the drawn one; evaluate must have run for this frame.
    struct History {
        const TextureDesc* color{};
        const TextureDesc* depth{};
        const TextureDesc* motion_vectors{};
        glm::mat4 drawn_to_last{}; // clip space of the drawn eye -> clip space of that picture
        glm::mat4 last_to_prev{};  // -> the frame its motion vectors point to, stored by rows
        float mv_to_px[2]{};
    };

    bool find_history(uint32_t eye, History& out) const {
        if (!m_history_valid || eye > 1) {
            return false;
        }

        const auto other = 1 - eye;
        out.color = &m_color[other];
        out.depth = &m_depth[other];
        out.motion_vectors = &m_mv[other];
        out.drawn_to_last = m_clip_to_other;
        out.last_to_prev = m_to_prev_clip[other];
        out.mv_to_px[0] = m_mv_to_px[0];
        out.mv_to_px[1] = m_mv_to_px[1];
        return true;
    }

    static constexpr float EYE_DISTANCE = 0.064f;

    static DXGI_FORMAT color_srv_format(DXGI_FORMAT format) {
        switch (format) {
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
            return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
            return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:
            return DXGI_FORMAT_R10G10B10A2_UNORM;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
            return DXGI_FORMAT_R16G16B16A16_FLOAT;
        default:
            return format;
        }
    }

private:
    static constexpr uint32_t CONSTANTS_SIZE = 512;
    static constexpr uint32_t NUM_SRVS = 12;
    static constexpr uint32_t NUM_DESCRIPTORS = NUM_SRVS + 2;
    static constexpr uint32_t TILE = 32;      // as in the shaders
    static constexpr uint32_t NUM_SLOTS = 64; // four per frame, more than the frames that can be in flight

    bool setup(ID3D12Device* device);

    static bool ensure_texture(D3D12RendererAPI* renderer, TextureDesc& texture, d3d12::ComPtr<ID3D12Resource>& retired,
        uint32_t width, uint32_t height, DXGI_FORMAT format)
    {
        if (texture.pTexture != nullptr) {
            const auto desc = texture.pTexture->GetDesc();
            if (desc.Width == width && desc.Height == height) {
                return true;
            }

            retired = texture.pTexture; // CreateTexture releases it while the GPU may still read it
        }

        return renderer->CreateTexture((int)width, (int)height, format, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE, texture, true) &&
               texture.pTexture != nullptr;
    }

    static DXGI_FORMAT depth_srv_format(DXGI_FORMAT format) {
        switch (format) {
        case DXGI_FORMAT_R32G8X24_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
            return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        case DXGI_FORMAT_R24G8_TYPELESS:
        case DXGI_FORMAT_D24_UNORM_S8_UINT:
        case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
            return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
        case DXGI_FORMAT_R32_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT:
        case DXGI_FORMAT_R32_FLOAT:
            return DXGI_FORMAT_R32_FLOAT;
        case DXGI_FORMAT_R16_TYPELESS:
        case DXGI_FORMAT_D16_UNORM:
        case DXGI_FORMAT_R16_UNORM:
            return DXGI_FORMAT_R16_UNORM;
        default:
            return DXGI_FORMAT_UNKNOWN;
        }
    }

    d3d12::ComPtr<ID3D12RootSignature> m_root_signature{};
    d3d12::ComPtr<ID3D12PipelineState> m_pso{};
    d3d12::ComPtr<ID3D12PipelineState> m_fill_pso{};
    d3d12::ComPtr<ID3D12PipelineState> m_tiles_pso{};
    d3d12::ComPtr<ID3D12PipelineState> m_arrivals_pso{};
    d3d12::ComPtr<ID3D12DescriptorHeap> m_heap{};
    d3d12::ComPtr<ID3D12Resource> m_constants{};
    uint8_t* m_constants_data{};
    uint32_t m_descriptor_size{};
    uint32_t m_next_slot{};
    bool m_failed{};
    bool m_logged_fill{};
    bool m_logged_history{};
    bool m_logged_motion{};
    bool m_history_valid{};
    glm::mat4 m_clip_to_other{0.0f};
    float m_mv_to_px[2]{};
    std::array<uint32_t, 4> m_logged_size{};
    std::array<int32_t, 2> m_frame{-1000, -1000};
    std::array<int32_t, 2> m_color_frame{-1, -1};
    std::array<glm::mat4, 2> m_to_prev_clip{glm::mat4{0.0f}, glm::mat4{0.0f}}; // stored by rows

    // Owned by the plugin's renderer, like VR::depthDesc.
    std::array<TextureDesc, 2> m_depth{};
    std::array<TextureDesc, 2> m_mv{};
    std::array<TextureDesc, 2> m_color{};
    TextureDesc m_light{};
    TextureDesc m_speedup{};
    TextureDesc m_arrivals{};
    std::array<d3d12::ComPtr<ID3D12Resource>, 2> m_retired_color{};
    d3d12::ComPtr<ID3D12Resource> m_retired_light{};
    d3d12::ComPtr<ID3D12Resource> m_retired_speedup{};
    d3d12::ComPtr<ID3D12Resource> m_retired_arrivals{};
    std::array<d3d12::ComPtr<ID3D12Resource>, 2> m_retired_depth{};
    std::array<d3d12::ComPtr<ID3D12Resource>, 2> m_retired_mv{};
};
} // namespace vrmod
