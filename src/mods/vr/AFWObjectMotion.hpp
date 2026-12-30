#pragma once

#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <utility>

#include <d3d12.h>
#include <glm/glm.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <spdlog/spdlog.h>

#include "PDAFWPlugin.h"
#include "d3d12/ComPtr.hpp"

// Completes the game's motion vectors for hands and weapons where the plugin's correction could not
// (shaders/afw_object_motion.hlsl). Unreal Engine 5 velocity encoding, reverse-Z depth.
namespace vrmod {
class AFWObjectMotion {
public:
    // MotionTiles and SpreadTiles of this frame, done already by AFWEarlyVelocity: layers of tiles in two buffers.
    struct EarlyTiles {
        ID3D12Resource* moving{}; // null = not done
        ID3D12Resource* spread{};
        uint32_t tiles_x{};
        uint32_t tiles_y{};
        uint32_t pitch{};
    };

    struct Input {
        uint32_t eye{};
        const TextureDesc* depth{};    // R32 depth, with or without stencil
        const TextureDesc* velocity{}; // from keep_velocity
        const TextureDesc* motion_vectors{};
        uint32_t render_width{}; // rendered part of the depth and velocity textures
        uint32_t render_height{};
        float jitter[2]{};       // in render pixels
        const TextureDesc* other_depth{};    // the same of the frame before, the other eye's
        const TextureDesc* other_velocity{};
        uint32_t other_render_width{};
        uint32_t other_render_height{};
        float other_jitter[2]{};
        float motion_scale[2]{}; // motion vector -> pixels of the motion vector texture
        CameraDataMVCorrection camera{};
        EarlyTiles early{};
    };

    struct Constants {
        float mv_size[2];
        float in_size[2];
        float jitter[2];
        float mv_to_uv[2];
        glm::mat4 clip_to_prev_view; // stored by rows
        glm::mat4 prev_view_to_clip;
        glm::mat4 prev_clip_to_view;
        glm::mat4 prev_view_to_other;
        glm::mat4 other_to_prev_view;
        float other_size[2];
        float other_jitter[2];
        float near_plane;
        float padding[3];
        glm::mat4 history_to_prev_view;
        glm::mat4 prev_view_to_clip_now;
        glm::mat4 history_turn;
        glm::mat4 other_now_to_prev_view;
    };

    // The part of the constants that comes from the cameras, and the space of the motion. False = no previous frame yet.
    static bool camera_constants(const CameraDataMVCorrection& camera, bool has_other, uint32_t other_width, uint32_t other_height,
        const float (&other_jitter)[2], Constants& constants)
    {
        const glm::dmat4 view_to_clip{camera.srcViewToClipMatrix};
        const glm::dmat4 prev_view_to_clip{camera.srcViewToClipMatrixPrev};
        const glm::dmat4 prev_view_to_world{camera.srcViewToWorldMatrixPrev};
        const glm::dmat4 world_to_prev_view = glm::inverse(prev_view_to_world);
        const glm::mat4 clip_to_prev_view{world_to_prev_view * glm::dmat4{camera.srcViewToWorldMatrix} * glm::inverse(view_to_clip)};
        const glm::mat4 prev_clip_to_view{glm::inverse(prev_view_to_clip)};
        if (!finite(clip_to_prev_view) || !finite(prev_clip_to_view)) {
            return false;
        }

        if (has_other) {
            const glm::mat4 to_other{glm::dmat4{camera.destViewToClipMatrix} * glm::inverse(glm::dmat4{camera.destViewToWorldMatrix}) *
                                     prev_view_to_world};
            const glm::mat4 from_other{world_to_prev_view * glm::dmat4{camera.destViewToWorldMatrixPrev} *
                                       glm::inverse(glm::dmat4{camera.destViewToClipMatrixPrev})};
            const glm::mat4 from_other_now{glm::inverse(glm::dmat4{to_other})};
            if (finite(to_other) && finite(from_other) && finite(from_other_now)) {
                constants.prev_view_to_other = glm::transpose(to_other);
                constants.other_to_prev_view = glm::transpose(from_other);
                constants.other_now_to_prev_view = glm::transpose(from_other_now);
                constants.other_size[0] = (float)other_width;
                constants.other_size[1] = (float)other_height;
                constants.other_jitter[0] = other_jitter[0];
                constants.other_jitter[1] = other_jitter[1];
            }
        }

        constants.clip_to_prev_view = glm::transpose(clip_to_prev_view);
        constants.prev_view_to_clip = glm::transpose(camera.srcViewToClipMatrixPrev);
        constants.prev_clip_to_view = glm::transpose(prev_clip_to_view);
        constants.near_plane = camera.srcViewToClipMatrix[3][2];
        return constants.near_plane > 0.0f;
    }

