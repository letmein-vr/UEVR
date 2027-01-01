#pragma once
// The frame warp for quad views: one eye's outer and inner view are drawn a frame, the other eye's two are made from that eye's
// last picture and the one just drawn (shaders/quad_views_warp.fx). Only Direct3D 12, so it can be tested without the game.
//
// Everything happens in the order of the graphics queue: the game's depth is copied to `m_fresh` just before DLSS reads it, and
// the warp, recorded when the same frame is presented, finds that frame's depth there whatever the threads were doing meanwhile.
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <optional>
#include <vector>

#include <d3d12.h>
#include <wrl/client.h>

#include "DlssPreset.hpp"
#include "FsrInput.hpp"
#include "QuadAfwWarp.hpp"
#include "QuadViews.hpp"
#include "WarpRecorder.hpp"

#include "shaders/Compiled/quad_views_warp_DepthComputeShader.inc"
#include "shaders/Compiled/quad_views_warp_MoveComputeShader.inc"
#include "shaders/Compiled/quad_views_warp_SeedPixelShader.inc"
#include "shaders/Compiled/quad_views_warp_SeedVertexShader.inc"
#include "shaders/Compiled/quad_views_warp_WarpPixelShader.inc"
#include "shaders/Compiled/quad_views_warp_WarpVertexShader.inc"
#include "shaders/Compiled/quad_views_warp_WarpToldPixelShader.inc"
#include "shaders/Compiled/quad_views_warp_GuideComputeShader.inc"

