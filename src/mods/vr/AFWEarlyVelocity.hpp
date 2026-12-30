#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <chrono>
#include <cstring>
#include <mutex>
#include <optional>
#include <string>

#include <d3d12.h>
#include <spdlog/spdlog.h>

#include "AFWObjectMotion.hpp"
#include "d3d12/ComPtr.hpp"
#include "d3d12/ComputeState.hpp"

// Completes the game's velocity of hands and weapons as soon as it is rendered, before Lumen looks its history up with it
// (shaders/afw_early_velocity.hlsl). Driven by the resource barriers of the game: these say when the velocity and the depth
// are finished. Everything goes into the game's own command lists, at exactly those places: the lists are recorded by
// several threads at once and used again within the frame, so what is recorded later need not come later on the GPU, and
// not even be in the same part of the frame.
namespace vrmod {
class AFWEarlyVelocity {
public:
    struct Input {
        uint32_t eye{};
        uint32_t render_width{}; // rendered part of the textures
        uint32_t render_height{};
        uint32_t other_render_width{}; // the same of the frame before, the other eye's
        uint32_t other_render_height{};
        float other_jitter[2]{};
        CameraDataMVCorrection camera{};
    };

    static bool is_depth(const D3D12_RESOURCE_DESC& desc) {
        return (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0 && desc.SampleDesc.Count == 1 &&
               (desc.Format == DXGI_FORMAT_R32G8X24_TYPELESS || desc.Format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT ||
                   desc.Format == DXGI_FORMAT_R32_TYPELESS || desc.Format == DXGI_FORMAT_D32_FLOAT);
    }

    // The game has moved a depth texture of the render size. The scene's is copied where it is finished: then the copy is
    // right wherever the velocity's list comes, and nothing has to be known about its state there. Only the first time in a
    // frame: the same texture is used for other things after that. The number of a texture is the order in which they are
    // finished, the scene's is normally the first. The order in which they are begun says nothing: in Outer Worlds 2 the
    // copy for the upscaler can be begun before and is finished long after the velocity.
    void on_depth(ID3D12Device* device, ID3D12GraphicsCommandList* cmd_list, const D3D12_RESOURCE_BARRIER& barrier, uint32_t eye, int frame) {
        const auto& t = barrier.Transition;
        if ((t.Subresource != D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES && t.Subresource != 0) || // stencil
            ((t.StateBefore | t.StateAfter) & D3D12_RESOURCE_STATE_DEPTH_WRITE) == 0) // last frame's, only read, or a copy
        {
            std::scoped_lock _{m_mutex};
            if (!m_logged_unseen && t.pResource == m_upscaler_depth) {
                m_upscaler_depth_moves = fmt::format("{:x}->{:x} in frame {}", (uint32_t)t.StateBefore, (uint32_t)t.StateAfter, frame);
            }
            return;
        }

        std::scoped_lock _{m_mutex};
        auto entry = std::find_if(m_depths.begin(), m_depths.end(), [&](const Depth& d) { return d.resource == t.pResource; });
        if (entry == m_depths.end()) {
            entry = std::min_element(m_depths.begin(), m_depths.end(), [](const Depth& a, const Depth& b) { return a.touched < b.touched; });
            *entry = {};
            entry->resource = t.pResource;
        }
        entry->touched = ++m_touch;
        if (entry->frame != frame) {
            if (m_depth_frame != frame) {
                m_depth_frame = frame;
                m_num_depths = 0;
            }
            entry->frame = frame;
            entry->order = NOT_FINISHED;
            entry->finished = 0;
        }

        if ((t.StateAfter & D3D12_RESOURCE_STATE_DEPTH_WRITE) != 0 || barrier.Flags == D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY) {
            return;
        }
        if (entry->finished != 0) {
            return;
        }
        entry->finished = m_touch;
        entry->order = m_num_depths++;
        if (m_failed || entry->order != m_depth_order || eye > 1 || device == nullptr || cmd_list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) {
            return;
        }

        const auto desc = t.pResource->GetDesc();
        if (desc.DepthOrArraySize != 1 || desc.MipLevels != 1) {
            return;
        }
        if (!ensure_buffers(device, (uint32_t)desc.Width, desc.Height)) {
            m_failed = true;
            spdlog::error("[AFW] Early velocity: no memory");
            return;
        }

        // Subresource 0 is the depth without the stencil, which may be in another state.
        auto& to = m_eyes[eye];
        transition(cmd_list, t.pResource, t.StateAfter, D3D12_RESOURCE_STATE_COPY_SOURCE, 0);
        transition(cmd_list, to.depth.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        D3D12_TEXTURE_COPY_LOCATION target{to.depth.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        target.PlacedFootprint.Footprint = {DXGI_FORMAT_R32_TYPELESS, m_width, m_height, 1, m_depth_pitch};
        D3D12_TEXTURE_COPY_LOCATION source{t.pResource, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        source.SubresourceIndex = 0;
        cmd_list->CopyTextureRegion(&target, 0, 0, 0, &source, nullptr);
        transition(cmd_list, to.depth.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        transition(cmd_list, t.pResource, D3D12_RESOURCE_STATE_COPY_SOURCE, t.StateAfter, 0);
        to.depth_frame = frame;
        to.depth_resource = t.pResource;
    }

    // It goes from one reader to the next. True = it can have our values in it, the game's own must not be read from it.
    bool on_velocity_read(ID3D12GraphicsCommandList* cmd_list, const D3D12_RESOURCE_BARRIER& barrier, int frame) {
        std::scoped_lock _{m_mutex};
        if (m_velocity != barrier.Transition.pResource) {
            return false;
        }
        trace(cmd_list, "read", barrier);
        m_velocity_state = barrier.Transition.StateAfter;
        if (barrier.Flags == D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY) {
            m_pending = false;
        }
        return m_fixed_frame == frame; // or given back, that is copied there
    }

    bool is_velocity(ID3D12Resource* resource, int frame) {
        std::scoped_lock _{m_mutex};
        return m_velocity == resource && m_wanted_frame == frame;
    }

    // Velocity finished: from now on the game reads it. This can come again later in a frame, with what is transparent in it
    // too. The first time is the one before Lumen.
    void on_velocity(ID3D12GraphicsCommandList* cmd_list, const D3D12_RESOURCE_BARRIER& barrier, int frame) {
        std::scoped_lock _{m_mutex};
        if (m_failed || barrier.Flags == D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY || cmd_list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) {
            return;
        }
        if (m_wanted_frame != frame) {
            count_frame(frame);
        }
        trace(cmd_list, "finished", barrier);
        if (m_fixed_frame == frame || m_upscaled_frame == frame) {
            return;
        }
        m_wanted_frame = frame;
        m_pending = true;
        m_velocity = barrier.Transition.pResource;
        m_velocity_state = barrier.Transition.StateAfter;
        m_velocity_list = cmd_list;
    }

    // It goes on to render into the velocity. Nothing can be done here: when several threads record, the first of these seen
    // need not be the first on the GPU (Stalker 2).
    void on_velocity_written(ID3D12GraphicsCommandList* cmd_list, const D3D12_RESOURCE_BARRIER& barrier, int frame) {
        std::scoped_lock _{m_mutex};
        if (barrier.Transition.pResource != m_velocity) {
            return;
        }
        trace(cmd_list, "rendered", barrier);
        m_pending = false;
    }

    // It has rendered into the velocity again and is done with that: give it back its own, the later passes and DLSS build on
    // that. Each time, whatever was recorded before: only what still has our value is changed, and what was rendered since
    // stays. So it comes out the same in any order. Before anything reads or copies it, but after the barriers.
    void put_back(ID3D12GraphicsCommandList* cmd_list, const D3D12_RESOURCE_BARRIER& barrier, int frame) {
        std::scoped_lock _{m_mutex};
        if (m_failed || m_fixed_frame != frame || barrier.Transition.pResource != m_velocity || barrier.Flags == D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY ||
            cmd_list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT)
        {
            return;
        }

        constexpr auto COMMON = D3D12_RESOURCE_STATE_COMMON;
        constexpr auto READ = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        constexpr auto WRITE = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        constexpr auto SOURCE = D3D12_RESOURCE_STATE_COPY_SOURCE;
        constexpr auto TARGET = D3D12_RESOURCE_STATE_COPY_DEST;
        const auto state_now = barrier.Transition.StateAfter;
        auto* original = m_eyes[m_fixed_eye].velocity.Get();

        auto& state = ComputeState::get();
        if (state.begin(cmd_list)) {
            transition(cmd_list, m_velocity, state_now, SOURCE);
            transition(cmd_list, m_current.Get(), COMMON, TARGET);
            copy_velocity(cmd_list, m_current.Get(), true);
            transition(cmd_list, m_velocity, SOURCE, TARGET);
            transition(cmd_list, m_current.Get(), TARGET, WRITE);
            transition(cmd_list, original, COMMON, READ);
            transition(cmd_list, m_result.Get(), COMMON, READ);

            cmd_list->SetComputeRootSignature(m_root_signature.Get());
            cmd_list->SetPipelineState(m_put_back_pso.Get());
            cmd_list->SetComputeRootConstantBufferView(0, m_constants->GetGPUVirtualAddress() + (UINT64)m_fixed_slot * CONSTANTS_SIZE);
            cmd_list->SetComputeRootShaderResourceView(2, original->GetGPUVirtualAddress());
            cmd_list->SetComputeRootShaderResourceView(4, m_result->GetGPUVirtualAddress());
            cmd_list->SetComputeRootUnorderedAccessView(7, m_current->GetGPUVirtualAddress());
            cmd_list->Dispatch((m_width + 7) / 8, (m_height + 7) / 8, 1);

            transition(cmd_list, m_current.Get(), WRITE, SOURCE);
            copy_velocity(cmd_list, m_current.Get(), false);
            transition(cmd_list, m_current.Get(), SOURCE, COMMON);
            transition(cmd_list, original, READ, COMMON);
            transition(cmd_list, m_result.Get(), READ, COMMON);
            transition(cmd_list, m_velocity, TARGET, state_now);
            state.end(cmd_list);
        } else {
            // Without what was rendered since, but never with ours in it: DLSS and the warp would correct that once more.
            ++m_num_plain_put_backs;
            transition(cmd_list, m_velocity, state_now, TARGET);
            transition(cmd_list, original, COMMON, SOURCE);
            copy_velocity(cmd_list, original, false);
            transition(cmd_list, original, SOURCE, COMMON);
            transition(cmd_list, m_velocity, TARGET, state_now);
        }

        if (m_tracing) {
            m_trace += " | put back";
        }
        ++m_num_put_backs;
        m_changed_later = true;
        if (!m_logged_restore) {
            m_logged_restore = true;
            spdlog::info("[AFW] Early velocity: the game renders into it again later in the frame, given back after that");
        }
    }

    // After the group of barriers with the finished velocity. Now or not at all, see above.
    template <typename GetInput>
    bool run(ID3D12Device* device, ID3D12GraphicsCommandList* cmd_list, int frame, GetInput&& get_input) {
        if (!m_pending.load(std::memory_order_relaxed)) {
            return false;
        }

        std::scoped_lock _{m_mutex};
        if (!m_pending || m_failed || m_velocity_list != cmd_list) {
            return false;
        }
        if (m_wanted_frame != frame) {
            m_pending = false;
            return false;
        }

        m_pending = false;
        const std::optional<Input> in = get_input();
        if (!in || in->eye > 1) {
            m_problem = NO_CAMERA;
            return false;
        }
        if (m_eyes[in->eye].depth_frame != frame) {
            m_problem = NO_DEPTH;
            return false;
        }

        auto& state = ComputeState::get();
        if (!state.begin(cmd_list)) {
            m_problem = UNKNOWN_STATE;
            return false;
        }
        const bool done = evaluate(device, cmd_list, *in, frame);
        state.end(cmd_list);
        if (!done) {
            m_problem = REFUSED;
            return false;
        }

        if (m_tracing) {
            m_trace += fmt::format(" FIXED(depth {} of {})", m_depth_order, m_num_depths);
        }
        ++m_num_fixes;
        m_problem = NONE;
        m_fixed_eye = in->eye;
        m_fixed_frame = frame;
        m_fixed_depth = m_eyes[in->eye].depth_resource;
        m_fixed_touch = m_touch;
        m_changed_later = false;
        return true;
    }

    // Right after run or on_velocity_read.
    ID3D12Resource* velocity() const { return m_velocity; }
    D3D12_RESOURCE_STATES velocity_state() const { return m_velocity_state; }

    // At the upscaler, which names the scene's depth: was it the one used here?
    void check_depth(ID3D12Resource* scene_depth, int frame) {
        std::scoped_lock _{m_mutex};
        m_upscaled_frame = frame;
        if (!m_failed && m_wanted_frame == frame && m_fixed_frame != frame && m_problem == NO_DEPTH && m_depth_order != 0) {
            m_depth_order = 0; // the number learned is not there any more, for example after a load: start again
        }
        if (m_failed || m_fixed_frame != frame || m_checked_frame == frame) {
            return;
        }
        m_checked_frame = frame;
        if (m_tracing) {
            m_trace += fmt::format(" | upscaler +{:.1f} ms +{} compute +{} rays, {} depth", elapsed_ms(), ComputeState::get().work() - m_trace_work,
                ComputeState::get().ray_work() - m_trace_rays, scene_depth == m_fixed_depth ? "same" : "another");
        }
        if (scene_depth == m_fixed_depth) {
            m_wrong_depths = 0;
            return;
        }

        const auto right = std::find_if(m_depths.begin(), m_depths.end(), [&](const Depth& d) { return d.resource == scene_depth && d.frame == frame; });
        if (right != m_depths.end() && (right->finished == 0 || right->finished > m_fixed_touch)) {
            // It did not exist yet: a copy of the scene's depth that the game makes later, as in Outer Worlds 2.
            m_wrong_depths = 0;
            if (!m_logged_copy) {
                m_logged_copy = true;
                spdlog::info("[AFW] Early velocity: the upscaler gets a depth finished later than the velocity, still using number {} of {}",
                    m_depth_order, m_num_depths);
            }
            return;
        }
        if (right == m_depths.end()) {
            // Not rendered as a depth in this frame, so a copy made in another way, as in Stalker 2. That says nothing about
            // the one used here: only a depth that was there before the velocity can show that it was the wrong one.
            m_wrong_depths = 0;
            if (m_upscaler_depth == nullptr) {
                m_upscaler_depth = scene_depth; // see how it is moved in the next frames
                m_unseen_frame = frame;
            } else if (!m_logged_unseen && (uint32_t)(frame - m_unseen_frame) > 10) {
                m_logged_unseen = true;
                const auto desc = scene_depth->GetDesc();
                spdlog::info("[AFW] Early velocity: the upscaler gets a depth not rendered in the frame ({}x{}, format {}, flags {:x}, moved {}), "
                             "still using number {} of {}",
                    desc.Width, desc.Height, (uint32_t)desc.Format, (uint32_t)desc.Flags,
                    m_upscaler_depth_moves.empty() ? "never" : m_upscaler_depth_moves, m_depth_order, m_num_depths);
            }
            return;
        }
        ++m_total_wrong_depths;
        if (right->order != m_depth_order) {
            spdlog::info("[AFW] Early velocity: the scene's depth is number {} of {} in a frame, not {}", right->order, m_num_depths, m_depth_order);
            m_depth_order = right->order;
        }
        if (++m_wrong_depths == 100) {
            m_failed = true;
            m_pending = false;
            spdlog::warn("[AFW] Early velocity: the upscaler has another depth texture, switched off");
        }
    }

    AFWObjectMotion::EarlyTiles tiles(uint32_t eye, int frame) {
        std::scoped_lock _{m_mutex};
        if (m_fixed_frame != frame || m_fixed_eye != eye || m_changed_later || m_moving_tiles == nullptr) {
            return {};
        }
        return {m_moving_tiles.Get(), m_spread_tiles.Get(), m_tiles_x, m_tiles_y, m_tile_pitch};
    }

private:
    static constexpr uint32_t NOT_FINISHED = ~0u;

    enum Problem { NONE, NO_DEPTH, NO_CAMERA, UNKNOWN_STATE, REFUSED, NUM_PROBLEMS };

    struct Depth {
        ID3D12Resource* resource{}; // not held: only used in a frame in which the game moved it
        int frame{-1};
        uint32_t order{};
        uint64_t finished{}; // when it was first rendered in this frame, as touched
        uint64_t touched{};
    };

    struct Eye {
        d3d12::ComPtr<ID3D12Resource> depth{};
        d3d12::ComPtr<ID3D12Resource> velocity{}; // as the game made it
        int frame{-1000};
        int depth_frame{-1000};
        ID3D12Resource* depth_resource{}; // only compared
    };

    struct Constants {
        AFWObjectMotion::Constants motion{};
        uint32_t texture_size[2]{};
        uint32_t depth_pitch{};
        uint32_t velocity_pitch{};
        uint32_t tile_count[2]{};
        uint32_t tile_pitch{};
        uint32_t padding{};
    };

    static constexpr uint32_t CONSTANTS_SIZE = 768;
    static constexpr uint32_t NUM_SLOTS = 64; // a few per frame, more than can be in flight
    static_assert(sizeof(Constants) <= CONSTANTS_SIZE);
    static_assert(sizeof(AFWObjectMotion::Constants) % 16 == 0);

    static uint32_t row_pitch(uint32_t bytes) { return (bytes + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1) & ~(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1u); }

    static void transition(ID3D12GraphicsCommandList* cmd_list, ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after,
        UINT subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES)
    {
        if (before == after) {
            return;
        }
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition = {resource, subresource, before, after};
        cmd_list->ResourceBarrier(1, &barrier);
    }

    void copy_velocity(ID3D12GraphicsCommandList* cmd_list, ID3D12Resource* buffer, bool to_buffer) {
        D3D12_TEXTURE_COPY_LOCATION in_buffer{buffer, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        in_buffer.PlacedFootprint.Footprint = {DXGI_FORMAT_R16G16B16A16_UNORM, m_width, m_height, 1, m_velocity_pitch};
        D3D12_TEXTURE_COPY_LOCATION texture{m_velocity, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        texture.SubresourceIndex = 0;
        cmd_list->CopyTextureRegion(to_buffer ? &in_buffer : &texture, 0, 0, 0, to_buffer ? &texture : &in_buffer, nullptr);
    }

    float elapsed_ms() const { return std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - m_trace_start).count(); }

    // The order of events in a few frames, for the log.
    void trace(ID3D12GraphicsCommandList* cmd_list, const char* what, const D3D12_RESOURCE_BARRIER& barrier) {
        if (!m_tracing || m_trace.size() > 1500) {
            return;
        }
        auto& state = ComputeState::get();
        m_trace += fmt::format(" | {} {:x}->{:x}{} list {:x} thread {} +{:.1f} ms +{} compute +{} rays", what, (uint32_t)barrier.Transition.StateBefore,
            (uint32_t)barrier.Transition.StateAfter, barrier.Flags == D3D12_RESOURCE_BARRIER_FLAG_NONE ? "" : " split", ((uintptr_t)cmd_list >> 4) & 0xFFFF,
            GetCurrentThreadId(), elapsed_ms(), state.work() - m_trace_work, state.ray_work() - m_trace_rays);
    }

    void trace_frame(int frame) {
        if (m_tracing) {
            spdlog::info("[AFW] Early velocity, order in frame {}:{}", m_wanted_frame, m_trace);
        }
        // Again after each load, which starts the count anew.
        if (frame < m_wanted_frame) {
            m_traced = 0;
            m_trace_wait = 0;
        }
        m_tracing = ++m_trace_wait == 200 || m_trace_wait == 201 || (m_trace_wait % 2000 == 0 && m_traced < 8);
        if (m_tracing) {
            ++m_traced;
            m_trace.clear();
            m_trace_start = std::chrono::steady_clock::now();
            m_trace_work = ComputeState::get().work();
            m_trace_rays = ComputeState::get().ray_work();
        }
    }

    void count_frame(int frame) {
        trace_frame(frame);
        if (m_wanted_frame >= 0) {
            ++m_problems[m_fixed_frame == m_wanted_frame ? NONE : (m_problem == NONE ? NO_DEPTH : m_problem)];
            if (++m_num_frames == 300 || m_num_frames % 2000 == 0) {
                spdlog::info("[AFW] Early velocity: fixed in {} of {} frames (no depth {}, no camera {}, unknown state {}, refused {}), "
                             "wrong depth {}, {} times in all, given back {} times, {} of them plainly",
                    m_problems[NONE], m_num_frames, m_problems[NO_DEPTH], m_problems[NO_CAMERA], m_problems[UNKNOWN_STATE],
                    m_problems[REFUSED], m_total_wrong_depths, m_num_fixes, m_num_put_backs, m_num_plain_put_backs);
            }
        }
        m_problem = NO_DEPTH;
    }

    bool evaluate(ID3D12Device* device, ID3D12GraphicsCommandList* cmd_list, const Input& in, int frame) {
        const auto velocity_desc = m_velocity->GetDesc();
        if (device == nullptr || velocity_desc.Width != m_width || velocity_desc.Height != m_height || velocity_desc.SampleDesc.Count != 1 ||
            velocity_desc.DepthOrArraySize != 1 || velocity_desc.MipLevels != 1 || in.render_width == 0 || in.render_height == 0 ||
            in.render_width > m_width || in.render_height > m_height)
        {
            return false;
        }

        if (m_fix_pso == nullptr && !setup(device)) {
            m_failed = true;
            spdlog::error("[AFW] Early velocity: setup failed");
            return false;
        }

        auto& now = m_eyes[in.eye];
        auto& other = m_eyes[1 - in.eye];
        const bool has_other = other.frame == frame - 1 && other.depth_frame == frame - 1 && in.other_render_width != 0 && in.other_render_height != 0 &&
                               in.other_render_width <= m_width && in.other_render_height <= m_height;

        Constants constants{};
        if (!AFWObjectMotion::camera_constants(in.camera, has_other, in.other_render_width, in.other_render_height, in.other_jitter, constants.motion)) {
            return false;
        }
        // This frame's jitter is not known yet. It hardly matters: the velocity itself has none in it.
        constants.motion.in_size[0] = (float)in.render_width;
        constants.motion.in_size[1] = (float)in.render_height;
        constants.texture_size[0] = m_width;
        constants.texture_size[1] = m_height;
        constants.depth_pitch = m_depth_pitch;
        constants.velocity_pitch = m_velocity_pitch;
        m_tiles_x = (in.render_width + AFWObjectMotion::TILE - 1) / AFWObjectMotion::TILE;
        m_tiles_y = (in.render_height + AFWObjectMotion::TILE - 1) / AFWObjectMotion::TILE;
        constants.tile_count[0] = m_tiles_x;
        constants.tile_count[1] = m_tiles_y;
        constants.tile_pitch = m_tile_pitch;

        const auto slot = m_next_slot;
        m_next_slot = (m_next_slot + 1) % NUM_SLOTS;
        m_fixed_slot = slot;
        std::memcpy(m_constants_data + (size_t)slot * CONSTANTS_SIZE, &constants, sizeof(constants));

        constexpr auto COMMON = D3D12_RESOURCE_STATE_COMMON; // buffers come back to it by themselves only at the end of a submission
        constexpr auto READ = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        constexpr auto WRITE = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        constexpr auto SOURCE = D3D12_RESOURCE_STATE_COPY_SOURCE;
        constexpr auto TARGET = D3D12_RESOURCE_STATE_COPY_DEST;

        transition(cmd_list, m_velocity, m_velocity_state, SOURCE);
        transition(cmd_list, now.velocity.Get(), COMMON, TARGET);
        copy_velocity(cmd_list, now.velocity.Get(), true);
        now.frame = frame;
        transition(cmd_list, m_velocity, SOURCE, TARGET);
        transition(cmd_list, now.depth.Get(), COMMON, READ);
        transition(cmd_list, now.velocity.Get(), TARGET, READ);
        if (has_other) {
            transition(cmd_list, other.depth.Get(), COMMON, READ);
            transition(cmd_list, other.velocity.Get(), COMMON, READ);
        }
        transition(cmd_list, m_moving_tiles.Get(), COMMON, WRITE);
        transition(cmd_list, m_spread_tiles.Get(), COMMON, WRITE);
        transition(cmd_list, m_result.Get(), COMMON, WRITE);

        cmd_list->SetComputeRootSignature(m_root_signature.Get());
        cmd_list->SetComputeRootConstantBufferView(0, m_constants->GetGPUVirtualAddress() + (UINT64)slot * CONSTANTS_SIZE);
        cmd_list->SetComputeRootShaderResourceView(1, now.depth->GetGPUVirtualAddress());
        cmd_list->SetComputeRootShaderResourceView(2, now.velocity->GetGPUVirtualAddress());
        cmd_list->SetComputeRootShaderResourceView(3, (has_other ? other : now).depth->GetGPUVirtualAddress());
        cmd_list->SetComputeRootShaderResourceView(4, (has_other ? other : now).velocity->GetGPUVirtualAddress());

        cmd_list->SetPipelineState(m_tiles_pso.Get());
        cmd_list->SetComputeRootUnorderedAccessView(7, m_moving_tiles->GetGPUVirtualAddress());
        cmd_list->Dispatch((m_tiles_x + 7) / 8, (m_tiles_y + 7) / 8, 1);
        transition(cmd_list, m_moving_tiles.Get(), WRITE, READ);

        cmd_list->SetPipelineState(m_spread_pso.Get());
        cmd_list->SetComputeRootShaderResourceView(5, m_moving_tiles->GetGPUVirtualAddress());
        cmd_list->SetComputeRootUnorderedAccessView(7, m_spread_tiles->GetGPUVirtualAddress());
        cmd_list->Dispatch((m_tiles_x + 7) / 8, (m_tiles_y + 7) / 8, 1);
        transition(cmd_list, m_spread_tiles.Get(), WRITE, READ);

        cmd_list->SetPipelineState(m_fix_pso.Get());
        cmd_list->SetComputeRootShaderResourceView(6, m_spread_tiles->GetGPUVirtualAddress());
        cmd_list->SetComputeRootUnorderedAccessView(7, m_result->GetGPUVirtualAddress());
        cmd_list->Dispatch((m_width + 7) / 8, (m_height + 7) / 8, 1);
        transition(cmd_list, m_result.Get(), WRITE, SOURCE);

        copy_velocity(cmd_list, m_result.Get(), false);
        transition(cmd_list, m_velocity, TARGET, m_velocity_state);

        transition(cmd_list, m_result.Get(), SOURCE, COMMON);
        transition(cmd_list, m_moving_tiles.Get(), READ, COMMON);
        transition(cmd_list, m_spread_tiles.Get(), READ, COMMON);
        transition(cmd_list, now.depth.Get(), READ, COMMON);
        transition(cmd_list, now.velocity.Get(), READ, COMMON);
        if (has_other) {
            transition(cmd_list, other.depth.Get(), READ, COMMON);
            transition(cmd_list, other.velocity.Get(), READ, COMMON);
        }

        if (!m_logged) {
            m_logged = true;
            spdlog::info("[AFW] Early velocity fix active: {}x{} of {}x{}, depth {} of {}, velocity in state {:x}", in.render_width, in.render_height,
                m_width, m_height, m_depth_order, m_num_depths, (uint32_t)m_velocity_state);
        }
        return true;
    }

    bool ensure_buffers(ID3D12Device* device, uint32_t width, uint32_t height) {
        if (m_current != nullptr && m_width == width && m_height == height) {
            return true;
        }

        // The GPU may still read the old ones. Sizes change one after the other, never while two sets are in flight.
        m_retired = {m_eyes[0].depth, m_eyes[0].velocity, m_eyes[1].depth, m_eyes[1].velocity, m_moving_tiles, m_spread_tiles, m_result, m_current};
        m_width = width;
        m_height = height;
        m_depth_pitch = row_pitch(width * 4);
        m_velocity_pitch = row_pitch(width * 8);
        m_tile_pitch = row_pitch((width + AFWObjectMotion::TILE - 1) / AFWObjectMotion::TILE * 8);
        const uint64_t tile_layer = (uint64_t)m_tile_pitch * ((height + AFWObjectMotion::TILE - 1) / AFWObjectMotion::TILE);

        const auto create = [&](uint64_t size, d3d12::ComPtr<ID3D12Resource>& out, const wchar_t* name) {
            D3D12_HEAP_PROPERTIES heap{};
            heap.Type = D3D12_HEAP_TYPE_DEFAULT;
            auto desc = buffer_desc(size);
            desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            out.Reset();
            if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&out)))) {
                return false;
            }
            out->SetName(name);
            return true;
        };
        for (auto& eye : m_eyes) {
            eye.frame = eye.depth_frame = -1000;
            if (!create((uint64_t)m_depth_pitch * height, eye.depth, L"AFW Early Depth") ||
                !create((uint64_t)m_velocity_pitch * height, eye.velocity, L"AFW Early Velocity"))
            {
                return false;
            }
        }
        return create(tile_layer * 3, m_moving_tiles, L"AFW Early Moving Tiles") && create(tile_layer * 4, m_spread_tiles, L"AFW Early Spread Tiles") &&
               create((uint64_t)m_velocity_pitch * height, m_result, L"AFW Early Result") &&
               create((uint64_t)m_velocity_pitch * height, m_current, L"AFW Early Current");
    }

    static D3D12_RESOURCE_DESC buffer_desc(uint64_t size) {
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = size;
        desc.Height = 1;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        return desc;
    }

    bool setup(ID3D12Device* device);

    std::mutex m_mutex{};
    bool m_failed{};

    std::array<Depth, 16> m_depths{};
    uint64_t m_touch{};
    int m_depth_frame{-1};
    uint32_t m_num_depths{};
    uint32_t m_depth_order{}; // which of the depth textures rendered in a frame is the scene's

    std::atomic<bool> m_pending{};
    int m_wanted_frame{-1};
    ID3D12Resource* m_velocity{};
    D3D12_RESOURCE_STATES m_velocity_state{};
    ID3D12GraphicsCommandList* m_velocity_list{};

    int m_fixed_frame{-1000};
    uint32_t m_fixed_slot{};
    uint32_t m_fixed_eye{};
    ID3D12Resource* m_fixed_depth{};
    uint64_t m_fixed_touch{};
    bool m_changed_later{};
    int m_checked_frame{-1};
    int m_upscaled_frame{-1};
    uint32_t m_wrong_depths{};
    uint32_t m_total_wrong_depths{};

    Problem m_problem{NO_DEPTH};
    std::array<uint32_t, NUM_PROBLEMS> m_problems{};
    uint32_t m_num_frames{};
    bool m_logged{};
    bool m_logged_restore{};
    bool m_logged_copy{};
    bool m_logged_unseen{};
    int m_unseen_frame{};
    ID3D12Resource* m_upscaler_depth{}; // only compared
    std::string m_upscaler_depth_moves{};
    uint32_t m_num_fixes{};
    uint32_t m_num_put_backs{};
    uint32_t m_num_plain_put_backs{};

    bool m_tracing{};
    std::string m_trace{};
    std::chrono::steady_clock::time_point m_trace_start{};
    uint32_t m_trace_work{};
    uint32_t m_trace_rays{};
    uint32_t m_trace_wait{};
    uint32_t m_traced{};

    uint32_t m_width{};
    uint32_t m_height{};
    uint32_t m_depth_pitch{};
    uint32_t m_velocity_pitch{};
    uint32_t m_tile_pitch{};
    uint32_t m_tiles_x{};
    uint32_t m_tiles_y{};
    std::array<Eye, 2> m_eyes{};
    d3d12::ComPtr<ID3D12Resource> m_moving_tiles{};
    d3d12::ComPtr<ID3D12Resource> m_spread_tiles{};
    d3d12::ComPtr<ID3D12Resource> m_result{}; // the velocity we gave the game
    d3d12::ComPtr<ID3D12Resource> m_current{};
    std::array<d3d12::ComPtr<ID3D12Resource>, 8> m_retired{};

    d3d12::ComPtr<ID3D12RootSignature> m_root_signature{};
    d3d12::ComPtr<ID3D12PipelineState> m_tiles_pso{};
    d3d12::ComPtr<ID3D12PipelineState> m_spread_pso{};
    d3d12::ComPtr<ID3D12PipelineState> m_fix_pso{};
    d3d12::ComPtr<ID3D12PipelineState> m_put_back_pso{};
    d3d12::ComPtr<ID3D12Resource> m_constants{};
    uint8_t* m_constants_data{};
    uint32_t m_next_slot{};
};
}