    // How near things in the other eye's previous frame moved since, for the gap fill. Tiles of TILE rendered pixels.
    struct HistoryMotion {
        const TextureDesc* moved{};
        const TextureDesc* turn{};
        glm::mat4 history_to_space{};       // clip space of that frame -> the space of the motion
        glm::dmat4 space_to_world{};
        float size[2]{};                    // rendered size and jitter of that frame
        float jitter[2]{};
    };

    // The plugin's correction rewrites the velocity texture, so this has to be called before it.
    const TextureDesc* keep_velocity(D3D12RendererAPI* renderer, ID3D12GraphicsCommandList* cmd_list, uint32_t eye, TextureDesc& source) {
        if (m_failed || renderer == nullptr || cmd_list == nullptr || eye > 1 || source.pTexture == nullptr) {
            return nullptr;
        }

        const auto desc = source.pTexture->GetDesc();
        auto& copy = m_velocity[eye];
        if (desc.Format != DXGI_FORMAT_R16G16B16A16_UNORM ||
            !ensure_texture(renderer, copy, m_retired_velocity[eye], (uint32_t)desc.Width, desc.Height, desc.Format))
        {
            return nullptr;
        }

        renderer->Copy(cmd_list, copy, source);
        return &copy;
    }

    const TextureDesc& velocity(uint32_t eye) const { return m_velocity[eye & 1]; }

