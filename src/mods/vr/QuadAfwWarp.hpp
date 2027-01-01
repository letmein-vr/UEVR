#pragma once
// UEVR's own frame warp (AFWEdgeDepth, AFWObjectMotion, AFWWarp: made for Alternate Frame Warping) for the views of quad views.
// The passes are the same; each of an eye's two views, the outer and the inner one, is a whole picture to them.
//
//  - VelocityTap copies Unreal's velocity texture as soon as the game has drawn it.
//  - take(), where DLSS or FSR is given a view: its depth, movement and velocity into textures of its own, the movement of hands and
//    weapons put right (afw_object_motion.hlsl), and given to DLSS as well.
//  - record(), when the picture is presented: the other eye's view, by afw_edge_depth.hlsl and afw_warp.hlsl.
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>

#include <d3d12.h>
#include <wrl/client.h>
#include <glm/glm.hpp>
#include <spdlog/spdlog.h>

#include "AFWEdgeDepth.hpp"
#include "AFWObjectMotion.hpp"
#include "AFWWarp.hpp"
#include "DlssPreset.hpp"
#include "QuadViews.hpp"

#include "shaders/Compiled/quad_views_afw_Take.inc"
#include "shaders/Compiled/quad_views_afw_Give.inc"

namespace uevr::quad_views {
inline std::atomic<bool> g_afw_engine{true};      // UEVR's own warp instead of quad_views_warp.fx.
inline std::atomic<float> g_afw_still{2.5f};      // As VR's "Ignore Motion Threshold": pixels of a picture 2160 high.

// The card may still use what is replaced, when the resolution changes: kept for a while.
class KeptForAWhile {
public:
    void add(IUnknown* object) {
        if (object == nullptr) { return; }
        const auto now = std::chrono::steady_clock::now();
        while (!m_old.empty() && now - m_old.front().second > std::chrono::seconds{3}) { m_old.pop_front(); }
        m_old.emplace_back(object, now);
    }
private:
    std::deque<std::pair<Microsoft::WRL::ComPtr<IUnknown>, std::chrono::steady_clock::time_point>> m_old{};
};

// The passes ask PureDark's renderer for the device and for textures, nothing else. Here they work without that plugin.
struct TextureMaker final : pd::D3D12RendererAPI {
    ID3D12Device* device{};
    KeptForAWhile old{};
    ID3D12Device* GetDevice() override { return device; }
    bool CreateTexture(int w, int h, DXGI_FORMAT format, D3D12_RESOURCE_STATES state, pd::TextureDesc& out, bool uav) override {
        if (out.pTexture != nullptr) { old.add(out.pTexture); out.pTexture->Release(); out.pTexture = nullptr; }
        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
        const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, UINT64(w), UINT(h), 1, 1, format, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE};
        out.initialState = state;
        return SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&out.pTexture)));
    }
    ID3D12GraphicsCommandList* BeginCommandList(int) override { return nullptr; }
    void EndCommandList(int) override {}
    void WaitIdle(int) override {}
    ID3D12CommandQueue* GetCommandQueue() override { return nullptr; }
    ID3D12DescriptorHeap* GetViewHeap() override { return nullptr; }
    D3D12_CPU_DESCRIPTOR_HANDLE GetRTV(ID3D12Resource*) override { return {}; }
    D3D12_CPU_DESCRIPTOR_HANDLE GetDSV(ID3D12Resource*) override { return {}; }
    int CreateSRV(ID3D12Resource*, int) override { return -1; }
    int CreateUAV(ID3D12Resource*, int) override { return -1; }
    int CreateCBV(ID3D12Resource*, int) override { return -1; }
    D3D12_CPU_DESCRIPTOR_HANDLE GetCPUDescriptorHandle(int) override { return {}; }
    D3D12_GPU_DESCRIPTOR_HANDLE GetGPUDescriptorHandle(int) override { return {}; }
    D3D12_GPU_DESCRIPTOR_HANDLE GetSamplerHandle(int) override { return {}; }
    void SetupTextureDesc(pd::TextureDesc&) override {}
    bool CreateVertexBuffer(ID3D12GraphicsCommandList*, pd::VextexBufferDesc&, uint32_t, uint32_t, float*) override { return false; }
    bool CreateFrameBuffer(int, int, pd::FrameBufferDesc&, D3D12_RESOURCE_STATES, bool) override { return false; }
    void Clear(ID3D12GraphicsCommandList*, pd::TextureDesc&, const FLOAT[4]) override {}
    void Blit(ID3D12GraphicsCommandList*, pd::TextureDesc&, pd::TextureDesc&, D3D12_VIEWPORT, pd::BlendType, bool) override {}
    void Copy(ID3D12GraphicsCommandList*, pd::TextureDesc&, pd::TextureDesc&, D3D12_BOX, UINT, UINT) override {}
    void Sharpen(ID3D12GraphicsCommandList*, pd::TextureDesc&, pd::TextureDesc&, float) override {}
    void Tonemap(ID3D12GraphicsCommandList*, pd::TextureDesc&, pd::TextureDesc&, pd::TonemapParams) override {}
    void ExtractUI(ID3D12GraphicsCommandList*, pd::TextureDesc&, pd::TextureDesc&, pd::TextureDesc&) override {}
    void CorrectMotionVectors(ID3D12GraphicsCommandList*, pd::TextureDesc&, pd::CorrectMotionVectorsParams&) override {}
    void FoveatedComposite(ID3D12GraphicsCommandList*, pd::TextureDesc&, pd::TextureDesc&, D3D12_VIEWPORT, pd::FoveatedCompositeParams) override {}
    void Blur(ID3D12GraphicsCommandList*, pd::TextureDesc&, pd::TextureDesc&, float) override {}
    void Crop(ID3D12GraphicsCommandList*, pd::TextureDesc&, pd::TextureDesc&, D3D12_BOX, D3D12_VIEWPORT) override {}
    void ApplyHiddenAreaMesh(ID3D12GraphicsCommandList*, pd::TextureDesc&, D3D12_VIEWPORT, pd::VextexBufferDesc&) override {}
    void GenerateVRSImage(ID3D12GraphicsCommandList*, pd::TextureDesc&, pd::VRSParams) override {}
    pd::VRSInfo GetVRSInfo() override { return {}; }
    void ShowVRSOverlay(ID3D12GraphicsCommandList*, pd::TextureDesc&, pd::TextureDesc&) override {}
};