namespace uevr::quad_views {
inline void change_state(ID3D12GraphicsCommandList* list, ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    if (before == after) { return; }
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
    list->ResourceBarrier(1, &barrier);
}

// From a view's picture (x and y from -1 to 1) and distance to its last picture: rows for (x, y, 1) * distance and 1.
inline std::array<float, 12> then_from_now(const WarpView& now, const WarpView& then) {
    const auto a = axes_of(now.pose.rotation), b = axes_of(then.pose.rotation);
    // The ray of (x, y): forward + right * (x - shift) / scale + up * the same.
    std::array<std::array<double, 3>, 4> in{};
    for (int i = 0; i < 3; ++i) {
        in[0][i] = a[1][i] / now.lens[0][0]; in[1][i] = a[2][i] / now.lens[1][1];
        in[2][i] = a[0][i] - a[1][i] * now.lens[2][0] / now.lens[0][0] - a[2][i] * now.lens[2][1] / now.lens[1][1];
        in[3][i] = now.pose.location[i] - then.pose.location[i];
    }
    std::array<float, 12> out{};
    for (int k = 0; k < 4; ++k) {
        const auto along = [&](int axis) { return in[k][0] * b[axis][0] + in[k][1] * b[axis][1] + in[k][2] * b[axis][2]; };
        const double z = along(0);
        out[k] = float(along(1) * then.lens[0][0] + z * then.lens[2][0]); out[4 + k] = float(along(2) * then.lens[1][1] + z * then.lens[2][1]); out[8 + k] = float(z);
    }
    return out;
}
// A way in the world as a view's picture sees it: (x, y) * distance, distance; and 1 if it is a way at all.
inline std::array<float, 4> way_seen(const std::array<double, 3>& from, const std::array<double, 3>& to, const WarpView& by) {
    const auto axes = axes_of(by.pose.rotation);
    const auto along = [&](int axis) { double sum{}; for (int i = 0; i < 3; ++i) { sum += (to[i] - from[i]) * axes[axis][i]; } return sum; };
    const double z = along(0), length = std::hypot(to[0] - from[0], to[1] - from[1], to[2] - from[2]);
    if (length < 0.002 || length > 300) { return {}; } // Standing, or put somewhere else. (A fifth of a millimetre is pixels at a stock against the cheek.)
    return {float(along(1) * by.lens[0][0] + z * by.lens[2][0]), float(along(2) * by.lens[1][1] + z * by.lens[2][1]), float(z), 1.0f};
}
// The game's movement for DLSS, and what is needed to tell a thing's own from the camera's.
struct Movement { ID3D12Resource* texture{}; uint32_t x{}, y{}; ViewSize size{}; std::array<float, 2> scale{}; WarpView now{}, then{}; uint32_t frames{2}; std::array<double, 3> last_body{}; std::array<float, 10> glass{}; };
// A scope's lens as a view sees it: right, up, ahead, how wide it is, where it points, and the way to a second one (binoculars).
inline std::array<float, 10> glass_seen(const std::array<double, 10>& glass, const WarpView& by) {
    if (glass[3] <= 0) { return {}; }
    const auto axes = axes_of(by.pose.rotation);
    const auto along = [&](int axis) { double sum{}; for (int i = 0; i < 3; ++i) { sum += (glass[i] - by.pose.location[i]) * axes[axis][i]; } return float(sum); };
    const auto points = [&](int axis) { double sum{}; for (int i = 0; i < 3; ++i) { sum += glass[4 + i] * axes[axis][i]; } return float(sum); };
    const auto beside = [&](int axis) { double sum{}; for (int i = 0; i < 3; ++i) { sum += glass[7 + i] * axes[axis][i]; } return float(sum); };
    return {along(1), along(2), along(0), float(glass[3]), points(1), points(2), points(0), beside(1), beside(2), beside(0)};
}

// What an upscaler is given for one view.
struct UpscalerInput {
    ID3D12Resource* depth{}; uint32_t x{}, y{}; ViewSize size{}, out{}; // Where the view is in the depth, and what it comes out as.
    std::array<float, 2> shake{};
    ID3D12Resource* movement{}; uint32_t move_x{}, move_y{}; std::array<float, 2> move_scale{};
    bool fine_movement{}; // It may have a texel for every pixel made, not for every texel of the depth.
    bool inner{}, right{}; // Which view, and whether it lies in the right eye's column.
};

// ---- The depth of the picture being drawn, taken where DLSS or FSR is given it ----
class DepthTap {
    template <typename T> using ComPtr = Microsoft::WRL::ComPtr<T>;
public:
    static DepthTap& get() { static DepthTap tap{}; return tap; }
    // One column of the grid of views; at most a whole eye.
    bool setup(ID3D12Device* device, uint32_t width, uint32_t height) {
        std::scoped_lock lock{m_mutex};
        clear();
        const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, width, height + 1, 1, 1, DXGI_FORMAT_R32_FLOAT, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
        const D3D12_DESCRIPTOR_HEAP_DESC views{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, SLOTS * 5, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
        auto move = desc; move.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        D3D12_COMPUTE_PIPELINE_STATE_DESC pso{};
        pso.CS = {quad_views_warp_DepthComputeShader, sizeof(quad_views_warp_DepthComputeShader)};
        if (FAILED(device->CreateRootSignature(0, quad_views_warp_DepthComputeShader, sizeof(quad_views_warp_DepthComputeShader), IID_PPV_ARGS(&m_root)))) { return false; }
        pso.pRootSignature = m_root.Get();
        auto move_pso = pso; move_pso.CS = {quad_views_warp_MoveComputeShader, sizeof(quad_views_warp_MoveComputeShader)};
        if (FAILED(device->CreateComputePipelineState(&pso, IID_PPV_ARGS(&m_pso))) || FAILED(device->CreateComputePipelineState(&move_pso, IID_PPV_ARGS(&m_move_pso))) || FAILED(device->CreateDescriptorHeap(&views, IID_PPV_ARGS(&m_heap))) ||
            FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&m_fresh))) ||
            FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &move, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&m_fresh_move)))) { clear(); return false; }
        m_device = device;
        m_width = width; m_height = height;
        return true;
    }
    void reset() { std::scoped_lock lock{m_mutex}; clear(); }
    // Where an inner view begins, in the grid and here. Nought: nothing is wanted.
    void want(uint32_t inner_y, bool inner = true) { m_inner.store(inner); m_inner_y.store(inner_y); }
    // Before the game's own call. Changes the list's compute state and heaps, as DLSS itself is about to.
    // `frame`: the one being drawn, if known. True: the movement in the parameters was replaced; give it back with `give_back`.
    ID3D12Resource* take(ID3D12GraphicsCommandList* list, NgxParameters* parameters, const std::optional<DrawnFrame>& frame = {}) {
        UpscalerInput in{};
        if (list == nullptr || parameters == nullptr || parameters->Get("Depth", &in.depth) != FastDlssHint::OK) { return nullptr; }
        parameters->Get("DLSS.Input.Depth.Subrect.Base.X", &in.x);
        parameters->Get("DLSS.Input.Depth.Subrect.Base.Y", &in.y);
        if (parameters->Get("DLSS.Render.Subrect.Dimensions.Width", &in.size.w) != FastDlssHint::OK || parameters->Get("DLSS.Render.Subrect.Dimensions.Height", &in.size.h) != FastDlssHint::OK) { return nullptr; }
        parameters->Get("Jitter.Offset.X", &in.shake[0]);
        parameters->Get("Jitter.Offset.Y", &in.shake[1]);
        if (parameters->Get("MotionVectors", &in.movement) != FastDlssHint::OK) { in.movement = nullptr; }
        parameters->Get("DLSS.Input.MV.SubrectBase.X", &in.move_x); parameters->Get("DLSS.Input.MV.SubrectBase.Y", &in.move_y);
        parameters->Get("MV.Scale.X", &in.move_scale[0]); parameters->Get("MV.Scale.Y", &in.move_scale[1]);
        if (parameters->Get("OutWidth", &in.out.w) != FastDlssHint::OK || parameters->Get("OutHeight", &in.out.h) != FastDlssHint::OK) { in.out = {}; }
        in.fine_movement = true;
        in.inner = in.y != 0; in.right = in.x != 0; // Every view at its place in one large depth.
        auto* const right = take(list, in, frame);
        if (right == nullptr) { return nullptr; }
        parameters->Set("MotionVectors", right);
        return in.movement;
    }
    // The same for any upscaler. What comes back is the movement to give it instead, in state NON_PIXEL_SHADER_RESOURCE, or nothing.
    ID3D12Resource* take(ID3D12GraphicsCommandList* list, const UpscalerInput& in, const std::optional<DrawnFrame>& frame) {
        const auto inner_y = m_inner_y.load();
        if (inner_y == 0 || list == nullptr || in.depth == nullptr) { return nullptr; }
        auto shake = in.shake;
        for (auto& s : shake) { s *= float(shake_sign.load()); }
        // By the frame itself, where it is known: when the kind changes, the wish is already the next frame's. With both sharp areas
        // drawn each is in its own eye's column; the depth of this frame's eye is kept only if one eye alone may come next.
        const bool known = frame && frame->eye, both = known && frame->both_centres;
        if (in.inner && !m_inner.load() && (!known || both)) { return nullptr; }
        if (in.right != (in.inner && both && *frame->eye == 1)) { return nullptr; } // The left column only: all there is with one eye drawn.
        Movement move{};
        [&] {
            if (!frame || !frame->eye || in.movement == nullptr) { return; }
            const auto view = view_of(*frame->eye, in.inner);
            const auto size = in.size;
            if (!frame->drawn_before[view] || frame->frame - *frame->drawn_before[view] > 3) { return; }
            move = {in.movement, in.move_x, in.move_y, size, in.move_scale, frame->views[view], frame->before[view], frame->frame - *frame->drawn_before[view], frame->last_body, glass_seen(frame->glass, frame->views[view])};
            // Finer than the depth: one for every pixel DLSS makes.
            auto out = in.out;
            const auto desc = in.movement->GetDesc();
            if (out.w == 0 || out.h == 0 || out.w > desc.Width || out.h > desc.Height) { out = {uint32_t(desc.Width), desc.Height}; }
            // Such a texture holds this one view, in its shape; the coarse ones are as large as the whole grid.
            if (in.fine_movement && move.x == 0 && move.y == 0 && out.w * 5 > size.w * 6 && out.w * 2 <= size.w * 7 && desc.Width * 2 <= size.w * 7 && std::abs(double(out.h) - double(out.w) * size.h / size.w) < 3) { move.size = out; }
            for (auto& s : move.scale) { s *= float(sign.load()); }
        }();
        const bool right = copy(list, in.depth, in.x, in.y, in.size, in.inner ? inner_y : 0, in.inner, shake, move);
        if (known) { take_for_afw(list, in, *frame, shake, move, right); }
        return right && correct.load() ? m_right_move[in.inner].Get() : nullptr;
    }
    // The same view for UEVR's own warp, see QuadAfwWarp.hpp. right: `copy` has put the movement right.
    void take_for_afw(ID3D12GraphicsCommandList* list, const UpscalerInput& in, const DrawnFrame& frame, const std::array<float, 2>& shake, const Movement& move, bool right) {
        const auto format = view_format(in.depth->GetDesc().Format);
        if (format == DXGI_FORMAT_UNKNOWN || in.depth->GetDesc().SampleDesc.Count != 1) { return; }
        const auto view = view_of(*frame.eye, in.inner);
        AfwPasses::Given given{in.depth, format, in.x, in.y, in.size, shake};
        given.now = frame.views[view]; given.then = frame.before[view];
        if (m_was_moving) { given.game_move = move.texture; given.right_move = right ? m_right_move[in.inner].Get() : nullptr; given.move_x = move.x; given.move_y = move.y; given.move_size = move.size; given.move_scale = move.scale; given.frames = move.frames; }
        AfwPasses::get().take(list, given, frame, in.inner);
    }
    static DXGI_FORMAT view_format(DXGI_FORMAT format) {
        switch (format) {
        case DXGI_FORMAT_R32G8X24_TYPELESS: case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        case DXGI_FORMAT_R24G8_TYPELESS: case DXGI_FORMAT_D24_UNORM_S8_UINT: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
        case DXGI_FORMAT_R32_TYPELESS: case DXGI_FORMAT_D32_FLOAT: case DXGI_FORMAT_R32_FLOAT: return DXGI_FORMAT_R32_FLOAT;
        default: return DXGI_FORMAT_UNKNOWN;
        }
    }
    std::atomic<bool> correct{true}; // Give DLSS the corrected movement.
    std::atomic<int> sign{1}, shake_sign{1}; // To find out how the game counts.
    std::atomic<uint32_t> corrected{};
    // True: the corrected movement is ready in `m_right_move`.
    bool copy(ID3D12GraphicsCommandList* list, ID3D12Resource* depth, uint32_t x, uint32_t y, ViewSize size, uint32_t to_y, bool inner, std::array<float, 2> shake = {}, const Movement& move = {}) {
        const auto desc = depth->GetDesc();
        const auto format = view_format(desc.Format);
        if (format == DXGI_FORMAT_UNKNOWN) { return false; }
        std::scoped_lock lock{m_mutex};
        m_was_moving = false;
        if (m_fresh == nullptr || desc.SampleDesc.Count != 1 || size.w < 16 || size.h < 16 || size.w > m_width || to_y + size.h > m_height ||
            x + size.w > desc.Width || y + size.h > desc.Height) { return false; }
        // Only as the game has it: a texel for every texel of the depth.
        const auto moved = move.texture != nullptr ? move.texture->GetDesc() : D3D12_RESOURCE_DESC{};
        const bool moving = moved.Format == DXGI_FORMAT_R16G16_FLOAT && moved.SampleDesc.Count == 1 && move.x + move.size.w <= moved.Width && move.y + move.size.h <= moved.Height &&
            move.scale[0] != 0 && move.scale[1] != 0 && right_move(inner, moved);
        m_was_moving = moving;
        const auto step = m_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        const auto slot = m_slot++ % SLOTS * 5 * step;
        auto cpu = m_heap->GetCPUDescriptorHandleForHeapStart();
        auto gpu = m_heap->GetGPUDescriptorHandleForHeapStart();
        cpu.ptr += slot; gpu.ptr += slot;
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{format, D3D12_SRV_DIMENSION_TEXTURE2D, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
        srv.Texture2D.MipLevels = 1;
        m_device->CreateShaderResourceView(depth, &srv, cpu);
        cpu.ptr += step;
        const D3D12_UNORDERED_ACCESS_VIEW_DESC uav{DXGI_FORMAT_R32_FLOAT, D3D12_UAV_DIMENSION_TEXTURE2D}, move_uav{DXGI_FORMAT_R16G16_FLOAT, D3D12_UAV_DIMENSION_TEXTURE2D};
        srv.Format = DXGI_FORMAT_R16G16_FLOAT;
        m_device->CreateShaderResourceView(moving ? move.texture : nullptr, &srv, cpu); cpu.ptr += step;
        m_device->CreateUnorderedAccessView(m_fresh.Get(), nullptr, &uav, cpu); cpu.ptr += step;
        m_device->CreateUnorderedAccessView(m_fresh_move.Get(), nullptr, nullptr, cpu); cpu.ptr += step;
        m_device->CreateUnorderedAccessView(moving ? m_right_move[inner].Get() : nullptr, nullptr, &move_uav, cpu);
        std::array<int32_t, 52> constants{int32_t(x), int32_t(y), 0, int32_t(to_y), int32_t(size.w), int32_t(size.h), std::bit_cast<int32_t>(shake[0]), std::bit_cast<int32_t>(shake[1]), inner ? 2 : 0, int32_t(m_height)};
        if (moving) {
            const auto then = then_from_now(move.now, move.then);
            const std::array<float, 6> rest{move.scale[0], move.scale[1], float(move.now.lens[0][0]), float(move.now.lens[1][1]), float(move.now.lens[3][2]), float(move.frames) - 1};
            constants[10] = int32_t(move.x); constants[11] = int32_t(move.y);
            std::memcpy(&constants[12], rest.data(), sizeof(rest));
            constants[18] = int32_t(move.size.w); constants[19] = int32_t(move.size.h);
            std::memcpy(&constants[20], then.data(), sizeof(then));
            const auto step = way_seen(move.last_body, move.now.body, move.then), since = way_seen(move.then.body, move.now.body, move.then);
            if (step[3] > 0 && since[3] > 0) { std::memcpy(&constants[32], step.data(), sizeof(step)); std::memcpy(&constants[36], since.data(), sizeof(since)); }
            const std::array<float, 12> glass{move.glass[0], move.glass[1], move.glass[2], move.glass[3], float(move.now.lens[2][0]), float(move.now.lens[2][1]), move.glass[4], move.glass[5], move.glass[6], move.glass[7], move.glass[8], move.glass[9]};
            std::memcpy(&constants[40], glass.data(), sizeof(glass));
            change_state(list, m_right_move[inner].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        }
        ID3D12DescriptorHeap* const heaps[]{m_heap.Get()};
        list->SetDescriptorHeaps(1, heaps);
        list->SetComputeRootSignature(m_root.Get());
        list->SetPipelineState(m_pso.Get());
        list->SetComputeRoot32BitConstants(0, UINT(constants.size()), constants.data(), 0);
        list->SetComputeRootDescriptorTable(1, gpu);
        list->Dispatch((size.w + 7) / 8, (size.h + 7) / 8, 1);
        const bool rewritten = moving && (move.frames > 1 || move.glass[3] > 0);
        if (rewritten) { list->SetPipelineState(m_move_pso.Get()); list->Dispatch((move.size.w + 7) / 8, (move.size.h + 7) / 8, 1); }
        D3D12_RESOURCE_BARRIER done{D3D12_RESOURCE_BARRIER_TYPE_UAV};
        done.UAV.pResource = m_fresh.Get();
        list->ResourceBarrier(1, &done);
        done.UAV.pResource = m_fresh_move.Get();
        list->ResourceBarrier(1, &done);
        if (moving) { change_state(list, m_right_move[inner].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE); corrected.fetch_add(1); }
        m_size[inner].store(size);
        m_taken[inner].fetch_add(1);
        return rewritten;
    }
    bool wants_inner() const { return m_inner.load(); }
    ID3D12Resource* fresh() const { return m_fresh.Get(); }
    ID3D12Resource* for_dlss(bool inner) const { return m_right_move[inner].Get(); } // In state NON_PIXEL_SHADER_RESOURCE.
    ID3D12Resource* fresh_move() const { return m_fresh_move.Get(); }
    ViewSize size(bool inner) const { return m_size[inner].load(); }
    // For the replay of a recording, which fills `fresh` and `fresh_move` itself.
    void pretend(const std::array<ViewSize, 2>& sizes) { for (int i = 0; i < 2; ++i) { m_size[i].store(sizes[i]); m_taken[i].fetch_add(1); } m_inner.store(true); }
    // How often each view's depth came by; both must, or there is nothing to warp with.
    uint32_t taken() const { return m_inner.load() ? (std::min)(m_taken[0].load(), m_taken[1].load()) : m_taken[0].load(); }

private:
    static constexpr uint32_t SLOTS = 64;
    // Lists of the game that are still running may use what is replaced, which happens when the headset's resolution changes: kept.
    void clear() { if (m_fresh != nullptr) { m_old.push_back({m_root, m_pso, m_heap, m_fresh, m_fresh_move, m_right_move[0], m_right_move[1]}); }
        m_fresh.Reset(); m_fresh_move.Reset(); for (auto& m : m_right_move) { m.Reset(); } m_move_pso.Reset(); m_heap.Reset(); m_pso.Reset(); m_root.Reset(); m_device = nullptr; m_taken[0] = m_taken[1] = 0; }
    // As large as the game's, so that DLSS finds each view where it was.
    bool right_move(bool inner, const D3D12_RESOURCE_DESC& games) {
        auto& ours = m_right_move[inner];
        if (ours != nullptr) { const auto has = ours->GetDesc(); if (has.Width == games.Width && has.Height == games.Height) { return true; } m_old.push_back({ours}); ours.Reset(); }
        const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, games.Width, games.Height, 1, 1, DXGI_FORMAT_R16G16_FLOAT, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
        return SUCCEEDED(m_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&ours)));
    }
    std::mutex m_mutex{};
    ID3D12Device* m_device{};
    ComPtr<ID3D12RootSignature> m_root{};
    ComPtr<ID3D12PipelineState> m_pso{}, m_move_pso{};
    ComPtr<ID3D12DescriptorHeap> m_heap{};
    ComPtr<ID3D12Resource> m_fresh{}, m_fresh_move{};
    std::array<ComPtr<ID3D12Resource>, 2> m_right_move{};
    std::vector<std::array<ComPtr<ID3D12DeviceChild>, 7>> m_old{};
    uint32_t m_width{}, m_height{}, m_slot{};
    bool m_was_moving{}; // The view taken last had a movement to go by. Only the thread that runs the upscaler asks.
    std::atomic<uint32_t> m_inner_y{};
    std::atomic<bool> m_inner{true}; // Are the inner views' depths needed too?
    std::array<std::atomic<ViewSize>, 2> m_size{};
    std::array<std::atomic<uint32_t>, 2> m_taken{};
};