    bool evaluate(D3D12RendererAPI* renderer, ID3D12GraphicsCommandList* cmd_list, const Input& in) {
        if (m_failed || renderer == nullptr || cmd_list == nullptr || in.depth == nullptr || in.velocity == nullptr ||
            in.motion_vectors == nullptr || in.depth->pTexture == nullptr || in.velocity->pTexture == nullptr ||
            in.motion_vectors->pTexture == nullptr || in.motion_scale[0] == 0.0f || in.motion_scale[1] == 0.0f)
        {
            return false;
        }

        const auto depth_desc = in.depth->pTexture->GetDesc();
        const auto velocity_desc = in.velocity->pTexture->GetDesc();
        const auto mv_desc = in.motion_vectors->pTexture->GetDesc();
        const bool with_stencil = depth_desc.Format == DXGI_FORMAT_R32G8X24_TYPELESS || depth_desc.Format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
        const bool without_stencil = depth_desc.Format == DXGI_FORMAT_R32_TYPELESS || depth_desc.Format == DXGI_FORMAT_D32_FLOAT ||
                                     depth_desc.Format == DXGI_FORMAT_R32_FLOAT;
        if ((!with_stencil && !without_stencil) || depth_desc.SampleDesc.Count != 1 || velocity_desc.SampleDesc.Count != 1 ||
            velocity_desc.Width != depth_desc.Width || velocity_desc.Height != depth_desc.Height ||
            mv_desc.Format != DXGI_FORMAT_R16G16_FLOAT || (mv_desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) == 0)
        {
            return false;
        }

        auto width = in.render_width;
        auto height = in.render_height;
        if (width == 0 || height == 0 || width > depth_desc.Width || height > depth_desc.Height) {
            width = (uint32_t)depth_desc.Width;
            height = depth_desc.Height;
        }

        Constants constants{};

        const auto same_kind = [](const TextureDesc* a, const TextureDesc* b) {
            if (a == nullptr || a->pTexture == nullptr) {
                return false;
            }
            const auto x = a->pTexture->GetDesc();
            const auto y = b->pTexture->GetDesc();
            return x.Width == y.Width && x.Height == y.Height && x.Format == y.Format;
        };
        const bool has_other = same_kind(in.other_depth, in.depth) && same_kind(in.other_velocity, in.velocity) && in.other_render_width != 0 &&
                               in.other_render_height != 0 && in.other_render_width <= depth_desc.Width && in.other_render_height <= depth_desc.Height;
        if (!camera_constants(in.camera, has_other, in.other_render_width, in.other_render_height, in.other_jitter, constants)) {
            return false;
        }

        // The motion vectors may be at the input size: the rendered part of the texture.
        const bool raw = mv_desc.Width == depth_desc.Width && mv_desc.Height == depth_desc.Height;
        if (raw && (width != depth_desc.Width || height != depth_desc.Height)) {
            constants.mv_size[0] = (float)width;
            constants.mv_size[1] = (float)height;
        } else {
            constants.mv_size[0] = (float)mv_desc.Width;
            constants.mv_size[1] = (float)mv_desc.Height;
        }
        constants.in_size[0] = (float)width;
        constants.in_size[1] = (float)height;
        constants.jitter[0] = in.jitter[0];
        constants.jitter[1] = in.jitter[1];
        constants.mv_to_uv[0] = in.motion_scale[0] / constants.mv_size[0];
        constants.mv_to_uv[1] = in.motion_scale[1] / constants.mv_size[1];

        if (m_fix_pso == nullptr && !setup(renderer->GetDevice())) {
            m_failed = true;
            return false;
        }

        // Which frame the tiles belong to: counts up each time the eye changes.
        if (in.eye > 1) {
            return false;
        }
        auto& frame = m_frames[in.eye];
        if (in.eye != m_last_eye) {
            ++m_serial;
            m_last_eye = in.eye;
        }
        frame.serial = 0;

        const auto tiles_x = (width + TILE - 1) / TILE;
        const auto tiles_y = (height + TILE - 1) / TILE;
        for (size_t i = 0; i < frame.tiles.size(); ++i) {
            if (!ensure_texture(renderer, frame.tiles[i], frame.retired[i], tiles_x, tiles_y, DXGI_FORMAT_R16G16B16A16_FLOAT)) {
                return false;
            }
        }

        const auto depth_format = with_stencil ? DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS : DXGI_FORMAT_R32_FLOAT;
        const std::array<std::pair<ID3D12Resource*, DXGI_FORMAT>, 4> inputs{{
            {in.depth->pTexture, depth_format},
            {in.velocity->pTexture, DXGI_FORMAT_R16G16B16A16_UNORM},
            {has_other ? in.other_depth->pTexture : nullptr, depth_format},
            {has_other ? in.other_velocity->pTexture : nullptr, DXGI_FORMAT_R16G16B16A16_UNORM},
        }};
        auto& t = frame.tiles;
        const bool early = in.early.moving != nullptr && in.early.tiles_x == tiles_x && in.early.tiles_y == tiles_y;
        if (early) {
            copy_tiles(cmd_list, in.early, {&t[LAST], &t[BEFORE], &t[STILL]}, {&t[SPREAD_BEFORE], &t[STILL_MOTION], &t[SPREAD_TURN], &t[STILL_TURN]});
        }
        begin(cmd_list);
        if (!early) {
            run(renderer, cmd_list, m_tiles_pso.Get(), constants, inputs, {}, nullptr, {&t[LAST], &t[BEFORE], &t[STILL]}, tiles_x, tiles_y);
            run(renderer, cmd_list, m_spread_pso.Get(), constants, inputs, {&t[LAST], &t[BEFORE], &t[STILL]}, nullptr,
                {&t[SPREAD_BEFORE], &t[STILL_MOTION], &t[SPREAD_TURN], &t[STILL_TURN]}, tiles_x, tiles_y);
        }
        run(renderer, cmd_list, m_fix_pso.Get(), constants, inputs,
            {&t[LAST], &t[BEFORE], &t[STILL], &t[SPREAD_BEFORE], &t[SPREAD_TURN], &t[STILL_MOTION], &t[STILL_TURN]}, in.motion_vectors, {},
            (uint32_t)constants.mv_size[0], (uint32_t)constants.mv_size[1]);

        frame.constants = constants;
        frame.space_to_world = glm::dmat4{in.camera.srcViewToWorldMatrixPrev};
        frame.serial = m_serial;

        if (!m_logged) {
            m_logged = true;
            spdlog::info("[AFW] Object motion fix active: input {}x{} of {}x{}, motion vectors {}x{}", width, height,
                (uint32_t)depth_desc.Width, depth_desc.Height, (uint32_t)mv_desc.Width, mv_desc.Height);
        }

        return true;
    }