// ---- Unreal's velocity of the picture being drawn, all views in one texture as large as the depth ----
// Everything happens in the order of the graphics queue, as with DepthTap: whatever the threads do, DLSS of a frame comes after its copy.
class VelocityTap {
public:
    static constexpr auto REST = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    static constexpr auto FORMAT = DXGI_FORMAT_R16G16B16A16_UNORM;
    using Barrier = void (STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, const D3D12_RESOURCE_BARRIER*);
    static VelocityTap& get() { static auto* const tap = new VelocityTap{}; return *tap; }
    // The depth's size, each time DLSS is given one. Nought: nothing is wanted.
    void want(ID3D12Device* device, uint32_t w, uint32_t h) {
        const auto size = uint64_t(w) << 32 | h;
        if (m_size.load(std::memory_order_relaxed) == size) { return; }
        std::scoped_lock lock{m_mutex};
        m_old.add(m_fresh.Get()); m_fresh.Reset(); m_copies = 0; m_seen = 0;
        if (size != 0) {
            const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
            const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, w, h, 1, 1, FORMAT, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE};
            if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, REST, nullptr, IID_PPV_ARGS(&m_fresh)))) { return; }
        }
        m_size.store(size, std::memory_order_release);
    }
    bool wanted() const { return m_size.load(std::memory_order_relaxed) != 0; }
    // After the game's own call: has it just finished drawing the velocity? Lumen has normals that look alike, but only the velocity can be written by compute work.
    void on_barrier(ID3D12GraphicsCommandList* list, UINT count, const D3D12_RESOURCE_BARRIER* barriers, Barrier original) {
        for (UINT i = 0; i < count; ++i) {
            const auto& b = barriers[i];
            if (b.Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION || b.Transition.pResource == nullptr || (b.Flags & D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY) != 0) { continue; }
            const auto before = b.Transition.StateBefore, after = b.Transition.StateAfter;
            if ((after & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) == 0 || (before != D3D12_RESOURCE_STATE_RENDER_TARGET && before != D3D12_RESOURCE_STATE_UNORDERED_ACCESS && before != D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE)) { continue; }
            const auto desc = b.Transition.pResource->GetDesc();
            if (desc.Format != FORMAT || desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) == 0 || desc.MipLevels != 1 || desc.DepthOrArraySize != 1 || desc.SampleDesc.Count != 1) { continue; }
            if ((uint64_t(desc.Width) << 32 | desc.Height) != m_size.load(std::memory_order_acquire) || list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) { continue; }
            std::scoped_lock lock{m_mutex};
            if (m_fresh == nullptr || m_fresh.Get() == b.Transition.pResource) { continue; }
            D3D12_RESOURCE_BARRIER around[2]{};
            around[0].Transition = {b.Transition.pResource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, after, D3D12_RESOURCE_STATE_COPY_SOURCE};
            around[1].Transition = {m_fresh.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, REST, D3D12_RESOURCE_STATE_COPY_DEST};
            original(list, 2, around);
            list->CopyResource(m_fresh.Get(), b.Transition.pResource);
            for (auto& a : around) { std::swap(a.Transition.StateBefore, a.Transition.StateAfter); }
            original(list, 2, around);
            m_copies.fetch_add(1);
            return;
        }
    }
    // For the test, which has no game to draw it.
    void pretend() { m_copies.fetch_add(1); }
    // The copy, if one was made since this was last asked for another frame.
    ID3D12Resource* fresh(uint32_t frame) {
        std::scoped_lock lock{m_mutex};
        if (frame != m_frame) { const auto now = m_copies.load(); m_new = now != m_seen; m_seen = now; m_frame = frame; }
        return m_new ? m_fresh.Get() : nullptr;
    }