// ---- For frame generation: how both eyes' pictures moved since the ones handed over before, one of them made by the warp ----
// Two textures of movement and two of depth, for the outer and for the inner views, the left eye's half first. Resting in NON_PIXEL_SHADER_RESOURCE.
class WarpGuides {
    template <typename T> using ComPtr = Microsoft::WRL::ComPtr<T>;
public:
    static constexpr auto REST = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    bool setup(ID3D12Device* device, ID3D12Resource* depths, ID3D12Resource* moves, ID3D12Resource* told) {
        *this = {};
        D3D12_COMPUTE_PIPELINE_STATE_DESC pso{};
        pso.CS = {quad_views_warp_GuideComputeShader, sizeof(quad_views_warp_GuideComputeShader)};
        if (FAILED(device->CreateRootSignature(0, quad_views_warp_GuideComputeShader, sizeof(quad_views_warp_GuideComputeShader), IID_PPV_ARGS(&m_root)))) { return false; }
        pso.pRootSignature = m_root.Get();
        if (FAILED(device->CreateComputePipelineState(&pso, IID_PPV_ARGS(&m_pso)))) { return false; }
        m_device = device; m_read = {depths, moves, told};
        return true;
    }
    bool ready() const { return m_pso != nullptr; }
    // What is read must be in state READ. `sizes`: of each view's depth.
    bool record(ID3D12GraphicsCommandList* list, const DrawnFrame& frame, const std::array<ViewSize, 2>& sizes) {
        m_done = false;
        if (!ready() || !frame.eye || frame.both_centres) { m_last.reset(); return false; }
        m_first = !m_last || frame.frame - m_last->frame > 3 || frame.frame == m_last->frame || m_last->sizes != sizes;
        const uint32_t height = UINT(m_read[0]->GetDesc().Height);
        if (sizes != m_sizes && !resize(sizes)) { m_last.reset(); return false; }
        ID3D12DescriptorHeap* const heaps[]{m_heap.Get()};
        list->SetDescriptorHeaps(1, heaps);
        list->SetComputeRootSignature(m_root.Get());
        list->SetPipelineState(m_pso.Get());
        const auto& past = m_first ? frame : m_last->drawn;
        for (const bool inner : {false, true}) {
            change_state(list, m_motion[inner].Get(), REST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            change_state(list, m_depth[inner].Get(), REST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            auto table = m_heap->GetGPUDescriptorHandleForHeapStart();
            table.ptr += UINT64(inner ? 5 : 0) * m_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            list->SetComputeRootDescriptorTable(1, table);
            const auto size = sizes[inner];
            const auto cell = frame.layout.rect(view_of(0, inner));
            for (uint32_t eye = 0; eye < 2; ++eye) {
                const auto &now = frame.views[view_of(eye, inner)], &then = past.views[view_of(eye, inner)];
                const bool made = eye != *frame.eye;
                const uint32_t column = eye * frame.layout.column();
                std::array<int32_t, 33> c{int32_t(eye * size.w), 0, int32_t(size.w), int32_t(size.h), made ? 0 : int32_t(column), int32_t(cell.y), made ? int32_t(cell.w) : int32_t(size.w), made ? int32_t(cell.h) : int32_t(size.h)};
                const std::array<float, 6> lens{float(now.lens[0][0]), float(now.lens[1][1]), float(now.lens[2][0]), float(now.lens[2][1]), float(now.lens[3][2]), made ? 1.0f : 0.0f};
                std::memcpy(&c[8], lens.data(), sizeof(lens));
                c[14] = int32_t(column + (inner ? 2 : 0)); c[15] = int32_t(height - 1);
                const auto way = then_from_now(now, then);
                std::memcpy(&c[16], way.data(), sizeof(way));
                const auto walk = way_seen(then.body, now.body, then);
                std::memcpy(&c[28], walk.data(), sizeof(walk));
                c[32] = std::bit_cast<int32_t>(m_first ? 0.0f : float(frame.frame - m_last->frame));
                list->SetComputeRoot32BitConstants(0, UINT(c.size()), c.data(), 0);
                list->Dispatch((size.w + 7) / 8, (size.h + 7) / 8, 1);
            }
            change_state(list, m_motion[inner].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, REST);
            change_state(list, m_depth[inner].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, REST);
        }
        m_last = Last{frame.frame, frame, sizes};
        return m_done = true;
    }
    void none() { m_done = false; m_last.reset(); }
    bool done() const { return m_done; }   // For the frame just recorded.
    bool first() const { return m_first; } // Nothing came before it: its movement says nothing.
    ID3D12Resource* motion(bool inner) const { return m_motion[inner].Get(); }
    ID3D12Resource* depth(bool inner) const { return m_depth[inner].Get(); }
    ViewSize size(bool inner) const { return m_sizes[inner]; }

private:
    struct Last { uint32_t frame{}; DrawnFrame drawn{}; std::array<ViewSize, 2> sizes{}; };
    bool resize(const std::array<ViewSize, 2>& sizes) {
        // The card may still be busy with the old ones: kept. It happens only when the resolution or the DLSS level changes.
        if (m_heap != nullptr) { m_old.push_back({m_heap, m_motion[0], m_motion[1], m_depth[0], m_depth[1]}); }
        m_sizes = {}; m_heap.Reset();
        const D3D12_DESCRIPTOR_HEAP_DESC views{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 10, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
        if (sizes[0].w < 16 || sizes[1].w < 16 || FAILED(m_device->CreateDescriptorHeap(&views, IID_PPV_ARGS(&m_heap)))) { return false; }
        const auto step = m_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        auto at = m_heap->GetCPUDescriptorHandleForHeapStart();
        for (const bool inner : {false, true}) {
            for (uint32_t i = 0; i < 3; ++i, at.ptr += step) {
                D3D12_SHADER_RESOURCE_VIEW_DESC srv{i == 0 ? DXGI_FORMAT_R32_FLOAT : DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_SRV_DIMENSION_TEXTURE2D, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
                srv.Texture2D.MipLevels = 1;
                m_device->CreateShaderResourceView(m_read[i].Get(), &srv, at);
            }
            for (const bool depth : {false, true}) {
                auto& out = (depth ? m_depth : m_motion)[inner];
                out.Reset();
                const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, sizes[inner].w * 2ull, sizes[inner].h, 1, 1, depth ? DXGI_FORMAT_R32_FLOAT : DXGI_FORMAT_R16G16_FLOAT, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
                const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
                if (FAILED(m_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, REST, nullptr, IID_PPV_ARGS(&out)))) { return false; }
                m_device->CreateUnorderedAccessView(out.Get(), nullptr, nullptr, at);
                at.ptr += step;
            }
        }
        m_sizes = sizes;
        return true;
    }
    ComPtr<ID3D12Device> m_device{};
    ComPtr<ID3D12RootSignature> m_root{};
    ComPtr<ID3D12PipelineState> m_pso{};
    ComPtr<ID3D12DescriptorHeap> m_heap{};
    std::array<ComPtr<ID3D12Resource>, 3> m_read{};
    std::array<ComPtr<ID3D12Resource>, 2> m_motion{}, m_depth{};
    std::vector<std::array<ComPtr<ID3D12DeviceChild>, 5>> m_old{};
    std::array<ViewSize, 2> m_sizes{};
    std::optional<Last> m_last{};
    bool m_done{}, m_first{};
};

// ---- The warp ----
class FrameWarp {
    template <typename T> using ComPtr = Microsoft::WRL::ComPtr<T>;
public:
    static constexpr auto READ = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    // `grid`: the copy of the views' pictures, a column per eye, each eye's last one.
    bool setup(ID3D12Device* device, ID3D12Resource* grid, DXGI_FORMAT format) {
        *this = {};
        const auto pictures = grid->GetDesc();
        const auto eye_w = uint32_t(pictures.Width / 2), eye_h = pictures.Height;
        const auto texture = [&](uint32_t w, uint32_t h, DXGI_FORMAT f, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state, ComPtr<ID3D12Resource>& out) {
            const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, w, h, 1, 1, f, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, flags};
            const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
            D3D12_CLEAR_VALUE clear{f};
            const bool target = (flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) != 0;
            return SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, target ? &clear : nullptr, IID_PPV_ARGS(&out)));
        };
        const D3D12_DESCRIPTOR_HEAP_DESC srvs{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 5, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE}, rtvs{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 4}, dsvs{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1};
        if (!DepthTap::get().setup(device, eye_w, eye_h) ||
            !texture(eye_w * 2, eye_h + 1, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_NONE, READ, m_depths) ||
            !texture(eye_w * 2, eye_h + 1, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_NONE, READ, m_moves) ||
            !texture(eye_w / 2, eye_h / 2, SEED_FORMAT, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, READ, m_seeds[0]) ||
            !texture(eye_w / 2, eye_h / 2, SEED_FORMAT, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, READ, m_seeds[1]) ||
            !texture(eye_w / 2, eye_h / 2, DXGI_FORMAT_D32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE, m_nearest) ||
            !texture(eye_w, eye_h, format, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, READ, m_made) ||
            !texture(eye_w, eye_h, TOLD_FORMAT, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, READ, m_told) ||
            FAILED(device->CreateDescriptorHeap(&srvs, IID_PPV_ARGS(&m_srv))) || FAILED(device->CreateDescriptorHeap(&rtvs, IID_PPV_ARGS(&m_rtv))) || FAILED(device->CreateDescriptorHeap(&dsvs, IID_PPV_ARGS(&m_dsv))) ||
            FAILED(device->CreateRootSignature(0, quad_views_warp_WarpPixelShader, sizeof(quad_views_warp_WarpPixelShader), IID_PPV_ARGS(&m_root)))) { *this = {}; return false; }

        D3D12_GRAPHICS_PIPELINE_STATE_DESC pso{};
        pso.pRootSignature = m_root.Get();
        pso.VS = {quad_views_warp_WarpVertexShader, sizeof(quad_views_warp_WarpVertexShader)};
        pso.PS = {quad_views_warp_WarpPixelShader, sizeof(quad_views_warp_WarpPixelShader)};
        pso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        pso.SampleMask = UINT_MAX;
        pso.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
        pso.RasterizerState.DepthClipEnable = TRUE;
        pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pso.NumRenderTargets = 1;
        pso.RTVFormats[0] = format;
        pso.SampleDesc.Count = 1;
        bool made = SUCCEEDED(device->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(&m_warp)));
        pso.PS = {quad_views_warp_WarpToldPixelShader, sizeof(quad_views_warp_WarpToldPixelShader)};
        pso.NumRenderTargets = 2;
        pso.RTVFormats[1] = TOLD_FORMAT;
        if (FAILED(device->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(&m_warp_told)))) { m_warp_told.Reset(); }
        pso.NumRenderTargets = 1;
        pso.RTVFormats[1] = DXGI_FORMAT_UNKNOWN;
        pso.VS = {quad_views_warp_SeedVertexShader, sizeof(quad_views_warp_SeedVertexShader)};
        pso.PS = {quad_views_warp_SeedPixelShader, sizeof(quad_views_warp_SeedPixelShader)};
        pso.RTVFormats[0] = SEED_FORMAT;
        pso.DSVFormat = DXGI_FORMAT_D32_FLOAT;
        pso.DepthStencilState.DepthEnable = TRUE;
        pso.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        pso.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER;
        made = made && SUCCEEDED(device->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(&m_mesh)));
        if (!made) { *this = {}; return false; }

        m_step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        m_rtv_step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        const std::array<std::pair<ID3D12Resource*, DXGI_FORMAT>, 5> read{{{grid, format}, {m_depths.Get(), DXGI_FORMAT_R32_FLOAT}, {m_moves.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT}, {m_seeds[0].Get(), SEED_FORMAT}, {m_seeds[1].Get(), SEED_FORMAT}}};
        for (uint32_t i = 0; i < read.size(); ++i) {
            D3D12_SHADER_RESOURCE_VIEW_DESC srv{read[i].second, D3D12_SRV_DIMENSION_TEXTURE2D, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
            srv.Texture2D.MipLevels = 1;
            auto at = m_srv->GetCPUDescriptorHandleForHeapStart();
            at.ptr += size_t(i) * m_step;
            device->CreateShaderResourceView(read[i].first, &srv, at);
        }
        const std::array<std::pair<ID3D12Resource*, DXGI_FORMAT>, 4> drawn{{{m_seeds[0].Get(), SEED_FORMAT}, {m_seeds[1].Get(), SEED_FORMAT}, {m_made.Get(), format}, {m_told.Get(), TOLD_FORMAT}}};
        for (uint32_t i = 0; i < drawn.size(); ++i) {
            const D3D12_RENDER_TARGET_VIEW_DESC rtv{drawn[i].second, D3D12_RTV_DIMENSION_TEXTURE2D};
            device->CreateRenderTargetView(drawn[i].first, &rtv, target(i));
        }
        device->CreateDepthStencilView(m_nearest.Get(), nullptr, m_dsv->GetCPUDescriptorHandleForHeapStart());
        m_grid = grid;
        m_format = format;
        // Without it there is a warp, but no frame generation with it.
        if (m_warp_told != nullptr && !m_guides.setup(device, m_depths.Get(), m_moves.Get(), m_told.Get())) { m_warp_told.Reset(); }
        m_ready = true;
        return true;
    }
    ID3D12Resource* made() const { return m_made.Get(); } // One column: the made eye's outer view, below it the inner one. In state READ.
    float later{}; // For the replay of a recording: how many frames after the drawn one the picture is made for.
    int tint{}; // 1: where each pixel came from. 2: what moves by itself, green in the new picture and blue in the old one.

    // `frame.eye` was drawn; the grid already holds it and is in state READ. True: `made` now holds the other eye.
    // guides: also how both eyes' pictures moved, for frame generation.
    const WarpGuides& guides() const { return m_guides; }
    void no_guides() { m_guides.none(); }
    bool record(ID3D12GraphicsCommandList* list, const DrawnFrame& frame, bool guides = false) {
        auto& tap = DepthTap::get();
        guides = guides && m_warp_told != nullptr && !frame.both_centres;
        if (!guides) { m_guides.none(); }
        if (!m_ready || !frame.eye || tap.fresh() == nullptr || tap.taken() == 0) { return false; }
        const uint32_t fresh = *frame.eye & 1, held = fresh ^ 1;
        const auto& layout = frame.layout;
        const auto column = layout.column();

        // Presented again, or a frame with four views between: the other eye's picture is then not the one before this.
        Eye now{frame.frame, layout.column(), {frame.views[view_of(fresh, false)], frame.views[view_of(fresh, true)]}, {tap.size(false), tap.size(true)}, true, !frame.both_centres || tap.wants_inner()};
        for (const auto& [fresh_one, all] : {std::pair{tap.fresh(), m_depths.Get()}, std::pair{tap.fresh_move(), m_moves.Get()}}) {
        change_state(list, all, READ, D3D12_RESOURCE_STATE_COPY_DEST);
        change_state(list, fresh_one, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        const D3D12_TEXTURE_COPY_LOCATION from{fresh_one, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, to{all, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        const D3D12_BOX box{0, 0, 0, column, UINT(tap.fresh()->GetDesc().Height), 1};
        list->CopyTextureRegion(&to, fresh * column, 0, 0, &from, &box);
        change_state(list, fresh_one, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        change_state(list, all, D3D12_RESOURCE_STATE_COPY_DEST, READ);
        }
        m_eyes[fresh] = now;

        // Frame generation is told of each pixel's movement, which only the warp below does.
        if (!guides && AfwPasses::get().record(list, m_grid.Get(), READ, m_format, frame, m_made.Get(), READ, tint == 1)) {
            WarpRecorder::get().frame(list, m_grid.Get(), m_depths.Get(), m_moves.Get(), m_made.Get(), frame, now.depth);
            return true;
        }

        const auto& old = m_eyes[held];
        ID3D12DescriptorHeap* const heaps[]{m_srv.Get()};
        list->SetDescriptorHeaps(1, heaps);
        list->SetGraphicsRootSignature(m_root.Get());
        auto table = m_srv->GetGPUDescriptorHandleForHeapStart();
        list->SetGraphicsRootDescriptorTable(1, table);
        table.ptr += 3ull * m_step;
        list->SetGraphicsRootDescriptorTable(2, table);
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        change_state(list, m_made.Get(), READ, D3D12_RESOURCE_STATE_RENDER_TARGET);
        if (guides) { change_state(list, m_told.Get(), READ, D3D12_RESOURCE_STATE_RENDER_TARGET); }
        for (const bool inner : {false, true}) {
            if (inner && frame.both_centres) { break; }
            const auto cell = layout.rect(view_of(0, inner));
            const auto size = now.depth[inner];
            // After a frame with both sharp areas drawn, the held eye's depth there may not have been kept: then the fresh eye alone, once.
            const bool use_old = old.known && (!inner || old.inner_depth) && frame.frame - old.frame <= 3 && old.column == column && old.depth[inner] == size;
            const auto& target_view = frame.views[view_of(held, inner)];
            std::array<float, 62> constants{};
            camera(&constants[0], target_view, target_view);
            camera(&constants[20], old.known ? old.views[inner] : target_view, target_view);
            camera(&constants[40], now.views[inner], target_view);
            if (use_old) { for (int i = 0; i < 3; ++i) { constants[i] = float(now.views[inner].body[i] - old.views[inner].body[i]); } }
            constants[3] = float(cell.w); constants[7] = float(cell.h); constants[11] = float(size.w); constants[15] = float(size.h);
            constants[23] = float(held * column); constants[27] = float(cell.y); constants[31] = float(target_view.lens[3][2]); constants[35] = use_old ? float(frame.frame - old.frame) : 0.0f;
            constants[43] = float(fresh * column); constants[47] = inner ? 1.0f : 0.0f; constants[51] = later;
            constants[61] = float(tint);
            const uint32_t w = size.w / 2, h = size.h / 2;
            const D3D12_VIEWPORT coarse{0, 0, float(w), float(h), 0, 1};
            const D3D12_RECT coarse_rect{0, 0, LONG(w), LONG(h)};
            list->RSSetViewports(1, &coarse);
            list->RSSetScissorRects(1, &coarse_rect);
            list->SetPipelineState(m_mesh.Get());
            const auto nearest = m_dsv->GetCPUDescriptorHandleForHeapStart();
            constexpr float NONE[4]{};
            for (uint32_t source = use_old ? 0 : 1; source < 2; ++source) {
                constants[60] = float(source);
                list->SetGraphicsRoot32BitConstants(0, UINT(constants.size()), constants.data(), 0);
                change_state(list, m_seeds[source].Get(), READ, D3D12_RESOURCE_STATE_RENDER_TARGET);
                const auto seeds = target(source);
                list->OMSetRenderTargets(1, &seeds, FALSE, &nearest);
                list->ClearRenderTargetView(seeds, NONE, 1, &coarse_rect);
                list->ClearDepthStencilView(nearest, D3D12_CLEAR_FLAG_DEPTH, 0.0f, 0, 1, &coarse_rect);
                list->DrawInstanced(w * h * 6, 1, 0, 0);
                change_state(list, m_seeds[source].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, READ);
            }
            const D3D12_VIEWPORT whole{0, float(cell.y), float(cell.w), float(cell.h), 0, 1};
            const D3D12_RECT whole_rect{0, cell.y, LONG(cell.w), LONG(cell.y + cell.h)};
            const auto out = target(2);
            list->SetPipelineState(guides ? m_warp_told.Get() : m_warp.Get());
            list->OMSetRenderTargets(guides ? 2 : 1, &out, TRUE, nullptr);
            list->RSSetViewports(1, &whole);
            list->RSSetScissorRects(1, &whole_rect);
            list->DrawInstanced(3, 1, 0, 0);
        }
        change_state(list, m_made.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, READ);
        if (guides) { change_state(list, m_told.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, READ); m_guides.record(list, frame, now.depth); }
        WarpRecorder::get().frame(list, m_grid.Get(), m_depths.Get(), m_moves.Get(), m_made.Get(), frame, now.depth);
        return true;
    }

private:
    static constexpr DXGI_FORMAT SEED_FORMAT = DXGI_FORMAT_R32G32B32A32_FLOAT, TOLD_FORMAT = DXGI_FORMAT_R16G16B16A16_FLOAT;
    struct Eye { uint32_t frame{}, column{}; std::array<WarpView, 2> views{}; std::array<ViewSize, 2> depth{}; bool known{}, inner_depth{}; };
    D3D12_CPU_DESCRIPTOR_HANDLE target(uint32_t i) const { auto at = m_rtv->GetCPUDescriptorHandleForHeapStart(); at.ptr += size_t(i) * m_rtv_step; return at; }
    static void camera(float* out, const WarpView& view, const WarpView& from) {
        const auto axes = axes_of(view.pose.rotation);
        for (int i = 0; i < 3; ++i) {
            out[i] = float(view.pose.location[i] - from.pose.location[i]);
            for (int axis = 0; axis < 3; ++axis) { out[4 + axis * 4 + i] = float(axes[axis][i]); }
        }
        out[16] = float(view.lens[0][0]); out[17] = float(view.lens[1][1]); out[18] = float(view.lens[2][0]); out[19] = float(view.lens[2][1]);
    }
    ComPtr<ID3D12RootSignature> m_root{};
    ComPtr<ID3D12PipelineState> m_mesh{}, m_warp{}, m_warp_told{};
    ComPtr<ID3D12DescriptorHeap> m_srv{}, m_rtv{}, m_dsv{};
    ComPtr<ID3D12Resource> m_grid{}, m_depths{}, m_moves{}, m_nearest{}, m_made{}, m_told{};
    WarpGuides m_guides{};
    std::array<ComPtr<ID3D12Resource>, 2> m_seeds{};
    std::array<Eye, 2> m_eyes{};
    uint32_t m_step{}, m_rtv_step{};
    DXGI_FORMAT m_format{};
    bool m_ready{};
};
} // namespace uevr::quad_views