    // eye = the one rendered in this frame, camera = the other one as it was rendered in the frame before.
    bool find_history_motion(D3D12RendererAPI* renderer, ID3D12GraphicsCommandList* cmd_list, uint32_t eye, const glm::mat4& history_view_to_world,
        const glm::mat4& history_view_to_clip, HistoryMotion& out)
    {
        if (m_failed || m_history_pso == nullptr || renderer == nullptr || cmd_list == nullptr || eye > 1) {
            return false;
        }

        const auto& now = m_frames[eye];
        const auto& before = m_frames[1 - eye];
        if (now.serial == 0 || before.serial + 1 != now.serial || now.constants.other_size[0] == 0.0f) {
            return false;
        }

        const glm::dmat4 world_to_space = glm::inverse(now.space_to_world);
        const glm::mat4 history_to_space{world_to_space * glm::dmat4{history_view_to_world} * glm::inverse(glm::dmat4{history_view_to_clip})};
        const glm::mat4 space_to_clip{glm::inverse(glm::dmat4{glm::transpose(now.constants.clip_to_prev_view)})};
        for (int i = 0; i < 16; ++i) {
            if (!std::isfinite(glm::value_ptr(history_to_space)[i]) || !std::isfinite(glm::value_ptr(space_to_clip)[i])) {
                return false;
            }
        }

        const auto tiles_x = ((uint32_t)now.constants.other_size[0] + TILE - 1) / TILE;
        const auto tiles_y = ((uint32_t)now.constants.other_size[1] + TILE - 1) / TILE;
        for (size_t i = 0; i < m_history.size(); ++i) {
            if (!ensure_texture(renderer, m_history[i], m_retired_history[i], tiles_x, tiles_y, DXGI_FORMAT_R16G16B16A16_FLOAT)) {
                return false;
            }
        }

        auto constants = now.constants;
        constants.history_to_prev_view = glm::transpose(history_to_space);
        constants.prev_view_to_clip_now = glm::transpose(space_to_clip);
        constants.history_turn = glm::transpose(glm::mat4{world_to_space * before.space_to_world});
        begin(cmd_list);
        run(renderer, cmd_list, m_history_pso.Get(), constants, {}, {&now.tiles[LAST], nullptr, nullptr, nullptr, nullptr, &before.tiles[STILL_MOTION], nullptr,
            &before.tiles[LAST], &before.tiles[STILL]}, nullptr, {&m_history[0], &m_history[1]}, tiles_x, tiles_y);

        out.moved = &m_history[0];
        out.turn = &m_history[1];
        out.history_to_space = history_to_space;
        out.space_to_world = now.space_to_world;
        for (int i = 0; i < 2; ++i) {
            out.size[i] = now.constants.other_size[i];
            out.jitter[i] = now.constants.other_jitter[i];
        }
        return true;
    }

    static constexpr uint32_t TILE = 8; // as in the shader

private:
    static bool finite(const glm::mat4& m) {
        for (int i = 0; i < 16; ++i) {
            if (!std::isfinite(glm::value_ptr(m)[i])) {
                return false;
            }
        }
        return true;
    }