private:
    std::mutex m_mutex{};
    Microsoft::WRL::ComPtr<ID3D12Resource> m_fresh{};
    KeptForAWhile m_old{};
    std::atomic<uint64_t> m_size{};
    std::atomic<uint32_t> m_copies{};
    uint32_t m_seen{}, m_frame{UINT32_MAX};
    bool m_new{};
};

class AfwPasses {
    template <typename T> using ComPtr = Microsoft::WRL::ComPtr<T>;
public:
    static constexpr auto READ = D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
    static AfwPasses& get() { static auto* const passes = new AfwPasses{}; return *passes; }
    // Once nothing of it is in use any more.
    void reset() { std::scoped_lock lock{m_mutex}; clear(); }

    struct Given { // What DLSS is given for a view of the drawn eye.
        ID3D12Resource* depth{}; DXGI_FORMAT depth_format{}; uint32_t x{}, y{}; ViewSize size{}; std::array<float, 2> shake{};
        ID3D12Resource *game_move{}, *right_move{}; // The second in state NON_PIXEL_SHADER_RESOURCE; nothing if it was not put right.
        uint32_t move_x{}, move_y{}; ViewSize move_size{}; std::array<float, 2> move_scale{};
        WarpView now{}, then{};
        uint32_t frames{}; // Since this eye was last drawn. Nought: unknown.
    };
    // Changes the list's compute state and heaps, as DLSS itself is about to.
    void take(ID3D12GraphicsCommandList* list, const Given& in, const DrawnFrame& frame, bool inner) {
        if (!g_afw_engine.load() || !frame.eye || (inner && frame.both_centres) || in.depth == nullptr || in.size.w < 16 || in.size.h < 16) { return; }
        std::scoped_lock lock{m_mutex};
        if (!prepare(list)) { return; }
        const uint32_t eye = *frame.eye & 1;
        auto& view = m_views[inner];
        auto& mine = view.taken[eye];
        const auto& other = view.taken[eye ^ 1];
        const auto depth_desc = in.depth->GetDesc();
        const auto cell = frame.layout.rect(view_of(0, inner));
        VelocityTap::get().want(m_maker.device, uint32_t(depth_desc.Width), depth_desc.Height);
        auto* const velocity = VelocityTap::get().fresh(frame.frame);

        mine.known = false;
        mine.frame = frame.frame; mine.size = in.size; mine.shake = in.shake; mine.now = in.now; mine.then = in.then;
        // The passes hold a movement for that of two frames, from one picture of this eye to the next. Without one, as in the first picture
        // after both eyes were drawn, they are told of a camera that stood still, and nought everywhere: then nothing moves by itself.
        mine.moving = in.game_move != nullptr && in.frames == 2;
        if (!mine.moving) { mine.then = mine.now; }
        mine.velocity_known = mine.moving && velocity != nullptr;
        mine.move_size = mine.moving ? in.move_size : in.size;
        mine.move_scale = mine.moving ? in.move_scale : std::array<float, 2>{1.0f, 1.0f};
        // As large as the view can get: the part drawn may change from frame to frame. A movement as fine as the picture has its own size.
        const uint32_t room_w = (std::max)(in.size.w, cell.w) + 8, room_h = (std::max)(in.size.h, cell.h) + 8;
        const bool fine = mine.move_size.w != in.size.w || mine.move_size.h != in.size.h;
        if (!texture(mine.depth, room_w, room_h, DXGI_FORMAT_R32_FLOAT) || !texture(mine.velocity, room_w, room_h, VelocityTap::FORMAT) ||
            !texture(mine.move, fine ? mine.move_size.w : room_w, fine ? mine.move_size.h : room_h, DXGI_FORMAT_R16G16_FLOAT)) { return; }

        auto* const right = in.right_move != nullptr ? in.right_move : in.game_move;
        const std::array<std::pair<ID3D12Resource*, DXGI_FORMAT>, 5> read{{{in.depth, in.depth_format}, {mine.moving ? right : nullptr, DXGI_FORMAT_R16G16_FLOAT}, {mine.moving ? in.game_move : nullptr, DXGI_FORMAT_R16G16_FLOAT},
            {mine.velocity_known ? velocity : nullptr, VelocityTap::FORMAT}, {nullptr, DXGI_FORMAT_R16G16_FLOAT}}};
        const std::array<std::pair<ID3D12Resource*, DXGI_FORMAT>, 4> written{{{mine.depth.pTexture, DXGI_FORMAT_R32_FLOAT}, {mine.velocity.pTexture, VelocityTap::FORMAT}, {mine.move.pTexture, DXGI_FORMAT_R16G16_FLOAT}, {nullptr, DXGI_FORMAT_R16G16_FLOAT}}};
        Constants constants{{int32_t(in.x), int32_t(in.y)}, {int32_t(in.size.w), int32_t(in.size.h)}, {int32_t(in.move_x), int32_t(in.move_y)}, {int32_t(mine.move_size.w), int32_t(mine.move_size.h)}, {mine.move_scale[0], mine.move_scale[1]}, mine.velocity_known ? 1u : 0u};
        const std::array<pd::TextureDesc*, 3> ours{&mine.depth, &mine.velocity, &mine.move};
        for (auto* t : ours) { change(list, t->pTexture, READ, D3D12_RESOURCE_STATE_UNORDERED_ACCESS); }
        run(list, m_take.Get(), constants, read, written, (std::max)(in.size.w, mine.move_size.w), (std::max)(in.size.h, mine.move_size.h));
        for (auto* t : ours) { change(list, t->pTexture, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, READ); }

        if (mine.velocity_known) {
            vrmod::AFWObjectMotion::Input motion{};
            motion.eye = eye;
            motion.depth = &mine.depth; motion.velocity = &mine.velocity; motion.motion_vectors = &mine.move;
            motion.render_width = in.size.w; motion.render_height = in.size.h;
            motion.jitter[0] = in.shake[0]; motion.jitter[1] = in.shake[1];
            motion.motion_scale[0] = in.move_scale[0]; motion.motion_scale[1] = in.move_scale[1];
            const auto& origin = in.now.pose.location;
            motion.camera.srcViewToWorldMatrix = glm::mat4{to_world(in.now, origin)}; motion.camera.srcViewToClipMatrix = glm::mat4{to_clip(in.now)};
            motion.camera.srcViewToWorldMatrixPrev = glm::mat4{to_world(mine.then, origin)}; motion.camera.srcViewToClipMatrixPrev = glm::mat4{to_clip(mine.then)};
            // The frame between, the other eye's.
            if (other.known && other.velocity_known && other.frame + 1 == frame.frame) {
                motion.other_depth = &other.depth; motion.other_velocity = &other.velocity;
                motion.other_render_width = other.size.w; motion.other_render_height = other.size.h;
                motion.other_jitter[0] = other.shake[0]; motion.other_jitter[1] = other.shake[1];
                motion.camera.destViewToWorldMatrix = glm::mat4{to_world(other.now, origin)}; motion.camera.destViewToClipMatrix = glm::mat4{to_clip(other.now)};
                motion.camera.destViewToWorldMatrixPrev = glm::mat4{to_world(other.then, origin)}; motion.camera.destViewToClipMatrixPrev = glm::mat4{to_clip(other.then)};
            }
            if (view.motion.evaluate(&m_maker, list, motion) && in.right_move != nullptr) {
                const std::array<std::pair<ID3D12Resource*, DXGI_FORMAT>, 5> near_move{{{nullptr, DXGI_FORMAT_R32_FLOAT}, {nullptr, DXGI_FORMAT_R16G16_FLOAT}, {nullptr, DXGI_FORMAT_R16G16_FLOAT}, {nullptr, VelocityTap::FORMAT}, {mine.move.pTexture, DXGI_FORMAT_R16G16_FLOAT}}};
                const std::array<std::pair<ID3D12Resource*, DXGI_FORMAT>, 4> for_dlss{{{nullptr, DXGI_FORMAT_R32_FLOAT}, {nullptr, VelocityTap::FORMAT}, {nullptr, DXGI_FORMAT_R16G16_FLOAT}, {in.right_move, DXGI_FORMAT_R16G16_FLOAT}}};
                change(list, in.right_move, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                run(list, m_give.Get(), constants, near_move, for_dlss, mine.move_size.w, mine.move_size.h);
                change(list, in.right_move, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            }
        }
        mine.known = true;
    }

    // `grid`: the views' pictures, a column per eye, in state `grid_state`. `made`: one column for the eye that was not drawn, in state `made_state`.
    // False: nothing was recorded that shows, take the other warp.
    bool record(ID3D12GraphicsCommandList* list, ID3D12Resource* grid, D3D12_RESOURCE_STATES grid_state, DXGI_FORMAT format, const DrawnFrame& frame, ID3D12Resource* made, D3D12_RESOURCE_STATES made_state, bool debug) {
        if (!g_afw_engine.load() || !frame.eye) { return false; }
        std::scoped_lock lock{m_mutex};
        if (!prepare(list)) { return false; }
        // Presented again: what is in the grid is then the finished picture, not a view.
        if (m_recorded == frame.frame && m_recorded_kind == frame.both_centres) { return m_recorded_well; }
        m_recorded = frame.frame; m_recorded_kind = frame.both_centres; m_recorded_well = false;
        const uint32_t fresh = *frame.eye & 1, held = fresh ^ 1;
        const auto& layout = frame.layout;
        for (const bool inner : {false, true}) {
            if (inner && frame.both_centres) { break; }
            const auto& mine = m_views[inner].taken[fresh];
            if (!mine.known || mine.frame != frame.frame) { return false; }
        }
        for (const bool inner : {false, true}) {
            if (inner && frame.both_centres) { break; }
            auto& view = m_views[inner];
            auto& mine = view.taken[fresh];
            const auto cell = layout.rect(view_of(0, inner));
            if (!texture(view.colour, cell.w, cell.h, format) || !texture(view.made, cell.w, cell.h, format)) { return false; }
            const D3D12_TEXTURE_COPY_LOCATION from_grid{grid, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, colour{view.colour.pTexture, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
            const uint32_t left = fresh * layout.column();
            const D3D12_BOX part{left, UINT(cell.y), 0, left + cell.w, cell.y + cell.h, 1};
            change(list, grid, grid_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
            change(list, view.colour.pTexture, READ, D3D12_RESOURCE_STATE_COPY_DEST);
            list->CopyTextureRegion(&colour, 0, 0, 0, &from_grid, &part);
            change(list, view.colour.pTexture, D3D12_RESOURCE_STATE_COPY_DEST, READ);
            change(list, grid, D3D12_RESOURCE_STATE_COPY_SOURCE, grid_state);

            const auto &now = frame.views[view_of(fresh, inner)], &wanted = frame.views[view_of(held, inner)];
            const auto& origin = now.pose.location;
            const auto world_from_clip = to_world(now, origin) * glm::inverse(to_clip(now)), clip_from_world = glm::inverse(world_from_clip);
            const float near_plane = float(to_clip(now)[3][2]), focal = float(now.lens[0][0]) * 0.5f * float(cell.w);
            // A sharp view's pixels are those of the whole eye.
            const float still = g_afw_still.load() * (inner ? float(layout.eye_h) / float(cell.h) : 1.0f);

            vrmod::AFWEdgeDepth::Input edge{};
            edge.color = &view.colour; edge.depth = &mine.depth; edge.motion_vectors = &mine.move;
            edge.render_width = mine.size.w; edge.render_height = mine.size.h;
            edge.jitter[0] = mine.shake[0]; edge.jitter[1] = mine.shake[1];
            edge.near_plane = near_plane; edge.focal_length = focal;
            edge.motion_scale[0] = mine.move_scale[0] * float(cell.w) / float(mine.move_size.w);
            edge.motion_scale[1] = mine.move_scale[1] * float(cell.h) / float(mine.move_size.h);
            edge.clip_to_prev_clip = glm::mat4{to_clip(mine.then) * glm::inverse(to_world(mine.then, origin)) * world_from_clip};
            edge.motion_from_same_eye = true;
            edge.ignore_motion_threshold = still;
            edge.frame = int32_t(frame.frame);
            const auto& other = view.taken[held];
            const bool has_other = other.known && other.frame + 1 == frame.frame;
            if (has_other) {
                // That picture, and its camera moved to where the eye is now.
                const auto other_to_world = to_world(other.now, origin);
                auto attached = other_to_world;
                attached[3] = to_world(wanted, origin)[3];
                const auto other_to_view = glm::inverse(to_clip(other.now));
                edge.clip_to_other = glm::mat4{to_clip(other.now) * glm::inverse(other_to_world) * world_from_clip};
                edge.other_to_clip = glm::mat4{clip_from_world * other_to_world * other_to_view};
                edge.other_to_clip_attached = glm::mat4{clip_from_world * attached * other_to_view};
            }
            pd::FrameBufferDesc drawn{}, out{};
            drawn.color = view.colour; drawn.depth = mine.depth; drawn.motionVectors = mine.move;
            out.color = view.made;
            if (!view.edge.evaluate(&m_maker, list, fresh, edge, drawn.depth, drawn.motionVectors)) { return false; }

            vrmod::AFWObjectMotion::HistoryMotion history{};
            const bool moved = has_other && mine.velocity_known && view.motion.find_history_motion(&m_maker, list, fresh, glm::mat4{to_world(other.now, origin)}, glm::mat4{to_clip(other.now)}, history);
            const auto wanted_to_clip = to_clip(wanted);
            const auto wanted_to_world = to_world(wanted, origin);
            vrmod::AFWWarp::Input warp{};
            warp.drawn = &drawn; warp.made = &out;
            warp.made_to_drawn = clip_from_world * wanted_to_world * glm::inverse(wanted_to_clip);
            warp.near_plane = near_plane; warp.focal_length = focal;
            warp.ignore_motion_threshold = still;
            warp.history_motion = moved ? &history : nullptr;
            if (moved) { warp.space_to_made = glm::mat4{wanted_to_clip * glm::inverse(wanted_to_world) * history.space_to_world}; }
            warp.debug = debug;
            warp.part_of_more = inner; // The outer view shows where the inner ones have nothing.
            if (!view.warp.evaluate(&m_maker, list, fresh, view.edge, warp)) { return false; }

            const D3D12_TEXTURE_COPY_LOCATION result{view.made.pTexture, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, column{made, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
            change(list, view.made.pTexture, READ, D3D12_RESOURCE_STATE_COPY_SOURCE);
            change(list, made, made_state, D3D12_RESOURCE_STATE_COPY_DEST);
            list->CopyTextureRegion(&column, 0, UINT(cell.y), 0, &result, nullptr);
            change(list, made, D3D12_RESOURCE_STATE_COPY_DEST, made_state);
            change(list, view.made.pTexture, D3D12_RESOURCE_STATE_COPY_SOURCE, READ);
            m_with_velocity[inner] = moved;
        }
        m_recorded_well = true;
        m_times.fetch_add(1);
        return true;
    }
    uint32_t times() const { return m_times.load(); }
    bool with_velocity(bool inner) const { return m_with_velocity[inner]; } // Was the motion of near things measured in the last one?

private:
    struct Constants { std::array<int32_t, 2> from{}, size{}, move_from{}, move_size{}; std::array<float, 2> move_scale{}; uint32_t has_velocity{}, padding{}; };
    struct Taken {
        pd::TextureDesc depth{}, velocity{}, move{};
        uint32_t frame{}; ViewSize size{}, move_size{}; std::array<float, 2> shake{}, move_scale{}; WarpView now{}, then{};
        bool known{}, moving{}, velocity_known{};
    };
    struct View { vrmod::AFWObjectMotion motion{}; vrmod::AFWEdgeDepth edge{}; vrmod::AFWWarp warp{}; std::array<Taken, 2> taken{}; pd::TextureDesc colour{}, made{}; };
    static constexpr uint32_t SLOTS = 64, VIEWS = 9;

    // Metres; right, up, ahead. Places from `origin`, or a float is too coarse far out in the map.
    static glm::dmat4 to_world(const WarpView& view, const std::array<double, 3>& origin) {
        const auto axes = axes_of(view.pose.rotation);
        glm::dmat4 m{1.0};
        for (int i = 0; i < 3; ++i) { m[0][i] = axes[1][i]; m[1][i] = axes[2][i]; m[2][i] = axes[0][i]; m[3][i] = (view.pose.location[i] - origin[i]) * 0.01; }
        return m;
    }
    static glm::dmat4 to_clip(const WarpView& view) {
        glm::dmat4 m{0.0};
        m[0][0] = view.lens[0][0]; m[1][1] = view.lens[1][1]; m[2][0] = view.lens[2][0]; m[2][1] = view.lens[2][1]; m[2][3] = 1.0; m[3][2] = view.lens[3][2] * 0.01;
        return m;
    }
    static void change(ID3D12GraphicsCommandList* list, ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
        list->ResourceBarrier(1, &barrier);
    }
    bool texture(pd::TextureDesc& out, uint32_t w, uint32_t h, DXGI_FORMAT format) {
        if (out.pTexture != nullptr) { const auto has = out.pTexture->GetDesc(); if (has.Width == w && has.Height == h && has.Format == format) { return true; } }
        return m_maker.CreateTexture(int(w), int(h), format, READ, out, true);
    }
    void clear() {
        for (auto& view : m_views) { view = std::make_unique<View>(); }
        m_take.Reset(); m_give.Reset(); m_root.Reset(); m_heap.Reset(); m_device.Reset(); m_maker.device = nullptr; m_failed = false; m_recorded = UINT32_MAX;
    }
    bool prepare(ID3D12GraphicsCommandList* list) {
        if (m_take != nullptr) { return true; }
        if (m_failed) { return false; }
        clear();
        m_failed = true;
        if (FAILED(list->GetDevice(IID_PPV_ARGS(&m_device)))) { return false; }
        // `Give` reads what it writes.
        D3D12_FEATURE_DATA_D3D12_OPTIONS options{};
        D3D12_FEATURE_DATA_FORMAT_SUPPORT support{DXGI_FORMAT_R16G16_FLOAT};
        if (FAILED(m_device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options))) || !options.TypedUAVLoadAdditionalFormats ||
            FAILED(m_device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))) || (support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD) == 0) { spdlog::info("[QuadViews] UEVR's frame warp: not with this graphics card"); return false; }
        const D3D12_DESCRIPTOR_HEAP_DESC views{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, SLOTS * VIEWS, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
        D3D12_COMPUTE_PIPELINE_STATE_DESC pso{};
        if (FAILED(m_device->CreateDescriptorHeap(&views, IID_PPV_ARGS(&m_heap))) || FAILED(m_device->CreateRootSignature(0, quad_views_afw_Take, sizeof(quad_views_afw_Take), IID_PPV_ARGS(&m_root)))) { return false; }
        pso.pRootSignature = m_root.Get();
        pso.CS = {quad_views_afw_Give, sizeof(quad_views_afw_Give)};
        if (FAILED(m_device->CreateComputePipelineState(&pso, IID_PPV_ARGS(&m_give)))) { return false; }
        pso.CS = {quad_views_afw_Take, sizeof(quad_views_afw_Take)};
        if (FAILED(m_device->CreateComputePipelineState(&pso, IID_PPV_ARGS(&m_take)))) { return false; }
        m_maker.device = m_device.Get();
        m_step = m_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        m_failed = false;
        spdlog::info("[QuadViews] UEVR's frame warp: ready");
        return true;
    }
    void run(ID3D12GraphicsCommandList* list, ID3D12PipelineState* pso, const Constants& constants, const std::array<std::pair<ID3D12Resource*, DXGI_FORMAT>, 5>& read, const std::array<std::pair<ID3D12Resource*, DXGI_FORMAT>, 4>& written, uint32_t w, uint32_t h) {
        static_assert(sizeof(Constants) == 48);
        const auto slot = SIZE_T(m_slot++ % SLOTS) * VIEWS * m_step;
        auto cpu = m_heap->GetCPUDescriptorHandleForHeapStart();
        auto gpu = m_heap->GetGPUDescriptorHandleForHeapStart();
        cpu.ptr += slot; gpu.ptr += slot;
        for (const auto& [resource, format] : read) {
            D3D12_SHADER_RESOURCE_VIEW_DESC srv{format, D3D12_SRV_DIMENSION_TEXTURE2D, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
            srv.Texture2D.MipLevels = 1;
            m_device->CreateShaderResourceView(resource, &srv, cpu); cpu.ptr += m_step;
        }
        for (const auto& [resource, format] : written) {
            const D3D12_UNORDERED_ACCESS_VIEW_DESC uav{format, D3D12_UAV_DIMENSION_TEXTURE2D};
            m_device->CreateUnorderedAccessView(resource, nullptr, &uav, cpu); cpu.ptr += m_step;
        }
        ID3D12DescriptorHeap* const heaps[]{m_heap.Get()};
        list->SetDescriptorHeaps(1, heaps);
        list->SetComputeRootSignature(m_root.Get());
        list->SetPipelineState(pso);
        list->SetComputeRoot32BitConstants(0, sizeof(Constants) / 4, &constants, 0);
        list->SetComputeRootDescriptorTable(1, gpu);
        list->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
    }
    struct Views { std::array<std::unique_ptr<View>, 2> all{}; auto begin() { return all.begin(); } auto end() { return all.end(); } View& operator[](bool inner) { return *all[inner]; } } m_views{};
    std::mutex m_mutex{};
    TextureMaker m_maker{};
    ComPtr<ID3D12Device> m_device{};
    ComPtr<ID3D12RootSignature> m_root{};
    ComPtr<ID3D12PipelineState> m_take{}, m_give{};
    ComPtr<ID3D12DescriptorHeap> m_heap{};
    uint32_t m_step{}, m_slot{}, m_recorded{UINT32_MAX};
    std::array<bool, 2> m_with_velocity{};
    std::atomic<uint32_t> m_times{};
    bool m_failed{}, m_recorded_kind{}, m_recorded_well{};
};
} // namespace uevr::quad_views