    static void copy_tiles(ID3D12GraphicsCommandList* cmd_list, const EarlyTiles& early, const std::array<const TextureDesc*, 3>& moving,
        const std::array<const TextureDesc*, 4>& spread)
    {
        std::array<D3D12_RESOURCE_BARRIER, 7> barriers{};
        uint32_t num = 0;
        const auto add = [&](const TextureDesc* texture) {
            auto& barrier = barriers[num++];
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barrier.Transition = {texture->pTexture, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, texture->initialState, D3D12_RESOURCE_STATE_COPY_DEST};
        };
        for (const auto* texture : moving) {
            add(texture);
        }
        for (const auto* texture : spread) {
            add(texture);
        }
        cmd_list->ResourceBarrier(num, barriers.data());

        const auto copy = [&](ID3D12Resource* from, size_t layer, const TextureDesc* to) {
            D3D12_TEXTURE_COPY_LOCATION source{from, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
            source.PlacedFootprint.Offset = (UINT64)layer * early.tiles_y * early.pitch;
            source.PlacedFootprint.Footprint = {DXGI_FORMAT_R16G16B16A16_FLOAT, early.tiles_x, early.tiles_y, 1, early.pitch};
            D3D12_TEXTURE_COPY_LOCATION target{to->pTexture, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
            target.SubresourceIndex = 0;
            cmd_list->CopyTextureRegion(&target, 0, 0, 0, &source, nullptr);
        };
        for (size_t i = 0; i < moving.size(); ++i) {
            copy(early.moving, i, moving[i]);
        }
        for (size_t i = 0; i < spread.size(); ++i) {
            copy(early.spread, i, spread[i]);
        }

        for (auto& barrier : barriers) {
            std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
        }
        cmd_list->ResourceBarrier(num, barriers.data());
    }

    void begin(ID3D12GraphicsCommandList* cmd_list) {
        ID3D12DescriptorHeap* heaps[] = {m_heap.Get()};
        cmd_list->SetDescriptorHeaps(1, heaps);
        cmd_list->SetComputeRootSignature(m_root_signature.Get());
    }

    void run(D3D12RendererAPI* renderer, ID3D12GraphicsCommandList* cmd_list, ID3D12PipelineState* pso, const Constants& constants,
        const std::array<std::pair<ID3D12Resource*, DXGI_FORMAT>, 4>& inputs, const std::array<const TextureDesc*, 9>& tiles,
        const TextureDesc* motion_vectors, const std::array<const TextureDesc*, 4>& outputs, uint32_t width, uint32_t height)
    {
        const auto device = renderer->GetDevice();
        const auto slot = m_next_slot;
        m_next_slot = (m_next_slot + 1) % NUM_SLOTS;

        auto cpu = m_heap->GetCPUDescriptorHandleForHeapStart();
        auto gpu = m_heap->GetGPUDescriptorHandleForHeapStart();
        cpu.ptr += (SIZE_T)slot * NUM_DESCRIPTORS * m_descriptor_size;
        gpu.ptr += (UINT64)slot * NUM_DESCRIPTORS * m_descriptor_size;

        const auto add_srv = [&](ID3D12Resource* resource, DXGI_FORMAT format) {
            D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
            desc.Format = resource != nullptr ? format : DXGI_FORMAT_R16G16B16A16_FLOAT;
            desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            desc.Texture2D.MipLevels = 1;
            device->CreateShaderResourceView(resource, &desc, cpu);
            cpu.ptr += m_descriptor_size;
        };
        const auto add_uav = [&](const TextureDesc* texture, DXGI_FORMAT format) {
            D3D12_UNORDERED_ACCESS_VIEW_DESC desc{};
            desc.Format = format;
            desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            device->CreateUnorderedAccessView(texture != nullptr ? texture->pTexture : nullptr, nullptr, &desc, cpu);
            cpu.ptr += m_descriptor_size;
        };

        for (const auto& [resource, format] : inputs) {
            add_srv(resource, format);
        }
        for (const auto* tile : tiles) {
            add_srv(tile != nullptr ? tile->pTexture : nullptr, DXGI_FORMAT_R16G16B16A16_FLOAT);
        }
        add_uav(motion_vectors, DXGI_FORMAT_R16G16_FLOAT);
        for (const auto* output : outputs) {
            add_uav(output, DXGI_FORMAT_R16G16B16A16_FLOAT);
        }

        std::array<D3D12_RESOURCE_BARRIER, 5> barriers{};
        uint32_t num_barriers = 0;
        const auto transition = [&](const TextureDesc* output) {
            if (output == nullptr || output->initialState == D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
                return;
            }
            auto& barrier = barriers[num_barriers++];
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barrier.Transition.pResource = output->pTexture;
            barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            barrier.Transition.StateBefore = output->initialState;
            barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        };
        transition(motion_vectors);
        for (const auto* output : outputs) {
            transition(output);
        }
        if (num_barriers != 0) {
            cmd_list->ResourceBarrier(num_barriers, barriers.data());
        }

        std::memcpy(m_constants_data + (size_t)slot * CONSTANTS_SIZE, &constants, sizeof(constants));
        cmd_list->SetPipelineState(pso);
        cmd_list->SetComputeRootDescriptorTable(0, gpu);
        cmd_list->SetComputeRootConstantBufferView(1, m_constants->GetGPUVirtualAddress() + (UINT64)slot * CONSTANTS_SIZE);
        cmd_list->Dispatch((width + 7) / 8, (height + 7) / 8, 1);

        for (uint32_t i = 0; i < num_barriers; ++i) {
            std::swap(barriers[i].Transition.StateBefore, barriers[i].Transition.StateAfter);
        }
        if (num_barriers != 0) {
            cmd_list->ResourceBarrier(num_barriers, barriers.data());
        }
    }

    static constexpr uint32_t CONSTANTS_SIZE = 768;
    static constexpr uint32_t NUM_SRVS = 13;
    static constexpr uint32_t NUM_DESCRIPTORS = NUM_SRVS + 5;
    static constexpr uint32_t NUM_SLOTS = 64; // four per frame, more than the frames that can be in flight
    static_assert(sizeof(Constants) <= CONSTANTS_SIZE);
    enum TileTexture { LAST, BEFORE, STILL, SPREAD_BEFORE, SPREAD_TURN, STILL_MOTION, STILL_TURN, NUM_TILE_TEXTURES };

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

    bool setup(ID3D12Device* device);

    d3d12::ComPtr<ID3D12RootSignature> m_root_signature{};
    d3d12::ComPtr<ID3D12PipelineState> m_tiles_pso{};
    d3d12::ComPtr<ID3D12PipelineState> m_spread_pso{};
    d3d12::ComPtr<ID3D12PipelineState> m_fix_pso{};
    d3d12::ComPtr<ID3D12PipelineState> m_history_pso{};
    d3d12::ComPtr<ID3D12DescriptorHeap> m_heap{};
    d3d12::ComPtr<ID3D12Resource> m_constants{};
    uint8_t* m_constants_data{};
    uint32_t m_descriptor_size{};
    uint32_t m_next_slot{};
    TextureDesc m_velocity[2]{};

    struct Frame {
        std::array<TextureDesc, NUM_TILE_TEXTURES> tiles{};
        std::array<d3d12::ComPtr<ID3D12Resource>, NUM_TILE_TEXTURES> retired{};
        Constants constants{};
        glm::dmat4 space_to_world{};
        uint64_t serial{}; // 0 = nothing in it
    };
    Frame m_frames[2]{};
    uint64_t m_serial{1};
    uint32_t m_last_eye{2};
    std::array<TextureDesc, 2> m_history{};
    std::array<d3d12::ComPtr<ID3D12Resource>, 2> m_retired_history{};
    d3d12::ComPtr<ID3D12Resource> m_retired_velocity[2]{};
    bool m_failed{};
    bool m_logged{};
};
}
